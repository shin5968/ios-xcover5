/*
 * The eMMC of an Exynos phone (devices/xcover5) as a block device: the board's system partition
 * ([sboot] system_partition, USERDATA on the XCover5) behind the DesignWare MSHC dwmmc0, as S-Boot left
 * the card: powered, clocked, its bus set up and the user area selected. Nothing of that is touched.
 *
 * mtk_emmc_root() hands over to this on a board that lists "emmc-dwmmc" (boot-arg emmc_root=1), and
 * mtk_emmc_devfs() makes its nodes, /dev/emmc0 and /dev/remmc0, as for the MediaTek phone's eMMC.
 *
 * Polled PIO, one request at a time under a mutex, up to EMMC_MAX_BLOCKS a command: CMD17/CMD18 to read,
 * CMD24/CMD25 to write (with boot-arg emmcwrite=1 only; read only otherwise), the controller sending
 * CMD12 after a multi-block transfer itself. What the controller needs was measured on the XCover5
 * with the older tree's driver (its a5xelte_emmc.c, XCOVER5 part) and is said where it is used: the
 * FIFO's unit from HCON, its data register by the IP's version, HTO not an error in PIO, CMD12 and a
 * FIFO reset after any failure (else the next read returns the old transfer's data). Registers as the
 * DesignWare databook names them (Linux drivers/mmc/host/dw_mmc.h).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/buf.h>
#include <sys/conf.h>
#include <sys/disk.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mtk_emmc.h>
#include "hakios_board.h"
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define EMMC_PART        (hakios_board()->system_partition)
#define EMMC_MAX_BLOCKS  512u               /* 256 KB a command */
#define FIFO_DEPTH       64u                /* entries (the board's dt: fifo-depth) */

#define CTRL             0x000
#define CTRL_FIFO_RESET  (1u << 1)
#define CTRL_INT_ENABLE  (1u << 4)
#define CTRL_DMA_ENABLE  (1u << 5)
#define CTRL_USE_IDMAC   (1u << 25)
#define PWREN            0x004
#define CLKENA           0x010
#define TMOUT            0x014
#define BLKSIZ           0x01c
#define BYTCNT           0x020
#define INTMASK          0x024
#define CMDARG           0x028
#define CMD              0x02c
#define RINTSTS          0x044
#define STATUS           0x048
#define STATUS_DATA_BUSY (1u << 9)
#define VERID            0x06c
#define HCON             0x070
#define CLKSEL           0x0a8              /* Samsung's: a non-zero sample phase wants CMD_HOLD */

#define CMD_START        (1u << 31)
#define CMD_HOLD         (1u << 29)
#define CMD_STOP_ABORT   (1u << 14)
#define CMD_WAIT_DATA    (1u << 13)
#define CMD_SEND_STOP    (1u << 12)
#define CMD_WRITE        (1u << 10)
#define CMD_DATA         (1u << 9)
#define CMD_RESP_CRC     (1u << 8)
#define CMD_RESP         (1u << 6)

#define INT_RE           (1u << 1)
#define INT_CMD_DONE     (1u << 2)
#define INT_DATA_OVER    (1u << 3)
#define INT_TXDR         (1u << 4)
#define INT_RXDR         (1u << 5)
#define INT_HTO          (1u << 10)         /* the FIFO full or empty, the card clock held: not an error in PIO */
#define INT_ACD          (1u << 14)         /* the controller's own CMD12 is done */
#define INT_ERRORS       ((1u << 12) | (1u << 11) | (1u << 9) | (1u << 8) | (1u << 7) | (1u << 6) | INT_RE)

static vm_offset_t regs;
static uint32_t fifo_data, fifo_unit;       /* the data register; bytes a FIFO entry: 2, 4 or 8 */
static uint64_t part_lba, part_blocks;
static bool writable;
static int bmajor = -1, cmajor = -1;
static uint64_t buffer[EMMC_MAX_BLOCKS * 512 / 8];
static uint64_t n_reads, n_read_blocks, n_writes, n_written_blocks, n_errors;
static uint32_t last_rint, last_status, last_cmd;
static LCK_GRP_DECLARE(dwmmc_grp, "exynos-dwmmc");
static LCK_MTX_DECLARE(dwmmc_lock, &dwmmc_grp);

