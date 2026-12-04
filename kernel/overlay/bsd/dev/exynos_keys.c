/*
 * The buttons of the Galaxy XCover5: volume up and down on GPIOs (the stock dtbo's gpio_keys, active low:
 * Volume Up GPA0-7, Volume Down GPA1-0, the XCover key GPA0-5), and the power key, which is the S2MPU12
 * PMIC's own (dtbo s2mpu12-keys "pmic-keys: KEY_POWER") and is reached only through the Exynos 850's ACPM,
 * the always-on power processor that owns the PMIC's bus. All are looked at every 20 ms and go to
 * /dev/hakios-touch as hakios_touch_post(HAKIOS_BUTTON_DOWN/UP) -- the way bsd/dev/mtk_keys.c does on the
 * first phone. The XCover key counts as the power key too, as the older XCover5 tree had it.
 *
 * ACPM, as the older tree's xc5_pmic.c spoke it (the channel table at initdata + 8, 72-byte descriptors,
 * the doorbell INTGR0 bit 16 + channel, answers in INTSR1, cleared in INTCR1, matched by a sequence in word 0
 * [21:16]; word 0 = block << 8 | register, word 1 = function | value << 8; the answer's word 1: value
 * [15:8], status [31:24]). The power key: PMIC block STATUS1 (0x0c) bit 0 (S2MPU12_STATUS1_PWRON in
 * Samsung's s2mpu12-regulator.h, Galaxy A21s kernel), set while pressed. Only read, nothing written.
 *
 * Boot-args: buttons=3 starts it (on a board that lists keys-xcover5); keylog=1 logs every press;
 * pwrkey_reg=, pwrkey_bit=, pwrkey_low=1 if the PMIC's register or bit turns out to be another;
 * pwrkey_scan=1 logs every change of the PMIC block's registers 0x00-0x0f for two minutes (to find it).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios_input.h>
#include <sys/systm.h>

#include "hakios_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
/* iokit/Kernel/hid/HakiosHIDButtons.cpp: the buttons as the kernel's own HID event service (boot-arg hidbuttons=0: not) */
extern int hakios_hid_buttons_start(void);
extern int hakios_hid_button(unsigned which, int down);

#define GPA0_DAT        0x004
#define GPA1_DAT        0x024
#define ACPM_SRAM_SIZE  0x30000u
#define ACPM_INITDATA   0x7000u
#define INTGR0          0x08
#define INTCR1          0x20
#define INTSR1          0x28
#define CH_PMIC         2
#define TYPE_BUFFER     2
#define SEQ_SHIFT       16
#define SEQ_MASK        (0x3fu << SEQ_SHIFT)
#define BLK_PMIC        1
#define PMIC_STATUS1    0x0c

static vm_offset_t alive;
static volatile uint8_t *mbox, *sram;
static struct {
	uint32_t id, len, elem, type, seq;
	volatile uint8_t *req_front, *req_rear, *req_base, *ans_front, *ans_rear, *ans_base;
} ch;
static unsigned pmic_reads, pmic_failures;

static inline uint32_t
rd(volatile uint8_t *at)
{
	return *(volatile uint32_t *)at;
}

