/*
 * The battery of a phone with Samsung's S2MU106 (the Galaxy XCover5): its fuel gauge (I2C address 0x3b)
 * and its charger (0x3d, the MFD's own address), on the Exynos 850's plain I2C controller I2C0
 * (samsung,s3c2440-i2c at 0x13830000, pins gpp0-0/1 function 2, gate CLK_CON_GAT_GOUT_PERI_I2C_0_PCLK).
 * Every reading goes to bsd/dev/hakios_battery.c, and from there to the IOPMPowerSource powerd reads
 * (iokit/Kernel/HakiosBattery.cpp).
 *
 * Only read. Nothing is written to either chip: the gauge keeps the model Android's driver gave it
 * (the phone ran Android before, and the cell keeps the gauge powered), the charger charges as S-Boot
 * left it. The register layout was read from Samsung's GPL drivers in the Galaxy A21s kernel (same
 * Exynos 850 and S2MU106; drivers/battery/fuelgauge/s2mu106_fuelgauge/, drivers/battery/charger/
 * s2mu106_charger/); no line of them is copied:
 *   gauge   0x04/05 RVBAT (mV = raw * 1000 >> 13), 0x06/07 RCUR_CC (two's complement, mA = raw * 1000 >> 12,
 *           negative = taking charge), 0x08/09 RSOC (two's complement, hundredths of a percent = raw * 10000
 *           >> 14), 0x1e and 0x1f (0x03 and 0x00 once the gauge has been given its model; anything else
 *           after a power-on reset: its RSOC is then not to be believed). Each byte read on its own, as
 *           Samsung's driver does (SINGLE_BYTE).
 *   charger 0x0e STATUS0: [2:0] CHGIN (3 or 5 = a good input), [7:5] 0xa0 / 0x60 charging;
 *           0x0f STATUS1: bit 0 done, bit 1 top-off, bit 7 discharging.
 * The I2C controller's sequence is the one of Linux's i2c-s3c2410.c (master transmit of the register,
 * a repeated start, master receive of one byte without acknowledge, stop), polled.
 *
 * Boot-args: xc5batt=1 starts it (on a board that lists "battery-s2mu106"); xc5batt=2 logs every
 * reading. Without a gauge that answers it still reports, once, what the old tree's SweetBattery did
 * (100 %, on a charger), so that the system always has a battery.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios_input.h>
#include <sys/systm.h>

#include "hakios_board.h"

#ifndef HAKIOS_MMIO_TEST
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#endif

#define GAUGE           0x3b
#define CHARGER         0x3d

/* the s3c2440 I2C controller */
#define IICCON          0x00
#define IICSTAT         0x04
#define IICDS           0x0c
#define CON_ACK         0x80u
#define CON_DIV512      0x40u
#define CON_IRQEN       0x20u
#define CON_PEND        0x10u
#define CON_PRESCALE    0x01u           /* PCLK / 512 / 2: about 130 kHz on a 133 MHz bus; the gauge allows 400 */
#define STAT_MRX        0x80u
#define STAT_MTX        0xc0u
#define STAT_START      0x20u           /* write: 1 start, 0 stop; read: the bus is busy */
#define STAT_TXRXEN     0x10u
#define STAT_NACK       0x01u           /* the last bit received: 1 = no acknowledge */

/* where the controller's clock and pins are, from soc/exynos850.toml's blocks */
#define PERI_I2C0_GATE  0x203c          /* CLK_CON_GAT_GOUT_PERI_I2C_0_PCLK in CMU_PERI */
#define GATE_MANUAL     (1u << 20)
#define GATE_ENABLE     (1u << 21)
#define GPP0            0x20            /* pinctrl_peri: GPP0's CON, DAT +4, PUD +8, DRV +0xc */

static volatile uint8_t *i2c;
static uint64_t reads, failures, looks;
static int last_hundredths = -1, last_mv, last_ma, last_status, last_source;    /* for the heartbeat */
static uint8_t last_por[2], last_chg[2];

static inline uint32_t
rd(uint32_t off)
{
	return *(volatile uint32_t *)(i2c + off);
}

static inline void
wr(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(i2c + off) = v;
}

static bool
wait_pending(void)
{
	for (unsigned i = 0; i < 2000; i++) {           /* 20 ms: a byte at 100 kHz is 90 us */
		if (rd(IICCON) & CON_PEND) {
			return true;
		}
		delay(10);
	}
	return false;
}

static bool
wait_idle(void)
{
	for (unsigned i = 0; i < 2000; i++) {
		if (!(rd(IICSTAT) & STAT_START)) {
			return true;
		}
		delay(10);
	}
	return false;
}

static void
stop(uint32_t mode, uint32_t con)
{
	wr(IICSTAT, mode | STAT_TXRXEN);                /* START = 0: a stop */
	wr(IICCON, con & ~CON_PEND);
	(void)wait_idle();
}

