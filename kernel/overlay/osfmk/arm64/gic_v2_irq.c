/*
 * A GICv2 (GIC-400) for generic ARMv8 boards: the Samsung Exynos phones (devices/xcover5), whose
 * firmware starts the kernel at EL1 with every interrupt in non-secure Group 1. The same work as
 * gic_v3_irq.c, through the memory-mapped CPU interface instead of the ICC_* registers; that file's
 * public functions hand over to these when the device tree's /arm-io/gic says gic-version = 2:
 *
 *   reg = <distributor offset, size, CPU interface offset, size>
 *
 *   - the kernel's timer: the EL1 virtual timer's PPI 27, or with phys_timer=1 the physical one's,
 *     PPI 30 (osfmk/arm64/machine_routines.c; Samsung's firmware leaves the virtual counters of the
 *     cores apart)
 *   - two software-generated interrupts between processors (0 a signal, 1 the order to stop), sent
 *     through GICD_SGIR to the target's CPU interface: a GICv2 addresses a core by its interface's bit
 *     (the banked GICD_ITARGETSR0 says which one is this core's), not by MPIDR, so every processor
 *     notes its own when it comes up
 *   - a shared interrupt (32 to 1019) is a driver's once it is attached, routed to the processor that
 *     attached it; any other that fires is masked and counted
 *
 * The register layout is ARM's (IHI 0048B, the GICv2 architecture specification).
 */
#include <mach/mach_types.h>
#include <kern/debug.h>
#include <kern/simple_lock.h>
#include <os/atomic_private.h>
#include <arm/cpu_data_internal.h>
#include <arm/cpu_internal.h>
#include <arm/machine_cpu.h>
#include <arm/machine_routines.h>
#include <arm/rtclock.h>
#include <arm64/psci_smp.h>
#include <arm64/proc_reg.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/board_config.h>

#if defined(GENERIC_GIC_V3_IRQ)

#define GICD_CTLR               0x000
#define GICD_ISENABLER(n)       (0x100 + 4 * (n))
#define GICD_ICENABLER(n)       (0x180 + 4 * (n))
#define GICD_ICPENDR(n)         (0x280 + 4 * (n))
#define GICD_ICACTIVER(n)       (0x380 + 4 * (n))
#define GICD_IPRIORITYR(n)      (0x400 + (n))
#define GICD_ITARGETSR(n)       (0x800 + (n))
#define GICD_ICFGR(n)           (0xc00 + 4 * (n))
#define GICD_SGIR               0xf00
#define GICD_SGIR_SELF          (2u << 24)  /* TargetListFilter: the requesting processor only */
#define GICD_CPENDSGIR(n)       (0xf10 + 4 * (n))
#define GICD_SPENDSGIR(n)       (0xf20 + 4 * (n))

#define GICC_CTLR               0x00
#define GICC_CTLR_ENABLE        (1u << 0)
#define GICC_CTLR_EOIMODENS     (1u << 9)
#define GICC_PMR                0x04
#define GICC_BPR                0x08
#define GICC_IAR                0x0c
#define GICC_EOIR               0x10
#define GICC_RPR                0x14        /* the running priority: 0xff with nothing active */
#define GICC_HPPIR              0x18        /* the highest pending interrupt */

/*
 * The two interrupts between processors are whichever SGIs reach the kernel: the secure firmware may
 * keep some in Group 0 for itself (Samsung's EL3 on the Exynos phones), and an SGI of Group 0 sent from
 * here is dropped without a word -- a signal that never arrives, a processor that waits for it for ever.
 * gic_v2_irq_cpu_init() tries them all on the boot processor and takes the first two that arrive.
 */
static uint32_t gic_sgi_signal = 0, gic_sgi_stop = 1;
/*
 * SGI 3 is the S-Boot loader's watcher knocking (a core outside the kernel, after a stall): whoever takes it
 * writes where it was interrupted -- pc, lr, and whether in user mode -- into slots 32 on (two a processor),
 * which the watcher then reads. A processor that does not write has not taken it.
 */
#define GIC_SGI_WATCHER         3
#define GIC_SGI_SIGNAL          gic_sgi_signal
#define GIC_SGI_STOP            gic_sgi_stop
#define GIC_INTID_VTIMER        27
#define GIC_INTID_PTIMER        30          /* the EL1 (non-secure) physical timer */
#define GIC_INTID_SPI_MIN       32
#define GIC_INTID_SPURIOUS_MIN  1020
#define GIC_SPI_MOST            48
#define GIC_PRIORITY_DEFAULT    0xa0

