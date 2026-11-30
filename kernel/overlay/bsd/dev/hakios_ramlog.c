/*
 * The kernel's log kept in DRAM that a reboot leaves alone, for a phone whose loader can show it on the
 * next boot (loader/sboot/: hold volume down while it starts). The loader names the place in the device
 * tree, /chosen/hakios-ramlog = <physical address, size> (tools/sboot/mkadt.py, from [sboot] log_kernel).
 *
 * Once a second the kernel's message buffer (everything printf and IOLog say) is copied there, oldest
 * first, in the zone format the loader reads: u32 "DBGC", u32 0, u32 the number of bytes, the bytes.
 * Last a line with the seconds since boot, so a reader sees when the copying stopped: a kernel that
 * hangs leaves the log as it was a second before. Nothing else is written; nothing is read back.
 *
 * And a stall's report: every processor's timer interrupt notes where that processor was
 * (hakios_ramlog_tick(), from gic_v2_irq.c). When the copying has not happened for 3 s and some timer
 * still fires, the notes go straight into the zone after the last copy, every 2 s, without printf
 * (whose lock a stuck processor may hold): "[stall ...] cpuN: t, pc, lr, user/kernel". A processor
 * whose note stops advancing has its interrupts off. Kernel addresses are slid: the line gives this
 * file's hakios_ramlog_init as it is in memory, to take the slide from.
 */
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <os/atomic_private.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/msgbuf.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define RAMLOG_SIG      0x43474244u     /* "DBGC" */
/*
 * The zone's last 256 bytes are not text: where each processor last masked and unmasked interrupts
 * (osfmk/arm/machine_routines_common.c, hakios_irqoff: 8 x 2 addresses), then hakios_ramlog_init's
 * address. loader/sboot's watcher reads them after a stall.
 */
#define RAMLOG_SLOTS    256u
extern volatile uint64_t *hakios_irqoff;

static volatile uint8_t *zone;
static uint32_t zone_size;
static uint64_t copies;
static volatile uint64_t last_copy, copied, last_report;
static volatile uint32_t reporting;
#define STALL_CPUS      8
static struct {
	uint64_t t, pc, lr, count;
	int user;
} ticks[STALL_CPUS];
void hakios_ramlog_tick(int cpu, uint64_t pc, uint64_t lr, int user);
/* interrupts between processors each one has taken (gic_v2_irq.c) */
static uint64_t ipis[STALL_CPUS];
void hakios_ramlog_ipi(int cpu);

void
hakios_ramlog_ipi(int cpu)
{
	if (cpu >= 0 && cpu < STALL_CPUS) {
		ipis[cpu]++;
	}
}
void hakios_ramlog_init(void);

static void
ramlog_copy(void)
{
	struct msgbuf *mb = msgbufp;
	uint32_t room = zone_size - 12 - RAMLOG_SLOTS, n = 0;
	char tail[200];
	int len;

	if (mb == NULL || mb->msg_bufc == NULL || mb->msg_size <= 0) {
		return;
	}
	/* the ring from the write pointer on (the oldest), then from its start; never-written bytes are zeros */
	for (int part = 0; part < 2; part++) {
		int from = part == 0 ? mb->msg_bufx : 0, to = part == 0 ? mb->msg_size : mb->msg_bufx;

		for (int i = from; i < to && n < room - sizeof(tail); i++) {
			char c = mb->msg_bufc[i];

			if (c != 0) {
				zone[12 + n++] = (uint8_t)c;
			}
		}
	}
	copies++;
	len = snprintf(tail, sizeof(tail), "\n[ramlog: copy %llu, %llu s after boot, on cpu %d; timer interrupts %llu %llu %llu %llu, "
	    "signals %llu %llu %llu %llu]\n", copies,
	    mach_absolute_time() / (gPEClockFrequencyInfo.timebase_frequency_hz ? gPEClockFrequencyInfo.timebase_frequency_hz : 1),
	    cpu_number(), ticks[0].count, ticks[1].count, ticks[2].count, ticks[3].count, ipis[0], ipis[1], ipis[2], ipis[3]);
	for (int i = 0; i < len && n < room; i++) {
		zone[12 + n++] = (uint8_t)tail[i];
	}
	*(volatile uint32_t *)(zone + 0) = RAMLOG_SIG;
	*(volatile uint32_t *)(zone + 4) = (uint32_t)copies;    /* (a watcher outside the kernel sees it go up: loader/sboot) */
	*(volatile uint32_t *)(zone + 8) = n;
	__builtin_arm_dsb(0xf);        /* dsb sy */
	copied = n;
	last_copy = mach_absolute_time();
}

