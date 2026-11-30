/*
 * The loader for a phone that Samsung's S-Boot starts (devices/xcover5): S-Boot loads the BOOT image's
 * kernel, which is this, and its ramdisk, which is the payload of loader/mkpayload.py ("XNUP": the kernel's
 * Mach-O, the device tree tools/sboot/mkadt.py made, the boot arguments). This copies the kernel's
 * segments into its RAM, puts the device tree and boot_args after it and starts it, as mtkloader.c's
 * run_xnu() does on the MediaTek phone -- with nothing of Android behind it and no way back.
 *
 * Entry (start.S): EL1, MMU and caches off, so every access is to device memory (build.sh: no SIMD,
 * strict alignment). What it says goes to the panel (S-Boot leaves its framebuffer scanned out) and to
 * a log zone in DRAM that a reboot keeps ([sboot] log_loader).
 *
 * The board's values are constants from tools/boards.py (build.sh writes sboot_board.h).
 */
#include <stdint.h>
#include "sboot_board.h"
#include "font8x16.h"

#define KERNEL_VIRT_BASE    0xfffffff004000000ULL       /* boot_args.virtBase: as mtkloader.c */
#define PAGE_SIZE           0x4000ULL                   /* what the kernel's pages may be */
#define BOOT_LINE_LENGTH    608
#define PAYLOAD_MAGIC       0x50554e58u                 /* "XNUP" */
#define MH_MAGIC_64         0xfeedfacfu
#define LC_SEGMENT_64       0x19
#define LC_UNIXTHREAD       0x5
#define FDT_MAGIC           0xd00dfeedu

uint64_t sboot_boot_args;               /* start.S passes it to the kernel */

/* ---- memory, device memory: aligned words where it can, bytes where it must ---- */

static void copy(uint64_t dst, uint64_t src, uint64_t n)
{
	if (!((dst | src) & 7)) {
		for (; n >= 8; n -= 8, dst += 8, src += 8) {
			*(volatile uint64_t *)dst = *(volatile uint64_t *)src;
		}
	}
	for (; n; n--, dst++, src++) {
		*(volatile uint8_t *)dst = *(volatile uint8_t *)src;
	}
}

static void zero(uint64_t dst, uint64_t n)
{
	for (; n && (dst & 7); n--, dst++) {
		*(volatile uint8_t *)dst = 0;
	}
	for (; n >= 8; n -= 8, dst += 8) {
		*(volatile uint64_t *)dst = 0;
	}
	for (; n; n--, dst++) {
		*(volatile uint8_t *)dst = 0;
	}
}

static uint32_t rd32(uint64_t a)
{
	return *(volatile uint32_t *)a;
}

static uint32_t be32(uint64_t a)
{
	const volatile uint8_t *p = (const volatile uint8_t *)a;

	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t rd64(uint64_t a)
{
	return (uint64_t)rd32(a) | (uint64_t)rd32(a + 4) << 32;
}

/* ---- what it says: the panel (two pixels a font pixel) and the log zone ---- */

struct log_zone {
	uint32_t sig, start, size;
	uint8_t data[];
};
#define LOG_SIG             0x43474244u                 /* "DBGC", as the older XCover5 loader had it */

static uint32_t cx, cy, fg = 0xffffffffu;
static uint32_t log_len;

static void px(uint32_t x, uint32_t y, uint32_t c)
{
	*(volatile uint32_t *)(SBOOT_FB_BASE + (uint64_t)y * SBOOT_FB_PITCH + x * 4ull) = c;
}

static void fill(uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, uint32_t c)
{
	for (uint32_t y = y0; y < y0 + h && y < SBOOT_FB_HEIGHT; y++) {
		for (uint32_t x = x0; x < x0 + w && x < SBOOT_FB_WIDTH; x++) {
			px(x, y, c);
		}
	}
}

static void newline(void)
{
	cx = 0;
	cy += 32;
	if (cy + 32 > SBOOT_FB_HEIGHT) {
		cy = 16;
	}
	fill(0, cy, SBOOT_FB_WIDTH, 32, 0xff000000u);
}

static void putc_(char c)
{
	volatile struct log_zone *z = (volatile struct log_zone *)SBOOT_LOG_LOADER;

	if (log_len < SBOOT_LOG_SIZE - 12) {
		z->data[log_len++] = (uint8_t)c;
		z->size = log_len;
	}
	if (c == '\n') {
		newline();
		return;
	}
	if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) {
		c = '?';
	}
	if (cx + 16 > SBOOT_FB_WIDTH) {
		newline();
	}
	const unsigned char *g = font8x16[(unsigned char)c - 0x20];
	for (uint32_t row = 0; row < 32; row++) {
		for (uint32_t col = 0; col < 16; col++) {
			px(cx + col, cy + row, (g[row / 2] & (0x80 >> (col / 2))) ? fg : 0xff000000u);
		}
	}
	cx += 16;
}

static void out(const char *s)
{
	while (*s) {
		putc_(*s++);
	}
}

