/*
 * The kernel's log kept in DRAM that a reboot leaves alone, for a phone whose loader can show it on the
 * next boot (loader/sboot/: hold volume down while it starts). The loader names the place in the device
 * tree, /chosen/hakios-ramlog = <physical address, size> (tools/sboot/mkadt.py, from [sboot] log_kernel).
 *
 * Once a second the kernel's message buffer (everything printf and IOLog say) is copied there, oldest
 * first, in the zone format the loader reads: u32 "DBGC", u32 0, u32 the number of bytes, the bytes.
 * Last a line with the seconds since boot, so a reader sees when the copying stopped: a kernel that
 * hangs leaves the log as it was a second before. Nothing else is written; nothing is read back.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include <sys/msgbuf.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define RAMLOG_SIG      0x43474244u     /* "DBGC" */

static volatile uint8_t *zone;
static uint32_t zone_size;
static uint64_t copies;

static void
ramlog_copy(void)
{
	struct msgbuf *mb = msgbufp;
	uint32_t room = zone_size - 12, n = 0;
	char tail[64];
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
	len = snprintf(tail, sizeof(tail), "\n[ramlog: copy %llu, %llu s after boot]\n", copies,
	    mach_absolute_time() / (gPEClockFrequencyInfo.timebase_frequency_hz ? gPEClockFrequencyInfo.timebase_frequency_hz : 1));
	for (int i = 0; i < len && n < room; i++) {
		zone[12 + n++] = (uint8_t)tail[i];
	}
	*(volatile uint32_t *)(zone + 0) = RAMLOG_SIG;
	*(volatile uint32_t *)(zone + 4) = 0;
	*(volatile uint32_t *)(zone + 8) = n;
	__builtin_arm_dsb(0xf);        /* dsb sy */
}

static void
ramlog_thread(__unused void *arg, __unused wait_result_t wr)
{
	for (;;) {
		ramlog_copy();
		delay_for_interval(1000, NSEC_PER_MSEC);
	}
}

void hakios_ramlog_init(void);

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
	printf("ramlog: the kernel's log goes to 0x%llx (%u KB) every second; volume down at the next boot shows it\n",
	    reg[0], zone_size >> 10);
	ramlog_copy();
	if (kernel_thread_start(ramlog_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
