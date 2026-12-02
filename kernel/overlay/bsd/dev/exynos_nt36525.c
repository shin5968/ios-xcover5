/*
 * The touch screen of the Galaxy XCover5: a Novatek NT36525 (TDDI) on the Exynos 850's USI_CMGP0 SPI
 * (spi@11d00000, chip select gpm3-0 as a GPIO). The chip has no flash; the S-Boot loader
 * (loader/sboot/sboot.c, touch_step) has set the bus up, sent the chip its firmware and started it, and
 * says so with touchscreen=3. Here the event buffer is only read, every 10 ms, and what it says goes to
 * /dev/hakios-touch (hakios_input.c).
 *
 * As the older XCover5 tree's kernel had it on the same phone (its a5xelte_touch.c, XCOVER5 part):
 *   framing  a page select (FF, a[23:15], a[14:7]) in a transfer of its own, then a[6:0], one dummy byte
 *            and the data; the controller polled a byte at a time (FIFO levels: TX [14:6], RX [23:15]).
 *   events   0x21c00 (the NT36672A memory map Samsung's driver takes for this chip's trim ID): six bytes a
 *            finger, id << 3 | state (1 or 2: touching) and x, y in 12 bits ((b1 << 4 | b3 >> 4),
 *            (b2 << 4 | b3 & 0xf)) on the 720 x 1480 panel. A buffer that begins with 0xfd, 0xfe or 0x77 is
 *            the firmware's watchdog or ESD marker, not touches.
 *   lifting  a finger is up after 5 reads that miss it: lifting on the first miss made every swipe a tap.
 *
 * Boot-args: touchscreen=3 (the loader's), fbfit as the display driver has it (where the picture sits on the
 * panel), touch_log=1 to log every landing and lifting.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios_input.h>
#include <sys/systm.h>

#include "hakios_board.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define SPI_STATUS      0x14
#define SPI_TX          0x18
#define SPI_RX          0x1c
#define CS_DAT          0x64            /* pinctrl_cmgp: gpm3's DAT, bit 0 the chip select */
#define EVENT_BUF       0x21c00u
#define TRIM_ID         0x1f64eu
#define FINGERS         10
#define MISSES          5
#define PANEL_W         (hakios_board()->display.width)
#define PANEL_H         (hakios_board()->display.height)

static vm_offset_t spi, pins;
static uint32_t fit, log_touches;
static bool down[FINGERS];
static uint8_t missed[FINGERS];
static uint32_t last_x[FINGERS], last_y[FINGERS];
static unsigned reads, failures, landings;

static inline uint32_t
rd(vm_offset_t base, uint32_t at)
{
	return *(volatile uint32_t *)(base + at);
}

static inline void
wr(vm_offset_t base, uint32_t at, uint32_t value)
{
	*(volatile uint32_t *)(base + at) = value;
}

static void
cs(bool high)
{
	uint32_t dat = rd(pins, CS_DAT);

	wr(pins, CS_DAT, high ? (dat | 1u) : (dat & ~1u));
	delay(2);
}

static int
xfer(uint8_t tx)
{
	for (int i = 0; i < 100000; i++) {
		if (((rd(spi, SPI_STATUS) >> 6) & 0x1ffu) < 64) {
			wr(spi, SPI_TX, tx);
			for (int j = 0; j < 100000; j++) {
				if ((rd(spi, SPI_STATUS) >> 15) & 0x1ffu) {
					return (int)(rd(spi, SPI_RX) & 0xffu);
				}
			}
			return -1;
		}
	}
	return -1;
}

static bool
nvt_read(uint32_t addr, uint8_t *buf, int n)
{
	bool ok = true;

	cs(false);
	ok &= xfer(0xff) >= 0;
	ok &= xfer((uint8_t)(addr >> 15)) >= 0;
	ok &= xfer((uint8_t)(addr >> 7)) >= 0;
	cs(true);
	cs(false);
	ok &= xfer((uint8_t)(addr & 0x7fu)) >= 0;
	ok &= xfer(0) >= 0;
	for (int i = 0; i < n; i++) {
		int v = xfer(0);

		ok &= v >= 0;
		buf[i] = (uint8_t)v;
	}
	cs(true);
	return ok;
}