static void hex(uint64_t v)
{
	char b[19];
	int n = 0;

	b[n++] = '0';
	b[n++] = 'x';
	for (int shift = 60; shift >= 0; shift -= 4) {
		unsigned d = (unsigned)(v >> shift) & 15;
		if (d || n > 2 || shift == 0) {
			b[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		}
	}
	b[n] = 0;
	out(b);
}

static void kv(const char *k, uint64_t v)
{
	out(k);
	out(" ");
	hex(v);
	out(" ");
}

static uint64_t fail(const char *why)
{
	fg = 0xffff4040u;
	out("\nSTOP: ");
	out(why);
	out("\nPower + volume down for 7 s restarts.\n");
	return 0;
}

/* ---- S-Boot's device tree: /chosen's linux,initrd-start and -end ---- */

static int fdt_chosen(uint64_t fdt, const char *want, uint64_t *value)
{
	uint64_t structs, strings;
	int depth = 0, in_chosen = 0;

	if (be32(fdt) != FDT_MAGIC) {
		return 0;
	}
	structs = fdt + be32(fdt + 8);
	strings = fdt + be32(fdt + 12);
	for (uint64_t p = structs;;) {
		uint32_t token = be32(p);

		p += 4;
		if (token == 1) {                       /* FDT_BEGIN_NODE */
			const volatile char *name = (const volatile char *)p;
			uint32_t n = 0;

			while (name[n]) {
				n++;
			}
			depth++;
			in_chosen = depth == 2 && n == 6 && name[0] == 'c' && name[1] == 'h' && name[2] == 'o' &&
			    name[3] == 's' && name[4] == 'e' && name[5] == 'n';
			p += (n + 4) & ~3u;
		} else if (token == 2) {                /* FDT_END_NODE */
			depth--;
			in_chosen = 0;
		} else if (token == 3) {                /* FDT_PROP */
			uint32_t len = be32(p), off = be32(p + 4);
			const volatile char *name = (const volatile char *)(strings + off);
			int same = in_chosen;

			for (uint32_t i = 0; same; i++) {
				if (name[i] != want[i]) {
					same = 0;
				} else if (!want[i]) {
					break;
				}
			}
			if (same && (len == 4 || len == 8)) {
				*value = len == 4 ? be32(p + 8) : (uint64_t)be32(p + 8) << 32 | be32(p + 12);
				return 1;
			}
			p += 8 + ((len + 3) & ~3u);
		} else if (token == 4) {                /* FDT_NOP */
		} else {
			return 0;                       /* FDT_END, or not a tree */
		}
	}
}

/* ---- the payload: entries of loader/mkpayload.py ---- */

struct entry {
	uint64_t data, size;
};

static int payload_find(uint64_t base, uint64_t length, const char *name, struct entry *e)
{
	uint64_t end, p;

	if (length < 8 || rd32(base) != PAYLOAD_MAGIC) {
		return 0;
	}
	end = base + 8 + rd32(base + 4);
	if (end > base + length) {
		end = base + length;
	}
	for (p = base + 8; p + 24 <= end;) {
		const volatile char *n = (const volatile char *)p;
		uint64_t size = rd32(p + 16);
		int same = 1;

		if (!n[0]) {
			break;
		}
		for (int i = 0; i < 16; i++) {
			if (n[i] != name[i]) {
				same = 0;
				break;
			}
			if (!name[i]) {
				break;
			}
		}
		if (size > end - p - 24) {
			return 0;
		}
		if (same) {
			e->data = p + 24;
			e->size = size;
			return 1;
		}
		p += 24 + ((size + 15) & ~15ull);
	}
	return 0;
}

/* ---- boot_args (pexpert/pexpert/arm64/boot.h, revision 2) ---- */

struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};
struct boot_args {
	uint16_t revision, version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char commandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};
_Static_assert(__builtin_offsetof(struct boot_args, video) == 40, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, deviceTreeP) == 96, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, commandLine) == 108, "boot_args");
_Static_assert(__builtin_offsetof(struct boot_args, bootFlags) == 720, "boot_args");

/* A property NAME of 16 bytes in the device tree at dt (Apple's format: name[32], u32 length, value): two
 * values written into it. The first one of that name; 0 when there is none. */
static int adt_set_reg(uint64_t dt, uint64_t size, const char *name, uint64_t a, uint64_t b)
{
	uint32_t n = 0;

	while (name[n]) {
		n++;
	}
	for (uint64_t p = dt; p + 36 + 16 <= dt + size; p += 4) {
		const volatile char *s = (const volatile char *)p;
		uint32_t i;

		for (i = 0; i < n && s[i] == name[i]; i++) {
		}
		if (i == n && s[n] == 0 && rd32(p + 32) == 16) {
			*(volatile uint32_t *)(p + 36) = (uint32_t)a;
			*(volatile uint32_t *)(p + 40) = (uint32_t)(a >> 32);
			*(volatile uint32_t *)(p + 44) = (uint32_t)b;
			*(volatile uint32_t *)(p + 48) = (uint32_t)(b >> 32);
			return 1;
		}
	}
	return 0;
}

/* The 8-byte property NAME in the device tree at dt: its value, or 0 when there is none. */
static uint64_t adt_get_u64(uint64_t dt, uint64_t size, const char *name)
{
	uint32_t n = 0;

	while (name[n]) {
		n++;
	}
	for (uint64_t p = dt; p + 36 + 8 <= dt + size; p += 4) {
		const volatile char *s = (const volatile char *)p;
		uint32_t i;

		for (i = 0; i < n && s[i] == name[i]; i++) {
		}
		if (i == n && s[n] == 0 && rd32(p + 32) == 8) {
			return rd32(p + 36) | (uint64_t)rd32(p + 40) << 32;
		}
	}
	return 0;
}

static uint64_t pa_of(uint64_t va)
{
	return SBOOT_XNU_BASE + (va - KERNEL_VIRT_BASE);
}

#if defined(SBOOT_KEY_VOLDOWN) && defined(SBOOT_KEY_VOLUP)
/*
 * The previous boot's kernel log ([sboot] log_kernel, written by bsd/dev/hakios_ramlog.c), when volume down
 * is held as the loader starts: one 8x16 character a cell, the newest page first; volume up shows an older
 * page, volume down a newer one. It stays until the phone is restarted (power + volume down for 7 s).
 */
#define VIEW_COLS           (SBOOT_FB_WIDTH / 8)
#define VIEW_ROWS           (SBOOT_FB_HEIGHT / 16 - 1)

static int key_down(uint64_t reg, unsigned bit)
{
	return !(rd32(reg) & (1u << bit));
}

static void wait_ms(uint64_t ms)
{
	uint64_t f, t0, t;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	if (f == 0) {
		f = 26000000;                   /* (the Exynos 850's timer, should the register be 0) */
	}
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t0));
	do {
		__asm__ volatile("mrs %0, cntpct_el0" : "=r"(t));
	} while (t - t0 < f / 1000 * ms);
}