extern bool ml_timer_physical;              /* machine_routines.c */
/* bsd/dev/hakios_ramlog.c: where each processor was when its timer last fired, for a stall's report */
extern void hakios_ramlog_tick(int cpu, uint64_t pc, uint64_t lr, int user);
extern void hakios_ramlog_ipi(int cpu);

static vm_offset_t gicd_base, gicc_base;
static uint32_t gic_timer_intid = GIC_INTID_VTIMER;
static uint64_t gic_active_iar[MAX_CPUS];   /* acknowledged, not yet ended (| bit 63) */
#define GIC_IAR_TAKEN           (1ULL << 63)
extern uint64_t gic_unhandled_count;        /* gic_v3_irq.c: the same counters for both */
extern uint32_t gic_last_unhandled;

/* every processor's CPU interface bit, by its MPIDR (Aff2.Aff1.Aff0), as it noted it at bring-up */
static struct {
	uint32_t mpidr;
	uint8_t mask;
} gic_target[MAX_CPUS];

struct gic_spi {
	uint32_t intid;
	void   (*handler)(void *context, uint32_t intid);
	void    *context;
	uint32_t busy;
	uint64_t count;
};
static struct gic_spi gic_spi[GIC_SPI_MOST];
static decl_simple_lock_data(, gic_spi_lock);

bool gic_v2_probe(void);
void gic_v2_idle_note(void);
void gic_v2_irq_cpu_init(void);
void gic_v2_irq_quiesce(void);
void gic_v2_irq_cpu_shutdown(void);
void gic_v2_irq_signal(uint32_t phys_id);
void gic_v2_irq_signal_stop(uint32_t phys_id);
kern_return_t gic_v2_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
void gic_v2_spi_mask(uint32_t intid);
void gic_v2_spi_unmask(uint32_t intid);
void gic_v2_spi_detach(uint32_t intid);
uint64_t gic_v2_spi_count(uint32_t intid);

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

/*
 * Right before a processor waits for an interrupt (cpu_idle()): its CPU interface's state, into the
 * slots after the masked/unmasked addresses (osfmk/arm/machine_routines_common.c, hakios_irqoff), for
 * the S-Boot loader's watcher to read after a stall: two words a processor from slot 17 on -- the running
 * priority and the highest pending interrupt, then how many times it went idle and the interrupt it had
 * acknowledged and not ended (0: none). A processor that waits with a running priority of 0xa0 can be
 * woken by nothing of that priority: its timer and the signals.
 */
extern volatile uint64_t *hakios_irqoff;
static uint32_t gic_idle_count[MAX_CPUS];

void
gic_v2_idle_note(void)
{
	volatile uint64_t *slots = hakios_irqoff;
	int cpu;

	if (gicc_base == 0 || slots == NULL) {
		return;
	}
	cpu = cpu_number();
	if (cpu < 0 || cpu >= 4) {
		return;
	}
	gic_idle_count[cpu]++;
	slots[17 + cpu * 2] = (uint64_t)rd(gicc_base, GICC_RPR) << 32 | rd(gicc_base, GICC_HPPIR);
	/* low half: the acknowledged, unended interrupt [15:0], GICC_CTLR [23:16], GICC_PMR [31:24] */
	slots[18 + cpu * 2] = (uint64_t)gic_idle_count[cpu] << 32 | ((uint32_t)gic_active_iar[cpu] & 0xffffu) |
	    (rd(gicc_base, GICC_CTLR) & 0xffu) << 16 | (rd(gicc_base, GICC_PMR) & 0xffu) << 24;
}

static inline void
wr(vm_offset_t base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
}

/* Does the device tree describe a GICv2? (once, on the boot processor, before anything else of the GIC) */
bool
gic_v2_probe(void)
{
	DTEntry entry;
	void const *prop;
	unsigned int size;

	return SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) == kSuccess &&
	       SecureDTGetProperty(entry, "gic-version", &prop, &size) == kSuccess &&
	       size >= sizeof(uint32_t) && *(uint32_t const *)prop == 2;
}

static uint8_t
gic_mask_of(uint32_t phys_id)
{
	for (unsigned i = 0; i < MAX_CPUS; i++) {
		if (gic_target[i].mask != 0 && gic_target[i].mpidr == (phys_id & 0xffffff)) {
			return gic_target[i].mask;
		}
	}
	return 0;
}