static inline uint32_t
rd(uint32_t off)
{
	return *(volatile uint32_t *)(regs + off);
}

static inline void
wr(uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(regs + off) = value;
}

static bool
wait_clear(uint32_t off, uint32_t bits, uint32_t spins)
{
	for (uint32_t i = 0; i < spins; i++) {
		if (!(rd(off) & bits)) {
			return true;
		}
	}
	return false;
}

static uint32_t
hold(uint32_t cmd)
{
	return ((rd(CLKSEL) >> 16) & 7u) ? cmd | CMD_HOLD : cmd;
}

/* After a failed CMD18/CMD25 the card is still in its data state: stop it, empty the FIFO. */
static void
abort_transfer(void)
{
	(void)wait_clear(CMD, CMD_START, 1000000);
	wr(RINTSTS, 0xffffffffu);
	wr(CMDARG, 0);
	wr(CMD, hold(CMD_START | CMD_RESP_CRC | CMD_RESP | CMD_STOP_ABORT | 12u));
	for (uint32_t i = 0; i < 1000000 && !(rd(RINTSTS) & INT_CMD_DONE); i++) {
	}
	(void)wait_clear(STATUS, STATUS_DATA_BUSY, 4000000);
	wr(CTRL, rd(CTRL) | CTRL_FIFO_RESET);
	(void)wait_clear(CTRL, CTRL_FIFO_RESET, 1000000);
	wr(RINTSTS, 0xffffffffu);
}

/* blocks at lba to or from buffer[]: lba is absolute, the caller keeps it inside the partition */
static int
transfer(uint64_t lba, uint32_t blocks, bool write)
{
	uint32_t ints = rd(INTMASK), words = blocks * 512u / fifo_unit, done = 0, command;
	uint64_t limit = 4000000ull + 400000ull * blocks;
	int error = 0;

	if (blocks == 0 || blocks > EMMC_MAX_BLOCKS || lba > 0xffffffffull) {
		return EINVAL;
	}
	if (!wait_clear(STATUS, STATUS_DATA_BUSY, 4000000)) {
		return EBUSY;
	}
	wr(INTMASK, 0);
	wr(CTRL, (rd(CTRL) & ~(CTRL_INT_ENABLE | CTRL_DMA_ENABLE | CTRL_USE_IDMAC)) | CTRL_FIFO_RESET);
	if (!wait_clear(CTRL, CTRL_FIFO_RESET, 1000000)) {
		error = ETIMEDOUT;
		goto out;
	}
	wr(TMOUT, 0x573177ffu);                 /* (the value the older driver ran with on this phone) */
	wr(BLKSIZ, 512);
	wr(BYTCNT, blocks * 512u);
	wr(RINTSTS, 0xffffffffu);
	wr(CMDARG, (uint32_t)lba);              /* a high-capacity card: addressed by block */
	command = CMD_START | CMD_WAIT_DATA | CMD_DATA | CMD_RESP_CRC | CMD_RESP | (write ? CMD_WRITE : 0);
	command |= blocks > 1 ? CMD_SEND_STOP | (write ? 25u : 18u) : (write ? 24u : 17u);
	last_cmd = command & 0x3f;
	wr(CMD, hold(command));
	for (uint64_t i = 0;; i++) {
		uint32_t pending = rd(RINTSTS), fifo = (rd(STATUS) >> 17) & 0x1fffu;

		if (pending & INT_HTO) {
			wr(RINTSTS, INT_HTO);
		}
		if (pending & INT_ERRORS) {
			last_rint = pending;
			last_status = rd(STATUS);
			error = EIO;
			goto out;
		}
		if (write) {
			for (; fifo < FIFO_DEPTH && done < words; fifo++, done++) {
				if (fifo_unit == 8) {
					/* (a 64-bit entry as two 32-bit accesses, low word first) */
					wr(fifo_data, (uint32_t)buffer[done]);
					wr(fifo_data + 4, (uint32_t)(buffer[done] >> 32));
				} else if (fifo_unit == 4) {
					wr(fifo_data, ((uint32_t *)buffer)[done]);
				} else {
					*(volatile uint16_t *)(regs + fifo_data) = ((uint16_t *)buffer)[done];
				}
			}
			if (pending & INT_TXDR) {
				wr(RINTSTS, INT_TXDR);
			}
		} else {
			for (; fifo > 0 && done < words; fifo--, done++) {
				if (fifo_unit == 8) {
					uint32_t lo = rd(fifo_data), hi = rd(fifo_data + 4);

					buffer[done] = (uint64_t)lo | (uint64_t)hi << 32;
				} else if (fifo_unit == 4) {
					((uint32_t *)buffer)[done] = rd(fifo_data);
				} else {
					((uint16_t *)buffer)[done] = *(volatile uint16_t *)(regs + fifo_data);
				}
			}
			if (pending & INT_RXDR) {
				wr(RINTSTS, INT_RXDR);
			}
		}
		if (done == words && (pending & INT_DATA_OVER) && (pending & INT_CMD_DONE)) {
			break;
		}
		if (i == limit) {
			last_rint = pending;
			last_status = rd(STATUS);
			error = ETIMEDOUT;
			goto out;
		}
	}
	if (blocks > 1) {
		for (uint32_t i = 0; i < 1000000 && !(rd(RINTSTS) & INT_ACD); i++) {
		}
	}
	if ((write || blocks > 1) && !wait_clear(STATUS, STATUS_DATA_BUSY, 4000000)) {
		error = ETIMEDOUT;
	}
out:
	if (error) {
		n_errors++;
		abort_transfer();
	}
	wr(RINTSTS, 0xffffffffu);
	wr(INTMASK, ints);
	return error;
}