static void cell(uint32_t col, uint32_t row, char c, uint32_t color)
{
	const unsigned char *g;

	if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) {
		c = ' ';
	}
	g = font8x16[(unsigned char)c - 0x20];
	for (uint32_t y = 0; y < 16; y++) {
		for (uint32_t x = 0; x < 8; x++) {
			px(col * 8 + x, row * 16 + y, (g[y] & (0x80 >> x)) ? color : 0xff000000u);
		}
	}
}

/* Rows of the text as the panel shows them (a line longer than the panel goes on in the next row);
 * draw those from `first` on, at screen row 1 and down, when draw is set. Returns how many rows there are. */
static uint32_t view_rows(uint64_t text, uint32_t n, uint32_t first, int draw)
{
	uint32_t row = 0, col = 0;

	for (uint32_t i = 0; i < n; i++) {
		char c = *(volatile char *)(text + i);

		if (c == '\n' || col == VIEW_COLS) {
			if (draw && row >= first && row - first < VIEW_ROWS) {
				for (; col < VIEW_COLS; col++) {
					cell(col, row - first + 1, ' ', 0);
				}
			}
			row++;
			col = 0;
			if (c == '\n') {
				continue;
			}
		}
		if (draw && row >= first && row - first < VIEW_ROWS) {
			cell(col, row - first + 1, c, 0xffffffffu);
		}
		col++;
	}
	return row + 1;
}

static void __attribute__((noreturn)) show_previous_log(void)
{
	volatile struct log_zone *z = (volatile struct log_zone *)SBOOT_LOG_KERNEL;
	uint32_t n = z->size, rows, page = 0, pages;
	uint64_t text = SBOOT_LOG_KERNEL + 12;
	int held = 1;

	fill(0, 0, SBOOT_FB_WIDTH, SBOOT_FB_HEIGHT, 0xff000000u);
	if (z->sig != LOG_SIG || n == 0 || n > SBOOT_LOG_SIZE - 12) {
		cy = 16;
		fg = 0xffff4040u;
		out("no kernel log from the previous boot\n");
		for (;;) {
			__asm__ volatile("wfe");
		}
	}
	rows = view_rows(text, n, 0, 0);
	pages = (rows + VIEW_ROWS - 1) / VIEW_ROWS;
	for (;;) {
		uint32_t last = rows > VIEW_ROWS * (page + 1) ? rows - VIEW_ROWS * (page + 1) : 0;
		const char *head = "PREVIOUS KERNEL LOG  vol up: older  vol down: newer  page ";
		uint32_t col = 0;

		for (; head[col]; col++) {
			cell(col, 0, head[col], 0xffffff00u);
		}
		cell(col++, 0, (char)('0' + (page + 1) / 100 % 10), 0xffffff00u);
		cell(col++, 0, (char)('0' + (page + 1) / 10 % 10), 0xffffff00u);
		cell(col++, 0, (char)('0' + (page + 1) % 10), 0xffffff00u);
		cell(col++, 0, '/', 0xffffff00u);
		cell(col++, 0, (char)('0' + pages / 100 % 10), 0xffffff00u);
		cell(col++, 0, (char)('0' + pages / 10 % 10), 0xffffff00u);
		cell(col++, 0, (char)('0' + pages % 10), 0xffffff00u);
		fill(0, 16, SBOOT_FB_WIDTH, SBOOT_FB_HEIGHT - 16, 0xff000000u);
		(void)view_rows(text, n, last, 1);
		/* the key that brought us here, let go first; then one page a press */
		for (;;) {
			int up = key_down(SBOOT_KEY_VOLUP, SBOOT_KEY_VOLUP_BIT), down = key_down(SBOOT_KEY_VOLDOWN, SBOOT_KEY_VOLDOWN_BIT);

			if (!up && !down) {
				held = 0;
			} else if (!held) {
				held = 1;
				if (up && page + 1 < pages) {
					page++;
					break;
				}
				if (down && page > 0) {
					page--;
					break;
				}
			}
			wait_ms(30);
		}
	}
}
#endif

#if defined(SBOOT_WATCHER_MPIDR) && defined(SBOOT_CPU_DEBUG) && defined(SBOOT_WATCHED_CORES) && \
    defined(SBOOT_CPU_DEBUG_STRIDE) && defined(SBOOT_KEY_VOLDOWN)
/*
 * The watcher: a core the kernel does not use ([sboot] watcher_mpidr), started before the kernel, which
 * stays in this loader with its MMU off and looks at the kernel's log zone once a second. The kernel
 * puts its copy count at +4 (bsd/dev/hakios_ramlog.c); when that has not moved for 3 s, the watcher reads
 * where each watched core is through its external debug registers (EDPCSR, the sampled PC; EDPRSR, its
 * power and halt state) and appends that to the zone, every 3 s, up to eight times. The next boot's log
 * viewer shows it. It never writes to the kernel, nor to anything but the zone.
 */
#define EDPCSR_LO           0x0a0
#define EDPCSR_HI           0x0ac
#define EDPRSR              0x314
#define EDLAR               0xfb0

#if defined(SBOOT_TOUCH_NT36525)
/*
 * ---- the touch controller: a Novatek NT36525 (TDDI) on USI_CMGP0's SPI ----
 *
 * The chip has no flash: its firmware (Samsung's, from the phone's vendor partition, never kept here) is
 * appended to the BOOT image's ramdisk by tools/sboot/mkboot.py --touch-fw: the bytes, then "NVTFWXC5",
 * u32 size, u32 0. This sends it into the chip's SRAM and starts it; when it says it runs, the kernel gets
 * touchscreen=3 and only reads the event buffer (kernel/overlay/bsd/dev/exynos_nt36525.c).
 *
 * As the older XCover5 loader did it, on the same phone (shim/xcover5/loader.c there):
 *   bus     stock dtbo: novatek,NVT-ts-spi on spi@11d00000, CS gpm3-0 as a GPIO, bus gpm0/1/2-0 function 2,
 *           interrupt gpa0-0. Clocks, USI mode and pins as mainline Linux has the Exynos 850 (CMU_CMGP,
 *           exynos-usi.c, spi-s3c64xx.c); the controller polled one byte at a time.
 *   framing NT36xxx over SPI: a page select (FF, a[23:15], a[14:7]) in a transfer of its own, then a[6:0]
 *           (| 0x80 to write) and the data; a read has one dummy byte before it.
 *   start   the chip's trim ID 1c ff ff 25 65 03 takes, in Samsung's driver, the NT36672A memory map (event
 *           buffer 0x21c00, BOOT_RDY 0x3f10d) with hardware CRC: bootloader reset, every partition into SRAM,
 *           ILM/DLM destination, length and golden CRC, BLD CRC on, reset state cleared, 0xae, BOOT_RDY, and
 *           a reset state of 0xa0..0xaf once the firmware runs.
 */