/* From each processor's timer interrupt (interrupts off): note it, and report a stall. */
void
hakios_ramlog_tick(int cpu, uint64_t pc, uint64_t lr, int user)
{
	uint64_t now = mach_absolute_time(), hz = gPEClockFrequencyInfo.timebase_frequency_hz;
	char line[160];
	uint32_t n;
	int len;

	if (zone == NULL || cpu < 0 || cpu >= STALL_CPUS || hz == 0) {
		return;
	}
	ticks[cpu].t = now;
	ticks[cpu].pc = pc;
	ticks[cpu].lr = lr;
	ticks[cpu].user = user;
	ticks[cpu].count++;
	if (last_copy == 0 || now - last_copy < 3 * hz || now - last_report < 2 * hz ||
	    !os_atomic_cmpxchg(&reporting, 0, 1, acquire)) {
		return;
	}
	last_report = now;
	n = (uint32_t)copied;
	len = snprintf(line, sizeof(line), "\n[stall: no copy for %llu s, at %llu s; hakios_ramlog_init at %p]\n",
	    (now - last_copy) / hz, now / hz, (void *)&hakios_ramlog_init);
	for (int i = 0; i < len && n < zone_size - 12 - RAMLOG_SLOTS; i++) {
		zone[12 + n++] = (uint8_t)line[i];
	}
	for (int c = 0; c < STALL_CPUS; c++) {
		if (ticks[c].count == 0) {
			continue;
		}
		len = snprintf(line, sizeof(line), "cpu%d: %llu ticks, last %llu ms ago, pc 0x%llx lr 0x%llx (%s)\n", c,
		    ticks[c].count, (now - ticks[c].t) * 1000 / hz, ticks[c].pc, ticks[c].lr, ticks[c].user ? "user" : "kernel");
		for (int i = 0; i < len && n < zone_size - 12 - RAMLOG_SLOTS; i++) {
			zone[12 + n++] = (uint8_t)line[i];
		}
	}
	*(volatile uint32_t *)(zone + 8) = n;
	__builtin_arm_dsb(0xf);
	os_atomic_store(&reporting, 0, release);
}

/*
 * A sign of life on the panel (boot-arg beat=0 leaves it out): the seconds since boot, drawn by this
 * thread straight into the boot framebuffer's top right corner once a second, over whatever the
 * system draws there. While the number goes up the kernel runs; when it stops, the kernel has stopped.
 */
static volatile uint32_t *beat_fb;
static uint32_t beat_pitch, beat_width;
static const uint8_t beat_digits[10][5] = {     /* 3 x 5, bit 2 the leftmost column */
	{ 7, 5, 5, 5, 7 }, { 2, 6, 2, 2, 7 }, { 7, 1, 7, 4, 7 }, { 7, 1, 7, 1, 7 }, { 5, 5, 7, 1, 1 },
	{ 7, 4, 7, 1, 7 }, { 7, 4, 7, 5, 7 }, { 7, 1, 1, 1, 1 }, { 7, 5, 7, 5, 7 }, { 7, 5, 7, 1, 7 },
};
#define BEAT_SCALE      4
#define BEAT_ROWS       (7 * BEAT_SCALE)

static void
beat_draw(uint64_t seconds)
{
	char text[8];
	int len = snprintf(text, sizeof(text), "%llu", seconds % 100000);
	uint32_t cell = 4 * BEAT_SCALE, x0;

	if (beat_fb == NULL || len <= 0) {
		return;
	}
	x0 = beat_width - (uint32_t)(len + 1) * cell;
	for (uint32_t y = 0; y < BEAT_ROWS; y++) {
		for (uint32_t x = x0 - cell / 2; x < beat_width; x++) {
			uint32_t color = 0xff000000u;
			int i = (int)((x - x0) / cell), col = (int)((x - x0) % cell) / BEAT_SCALE, row = (int)y / BEAT_SCALE - 1;

			if (x >= x0 && i < len && col < 3 && row >= 0 && row < 5 &&
			    (beat_digits[text[i] - '0'][row] & (4 >> col))) {
				color = 0xff40ff40u;
			}
			beat_fb[y * (beat_pitch / 4) + x] = color;
		}
	}
}

static void
ramlog_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t beat = 1;
	uint64_t hz = gPEClockFrequencyInfo.timebase_frequency_hz;

	PE_parse_boot_argn("beat", &beat, sizeof(beat));
	if (beat && PE_state.video.v_baseAddr != 0 && PE_state.video.v_depth == 32 &&
	    PE_state.video.v_width >= 200 && PE_state.video.v_rowBytes >= PE_state.video.v_width * 4) {
		beat_pitch = (uint32_t)PE_state.video.v_rowBytes;
		beat_width = (uint32_t)PE_state.video.v_width;
		beat_fb = (volatile uint32_t *)ml_io_map((vm_offset_t)PE_state.video.v_baseAddr,
		    round_page((vm_size_t)beat_pitch * BEAT_ROWS));
	}
	for (;;) {
		ramlog_copy();
		beat_draw(hz ? mach_absolute_time() / hz : 0);
		delay_for_interval(1000, NSEC_PER_MSEC);
	}
}

void
hakios_ramlog_init(void)
{
	DTEntry chosen;
	void const *prop;
	unsigned int size;
	uint64_t const *reg;
	thread_t thread;

	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "hakios-ramlog", &prop, &size) != kSuccess || size != 2 * sizeof(uint64_t)) {
		return;
	}
	reg = prop;
	if (reg[1] < 4096 || reg[1] > 0x1000000) {
		return;
	}
	zone = (volatile uint8_t *)ml_io_map(reg[0], reg[1]);
	if (zone == NULL) {
		return;
	}
	zone_size = (uint32_t)reg[1];
	{
		volatile uint64_t *slots = (volatile uint64_t *)(zone + zone_size - RAMLOG_SLOTS);

		for (int i = 0; i < 32; i++) {
			slots[i] = 0;
		}
		slots[16] = (uint64_t)&hakios_ramlog_init;
		__builtin_arm_dsb(0xf);
		hakios_irqoff = slots;
	}
	printf("ramlog: the kernel's log goes to 0x%llx (%u KB) every second; volume down at the next boot shows it "
	    "(hakios_ramlog_init at %p, for the slide)\n", reg[0], zone_size >> 10, (void *)&hakios_ramlog_init);
	ramlog_copy();
	if (kernel_thread_start(ramlog_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