static int
transfer_retrying(uint64_t lba, uint32_t blocks, bool write)
{
	int error = 0;

	for (int i = 0; i < 3; i++) {
		if ((error = transfer(lba, blocks, write)) == 0) {
			return 0;
		}
	}
	printf("emmc: CMD%u at block %llu, %u blocks: error %d, RINTSTS %#x STATUS %#x\n", last_cmd, lba, blocks,
	    error, last_rint, last_status);
	return error;
}

static bool
name_is(const uint8_t *utf16, const char *name)
{
	size_t k;

	for (k = 0; name[k]; k++) {
		char c = name[k], g = (char)utf16[2 * k];

		if (utf16[2 * k + 1] != 0 || (g | 0x20) != (c | 0x20)) {    /* (Samsung's GPT names are upper case) */
			return false;
		}
	}
	return utf16[2 * k] == 0 && utf16[2 * k + 1] == 0;
}

/*
 * As long as the APFS containers at the partition's start, back to back, when there are any: what the
 * system image is (tools/sboot/mkuserdata.py writes it there), as mtk_emmc.c measures it. The rest of the
 * partition is whatever was on it before.
 */
static void
measure_apfs(void)
{
	const uint32_t *w = (const uint32_t *)buffer;
	uint64_t at = 0, n;

	while (at < part_blocks * 512) {
		uint32_t bs;

		if (transfer_retrying(part_lba + at / 512, 1, false) != 0 || w[8] != 0x4253584eu) {        /* "NXSB" */
			break;
		}
		bs = w[9];
		memcpy(&n, (const uint8_t *)buffer + 40, 8);
		if (bs < 512 || bs > 65536 || n == 0 || n * bs > part_blocks * 512 - at) {
			break;
		}
		at += n * bs;
	}
	if (at != 0) {
		printf("emmc: %llu MB of APFS containers at the start of %s\n", at >> 20, EMMC_PART);
		part_blocks = at / 512;
	}
}

static bool
find_partition(void)
{
	const uint8_t *b = (const uint8_t *)buffer;
	uint64_t entries_lba, first, last;
	uint32_t count, size;

	if (transfer_retrying(1, 1, false) != 0 || memcmp(b, "EFI PART", 8) != 0) {
		printf("emmc: no GPT at block 1\n");
		return false;
	}
	memcpy(&entries_lba, b + 72, 8);
	memcpy(&count, b + 80, 4);
	memcpy(&size, b + 84, 4);
	if (count > 128 || size != 128 || transfer_retrying(entries_lba, count * size / 512, false) != 0) {
		printf("emmc: the GPT's entries: %u of %u bytes\n", count, size);
		return false;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *e = b + i * size;

		if (!name_is(e + 56, EMMC_PART)) {
			continue;
		}
		memcpy(&first, e + 32, 8);
		memcpy(&last, e + 40, 8);
		if (first == 0 || last < first) {
			break;
		}
		part_lba = first;
		part_blocks = last - first + 1;
		measure_apfs();
		return true;
	}
	printf("emmc: no %s partition\n", EMMC_PART);
	return false;
}