#define CMU_TOP_CMGP_BUS        (SBOOT_CMU_TOP + 0x2000)
#define GATE_ON                 (1u << 21)
#define CMGP_GPIO               0x60u                   /* gpm3: the chip select, a plain output */
#define NVT_EVENT_BUF           0x21c00u
#define NVT_BOOT_RDY            0x3f10du
#define NVT_ILM_LENGTH          0x3f118u
#define NVT_DLM_LENGTH          0x3f130u
#define NVT_ILM_DES             0x3f128u
#define NVT_DLM_DES             0x3f12cu
#define NVT_G_ILM_CHECKSUM      0x3f100u
#define NVT_G_DLM_CHECKSUM      0x3f104u
#define NVT_BLD_CRC_EN          0x3f30eu
#define NVT_SWRST_N8            0x3f0feu
#define NVT_SPI_RD_FAST         0x3f310u
#define NVT_TRIM_ID             0x1f64eu
#define NVT_MAX_PART            24

static void wr32(uint64_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
}

static void touch_cs(int level)
{
	uint32_t dat = rd32(SBOOT_PINCTRL_CMGP + CMGP_GPIO + 4);

	wr32(SBOOT_PINCTRL_CMGP + CMGP_GPIO + 4, level ? (dat | 1u) : (dat & ~1u));
	wait_ms(1);
}

/* One byte each way; the byte received, or -1 when the controller does not move (FIFO levels: TX [14:6], RX [23:15]). */
static int spi_xfer(uint8_t tx)
{
	for (int i = 0; i < 100000; i++) {
		if (((rd32(SBOOT_SPI_CMGP0 + 0x14) >> 6) & 0x1ffu) < 64) {
			wr32(SBOOT_SPI_CMGP0 + 0x18, tx);
			for (int j = 0; j < 100000; j++) {
				if ((rd32(SBOOT_SPI_CMGP0 + 0x14) >> 15) & 0x1ffu) {
					return (int)(rd32(SBOOT_SPI_CMGP0 + 0x1c) & 0xffu);
				}
			}
			return -1;
		}
	}
	return -1;
}

static void touch_page(uint32_t addr)
{
	touch_cs(0);
	spi_xfer(0xff);
	spi_xfer((uint8_t)(addr >> 15));
	spi_xfer((uint8_t)(addr >> 7));
	touch_cs(1);
}

static void touch_read(uint32_t addr, uint8_t *buf, int n)
{
	touch_page(addr);
	touch_cs(0);
	spi_xfer((uint8_t)(addr & 0x7f));
	spi_xfer(0);                                    /* the dummy byte */
	for (int i = 0; i < n; i++) {
		buf[i] = (uint8_t)spi_xfer(0);
	}
	touch_cs(1);
}

static void touch_write(uint32_t addr, const volatile uint8_t *data, uint32_t n)
{
	touch_page(addr);
	touch_cs(0);
	spi_xfer((uint8_t)((addr & 0x7f) | 0x80));
	for (uint32_t i = 0; i < n; i++) {
		spi_xfer(data[i]);
	}
	touch_cs(1);
}

static void touch_write1(uint32_t addr, uint8_t v)
{
	touch_write(addr, &v, 1);
}