/* One register of one chip: 0..255, or -1. */
static int
read_byte(uint8_t chip, uint8_t reg)
{
	const uint32_t con = CON_ACK | CON_DIV512 | CON_IRQEN | CON_PRESCALE;
	int value = -1;

	reads++;
	if (!wait_idle()) {
		goto out;
	}
	wr(IICCON, con);
	wr(IICSTAT, STAT_MTX | STAT_TXRXEN);
	wr(IICDS, (uint32_t)chip << 1);
	delay(1);
	wr(IICSTAT, STAT_MTX | STAT_TXRXEN | STAT_START);
	if (!wait_pending() || (rd(IICSTAT) & STAT_NACK)) {
		stop(STAT_MTX, con);
		goto out;
	}
	wr(IICDS, reg);
	wr(IICCON, con);                                /* pending cleared: the register goes out */
	if (!wait_pending() || (rd(IICSTAT) & STAT_NACK)) {
		stop(STAT_MTX, con);
		goto out;
	}
	/* a repeated start in master receive (with the bus still held: pending stays set until the last write) */
	wr(IICSTAT, STAT_MRX | STAT_TXRXEN);
	wr(IICDS, ((uint32_t)chip << 1) | 1);
	delay(1);
	wr(IICCON, con | CON_PEND);
	wr(IICSTAT, STAT_MRX | STAT_TXRXEN | STAT_START);
	wr(IICCON, con);
	if (!wait_pending() || (rd(IICSTAT) & STAT_NACK)) {
		stop(STAT_MRX, con);
		goto out;
	}
	wr(IICCON, con & ~CON_ACK);                     /* one byte, not acknowledged: the last */
	if (!wait_pending()) {
		stop(STAT_MRX, con & ~CON_ACK);
		goto out;
	}
	value = (int)(rd(IICDS) & 0xff);
	stop(STAT_MRX, con & ~CON_ACK);
out:
	if (value < 0) {
		failures++;
	}
	return value;
}

static int
read_word(uint8_t chip, uint8_t reg)
{
	int lo = read_byte(chip, reg), hi = read_byte(chip, reg + 1);

	return lo < 0 || hi < 0 ? -1 : lo | hi << 8;
}

/* by the voltage alone, for a gauge that lost its model: rough, at rest, a 4.4 V cell */
static int
hundredths_by_voltage(int mv)
{
	static const int volts[] = {3400, 3500, 3600, 3700, 3800, 3900, 4000, 4100, 4200, 4350};
	static const int soc[] = {100, 500, 1000, 2000, 4000, 6000, 7500, 8500, 9300, 10000};

	if (mv <= volts[0]) {
		return soc[0];
	}
	for (unsigned i = 1; i < sizeof(volts) / sizeof(volts[0]); i++) {
		if (mv < volts[i]) {
			return soc[i - 1] + (mv - volts[i - 1]) * (soc[i] - soc[i - 1]) / (volts[i] - volts[i - 1]);
		}
	}
	return 10000;
}

static bool
setup(void)
{
	const struct hakios_board *board = hakios_board();
	volatile uint32_t *gate, *pins;
	uint32_t g, con;

	i2c = (volatile uint8_t *)ml_io_map(board->blocks.i2c0, 0x100);
	gate = (volatile uint32_t *)ml_io_map(board->blocks.cmu_peri + (PERI_I2C0_GATE & ~0xfffu), 0x1000);
	pins = (volatile uint32_t *)ml_io_map(board->blocks.pinctrl_peri, 0x1000);
	if (i2c == NULL || gate == NULL || pins == NULL) {
		return false;
	}
	gate += (PERI_I2C0_GATE & 0xfffu) / 4;
	g = *gate;
	if ((g & GATE_MANUAL) && !(g & GATE_ENABLE)) {   /* (in the hardware's own gating the clock is there when asked) */
		*gate = g | GATE_ENABLE;
	}
	con = pins[GPP0 / 4];
	if ((con & 0xff) != 0x22) {                     /* gpp0-0 and gpp0-1: function 2, I2C0's SDA and SCL */
		pins[GPP0 / 4] = (con & ~0xffu) | 0x22;
		pins[(GPP0 + 8) / 4] &= ~0xffu;         /* no pull: the board has its own */
	}
	printf("xc5batt: I2C0 at %#llx; gate %#x -> %#x, gpp0 con %#x -> %#x, IICSTAT %#x\n",
	    board->blocks.i2c0, g, *gate, con, pins[GPP0 / 4], rd(IICSTAT));
	return true;
}