/* ---- the devices ---- */

static int
dwmmc_open(__unused dev_t dev, int flags, __unused int devtype, __unused proc_t p)
{
	return (flags & FWRITE) && !writable ? EROFS : 0;
}

static int
dwmmc_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	return 0;
}

static void
dwmmc_strategy(buf_t bp)
{
	uint64_t block = (uint64_t)buf_blkno(bp);
	uint32_t count = buf_count(bp), done = 0;
	uint8_t *data = (uint8_t *)buf_dataptr(bp);
	bool write = !(buf_flags(bp) & B_READ);
	int error = 0;

	if (write && !writable) {
		error = EROFS;
		goto out;
	}
	if (block >= part_blocks) {
		buf_setresid(bp, count);
		error = block == part_blocks ? 0 : EINVAL;
		goto out;
	}
	if (count > (part_blocks - block) * 512) {
		count = (uint32_t)((part_blocks - block) * 512);
	}
	lck_mtx_lock(&dwmmc_lock);
	while (done < count && error == 0) {
		uint32_t bytes = count - done, blocks;

		blocks = (bytes + 511) / 512;
		if (blocks > EMMC_MAX_BLOCKS) {
			blocks = EMMC_MAX_BLOCKS;
			bytes = blocks * 512;
		}
		if (write) {
			if (bytes % 512) {
				/* a part block: what the rest of it holds first */
				if ((error = transfer_retrying(part_lba + block + done / 512, blocks, false)) != 0) {
					break;
				}
			}
			memcpy(buffer, data + done, bytes);
			error = transfer_retrying(part_lba + block + done / 512, blocks, true);
			n_writes++;
			n_written_blocks += blocks;
		} else {
			error = transfer_retrying(part_lba + block + done / 512, blocks, false);
			if (error == 0) {
				memcpy(data + done, buffer, bytes);
			}
			n_reads++;
			n_read_blocks += blocks;
		}
		done += bytes;
	}
	lck_mtx_unlock(&dwmmc_lock);
	buf_setresid(bp, buf_count(bp) - (error ? 0 : done));
out:
	if (error) {
		buf_seterror(bp, error);
	}
	buf_biodone(bp);
}

static int
dwmmc_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused proc_t p)
{
	switch (cmd) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = 512;
		return 0;
	case DKIOCSETBLOCKSIZE:
		return *(uint32_t *)data == 512 ? 0 : EINVAL;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = part_blocks;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = writable ? 1 : 0;
		return 0;
	case DKIOCGETMAXBLOCKCOUNTREAD:
	case DKIOCGETMAXBLOCKCOUNTWRITE:
		*(uint64_t *)data = EMMC_MAX_BLOCKS;
		return 0;
	case DKIOCSYNCHRONIZE:
	case DKIOCSYNCHRONIZECACHE:
		return 0;                       /* every write has reached the card when it returns */
	default:
		return ENOTTY;
	}
}

static int
dwmmc_size(__unused dev_t dev)
{
	return 512;
}

static int
dwmmc_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(dwmmc_strategy, NULL, dev, B_READ, (u_int (*)(buf_t))dwmmc_size, uio, 512);
}

static int
dwmmc_write(dev_t dev, struct uio *uio, __unused int ioflag)
{
	return physio(dwmmc_strategy, NULL, dev, B_WRITE, (u_int (*)(buf_t))dwmmc_size, uio, 512);
}

static const struct bdevsw dwmmc_bdevsw = {
	.d_open     = dwmmc_open,
	.d_close    = dwmmc_close,
	.d_strategy = dwmmc_strategy,
	.d_ioctl    = dwmmc_ioctl,
	.d_dump     = eno_dump,
	.d_psize    = dwmmc_size,
	.d_type     = D_DISK,
};