static uint32_t le32(const volatile uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put4(uint8_t *b, uint32_t v)
{
	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
	b[2] = (uint8_t)(v >> 16);
	b[3] = (uint8_t)(v >> 24);
}

/* Clocks, USI in SPI mode, pins, the controller: master, mode 0, 8 bits, polled. */
static void touch_bus(void)
{
	/* USI0 stays on the CMGP bus as S-Boot left it (mux 1); divided by 32, the SPI block divides by 4 more */
	wr32(CMU_TOP_CMGP_BUS, rd32(CMU_TOP_CMGP_BUS) | GATE_ON);
	wr32(SBOOT_CMU_CMGP + 0x2018, rd32(SBOOT_CMU_CMGP + 0x2018) | GATE_ON);
	wr32(SBOOT_CMU_CMGP + 0x2040, rd32(SBOOT_CMU_CMGP + 0x2040) | GATE_ON);
	wr32(SBOOT_CMU_CMGP + 0x1004, rd32(SBOOT_CMU_CMGP + 0x1004) | 1u);
	wr32(SBOOT_CMU_CMGP + 0x1804, (rd32(SBOOT_CMU_CMGP + 0x1804) & ~0x1fu) | 0x1f);
	wr32(SBOOT_CMU_CMGP + 0x2044, rd32(SBOOT_CMU_CMGP + 0x2044) | GATE_ON);
	wr32(SBOOT_CMU_CMGP + 0x2048, rd32(SBOOT_CMU_CMGP + 0x2048) | GATE_ON);
	wait_ms(1);
	wr32(SBOOT_SYSREG_CMGP + 0x2000, (rd32(SBOOT_SYSREG_CMGP + 0x2000) & ~7u) | 2);    /* SW_CONF: SPI */
	wr32(SBOOT_USI_CMGP0 + 4, rd32(SBOOT_USI_CMGP0 + 4) & ~1u);                     /* out of reset */
	wr32(SBOOT_USI_CMGP0 + 8, (rd32(SBOOT_USI_CMGP0 + 8) & ~4u) | 2);               /* CLKREQ_ON */
	for (uint64_t b = 0; b < 0x60; b += 0x20) {                                     /* gpm0/1/2-0: SPI */
		wr32(SBOOT_PINCTRL_CMGP + b, (rd32(SBOOT_PINCTRL_CMGP + b) & ~0xfu) | 2);
	}
	wr32(SBOOT_PINCTRL_CMGP + CMGP_GPIO + 4, rd32(SBOOT_PINCTRL_CMGP + CMGP_GPIO + 4) | 1u);
	wr32(SBOOT_PINCTRL_CMGP + CMGP_GPIO, (rd32(SBOOT_PINCTRL_CMGP + CMGP_GPIO) & ~0xfu) | 1);
	wr32(SBOOT_SPI_CMGP0 + 0x00, 1u << 5);
	wait_ms(1);
	wr32(SBOOT_SPI_CMGP0 + 0x00, 0);
	wr32(SBOOT_SPI_CMGP0 + 0x08, 0);
	wr32(SBOOT_SPI_CMGP0 + 0x0c, 0);                /* the controller's own chip select active as well */
	wr32(SBOOT_SPI_CMGP0 + 0x10, 0);
	wr32(SBOOT_SPI_CMGP0 + 0x24, 0x1f);
	wr32(SBOOT_SPI_CMGP0 + 0x24, 0);
	wr32(SBOOT_SPI_CMGP0 + 0x00, 3);                /* transmit and receive on */
}

static int is_nvt_fw(const volatile uint8_t *fw, uint64_t len)
{
	for (uint64_t i = len / 4096; i > 0; i--) {
		const volatile uint8_t *t = fw + i * 4096 - 3;

		if ((t[0] == 'N' && t[1] == 'V' && t[2] == 'T') || (t[0] == 'M' && t[1] == 'O' && t[2] == 'D')) {
			return 1;
		}
	}
	return 0;
}

/* 0 once the firmware runs; less than 0 otherwise. */
static int touch_start(const volatile uint8_t *fw, uint64_t len)
{
	struct { uint32_t bin, sram, size, crc; } p[NVT_MAX_PART];
	uint32_t end = le32(fw), info = 0, n, ovly;
	uint8_t b[16], en;
	int ok = 0;

	touch_bus();
	touch_read(NVT_TRIM_ID, b, 6);
	kv("touch id", (uint64_t)b[3] << 16 | (uint64_t)b[4] << 8 | b[5]);
	if (!is_nvt_fw(fw, len)) {
		return -1;
	}
	for (uint32_t pos = 0x30; pos < end; pos += 0x10) {
		info++;
	}
	ovly = (fw[0x28] & 0x10) ? (fw[0x28] & 0x0f) : 0;
	n = 2 + ovly + info;
	if (n > NVT_MAX_PART) {
		return -2;
	}
	for (uint32_t i = 0; i < n; i++) {
		if (i < 2) {
			p[i].bin = le32(fw + i * 12);
			p[i].sram = le32(fw + 4 + i * 12);
			p[i].size = le32(fw + 8 + i * 12);
			p[i].crc = le32(fw + 0x18 + i * 4);
		} else {
			uint32_t o = i < 2 + info ? 0x30 + 0x10 * (i - 2) : p[1].bin + 0x10 * (i - 2 - info);

			p[i].sram = le32(fw + o);
			p[i].size = le32(fw + o + 4);
			p[i].bin = le32(fw + o + 8);
			p[i].crc = le32(fw + o + 12);
		}
		if ((uint64_t)p[i].bin + p[i].size + 1 > len) {
			return -3;
		}
	}
	touch_write1(NVT_SWRST_N8, 0x69);               /* the bootloader's reset */
	wait_ms(5);
	touch_write1(NVT_SPI_RD_FAST, 0x00);
	for (uint32_t i = 0; i < n; i++) {
		if (p[i].size) {
			touch_write(p[i].sram, fw + p[i].bin, p[i].size + 1);
		}
	}
	put4(b, p[0].sram);
	touch_write(NVT_ILM_DES, b, 3);
	put4(b, p[0].size);
	touch_write(NVT_ILM_LENGTH, b, 2);
	put4(b, p[0].crc);
	touch_write(NVT_G_ILM_CHECKSUM, b, 4);
	put4(b, p[1].sram);
	touch_write(NVT_DLM_DES, b, 3);
	put4(b, p[1].size);
	touch_write(NVT_DLM_LENGTH, b, 2);
	put4(b, p[1].crc);
	touch_write(NVT_G_DLM_CHECKSUM, b, 4);
	touch_read(NVT_BLD_CRC_EN, &en, 1);
	touch_write1(NVT_BLD_CRC_EN, en | 0x80);
	touch_write1(NVT_EVENT_BUF | 0x60, 0x00);
	touch_write1(NVT_EVENT_BUF | 0x50, 0xae);
	touch_write1(NVT_BOOT_RDY, 1);
	wait_ms(5);
	for (int r = 0; r < 50 && !ok; r++) {
		wait_ms(10);
		touch_read(NVT_EVENT_BUF | 0x60, b, 6);
		ok = b[0] >= 0xa0 && b[0] <= 0xaf;
	}
	kv("reset state", b[0]);
	return ok ? 0 : -4;
}

/* The firmware at the ramdisk's end, if mkboot.py put one there: started, and touchscreen=3 for the kernel. */
static void touch_step(uint64_t rd_start, uint64_t length, volatile char *line)
{
	const volatile uint8_t *tr = (const volatile uint8_t *)(rd_start + length - 16);
	static const char tag[8] = { 'N', 'V', 'T', 'F', 'W', 'X', 'C', '5' };
	static const char arg[] = " touchscreen=3";
	uint32_t size;
	int r, at = 0;

	if (length <= 16) {
		return;
	}
	for (int i = 0; i < 8; i++) {
		if (tr[i] != tag[i]) {
			return;
		}
	}
	size = le32(tr + 8);
	if (size == 0 || size >= length - 16) {
		return;
	}
	out("touch firmware: ");
	kv("size", size);
	r = touch_start(tr - size, size);
	kv("result", (uint64_t)(int64_t)r);
	out("\n");
	if (r != 0) {
		return;
	}
	while (at < BOOT_LINE_LENGTH && line[at]) {
		at++;
	}
	if (at + (int)sizeof(arg) <= BOOT_LINE_LENGTH) {
		for (int i = 0; i < (int)sizeof(arg); i++) {
			line[at + i] = arg[i];
		}
	}
}
#endif /* SBOOT_TOUCH_NT36525 */

extern void watcher_entry(void);
extern uint64_t sboot_smc(uint64_t function, uint64_t a1, uint64_t a2, uint64_t a3);

static void zone_text(const char *s)
{
	volatile struct log_zone *z = (volatile struct log_zone *)SBOOT_LOG_KERNEL;
	uint32_t n = z->size;

	while (*s && n < SBOOT_LOG_SIZE - 12 - 512) {   /* (the last 512 bytes are the kernel's slots) */
		z->data[n++] = (uint8_t)*s++;
	}
	z->size = n;
}

static void zone_hex(uint64_t v)
{
	char b[19];
	int n = 0;

	b[n++] = '0';
	b[n++] = 'x';
	for (int shift = 60; shift >= 0; shift -= 4) {
		unsigned d = (unsigned)(v >> shift) & 15;
		if (d || n > 2 || shift == 0) {
			b[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		}
	}
	b[n] = 0;
	zone_text(b);
}

void __attribute__((noreturn)) sboot_watcher(void)
{
	volatile struct log_zone *z = (volatile struct log_zone *)SBOOT_LOG_KERNEL;
	uint32_t last = 0, same = 0, reports = 0;

	for (;;) {
		uint32_t copies = z->start;

		wait_ms(1000);
		if (z->sig != LOG_SIG || copies == 0 || copies != last) {
			last = copies;
			same = 0;
			continue;
		}
		if (++same < 3 || same % 3 != 0 || reports >= 8) {
			continue;
		}
		reports++;
#if defined(SBOOT_PANIC_LOG)
		/* a panic the screen never showed: the kernel's embedded panic log ("pram", struct embedded_panic_header) */
		if (reports == 1 && rd32(SBOOT_PANIC_LOG) == 0x46554e4bu) {          /* "FUNK" */
			uint32_t off = rd32(SBOOT_PANIC_LOG + 20), len = rd32(SBOOT_PANIC_LOG + 24);
			char c[2] = { 0, 0 };

			zone_text("\n[the kernel's panic log (pram):\n");
			if (off < 0x80000 && len < 0x80000 - off) {
				for (uint32_t i = 0; i < len && i < 2400; i++) {
					c[0] = *(volatile char *)(SBOOT_PANIC_LOG + off + i);
					if (c[0] == '\n' || (c[0] >= 0x20 && c[0] < 0x7f)) {
						zone_text(c);
					}
				}
			}
			zone_text("\n]\n");
		}
#endif
		zone_text("\n[watcher, a core outside the kernel: no copy for ");
		zone_hex(same);
		zone_text(" s after copy ");
		zone_hex(copies);
		zone_text("]\n");
		for (uint32_t core = 0; core < SBOOT_WATCHED_CORES; core++) {
			uint64_t base = SBOOT_CPU_DEBUG + core * (uint64_t)SBOOT_CPU_DEBUG_STRIDE;
			uint32_t prsr;

			*(volatile uint32_t *)(base + EDLAR) = 0xc5acce55u;
			__asm__ volatile("dsb sy" ::: "memory");
			prsr = rd32(base + EDPRSR);
			zone_text("cpu");
			zone_hex(core);
			zone_text(" prsr ");
			zone_hex(prsr);
			zone_text(" pc");
			if (prsr & 1) {                 /* PU: powered up, its PC can be sampled */
				for (int i = 0; i < 4; i++) {
					uint32_t lo = rd32(base + EDPCSR_LO), hi = rd32(base + EDPCSR_HI);

					zone_text(" ");
					zone_hex((uint64_t)hi << 32 | lo);
				}
			} else {
				zone_text(" (powered down)");
			}
			zone_text("\n");
		}
		{
			/* where each core last masked and unmasked interrupts (hakios_irqoff), and the slide's reference */
			uint64_t slots = SBOOT_LOG_KERNEL + SBOOT_LOG_SIZE - 512;

			zone_text("irq off/on by core, kernel addresses (hakios_ramlog_init at ");
			zone_hex(rd64(slots + 16 * 8));
			zone_text("):\n");
			for (uint32_t core = 0; core < SBOOT_WATCHED_CORES; core++) {
				zone_text("cpu");
				zone_hex(core);
				zone_text(" off ");
				zone_hex(rd64(slots + core * 16));
				zone_text(" on ");
				zone_hex(rd64(slots + core * 16 + 8));
				zone_text("\n");
			}
			/* as each went to sleep last (gic_v2_idle_note): running priority, highest pending, idles, active */
			for (uint32_t core = 0; core < SBOOT_WATCHED_CORES && core < 4; core++) {
				uint64_t gic = rd64(slots + (17 + core * 2) * 8), idle = rd64(slots + (18 + core * 2) * 8);

				zone_text("cpu");
				zone_hex(core);
				zone_text(" asleep: rpr ");
				zone_hex(gic >> 32);
				zone_text(" hppir ");
				zone_hex(gic & 0xffffffffu);
				zone_text(" idles ");
				zone_hex(idle >> 32);
				zone_text(" active ");
				zone_hex(idle & 0xffffu);
				zone_text(" gicc_ctlr ");
				zone_hex((idle >> 16) & 0xffu);
				zone_text(" pmr ");
				zone_hex((idle >> 24) & 0xffu);
				zone_text("\n");
			}
#if defined(SBOOT_GIC_DIST)
			/* the distributor, shared by all: on, and which shared interrupts are enabled, pending, active */
			zone_text("gicd ctlr ");
			zone_hex(rd32(SBOOT_GIC_DIST + 0x000));
			zone_text(" typer ");
			zone_hex(rd32(SBOOT_GIC_DIST + 0x004));
			zone_text("\n enabled");
			for (uint32_t n = 1; n < 8; n++) {
				zone_text(" ");
				zone_hex(rd32(SBOOT_GIC_DIST + 0x100 + 4 * n));
			}
			zone_text("\n pending");
			for (uint32_t n = 1; n < 8; n++) {
				zone_text(" ");
				zone_hex(rd32(SBOOT_GIC_DIST + 0x200 + 4 * n));
			}
			zone_text("\n active");
			for (uint32_t n = 1; n < 8; n++) {
				zone_text(" ");
				zone_hex(rd32(SBOOT_GIC_DIST + 0x300 + 4 * n));
			}
			zone_text("\n");
			/*
			 * Knock: SGI 3 to the watched cores' CPU interfaces (bits 0-3 of the target list). A core that
			 * takes it writes where it was (gic_v2_irq.c) into slots 32 on; none written, none taken.
			 */
			for (uint32_t i = 32; i < 40; i++) {
				*(volatile uint64_t *)(slots + i * 8) = 0;
			}
			__asm__ volatile("dsb sy" ::: "memory");
			*(volatile uint32_t *)(SBOOT_GIC_DIST + 0xf00) = 0x0fu << 16 | 3;
			__asm__ volatile("dsb sy" ::: "memory");
			wait_ms(200);
			for (uint32_t core = 0; core < SBOOT_WATCHED_CORES && core < 4; core++) {
				uint64_t pc = rd64(slots + (32 + core * 2) * 8), lr = rd64(slots + (33 + core * 2) * 8);

				zone_text("cpu");
				zone_hex(core);
				if (pc == 0) {
					zone_text(" did not take the knock (SGI 3)\n");
					continue;
				}
				zone_text(" knocked: pc ");
				zone_hex(pc & ~1ull);
				zone_text(" lr ");
				zone_hex(lr);
				zone_text((pc & 1) ? " (user)\n" : " (kernel)\n");
			}
#endif
		}
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

static void start_watcher(void)
{
	uint64_t status = sboot_smc(0xc4000003u, SBOOT_WATCHER_MPIDR, (uint64_t)&watcher_entry, 0);

	kv("watcher core", SBOOT_WATCHER_MPIDR);
	kv("PSCI CPU_ON", status);
	out("\n");
}
#endif

uint64_t sboot_main(uint64_t fdt, uint64_t el, uint64_t sctlr)
{
#if defined(SBOOT_KEY_VOLDOWN) && defined(SBOOT_KEY_VOLUP)
	if (key_down(SBOOT_KEY_VOLDOWN, SBOOT_KEY_VOLDOWN_BIT)) {
		show_previous_log();
	}
#endif
	volatile struct log_zone *z = (volatile struct log_zone *)SBOOT_LOG_LOADER;
	uint64_t rd_start, rd_end, length, vm_hi = 0, entry_va = 0, dt_pa, ba_pa;
	struct entry kernel, adt, cmdline, ramdisk;
	uint64_t rd_pa = 0, rd_size = 0;
	int verbose = 0;

	z->sig = LOG_SIG;
	z->start = 0;
	z->size = 0;
	fill(0, 0, SBOOT_FB_WIDTH, SBOOT_FB_HEIGHT, 0xff000000u);
	fill(0, 0, SBOOT_FB_WIDTH, 8, 0xff00a0ffu);
	cy = 16;
	fg = 0xffffff00u;
	out("hakios sboot loader: " SBOOT_BOARD_NAME "\n");
	fg = 0xffffffffu;
	kv("EL", el);
	kv("SCTLR", sctlr);
	kv("DT", fdt);
	out("\n");
	if (el != 1) {
		return fail("not started at EL1");
	}
	if (!fdt_chosen(fdt, "linux,initrd-start", &rd_start) || !fdt_chosen(fdt, "linux,initrd-end", &rd_end)) {
		return fail("S-Boot's device tree has no initrd");
	}
	kv("ramdisk", rd_start);
	kv("to", rd_end);
	out("\n");
	if (rd_start < SBOOT_INITRD_LOW || rd_end > SBOOT_INITRD_HIGH || rd_end <= rd_start) {
		return fail("the ramdisk is not where S-Boot puts it");
	}
	length = rd_end - rd_start;
	if (!payload_find(rd_start, length, "kernel", &kernel) || !payload_find(rd_start, length, "adt", &adt)) {
		return fail("the ramdisk is no XNUP payload with a kernel and an adt");
	}
	kv("kernel", kernel.size);
	kv("adt", adt.size);
	out("\n");
	if (kernel.size < 32 || rd32(kernel.data) != MH_MAGIC_64) {
		return fail("the kernel is not a 64-bit Mach-O");
	}

	/*
	 * The kernel's RAM: the device tree's /chosen/dram-size (tools/sboot/mkadt.py --mem), at most the
	 * board's [sboot] xnu_size -- a smaller one for a test needs no other loader.
	 */
	uint64_t mem = adt_get_u64(adt.data, adt.size, "dram-size");

	if (mem == 0 || mem > SBOOT_XNU_SIZE || (mem & (PAGE_SIZE - 1)) != 0) {
		mem = SBOOT_XNU_SIZE;
	}
	kv("RAM", mem);
	out("\n");

	/* the previous system's data is in this RAM; the kernel takes it as clean */
	out("zeroing the kernel's RAM ...");
	zero(SBOOT_XNU_BASE, mem);
	out(" done\n");

	uint32_t ncmds = rd32(kernel.data + 16);
	uint64_t lc = kernel.data + 32;
	for (uint32_t i = 0; i < ncmds; i++) {
		uint32_t cmd = rd32(lc), size = rd32(lc + 4);

		if (size < 8 || lc + size > kernel.data + kernel.size) {
			return fail("the kernel's load commands run past its end");
		}
		if (cmd == LC_SEGMENT_64) {
			uint64_t vmaddr = rd64(lc + 24), vmsize = rd64(lc + 32), fileoff = rd64(lc + 40), filesize = rd64(lc + 48);

			if (vmsize != 0) {
				if (vmaddr < KERNEL_VIRT_BASE || vmaddr - KERNEL_VIRT_BASE + vmsize > mem ||
				    filesize > vmsize || fileoff + filesize > kernel.size) {
					return fail("a segment of the kernel does not fit");
				}
				copy(pa_of(vmaddr), kernel.data + fileoff, filesize);
				if (vmaddr + vmsize > vm_hi) {
					vm_hi = vmaddr + vmsize;
				}
			}
		} else if (cmd == LC_UNIXTHREAD) {
			entry_va = rd64(lc + 16 + 32 * 8);      /* the thread state's pc */
		}
		lc += size;
	}
	if (entry_va < KERNEL_VIRT_BASE || entry_va >= vm_hi) {
		return fail("no entry point in the kernel");
	}

	/*
	 * The small root image (userland/root.apfs), if the payload has one: right after the kernel, and
	 * the device tree's /chosen/memory-map "RAMDisk1" (which mkadt.py --ramdisk1 leaves as 0, 0) says
	 * where -- /dev/md1, as mtkloader.c has it with the root on the flash.
	 */
	dt_pa = (pa_of(vm_hi) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
	if (payload_find(rd_start, length, "ramdisk", &ramdisk)) {
		rd_pa = dt_pa;
		rd_size = (ramdisk.size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
		if (rd_pa + rd_size > SBOOT_XNU_BASE + mem) {
			return fail("no room for the ramdisk");
		}
		copy(rd_pa, ramdisk.data, ramdisk.size);
		dt_pa = rd_pa + rd_size;
		kv("ramdisk1", rd_pa);
		kv("size", ramdisk.size);
		out("\n");
	}
	ba_pa = (dt_pa + adt.size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
	if (ba_pa + PAGE_SIZE > SBOOT_XNU_BASE + mem) {
		return fail("no room for the device tree");
	}
	copy(dt_pa, adt.data, adt.size);
	if (rd_size != 0 && !adt_set_reg(dt_pa, adt.size, "RAMDisk1", rd_pa, rd_size)) {
		return fail("the device tree has no RAMDisk1 to say where the ramdisk is (mkadt.py --ramdisk1)");
	}

	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->revision = 2;
	ba->version = 2;
	ba->virtBase = KERNEL_VIRT_BASE;
	ba->physBase = SBOOT_XNU_BASE;
	ba->memSize = mem;
	ba->memSizeActual = mem;
	ba->topOfKernelData = ba_pa + PAGE_SIZE;
	ba->deviceTreeP = KERNEL_VIRT_BASE + (dt_pa - SBOOT_XNU_BASE);
	ba->deviceTreeLength = (uint32_t)adt.size;
	if (payload_find(rd_start, length, "cmdline", &cmdline)) {
		const volatile char *c = (const volatile char *)cmdline.data;

		for (uint64_t i = 0; i < cmdline.size && i < BOOT_LINE_LENGTH - 1 && c[i]; i++) {
			ba->commandLine[i] = c[i];
			if (c[i] == '-' && c[i + 1] == 'v' && (i == 0 || c[i - 1] == ' ') && (c[i + 2] == ' ' || !c[i + 2])) {
				verbose = 1;
			}
		}
	}
#if defined(SBOOT_TOUCH_NT36525)
	touch_step(rd_start, length, ba->commandLine);
#endif
	ba->video.v_baseAddr = SBOOT_FB_BASE;
	ba->video.v_display = verbose ? 0 : 1;          /* 0: the kernel's text console; 1: the system draws */
	ba->video.v_rowBytes = SBOOT_FB_PITCH;
	ba->video.v_width = SBOOT_FB_WIDTH;
	ba->video.v_height = SBOOT_FB_HEIGHT;
	ba->video.v_depth = 32;
	sboot_boot_args = ba_pa;

	kv("entry", pa_of(entry_va));
	kv("dt", dt_pa);
	kv("boot_args", ba_pa);
	out("\nboot-args: ");
	for (int i = 0; i < BOOT_LINE_LENGTH && ba->commandLine[i]; i++) {
		putc_(ba->commandLine[i]);
	}
#if defined(SBOOT_WATCHER_MPIDR) && defined(SBOOT_CPU_DEBUG) && defined(SBOOT_WATCHED_CORES) && \
    defined(SBOOT_CPU_DEBUG_STRIDE) && defined(SBOOT_KEY_VOLDOWN)
	{
		/* the previous boot's log is not this one's: the watcher must not take it for a kernel that stopped */
		volatile struct log_zone *kz = (volatile struct log_zone *)SBOOT_LOG_KERNEL;

		kz->sig = 0;
		kz->start = 0;
		kz->size = 0;
#if defined(SBOOT_PANIC_LOG)
		*(volatile uint32_t *)SBOOT_PANIC_LOG = 0;      /* (an older panic is not this boot's) */
#endif
		out("\n");
		start_watcher();
	}
#endif
	fg = 0xff40ff40u;
	out("\nstarting the kernel\n");
	return pa_of(entry_va);
}

void sboot_exception(uint64_t slot)
{
	uint64_t esr, elr, far;

	__asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
	__asm__ volatile("mrs %0, elr_el1" : "=r"(elr));
	__asm__ volatile("mrs %0, far_el1" : "=r"(far));
	fg = 0xffff4040u;
	out("\nLOADER EXCEPTION ");
	kv("slot", slot);
	kv("ESR", esr);
	kv("ELR", elr);
	kv("FAR", far);
	for (;;) {
		__asm__ volatile("wfe");
	}
}

/* (the compiler may call these for structure copies) */
void *memset(void *d, int c, unsigned long n)
{
	volatile unsigned char *q = d;

	while (n--) {
		*q++ = (unsigned char)c;
	}
	return d;
}

void *memcpy(void *d, const void *s, unsigned long n)
{
	volatile unsigned char *q = d;
	const volatile unsigned char *r = s;

	while (n--) {
		*q++ = *r++;
	}
	return d;
}