/* A panel pixel as a position across the picture, 0..65535 (what /dev/hakios-touch carries). */
static uint32_t
across(uint32_t v, uint32_t size)
{
	return v >= size ? 65535 : v * 65535 / (size - 1);
}

/*
 * With fbfit=1 the picture keeps its proportions: on this panel, wider for its height than the reference
 * phone's screen, it has the panel's whole height and is PICTURE_W wide in the middle, black bands at the
 * sides (a finger on a band counts as the picture's edge). Every other fbfit stretches it over the panel here.
 */
#define PICTURE_W       (PANEL_H * 1125 / 2436)

static uint32_t
picture_x(uint32_t x)
{
	if (fit == 1 && PICTURE_W < PANEL_W) {
		uint32_t left = (PANEL_W - PICTURE_W) / 2;

		return across(x <= left ? 0 : x - left, PICTURE_W);
	}
	return across(x, PANEL_W);
}

static uint32_t
picture_y(uint32_t y)
{
	return across(y, PANEL_H);
}

static void
events(const uint8_t *pt)
{
	bool now[FINGERS] = { false };

	for (int i = 0; i < FINGERS; i++) {
		const uint8_t *q = &pt[6 * i];
		unsigned id = q[0] >> 3, state = q[0] & 7u;
		uint32_t x = (uint32_t)q[1] << 4 | q[3] >> 4, y = (uint32_t)q[2] << 4 | (q[3] & 0xfu);
		int f;

		if (id == 0 || id > FINGERS || (state != 1 && state != 2) || x >= PANEL_W || y >= PANEL_H) {
			continue;
		}
		f = (int)id - 1;
		now[f] = true;
		missed[f] = 0;
		if (!down[f]) {
			landings++;
			if (log_touches) {
				printf("nt36525: finger %d down at %u, %u\n", f, x, y);
			}
		}
		hakios_touch_post(down[f] ? HAKIOS_TOUCH_MOVE : HAKIOS_TOUCH_DOWN, (uint32_t)f, picture_x(x), picture_y(y));
		down[f] = true;
		last_x[f] = x;
		last_y[f] = y;
	}
	for (int f = 0; f < FINGERS; f++) {
		if (down[f] && !now[f] && ++missed[f] >= MISSES) {
			down[f] = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, (uint32_t)f, picture_x(last_x[f]), picture_y(last_y[f]));
			if (log_touches) {
				printf("nt36525: finger %d up\n", f);
			}
		}
	}
}

static void
nt36525_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t id[6] = { 0 }, pt[66];
	bool answered;

	PE_parse_boot_argn("fbfit", &fit, sizeof(fit));
	PE_parse_boot_argn("touch_log", &log_touches, sizeof(log_touches));
	answered = nvt_read(TRIM_ID, id, 6);
	printf("nt36525: chip %02x %02x %02x %02x %02x %02x%s, the event buffer read every 10 ms\n",
	    id[0], id[1], id[2], id[3], id[4], id[5], answered ? "" : " (the bus did not answer)");
	for (unsigned tick = 1;; tick++) {
		reads++;
		if (!nvt_read(EVENT_BUF, pt, 65)) {
			if (failures++ < 5) {
				printf("nt36525: a read of the event buffer timed out\n");
			}
		} else if (pt[0] != 0xfd && pt[0] != 0xfe && pt[0] != 0x77) {
			events(pt);
		}
		if (tick % 6000 == 0) {
			printf("nt36525: so far %u reads, %u failed, %u fingers landed\n", reads, failures, landings);
		}
		delay(10000);
	}
}

void
exynos_nt36525_init(void)
{
	uint32_t which = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &which, sizeof(which)) || which != 3) {
		return;
	}
	if (!hakios_board_wants(HAKIOS_HAS_TOUCH_NT36525, "touchscreen=3")) {
		return;
	}
	spi = ml_io_map(hakios_board()->blocks.spi_cmgp0, 0x1000);
	pins = ml_io_map(hakios_board()->blocks.pinctrl_cmgp, 0x1000);
	if (spi == 0 || pins == 0) {
		printf("nt36525: cannot map the SPI controller or its pins\n");
		return;
	}
	if (kernel_thread_start(nt36525_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		printf("nt36525: cannot start the thread that reads the touch screen\n");
	}
}