static void
gic_send_sgi(uint32_t phys_id, uint32_t sgi)
{
	uint8_t mask = gic_mask_of(phys_id);

	if (gicd_base == 0 || mask == 0) {
		return;         /* that processor has not come up yet: it has nothing to be told */
	}
	__builtin_arm_dsb(DSB_ISHST);
	wr(gicd_base, GICD_SGIR, (uint32_t)mask << 16 | sgi);
}

void
gic_v2_irq_signal(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_SIGNAL);
}

void
gic_v2_irq_signal_stop(uint32_t phys_id)
{
	gic_send_sgi(phys_id, GIC_SGI_STOP);
}

static bool
gic_spi_handle(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		struct gic_spi *spi = &gic_spi[i];

		if (os_atomic_load(&spi->intid, acquire) == intid) {
			os_atomic_inc(&spi->busy, acquire);
			if (os_atomic_load(&spi->intid, relaxed) == intid) {
				spi->count++;
				spi->handler(spi->context, intid);
			}
			os_atomic_dec(&spi->busy, release);
			return true;
		}
	}
	return false;
}

void
gic_v2_spi_mask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		wr(gicd_base, GICD_ICENABLER(intid / 32), 1u << (intid % 32));
	}
}

void
gic_v2_spi_unmask(uint32_t intid)
{
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		wr(gicd_base, GICD_ISENABLER(intid / 32), 1u << (intid % 32));
	}
}

kern_return_t
gic_v2_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context)
{
	struct gic_spi *slot = NULL;
	uint8_t mine;
	uint32_t config;

	if (gicd_base == 0 || intid < GIC_INTID_SPI_MIN || intid >= GIC_INTID_SPURIOUS_MIN || handler == NULL) {
		return KERN_INVALID_ARGUMENT;
	}
	mine = (uint8_t)(rd(gicd_base, GICD_ITARGETSR(0)) & 0xff);
	simple_lock(&gic_spi_lock, LCK_GRP_NULL);
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			simple_unlock(&gic_spi_lock);
			return KERN_NAME_EXISTS;
		}
		if (slot == NULL && gic_spi[i].intid == 0 && gic_spi[i].busy == 0) {
			slot = &gic_spi[i];
		}
	}
	if (slot == NULL) {
		simple_unlock(&gic_spi_lock);
		return KERN_RESOURCE_SHORTAGE;
	}
	slot->handler = handler;
	slot->context = context;
	slot->count = 0;
	os_atomic_store(&slot->intid, intid, release);
	simple_unlock(&gic_spi_lock);

	gic_v2_spi_mask(intid);
	wr(gicd_base, GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	wr(gicd_base, GICD_ICACTIVER(intid / 32), 1u << (intid % 32));
	*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(intid)) = GIC_PRIORITY_DEFAULT;
	*(volatile uint8_t *)(gicd_base + GICD_ITARGETSR(intid)) = mine;
	config = rd(gicd_base, GICD_ICFGR(intid / 16)) & ~(3u << (intid % 16 * 2));
	wr(gicd_base, GICD_ICFGR(intid / 16), config | (edge ? 2u : 0u) << (intid % 16 * 2));
	gic_v2_spi_unmask(intid);
	return KERN_SUCCESS;
}

void
gic_v2_spi_detach(uint32_t intid)
{
	gic_v2_spi_mask(intid);
	if (gicd_base != 0 && intid >= GIC_INTID_SPI_MIN && intid < GIC_INTID_SPURIOUS_MIN) {
		wr(gicd_base, GICD_ICPENDR(intid / 32), 1u << (intid % 32));
	}
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			os_atomic_store(&gic_spi[i].intid, 0, release);
			while (os_atomic_load(&gic_spi[i].busy, acquire) != 0) {
				/* a handler of it on another processor is finishing */
			}
		}
	}
}

uint64_t
gic_v2_spi_count(uint32_t intid)
{
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		if (gic_spi[i].intid == intid) {
			return gic_spi[i].count;
		}
	}
	return 0;
}