static void
xc5batt_thread(__unused void *arg, __unused wait_result_t wr_unused)
{
	uint32_t level = 1;
	bool fallback_said = false, model_said = false;

	PE_parse_boot_argn("xc5batt", &level, sizeof(level));
	if (!setup()) {
		printf("xc5batt: the blocks could not be mapped\n");
		return;
	}
	for (;; delay_for_interval(20000, NSEC_PER_MSEC)) {
		struct hakios_battery_state b = { .size = sizeof(b) };
		const struct hakios_board *board = hakios_board();
		int raw_soc = read_word(GAUGE, 0x08), raw_v = read_word(GAUGE, 0x04), raw_i = read_word(GAUGE, 0x06);
		int r1e = read_byte(GAUGE, 0x1e), r1f = read_byte(GAUGE, 0x1f);
		int s0 = read_byte(CHARGER, 0x0e), s1 = read_byte(CHARGER, 0x0f);
		int mv, ma, hundredths;
		bool modelled, external;

		looks++;
		if (raw_v < 0 || raw_soc < 0) {
			if (!fallback_said) {
				fallback_said = true;
				printf("xc5batt: the gauge does not answer (%llu of %llu reads failed): 100 %%, on a charger, until it does\n",
				    failures, reads);
				b.percent_hundredths = 10000;
				b.voltage_uv = 4200000;
				b.temperature_hundredths = 2500;
				b.present = 1;
				b.external = 1;
				b.status = 4;
				b.design_uah = (int32_t)board->battery.design_uah;
				hakios_battery_report(&b);
				last_source = 0;
			}
			continue;
		}
		mv = (raw_v * 1000) >> 13;
		ma = raw_i < 0 ? 0 : (raw_i & 0x8000) ? (((~raw_i & 0xffff) + 1) * 1000) >> 12 : -(((raw_i & 0x7fff) * 1000) >> 12);
		modelled = r1e == 0x03 && r1f == 0x00;
		hundredths = (raw_soc & 0x8000) ? 0 : ((raw_soc & 0x7fff) * 10000) >> 14;
		if (!modelled) {
			hundredths = hundredths_by_voltage(mv - ma * 150 / 1000);       /* (about 150 mOhm inside the cell) */
			if (!model_said) {
				model_said = true;
				printf("xc5batt: the gauge has no model (0x1e %#x 0x1f %#x: it was reset without Android): "
				    "the percentage is by the voltage\n", r1e, r1f);
			}
		}
		hundredths = hundredths < 0 ? 0 : hundredths > 10000 ? 10000 : hundredths;
		external = s0 >= 0 && ((s0 & 7) == 3 || (s0 & 7) == 5);
		b.percent_hundredths = hundredths;
		b.voltage_uv = mv * 1000;
		b.current_ua = ma * 1000;
		b.temperature_hundredths = 2500;                /* not read (the thermistor is on an ADC): 25 degrees */
		b.present = 1;
		b.external = external;
		b.design_uah = (int32_t)board->battery.design_uah;
		b.charge_uah = (int32_t)((int64_t)board->battery.design_uah * hundredths / 10000);
		if (!external) {
			b.status = 2;                           /* discharging */
		} else if (s1 >= 0 && (s1 & 0x01)) {
			b.status = 4;                           /* full */
		} else if ((s1 >= 0 && (s1 & 0x02)) || (s0 & 0xe0) == 0xa0 || (s0 & 0xe0) == 0x60) {
			b.status = 1;                           /* charging */
		} else {
			b.status = 3;                           /* on a charger, not charging */
		}
		if (external) {
			b.usb_voltage_uv = 5000000;
		}
		hakios_battery_report(&b);
		last_hundredths = hundredths;
		last_mv = mv;
		last_ma = ma;
		last_status = b.status;
		last_source = modelled ? 1 : 2;
		last_por[0] = (uint8_t)r1e;
		last_por[1] = (uint8_t)r1f;
		last_chg[0] = (uint8_t)s0;
		last_chg[1] = (uint8_t)s1;
		if (level >= 2 || looks == 1 || (looks % 15) == 0) {
			printf("xc5batt: %d.%02d%% (%s), %d mV, %d mA, charger STATUS0 %#x STATUS1 %#x: %s\n",
			    hundredths / 100, hundredths % 100, modelled ? "the gauge's" : "by the voltage", mv, ma, s0, s1,
			    b.status == 1 ? "charging" : b.status == 2 ? "discharging" : b.status == 4 ? "full" : "not charging");
		}
	}
}

/* One line for a heartbeat or a log filter. */
void
exynos_s2mu106_status(void)
{
	printf("xc5batt looks %llu reads %llu failed %llu | %d.%02d%% %d mV %d mA status %d src %s | 1e %02x 1f %02x chg %02x %02x\n",
	    looks, reads, failures, last_hundredths / 100, last_hundredths < 0 ? 0 : last_hundredths % 100, last_mv, last_ma,
	    last_status, last_source == 1 ? "gauge" : last_source == 2 ? "voltage" : "fallback", last_por[0], last_por[1],
	    last_chg[0], last_chg[1]);
}

void
exynos_s2mu106_init(void)
{
	uint32_t level = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("xc5batt", &level, sizeof(level)) || level < 1) {
		return;
	}
	if (!hakios_board_wants(HAKIOS_HAS_BATTERY_S2MU106, "xc5batt=1")) {
		return;
	}
	if (kernel_thread_start(xc5batt_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