static inline void
wr(volatile uint8_t *at, uint32_t v)
{
	*(volatile uint32_t *)at = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static bool
in_sram(uint32_t off, uint32_t size)
{
	return off < ACPM_SRAM_SIZE && size <= ACPM_SRAM_SIZE - off;
}

/* The PMIC's ACPM channel; false when what the power processor left is not one. */
static bool
acpm_open(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t table, count, rq_rear, rq_front, rq_base, an_rear, an_front, an_base;
	volatile uint8_t *d;

	mbox = (volatile uint8_t *)ml_io_map(board->blocks.acpm_mbox, 0x1000);
	sram = (volatile uint8_t *)ml_io_map(board->blocks.acpm_sram, ACPM_SRAM_SIZE);
	if (mbox == NULL || sram == NULL) {
		return false;
	}
	table = rd(sram + ACPM_INITDATA + 8);
	count = rd(sram + ACPM_INITDATA + 24);
	if (!in_sram(table, (CH_PMIC + 1) * 72) || count <= CH_PMIC || count > 32) {
		return false;
	}
	d = sram + table + CH_PMIC * 72;
	ch.id = rd(d) & 0xff;
	ch.type = rd(d + 12);
	ch.len = rd(d + 52);
	ch.elem = rd(d + 56);
	rq_rear = rd(d + 16);
	rq_front = rd(d + 20);
	rq_base = rd(d + 24);
	an_rear = rd(d + 40);
	an_front = rd(d + 44);
	an_base = rd(d + 48);
	if (ch.id > 15 || ch.elem < 16 || ch.elem > 64 || ch.len > 64 || !in_sram(rq_rear, 4) || !in_sram(rq_front, 4) ||
	    !in_sram(an_rear, 4) || !in_sram(an_front, 4) || !in_sram(rq_base, ch.elem * (ch.len ? ch.len : 1u)) ||
	    !in_sram(an_base, ch.elem * (ch.len ? ch.len : 1u))) {
		return false;
	}
	ch.req_rear = sram + rq_rear;
	ch.req_front = sram + rq_front;
	ch.req_base = sram + rq_base;
	ch.ans_rear = sram + an_rear;
	ch.ans_front = sram + an_front;
	ch.ans_base = sram + an_base;
	return true;
}

/* One request; its answer in cmd. 0, or -1. */
static int
ipc(uint32_t cmd[4])
{
	bool buffer = ch.type == TYPE_BUFFER || ch.len < 2;
	uint32_t front = buffer ? 0 : rd(ch.req_front), next = buffer ? 0 : (front + 1 == ch.len ? 0 : front + 1), seq;
	uint64_t deadline;

	if (!buffer) {
		if (front >= ch.len || rd(ch.req_rear) >= ch.len || rd(ch.ans_rear) >= ch.len || rd(ch.ans_front) >= ch.len) {
			return -1;
		}
		if (rd(ch.ans_rear) != rd(ch.ans_front)) {       /* stale answers first: a full queue stops the APM */
			wr(ch.ans_rear, rd(ch.ans_front));
			wr(mbox + INTCR1, 1u << ch.id);
		}
		if (next == rd(ch.req_rear)) {
			return -1;
		}
	}
	seq = ch.seq = ch.seq >= 63 ? 1 : ch.seq + 1;
	cmd[0] = (cmd[0] & ~SEQ_MASK) | (seq << SEQ_SHIFT);
	for (uint32_t i = 0; i < ch.elem / 4; i++) {
		wr(ch.req_base + ch.elem * front + i * 4, i < 4 ? cmd[i] : 0);
	}
	if (!buffer) {
		wr(ch.req_front, next);
	}
	wr(mbox + INTGR0, (1u << ch.id) << 16);
	clock_interval_to_deadline(100, NSEC_PER_MSEC, &deadline);
	while (mach_absolute_time() < deadline) {
		if (rd(mbox + INTSR1) & (1u << ch.id)) {
			if (buffer) {
				for (int w = 0; w < 4; w++) {
					cmd[w] = rd(ch.ans_base + w * 4);
				}
				wr(mbox + INTCR1, 1u << ch.id);
				return 0;
			}
			uint32_t rear = rd(ch.ans_rear), last = rd(ch.ans_front);

			for (uint32_t i = rear; i != last && i < ch.len; i = i + 1 == ch.len ? 0 : i + 1) {
				volatile uint8_t *e = ch.ans_base + ch.elem * i;

				if (((rd(e) & SEQ_MASK) >> SEQ_SHIFT) == seq) {
					for (int w = 0; w < 4; w++) {
						cmd[w] = rd(e + w * 4);
					}
					wr(ch.ans_rear, last);
					wr(mbox + INTCR1, 1u << ch.id);
					return 0;
				}
			}
		}
		delay(20);
	}
	return -1;
}

static int
pmic_read(uint32_t block, uint32_t reg)
{
	uint32_t cmd[4] = { block << 8 | reg, 0, 0, 0 };

	pmic_reads++;
	if (ipc(cmd) != 0 || (cmd[1] >> 24) != 0) {
		pmic_failures++;
		return -1;
	}
	return (int)((cmd[1] >> 8) & 0xff);
}

struct key {
	const char *name;
	uint32_t button;
	bool down, seen;
};

static struct key keys[3] = {
	{ "volume up", HAKIOS_BUTTON_VOLUME_UP, false, false },
	{ "volume down", HAKIOS_BUTTON_VOLUME_DOWN, false, false },
	{ "power", HAKIOS_BUTTON_LOCK, false, false },
};

static void
keys_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t log = 0, reg = PMIC_STATUS1, bit = 0, low = 0, scan = 0, presses = 0;
	bool pmic;
	uint8_t last[2][64] = { { 0 } };
	uint32_t nregs, pulse = 0;

	PE_parse_boot_argn("keylog", &log, sizeof(log));
	PE_parse_boot_argn("pwrkey_reg", &reg, sizeof(reg));
	PE_parse_boot_argn("pwrkey_bit", &bit, sizeof(bit));
	PE_parse_boot_argn("pwrkey_low", &low, sizeof(low));
	PE_parse_boot_argn("pwrkey_scan", &scan, sizeof(scan));
	nregs = 64;
	alive = ml_io_map(hakios_board()->blocks.pinctrl_alive, 0x1000);
	{
		uint32_t hid = 1;

		PE_parse_boot_argn("hidbuttons", &hid, sizeof(hid));
		if (hid && !hakios_hid_buttons_start()) {
			printf("xc5keys: no HID event service for the buttons: they go to /dev/hakios-touch\n");
		}
	}
	/*
	 * The PMIC is not read for the power key by default: its bits that moved (INT1 bit 1, STATUS1 bit 0)
	 * follow the USB charger, not the key (boot33scan without a cable: nothing), and boot39 had a lock
	 * press nobody made at 146 s from them. pwrkey_pmic=1 or pwrkey_scan= reads it again.
	 */
	{
		uint32_t want = 0;

		PE_parse_boot_argn("pwrkey_pmic", &want, sizeof(want));
		pmic = (want || scan) && hakios_board_has(HAKIOS_HAS_PMIC_S2MPU12) && acpm_open();
	}
	if (pmic) {
		int v = pmic_read(BLK_PMIC, reg);

		printf("xc5keys: power key = PMIC register %#x bit %u (%s when pressed), now %#x%s\n", reg, bit,
		    low ? "clear" : "set", v, v < 0 ? " (the PMIC did not answer)" : "");
		for (uint32_t b = 0; b < 2; b++) {
			for (uint32_t r = 0; r < nregs; r++) {
				int x = pmic_read(b, r);

				last[b][r] = (uint8_t)(x < 0 ? 0 : x);
			}
		}
	} else {
		printf("xc5keys: no ACPM channel to the PMIC: the XCover key is the power key\n");
	}
	printf("xc5keys: the buttons are looked at every 20 ms; GPA0 %#x GPA1 %#x\n",
	    *(volatile uint32_t *)(alive + GPA0_DAT), *(volatile uint32_t *)(alive + GPA1_DAT));

	for (unsigned tick = 1;; tick++) {
		uint32_t a0 = *(volatile uint32_t *)(alive + GPA0_DAT), a1 = *(volatile uint32_t *)(alive + GPA1_DAT);

		/*
		 * keylog=2: every change of the ALIVE banks' pins (GPA0..GPA4 at 0x20 steps, GPQ0 at 0xa0), with
		 * the bank's CON (function per pin, 4 bits) the first time -- boot33scan: the XCover key (GPA0-5)
		 * did nothing at all, so is it another pin, or a pin not set as an input?
		 */
		if (log >= 2) {
			static uint32_t seen_dat[6], said;

			for (uint32_t bank = 0; bank < 6; bank++) {
				uint32_t base = bank < 5 ? bank * 0x20 : 0xa0;
				uint32_t dat = *(volatile uint32_t *)(alive + base + 4) & 0xff;

				if (!(said & (1u << bank))) {
					said |= 1u << bank;
					seen_dat[bank] = dat;
					printf("xc5keys: bank %#x CON %#x DAT %#x PUD %#x\n", base,
					    *(volatile uint32_t *)(alive + base), dat, *(volatile uint32_t *)(alive + base + 8));
				} else if (dat != seen_dat[bank]) {
					printf("xc5keys: bank %#x DAT %#x -> %#x\n", base, seen_dat[bank], dat);
					seen_dat[bank] = dat;
				}
			}
		}
		bool now[3], power = false;

		if (pmic) {
			/*
			 * The whole sweep boot31scan made, every look: the top block and the PMIC block, 0x00-0x3f.
			 * Only with it did the key show (boot32 read STATUS1 and INT1 alone and saw nothing: the
			 * other interrupt registers, never read and so never cleared, seem to hold it back). Pressed:
			 * INT1 (1.00) bit 1, and STATUS1 (1.0c) bit 0 while it is held; released: INT1 bit 0.
			 */
			bool pressed = false;

			for (uint32_t b = 0; b < 2; b++) {
				for (uint32_t r = 0; r < 64; r++) {
					int x = pmic_read(b, r);
					uint8_t quiet = b == 1 && r == 1 ? 0x10 : 0;   /* (once a second by itself) */

					if (x < 0) {
						continue;
					}
					if (scan && tick < 6000 && (((uint8_t)x ^ last[b][r]) & ~quiet) != 0) {
						printf("xc5keys: pmic %u.%02x: %02x -> %02x\n", b, r, last[b][r], x);
					}
					last[b][r] = (uint8_t)x;
					if (b == 1 && r == 0 && (x & 0x02)) {
						pulse = 3;
					}
					if (b == 1 && r == reg && (((uint32_t)x >> bit) & 1u) != low) {
						pressed = true;
					}
				}
			}
			if (pulse > 0) {
				pressed = true;
				pulse--;
			}
			power = pressed;
		}
		now[0] = !(a0 & (1u << 7));
		now[1] = !(a1 & (1u << 0));
		now[2] = power || !(a0 & (1u << 5));
		/*
		 * Volume up and down held together are the side (lock) button, as the Galaxy A21s port does it
		 * (same Exynos 850 and S2MPU12; it reads no power key from the PMIC either): boot33/33scan saw
		 * neither the PMIC's key nor the XCover key. Held 5 s, the phone restarts (PMU SWRESET).
		 */
		{
			static uint64_t chord_since;

			if (now[0] && now[1]) {
				uint64_t t = mach_absolute_time(), ns;

				if (chord_since == 0) {
					chord_since = t;
				}
				absolutetime_to_nanoseconds(t - chord_since, &ns);
				if (ns >= 5ull * NSEC_PER_SEC && hakios_board()->blocks.exynos_pmu != 0) {
					printf("xc5keys: both volume keys held 5 s: restarting\n");
					delay(100000);
					*(volatile uint32_t *)(ml_io_map(hakios_board()->blocks.exynos_pmu + 0x3000, 0x1000) + 0xa00) = 2;   /* SWRESET, 0x11863a00 */
				}
				now[0] = now[1] = false;
				now[2] = true;
			} else {
				chord_since = 0;
			}
		}
		for (unsigned i = 0; i < 3; i++) {
			struct key *k = &keys[i];

			if (now[i] == k->seen && now[i] != k->down) {     /* the same twice in a row, or it is a bounce */
				k->down = now[i];
				/* the kernel's HID service when there is one (the system's own buttons), else backboardd's way */
				if (!hakios_hid_button(k->button, k->down)) {
					hakios_touch_post(k->down ? HAKIOS_BUTTON_DOWN : HAKIOS_BUTTON_UP, k->button, 0, 0);
				}
				presses += k->down;
				if (log) {
					printf("xc5keys: %s %s\n", k->name, k->down ? "down" : "up");
				}
			}
			k->seen = now[i];
		}
		if (tick % 3000 == 0) {
			printf("xc5keys: so far %u presses; PMIC %u reads, %u failed\n", presses, pmic_reads, pmic_failures);
		}
		delay(20000);
	}
}

void
exynos_keys_init(void)
{
	uint32_t which = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("buttons", &which, sizeof(which)) || which != 3) {
		return;
	}
	if (!hakios_board_wants(HAKIOS_HAS_KEYS_XCOVER5, "buttons=3")) {
		return;
	}
	if (kernel_thread_start(keys_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("xc5keys: cannot start the thread that reads the buttons\n");
	}
}