static void
gic_irq_handler(__unused void *target, __unused void *refCon, __unused void *nub, __unused int source)
{
	int cpu = cpu_number();

	for (;;) {
		uint32_t iar = rd(gicc_base, GICC_IAR);
		uint32_t intid = iar & 0x3ff;           /* [12:10]: the CPU an SGI came from */

		if (intid >= GIC_INTID_SPURIOUS_MIN) {
			break;
		}
		gic_active_iar[cpu] = iar | GIC_IAR_TAKEN;
		if (intid == gic_timer_intid) {
			arm_saved_state_t *st = (arm_saved_state_t *)getCpuDatap()->cpu_int_state;

			if (st != NULL) {
				hakios_ramlog_tick(cpu, get_saved_state_pc(st), get_saved_state_lr(st),
				    !PSR64_IS_KERNEL(get_saved_state_cpsr(st)));
			}
			getCpuDatap()->cpu_decrementer = -1; /* Large */
			rtclock_intr(TRUE);
		} else if (intid == GIC_SGI_WATCHER && hakios_irqoff != NULL && cpu < 4) {
			arm_saved_state_t *st = (arm_saved_state_t *)getCpuDatap()->cpu_int_state;

			if (st != NULL) {
				hakios_irqoff[32 + cpu * 2] = get_saved_state_pc(st) |
				    (PSR64_IS_KERNEL(get_saved_state_cpsr(st)) ? 0 : 1);     /* (bit 0: user mode) */
				hakios_irqoff[33 + cpu * 2] = get_saved_state_lr(st);
			}
		} else if (intid < 16 && intid == GIC_SGI_SIGNAL) {
			hakios_ramlog_ipi(cpu);
			cpu_signal_handler();
		} else if (intid < 16 && intid == GIC_SGI_STOP) {
			psci_smp_stop_here();
		} else if (intid >= GIC_INTID_SPI_MIN && gic_spi_handle(intid)) {
			/* a driver's */
		} else {
			if (intid < 32) {
				wr(gicd_base, GICD_ICENABLER(0), 1u << intid);
			} else {
				wr(gicd_base, GICD_ICENABLER(intid / 32), 1u << (intid % 32));
			}
			gic_unhandled_count++;
			gic_last_unhandled = intid;
		}
		wr(gicc_base, GICC_EOIR, iar);
		gic_active_iar[cpu] = 0;
	}
}

void
gic_v2_irq_quiesce(void)
{
	int cpu;

	if (gicd_base == 0) {
		return;
	}
	cpu = cpu_number();
	for (unsigned i = 0; i < GIC_SPI_MOST; i++) {
		uint32_t intid = gic_spi[i].intid;

		if (intid != 0) {
			wr(gicd_base, GICD_ICENABLER(intid / 32), 1u << (intid % 32));
		}
	}
	if (gic_active_iar[cpu] != 0) {
		wr(gicc_base, GICC_EOIR, (uint32_t)(gic_active_iar[cpu] & ~GIC_IAR_TAKEN));
		gic_active_iar[cpu] = 0;
	}
}

void
gic_v2_irq_cpu_shutdown(void)
{
	if (gicd_base == 0) {
		return;
	}
	gic_v2_irq_quiesce();
	/* this processor's banked SGIs and PPIs */
	wr(gicd_base, GICD_ICENABLER(0), 0xffffffffu);
	wr(gicd_base, GICD_ICPENDR(0), 0xffff0000u);    /* (the SGIs' pending bits are cleared below) */
	wr(gicd_base, GICD_ICACTIVER(0), 0xffffffffu);
	for (unsigned n = 0; n < 4; n++) {
		wr(gicd_base, GICD_CPENDSGIR(n), 0xffffffffu);
	}
	wr(gicc_base, GICC_CTLR, rd(gicc_base, GICC_CTLR) & ~GICC_CTLR_ENABLE);
}