static const struct cdevsw dwmmc_cdevsw = {
	.d_open       = dwmmc_open,
	.d_close      = dwmmc_close,
	.d_read       = dwmmc_read,
	.d_write      = dwmmc_write,
	.d_ioctl      = dwmmc_ioctl,
	.d_stop       = eno_stop,
	.d_reset      = eno_reset,
	.d_ttys       = NULL,
	.d_select     = eno_select,
	.d_mmap       = eno_mmap,
	.d_strategy   = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type       = D_DISK,
};

int
exynos_dwmmc_root(dev_t *root)
{
	uint32_t hcon, version, width, on = 0;
	uint64_t t0 = mach_absolute_time(), ns;

	if (bmajor >= 0) {
		*root = makedev(bmajor, 0);
		return 0;
	}
	if (!hakios_board_wants(HAKIOS_HAS_EMMC_DWMMC, "emmc_root=1") || EMMC_PART == NULL) {
		return ENXIO;
	}
	regs = ml_io_map(hakios_board()->blocks.dwmmc0, 0x1000);
	if (regs == 0) {
		return ENXIO;
	}
	hcon = rd(HCON);
	version = rd(VERID) & 0xffffu;
	width = (hcon >> 7) & 7u;
	printf("emmc: dwmmc0 at %#llx: VERID %#x HCON %#x CTRL %#x PWREN %#x CLKENA %#x STATUS %#x CLKSEL %#x\n",
	    hakios_board()->blocks.dwmmc0, rd(VERID), hcon, rd(CTRL), rd(PWREN), rd(CLKENA), rd(STATUS), rd(CLKSEL));
	if (version == 0 || version == 0xffff || width > 2 || !(rd(PWREN) & 1u) || !(rd(CLKENA) & 1u)) {
		printf("emmc: the controller is not as S-Boot leaves it: nothing is done\n");
		return ENXIO;
	}
	fifo_unit = 2u << width;
	fifo_data = version < 0x240a ? 0x100 : 0x200;
	lck_mtx_lock(&dwmmc_lock);
	if (!find_partition()) {
		lck_mtx_unlock(&dwmmc_lock);
		return ENXIO;
	}
	/* how fast: the first 4 MB, which the root's mount reads anyway */
	for (uint32_t at = 0; at < 4 * 2048 && at + EMMC_MAX_BLOCKS <= part_blocks; at += EMMC_MAX_BLOCKS) {
		if (transfer_retrying(part_lba + at, EMMC_MAX_BLOCKS, false) != 0) {
			break;
		}
	}
	lck_mtx_unlock(&dwmmc_lock);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	(void)PE_parse_boot_argn("emmcwrite", &on, sizeof(on));
	writable = on != 0;
	printf("emmc: %s at block %llu, %llu MB, %s; the first 4 MB in %llu ms\n", EMMC_PART, part_lba,
	    (part_blocks * 512) >> 20, writable ? "read and write (emmcwrite=1)" : "read only", ns / 1000000);
	bmajor = bdevsw_add(-1, &dwmmc_bdevsw);
	if (bmajor < 0 || (cmajor = cdevsw_add_with_bdev(-1, &dwmmc_cdevsw, bmajor)) < 0) {
		printf("emmc: no room among the devices (%d, %d)\n", bmajor, cmajor);
		return ENXIO;
	}
	*root = makedev(bmajor, 0);
	return 0;
}

void
exynos_dwmmc_devfs(void)
{
	if (bmajor < 0 || cmajor < 0) {
		return;
	}
	if (devfs_make_node(makedev(bmajor, 0), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0640, "emmc0") == NULL ||
	    devfs_make_node(makedev(cmajor, 0), DEVFS_CHAR, UID_ROOT, GID_OPERATOR, 0640, "remmc0") == NULL) {
		printf("emmc: no /dev nodes\n");
	}
}

/* sysctl kern.hakios.dwmmc */
static int
dwmmc_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[200];

	snprintf(line, sizeof(line), "dwmmc: %llu reads (%llu MB), %llu writes (%llu MB), %llu errors; last RINTSTS %#x",
	    n_reads, n_read_blocks >> 11, n_writes, n_written_blocks >> 11, n_errors, last_rint);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

SYSCTL_DECL(_kern_hakios);
SYSCTL_PROC(_kern_hakios, OID_AUTO, dwmmc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, dwmmc_sysctl, "A",
    "the Exynos eMMC: reads, writes and errors");