void
gic_v2_irq_cpu_init(void)
{
	int cpu = cpu_number();
	uint64_t mpidr = __builtin_arm_rsr64("MPIDR_EL1");
	uint32_t mine, other;
	uint8_t mask;

	if (gicd_base == 0) {
		DTEntry entry;
		void const *prop;
		unsigned int size;
		uint64_t const *reg;
		vm_offset_t soc = pe_arm_get_soc_base_phys();

		if (SecureDTLookupEntry(NULL, "/arm-io/gic", &entry) != kSuccess ||
		    SecureDTGetProperty(entry, "reg", &prop, &size) != kSuccess || size < 4 * sizeof(uint64_t)) {
			panic("gic: v2, but /arm-io/gic has no reg of four values");
		}
		reg = prop;
		simple_lock_init(&gic_spi_lock, 0);
		gicd_base = ml_io_map((reg[0] >= 0x01000000ULL) ? reg[0] : soc + reg[0], reg[1]);
		gicc_base = ml_io_map((reg[2] >= 0x01000000ULL) ? reg[2] : soc + reg[2], reg[3]);
		if (gicd_base == 0 || gicc_base == 0) {
			panic("gic: v2: cannot map the distributor and the CPU interface");
		}
		gic_timer_intid = ml_timer_physical ? GIC_INTID_PTIMER : GIC_INTID_VTIMER;
		{
			/* which SGIs reach us: each one sent to this processor, its pending bit read back (RAZ for Group 0) */
			uint32_t reach = 0, found = 0, picked[2] = { 0, 1 };

			for (uint32_t sgi = 0; sgi < 16; sgi++) {
				uint32_t shift = (sgi % 4) * 8;

				wr(gicd_base, GICD_CPENDSGIR(sgi / 4), 0xffu << shift);
				__builtin_arm_dsb(DSB_SY);
				wr(gicd_base, GICD_SGIR, GICD_SGIR_SELF | sgi);
				__builtin_arm_dsb(DSB_SY);
				for (int spin = 0; spin < 1000; spin++) {
					if (rd(gicd_base, GICD_SPENDSGIR(sgi / 4)) & (0xffu << shift)) {
						reach |= 1u << sgi;
						break;
					}
				}
				wr(gicd_base, GICD_CPENDSGIR(sgi / 4), 0xffu << shift);
				if ((reach & (1u << sgi)) && found < 2) {
					picked[found++] = sgi;
				}
			}
			__builtin_arm_dsb(DSB_SY);
			if (found == 2) {
				gic_sgi_signal = picked[0];
				gic_sgi_stop = picked[1];
			}
			kprintf("gic: v2: SGIs that reach the kernel: 0x%04x; signal %u, stop %u%s\n", reach, gic_sgi_signal,
			    gic_sgi_stop, found == 2 ? "" : " (fewer than two arrive: the defaults, which may not)");
		}
	} else if (cpu < MAX_CPUS && gic_target[cpu].mask != 0) {
		return;
	}

	/* the banked ITARGETSR0 reads as this core's own interface bit */
	mask = (uint8_t)(rd(gicd_base, GICD_ITARGETSR(0)) & 0xff);
	if (mask == 0 || (mask & (mask - 1)) != 0) {
		panic("gic: v2: cpu %d (MPIDR 0x%llx) reads interface mask 0x%x", cpu, mpidr, mask);
	}
	gic_target[cpu].mpidr = (uint32_t)(mpidr & 0xffffff);
	gic_target[cpu].mask = mask;

	mine = 1u << gic_timer_intid;
	other = 1u << (gic_timer_intid == GIC_INTID_PTIMER ? GIC_INTID_VTIMER : GIC_INTID_PTIMER);
	if (ml_get_cpu_count() > 1) {
		uint32_t sgis = (1u << GIC_SGI_SIGNAL) | (1u << GIC_SGI_STOP) | (1u << GIC_SGI_WATCHER);

		wr(gicd_base, GICD_ICACTIVER(0), sgis);
		for (unsigned n = 0; n < 4; n++) {
			wr(gicd_base, GICD_CPENDSGIR(n), 0xffffffffu);
		}
		*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(GIC_SGI_SIGNAL)) = GIC_PRIORITY_DEFAULT;
		*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(GIC_SGI_STOP)) = GIC_PRIORITY_DEFAULT;
		*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(GIC_SGI_WATCHER)) = GIC_PRIORITY_DEFAULT;
		mine |= sgis;
	}
	*(volatile uint8_t *)(gicd_base + GICD_IPRIORITYR(gic_timer_intid)) = GIC_PRIORITY_DEFAULT;
	wr(gicd_base, GICD_ICENABLER(0), other);        /* the timer the kernel does not use stays quiet */
	wr(gicd_base, GICD_ISENABLER(0), mine);
	wr(gicd_base, GICD_CTLR, rd(gicd_base, GICD_CTLR) | 1u);

	/* all priorities, no grouping, EOI both drops the priority and deactivates, on */
	wr(gicc_base, GICC_PMR, 0xff);
	wr(gicc_base, GICC_BPR, 0);
	wr(gicc_base, GICC_CTLR, (rd(gicc_base, GICC_CTLR) & ~GICC_CTLR_EOIMODENS) | GICC_CTLR_ENABLE);
	__builtin_arm_dsb(DSB_SY);
	__builtin_arm_isb(ISB_SY);

	ml_install_interrupt_handler(NULL, 0, NULL, gic_irq_handler, NULL);
	kprintf("gic: v2, distributor %p, CPU interface %p, cpu %d (MPIDR 0x%llx) is interface 0x%x, timer PPI %u\n",
	    (void *)gicd_base, (void *)gicc_base, cpu, mpidr, mask, gic_timer_intid);
}

#endif /* GENERIC_GIC_V3_IRQ */
