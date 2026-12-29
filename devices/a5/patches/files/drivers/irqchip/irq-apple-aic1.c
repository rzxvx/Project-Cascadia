// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Interrupt Controller revision 1 ("aic,1") — 32-bit S5L89xx (A4–A6).
 *
 * This is a custom driver for the AIC found on Apple A5/A5X and related 32-bit
 * SoCs.  It is NOT interchangeable with drivers/irqchip/irq-apple-aic.c, which
 * targets arm64 Apple Silicon (A7+) and uses a different device-tree binding
 * and interrupt specifier.
 *
 * aic1-lab (P105AP) hard-won facts:
 *   - Per-CPU EVENT is at 0x5004 + (cpu << 7); classic 0x2004 stays 0
 *   - EVENT word is type<<16 | num (HW type=1), same packing as later AIC
 *   - Read acks and auto-masks; EOI path must MASK_CLR to re-enable
 *   - SW_SET @ 0x4000 works; arm: TARGET=CPU0, MASK_CLR, SW_CLR/SET
 *   - PMGR gate 0x4D clears HWM sticky lines but kills AIC — never use
 *     while AIC must stay live
 *   - Real I=0 hold works after draining 0x5004 (no SPSR.I force needed)
 */

#define pr_fmt(fmt) "apple-aic1: " fmt

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clockchips.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/math64.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/processor.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/syscore_ops.h>

#include <asm/exception.h>
#include <asm/mach/map.h>
#include <asm/ptrace.h>
#ifdef CONFIG_SMP
#include <asm/smp.h>
#endif

#define AIC1_INFO		0x0004
#define AIC1_INFO_NR_IRQ	GENMASK(15, 0)

#define AIC1_CONFIG		0x0010
#define AIC1_CONFIG_ENABLE	BIT(0)
#define AIC1_CONFIG_IMPL	0xE0000000	/* pongoOS interrupt_init() */

#define AIC1_WHOAMI		0x2000
#define AIC1_EVENT		0x2004		/* idle on aic,1; keep for drain */
#define AIC1_IPI_SEND		0x2008
#define AIC1_IPI_ACK		0x200c
#define AIC1_IPI_MASK_SET	0x2024
#define AIC1_IPI_MASK_CLR	0x2028
#define AIC1_IPI_SELF		BIT(31)
#define AIC1_IPI_OTHER		BIT(0)
#define AIC1_IPI_SEND_CPU(cpu)	BIT(cpu)

#define AIC1_TARGET_CPU		0x3000
#define AIC1_SW_SET		0x4000
#define AIC1_SW_CLR		0x4080
#define AIC1_MASK_SET		0x4100
#define AIC1_MASK_CLR		0x4180

/* Per-CPU window (lab): EVENT @ 0x5004, IPI @ 0x5008/0x500c, stride 0x80 */
#define AIC1_CPU_EVENT(cpu)	(0x5004 + ((cpu) << 7))
#define AIC1_CPU_IPI_SET(cpu)	(0x5008 + ((cpu) << 7))
#define AIC1_CPU_IPI_ACK(cpu)	(0x500c + ((cpu) << 7))
#define AIC1_CPU_IPI_MASK_SET(cpu) (0x5024 + ((cpu) << 7))
#define AIC1_CPU_IPI_MASK_CLR(cpu) (0x5028 + ((cpu) << 7))

#define AIC1_EVENT_TYPE		GENMASK(31, 16)
#define AIC1_EVENT_NUM		GENMASK(15, 0)
#define AIC1_EVENT_TYPE_HW	1
#define AIC1_EVENT_TYPE_IPI	4	/* same packing as later AIC */

#define AIC1_MAX_IRQ		1024
#define AIC1_FALLBACK_NR_IRQ	192	/* S5L894x ADT / INFO = 0xc0 */
#define AIC1_NR_SWIPI		32
#define AIC1_NR_CPUS		2

/*
 * The AIC's own timer (2026-09-18), read out of the AIC driver inside iBEC
 * 12H321 -- iBoot uses literal addresses, so unlike XNU it can simply be read.
 * The timebase was then confirmed live from Linux with peek: it runs at the
 * same 24 MHz as the watchdog counter, and its low word matches it.
 *
 *   AIC +0x0020 / +0x0028  TIME_LO / TIME_HI, 64 bits, 24 MHz.  iBoot reads it
 *                          hi, lo, hi and retries if hi moved.
 * In a local window (the current CPU's alias at 0x2000, or the explicit copy
 * at 0x5000 + (cpu << 7), which is where this driver already reads EVENT):
 *   +0x10  config: bit 0 enables the timer; iBoot's init writes 0xe
 *   +0x14  countdown: iBoot parks it at ~0, enables, clears status, then
 *          writes deadline - now in timebase ticks
 *   +0x18  status: write 1 to clear
 *   +0x1c / +0x20  local event mask set / clear; the timer is bit 1
 * It fires as EVENT 0x00070001 -- type 7, number 1 -- which the dispatcher
 * below knew nothing about before this.
 */
#define AIC1_TIME_LO		0x0020
#define AIC1_TIME_HI		0x0028
#define AIC1_TMR_CFG		0x10
#define AIC1_TMR_CFG_ENABLE	BIT(0)
#define AIC1_TMR_CFG_IBOOT	0xe
#define AIC1_TMR_CNT		0x14
#define AIC1_TMR_STAT		0x18
#define AIC1_LOCAL_MASK_SET	0x1c
#define AIC1_LOCAL_MASK_CLR	0x20
#define AIC1_LOCAL_TIMER	BIT(1)
#define AIC1_EVENT_TYPE_LOCAL	7
#define AIC1_EVENT_NUM_TIMER	1
#define AIC1_TIMER_HZ		24000000
#define AIC1_ALIAS_WINDOW	0x2000
#define AIC1_CPU_WINDOW(cpu)	(0x5000 + ((cpu) << 7))

struct apple_aic1 {
	void __iomem		*base;
	unsigned int		nr_irq;
	struct irq_domain	*domain;
};

static struct apple_aic1 *apple_aic1;

/* DIAG (2026-09-13): count every entry into aic1_handle_irq to prove
 * whether the CPU ever takes an IRQ exception from AIC1's output line.
 * Read by the late_initcall smoke-test at the bottom of the file. */
static unsigned int aic1_handler_entries;

void apple_a9_gic_drain(void);
extern bool apple_aic1_early_irq_escape;

static void aic1_tmr_event(struct apple_aic1 *aic);

static inline u32 aic1_read(struct apple_aic1 *aic, u32 reg)
{
	return readl_relaxed(aic->base + reg);
}

static inline void aic1_write(struct apple_aic1 *aic, u32 reg, u32 val)
{
	writel_relaxed(val, aic->base + reg);
}

static u32 aic1_cpu_event_off(void)
{
	return AIC1_CPU_EVENT(smp_processor_id());
}

static void aic1_mask_all(struct apple_aic1 *aic)
{
	unsigned int i, nr_words = DIV_ROUND_UP(aic->nr_irq, 32);

	for (i = 0; i < nr_words; i++) {
		aic1_write(aic, AIC1_MASK_SET + i * 4, ~0U);
		aic1_write(aic, AIC1_SW_CLR + i * 4, ~0U);
	}
}

static void aic1_target_all(struct apple_aic1 *aic, u32 dest)
{
	unsigned int i;

	for (i = 0; i < aic->nr_irq; i++)
		aic1_write(aic, AIC1_TARGET_CPU + i * 4, dest);
}

static void aic1_ipi_quiesce(struct apple_aic1 *aic)
{
	unsigned int cpu;

	aic1_write(aic, AIC1_IPI_MASK_SET, ~0U);
	aic1_write(aic, AIC1_IPI_ACK, AIC1_IPI_SELF | AIC1_IPI_OTHER);
	aic1_write(aic, AIC1_IPI_MASK_SET, ~0U);
	for (cpu = 0; cpu < AIC1_NR_CPUS; cpu++) {
		aic1_write(aic, AIC1_CPU_IPI_ACK(cpu),
			   AIC1_IPI_SELF | AIC1_IPI_OTHER);
		aic1_write(aic, AIC1_CPU_IPI_MASK_SET(cpu), ~0U);
	}
}

static u32 aic1_read_event(struct apple_aic1 *aic)
{
	u32 e5 = aic1_read(aic, aic1_cpu_event_off());

	if (e5 || smp_processor_id())
		return e5;
	/* Fallback: some firmware paths may still use the shared view.  CPU0
	 * only: reading it pops an event, and from CPU1 that could be one of
	 * CPU0's. */
	return aic1_read(aic, AIC1_EVENT);
}

static unsigned int aic1_drain_events(struct apple_aic1 *aic)
{
	unsigned int limit = aic->nr_irq * 2 + 16;
	unsigned int n = 0;
	unsigned int cpu;

	while (n < limit) {
		u32 e = aic1_read(aic, AIC1_EVENT);
		u32 any = e;

		for (cpu = 0; cpu < AIC1_NR_CPUS; cpu++)
			any |= aic1_read(aic, AIC1_CPU_EVENT(cpu));
		if (!any)
			break;
		n++;
	}

	return n;
}

/*
 * Lab P0 / I0 HOLD: mask, TARGET=0, IPI quiesce, drain per-CPU EVENT @0x5004,
 * CFG.enable=0.  Do NOT poke PMGR gate 0x4D (kills AIC clocks).
 */
static void aic1_clear_sticky_nirq(struct apple_aic1 *aic)
{
	u32 cfg;

	aic1_mask_all(aic);
	aic1_target_all(aic, 0);
	aic1_ipi_quiesce(aic);
	aic1_drain_events(aic);
	aic1_mask_all(aic);

	cfg = aic1_read(aic, AIC1_CONFIG);
	cfg |= AIC1_CONFIG_IMPL;
	cfg &= ~AIC1_CONFIG_ENABLE;
	aic1_write(aic, AIC1_CONFIG, cfg);
}

static void aic1_enable_hw(struct apple_aic1 *aic)
{
	u32 cfg;

	cfg = aic1_read(aic, AIC1_CONFIG);
	cfg |= AIC1_CONFIG_IMPL;
	aic1_write(aic, AIC1_CONFIG, cfg);
	cfg = aic1_read(aic, AIC1_CONFIG);
	cfg |= AIC1_CONFIG_ENABLE;
	aic1_write(aic, AIC1_CONFIG, cfg);
}

/*
 * Lab: SW_SET irq0 → EVENT 0x00010000 (type=HW, num=0).
 * Accept type=HW, or a raw index < nr_irq for safety.
 */
static unsigned int aic1_event_hwirq(struct apple_aic1 *aic, u32 event)
{
	u32 type = FIELD_GET(AIC1_EVENT_TYPE, event);
	u32 num = FIELD_GET(AIC1_EVENT_NUM, event);

	if (!event)
		return aic->nr_irq;

	if (type == AIC1_EVENT_TYPE_HW) {
		if (num < aic->nr_irq)
			return num;
		return aic->nr_irq;
	}

	if (event < aic->nr_irq)
		return event;

	return aic->nr_irq;
}

void apple_aic1_quiesce(void)
{
	struct apple_aic1 *aic = apple_aic1;

	if (!aic)
		return;

	aic1_clear_sticky_nirq(aic);
}

void apple_aic1_enable(void)
{
	struct apple_aic1 *aic = apple_aic1;

	if (!aic)
		return;

	aic1_enable_hw(aic);
}

/**
 * apple_aic1_rearm - bring AIC1 back to a live-but-quiet state
 *
 * kernel_init() quiesces AIC1 (mask all, TARGET=0, CFG.ENABLE=0) right before
 * do_initcalls() and never turns it back on, so every driver that requests an
 * IRQ afterwards gets a dead controller.  Call this at the end of that quiesce:
 * every hardware line stays MASKED (drivers unmask through request_irq, so no
 * sticky-line storm), but routing is restored to CPU0, IPIs are live again and
 * CFG.ENABLE is set.
 */
void apple_aic1_rearm(void)
{
	struct apple_aic1 *aic = apple_aic1;
	unsigned int i, nr_words;

	if (!aic) {
		pr_err("AIC1-REARM: no aic instance, skipping\n");
		return;
	}

	nr_words = DIV_ROUND_UP(aic->nr_irq, 32);

	/* Keep every HW line masked and free of stale SW triggers. */
	for (i = 0; i < nr_words; i++) {
		aic1_write(aic, AIC1_MASK_SET + i * 4, ~0U);
		aic1_write(aic, AIC1_SW_CLR + i * 4, ~0U);
	}

	/* Route every line at CPU0 (quiesce zeroed all of them). */
	for (i = 0; i < aic->nr_irq; i++)
		aic1_write(aic, AIC1_TARGET_CPU + i * 4, BIT(0));

	aic1_drain_events(aic);

	/* IPIs back on for this CPU. */
	aic1_write(aic, AIC1_IPI_MASK_CLR, AIC1_IPI_OTHER | AIC1_IPI_SELF);
	aic1_write(aic, AIC1_CPU_IPI_MASK_CLR(0), ~0U);

	aic1_enable_hw(aic);
	dsb(sy);

	pr_err("AIC1-REARM: CONFIG=%#x (ENABLE=%u) all lines masked, TARGET=CPU0, IPI live\n",
	       aic1_read(aic, AIC1_CONFIG),
	       !!(aic1_read(aic, AIC1_CONFIG) & AIC1_CONFIG_ENABLE));
}

#ifdef CONFIG_SMP
/* IPI accounting, /sys/module/aic1/parameters/: sends by target CPU (and to
 * the sender itself), IPI events taken per CPU and the last one's value. */
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "aic1."
static unsigned int ipi_tx[AIC1_NR_CPUS], ipi_tx_self, ipi_rx[AIC1_NR_CPUS];
static unsigned int ipi_rx_event[AIC1_NR_CPUS];
module_param_array(ipi_tx, uint, NULL, 0444);
module_param(ipi_tx_self, uint, 0444);
module_param_array(ipi_rx, uint, NULL, 0444);
module_param_array(ipi_rx_event, uint, NULL, 0444);

static void aic1_handle_ipi(struct pt_regs *regs)
{
	struct apple_aic1 *aic = apple_aic1;

	if (!aic)
		return;

	unsigned int cpu = smp_processor_id();

	/* The AIC masks an IPI as it delivers it; the receiver acks and opens
	 * it again in its own window, 0x5000 + (cpu << 7).  CPU0 also keeps
	 * the 0x2000 alias it was proven on -- CPU1 stays off it, in case that
	 * alias is CPU0's rather than the running CPU's. */
	/* Both kinds: an IPI from the other CPU (OTHER, bit 0) and one a CPU
	 * sent itself (SELF, bit 31) -- each is masked as it is delivered. */
	if (!cpu)
		aic1_write(aic, AIC1_IPI_ACK, AIC1_IPI_SELF | AIC1_IPI_OTHER);
	aic1_write(aic, AIC1_CPU_IPI_ACK(cpu), AIC1_IPI_SELF | AIC1_IPI_OTHER);
	/* The ack has to land before the vIPI flags are read.  An IPI raised
	 * after the read and wiped by a late ack leaves its flag set -- and
	 * ipi_mux never sends a pending vIPI again, so that kind of IPI is gone
	 * for good (with the L2 on, every one of them was, and every wakeup
	 * across CPUs waited for a timer).  wmb() is dsb plus a PL310 sync. */
	wmb();
	ipi_mux_process();
	if (!cpu)
		aic1_write(aic, AIC1_IPI_MASK_CLR, AIC1_IPI_SELF | AIC1_IPI_OTHER);
	aic1_write(aic, AIC1_CPU_IPI_MASK_CLR(cpu), AIC1_IPI_SELF | AIC1_IPI_OTHER);
}

static void aic1_ipi_send_single(unsigned int cpu)
{
	struct apple_aic1 *aic = apple_aic1;

	if (!aic || cpu >= AIC1_NR_CPUS)
		return;

	/* The vIPI flag ipi_mux has just set, a store to Normal memory, must be
	 * visible to the other CPU before the IPI is: smp_mb() (dmb ish) does
	 * not order it against a device write.  wmb() -- dsb plus a PL310 sync
	 * -- does, and the second one pushes the IPI itself out of the L2's
	 * store buffer, which does not drain on its own (PL310 erratum 769419). */
	if (cpu == smp_processor_id())
		ipi_tx_self++;
	else
		ipi_tx[cpu]++;
	wmb();
	/* To itself a CPU sends SELF (bit 31): BIT(cpu) is an IPI to *another*
	 * CPU, and aimed at the sender it never arrives.  ipi_mux sends itself
	 * one whenever it unmasks a vIPI that is already pending -- as CPU1
	 * does coming up -- and with that one lost the vIPI flag stayed set and
	 * no IPI of that kind was ever sent again, to either CPU. */
	aic1_write(aic, AIC1_IPI_SEND, cpu == smp_processor_id() ?
		   AIC1_IPI_SELF : AIC1_IPI_SEND_CPU(cpu));
	wmb();
}

/*
 * Cascadia: from platsmp's smp_secondary_init, on the new CPU before it takes
 * interrupts.  Stops a timer iBoot may have left running in its window and
 * opens its IPIs.  Never read another CPU's window +4 (EVENT) from here: a
 * read takes the event, and the IRQ it stood for stays masked for good.
 */
void apple_aic1_secondary_init(unsigned int cpu)
{
	struct apple_aic1 *aic = apple_aic1;
	u32 w = AIC1_CPU_WINDOW(cpu);

	if (!aic || cpu >= AIC1_NR_CPUS)
		return;

	aic1_write(aic, w + AIC1_LOCAL_MASK_SET, AIC1_LOCAL_TIMER);
	aic1_write(aic, w + AIC1_TMR_CFG,
		   aic1_read(aic, w + AIC1_TMR_CFG) & ~AIC1_TMR_CFG_ENABLE);
	aic1_write(aic, w + AIC1_TMR_STAT, 1);
	aic1_write(aic, AIC1_CPU_IPI_MASK_CLR(cpu), ~0U);
}

/** Wake a parked core via AIC IPI_SEND (lab: EV1 becomes 0x00040001). */
void apple_aic1_ipi_wake(unsigned int cpu)
{
	struct apple_aic1 *aic = apple_aic1;

	if (!aic || cpu >= AIC1_NR_CPUS)
		return;

	aic1_write(aic, AIC1_IPI_MASK_CLR, AIC1_IPI_OTHER | AIC1_IPI_SELF);
	aic1_write(aic, AIC1_CPU_IPI_MASK_CLR(cpu), ~0U);
	aic1_write(aic, AIC1_IPI_SEND, AIC1_IPI_SEND_CPU(cpu));
	dsb(sy);
}

static int __init aic1_init_smp(struct apple_aic1 *aic)
{
	int base_ipi;
	unsigned int cpu;

	base_ipi = ipi_mux_create(AIC1_NR_SWIPI, aic1_ipi_send_single);
	if (WARN_ON(base_ipi <= 0))
		return -ENODEV;

	set_smp_ipi_range(base_ipi, AIC1_NR_SWIPI);

	/* Unmask OTHER (and per-CPU windows) so cross-calls can arrive. */
	aic1_write(aic, AIC1_IPI_MASK_CLR, AIC1_IPI_OTHER | AIC1_IPI_SELF);
	for (cpu = 0; cpu < AIC1_NR_CPUS; cpu++)
		aic1_write(aic, AIC1_CPU_IPI_MASK_CLR(cpu), ~0U);

	pr_info("aic,1: SMP IPIs via IPI_SEND @0x2008 (%u vIPIs)\n",
		AIC1_NR_SWIPI);
	return 0;
}
#else
static void aic1_handle_ipi(struct pt_regs *regs) { }
static int __init aic1_init_smp(struct apple_aic1 *aic) { return 0; }
void apple_aic1_ipi_wake(unsigned int cpu) { }
#endif

/**
 * apple_aic1_release_escape - drop SPSR.I force after lab-proven drain
 *
 * Call only after aic1_clear_sticky_nirq() / hw_quiesce and a successful
 * local_irq_enable window (see irq_thaw / arm_cpu0).
 */
void apple_aic1_release_escape(void)
{
	apple_aic1_early_irq_escape = false;
}

/** Software-trigger one hwirq (lab SW_SET path). */
void apple_aic1_sw_trigger(unsigned int hwirq)
{
	struct apple_aic1 *aic = apple_aic1;

	if (!aic || hwirq >= aic->nr_irq)
		return;

	aic1_write(aic, AIC1_TARGET_CPU + hwirq * 4, BIT(0));
	aic1_write(aic, AIC1_SW_CLR + (hwirq >> 5) * 4, BIT(hwirq & 31));
	aic1_write(aic, AIC1_SW_SET + (hwirq >> 5) * 4, BIT(hwirq & 31));
	aic1_write(aic, AIC1_MASK_CLR + (hwirq >> 5) * 4, BIT(hwirq & 31));
}

static void aic1_irq_mask(struct irq_data *d)
{
	struct apple_aic1 *aic = irq_data_get_irq_chip_data(d);
	irq_hw_number_t hw = irqd_to_hwirq(d);

	aic1_write(aic, AIC1_MASK_SET + (hw >> 5) * 4, BIT(hw & 31));
}

static void aic1_irq_unmask(struct irq_data *d)
{
	struct apple_aic1 *aic = irq_data_get_irq_chip_data(d);
	irq_hw_number_t hw = irqd_to_hwirq(d);

	/* FIX (2026-09-14): the kernel_init() quiesce zeroes TARGET_CPU for every
	 * line, and nothing else restores it per line.  Unmasking without a target
	 * leaves the IRQ routed to no CPU at all, so re-assert CPU0 here. */
	aic1_write(aic, AIC1_TARGET_CPU + hw * 4, BIT(0));
	aic1_write(aic, AIC1_MASK_CLR + (hw >> 5) * 4, BIT(hw & 31));
}

static void aic1_irq_eoi(struct irq_data *d)
{
	/* EVENT read auto-masked; unmask if still wanted (lab MASK_CLR). */
	if (!irqd_irq_masked(d) && !irqd_irq_disabled(d))
		aic1_irq_unmask(d);
}

static struct irq_chip aic1_chip = {
	.name		= "APPLE-AIC1",
	.irq_mask	= aic1_irq_mask,
	.irq_unmask	= aic1_irq_unmask,
	.irq_eoi	= aic1_irq_eoi,
};

/* IRQ entries that found no event, and events handled in one entry beyond
 * which a line counts as stuck.  Both used to shut the whole AIC down
 * (aic1_clear_sticky_nirq / aic1_mask_all): every line masked, CONFIG.ENABLE
 * cleared, forever.  One empty entry the moment the digitizer started
 * scanning did exactly that -- USB, network and NFS gone, only the local
 * timer left (2026-09-25, z2-boot -S with bf/af: AIC masks all ffffffff at
 * t+2.8 s, dwc2 GINTSTS pending, its IRQ count frozen).  An empty entry is a
 * line that dropped before EVENT was read; a stuck line gets masked alone.
 * They are counted where ARM counts spurious interrupts: the "Err:" line of
 * /proc/interrupts (arch/arm/kernel/irq.c; its only declaration is inside
 * ack_bad_irq(), hence the one here). */
extern unsigned long irq_err_count;

static void __exception_irq_entry aic1_handle_irq(struct pt_regs *regs)
{
	struct apple_aic1 *aic = apple_aic1;
	unsigned int limit, n = 0, last_hw = ~0U, same = 0;
	u32 event;

	aic1_handler_entries++;

	if (apple_aic1_early_irq_escape)
		regs->ARM_cpsr |= PSR_I_BIT;

	if (!aic) {
		apple_a9_gic_drain();
		return;
	}

	apple_a9_gic_drain();
	event = aic1_read_event(aic);
	if (!event) {
		/* They do happen in normal running, a few a minute.  Not
		 * logged: the command line carries ignore_loglevel, so even
		 * KERN_DEBUG went over the shell on the glass. */
		irq_err_count++;
		return;
	}

	limit = aic->nr_irq * 2 + 16;
	do {
		u32 type = FIELD_GET(AIC1_EVENT_TYPE, event);
		u32 num = FIELD_GET(AIC1_EVENT_NUM, event);
		unsigned int hw;

		n++;
		if (type == AIC1_EVENT_TYPE_IPI) {
#ifdef CONFIG_SMP
			if (smp_processor_id() < AIC1_NR_CPUS) {
				ipi_rx[smp_processor_id()]++;
				ipi_rx_event[smp_processor_id()] = event;
			}
#endif
			aic1_handle_ipi(regs);
			continue;
		}

		if (type == AIC1_EVENT_TYPE_LOCAL) {
			if (num == AIC1_EVENT_NUM_TIMER)
				aic1_tmr_event(aic);
			else
				pr_err_ratelimited("AIC-TIMER: unexpected local event %#x\n",
						   event);
			continue;
		}

		hw = aic1_event_hwirq(aic, event);
		if (hw == last_hw)
			same++;
		last_hw = hw;
		if (hw < aic->nr_irq)
			generic_handle_domain_irq(aic->domain, hw);
		else if (event)
			pr_err_ratelimited("unknown EVENT %#x (type=%u num=%u)\n",
					   event, type, num);
	} while (n < limit && (event = aic1_read_event(aic)));

	if (n >= limit) {
		if (last_hw < aic->nr_irq) {
			aic1_write(aic, AIC1_MASK_SET + (last_hw >> 5) * 4, BIT(last_hw & 31));
			pr_err("aic,1: hwirq %u fired %u times in one entry (%u events) -- masked\n",
			       last_hw, same + 1, n);
		} else {
			pr_err("aic,1: %u events in one entry, last %#x -- nothing masked\n",
			       n, event);
		}
	}
}

static int aic1_irq_domain_map(struct irq_domain *d, unsigned int virq,
			       irq_hw_number_t hw)
{
	struct apple_aic1 *aic = d->host_data;

	irq_domain_set_info(d, virq, hw, &aic1_chip, aic, handle_fasteoi_irq,
			    NULL, NULL);
	irq_set_probe(virq);

	return 0;
}

static const struct irq_domain_ops aic1_irq_domain_ops = {
	.map	= aic1_irq_domain_map,
	.xlate	= irq_domain_xlate_onecell,
};

static int __init aic1_of_init(struct device_node *node,
			       struct device_node *parent)
{
	struct apple_aic1 *aic;
	void __iomem *regs;
	u32 info;

	if (apple_aic1) {
		pr_err("only one aic,1 instance supported\n");
		return -EEXIST;
	}

	/* Strongly-ordered (MT_UNCACHED), not ioremap()'s Device: behind the
	 * PL310, bufferable writes lose the writing CPU's identity on their way
	 * through its store buffer, and IPI_SEND in the per-CPU 0x2000 window
	 * then sends nothing (the same write from /dev/mem, strongly-ordered,
	 * arrives).  Not the static MT_DEVICE map in mach-apple/apple.c: the
	 * types differ, so this gets a mapping of its own. */
	{
		struct resource res;

		regs = of_address_to_resource(node, 0, &res) ? NULL :
			__arm_ioremap_caller(res.start, resource_size(&res),
					     MT_UNCACHED, __builtin_return_address(0));
	}
	if (!regs) {
		pr_err("failed to map MMIO\n");
		return -ENOMEM;
	}

	aic = kzalloc(sizeof(*aic), GFP_KERNEL);
	if (!aic) {
		iounmap(regs);
		return -ENOMEM;
	}
	aic->base = regs;

	info = aic1_read(aic, AIC1_INFO);
	aic->nr_irq = FIELD_GET(AIC1_INFO_NR_IRQ, info);
	if (!aic->nr_irq || aic->nr_irq > AIC1_MAX_IRQ) {
		pr_warn("INFO %#010x out of range, using %u lines\n",
			info, AIC1_FALLBACK_NR_IRQ);
		aic->nr_irq = AIC1_FALLBACK_NR_IRQ;
	}

	aic1_clear_sticky_nirq(aic);

	aic->domain = irq_domain_add_linear(node, aic->nr_irq,
					    &aic1_irq_domain_ops, aic);
	if (!aic->domain) {
		pr_err("failed to create IRQ domain\n");
		kfree(aic);
		iounmap(regs);
		return -ENOMEM;
	}

	apple_aic1 = aic;
	set_handle_irq(aic1_handle_irq);

	aic1_init_smp(aic);

	/* FIX (2026-09-13): aic1_clear_sticky_nirq() above cleared CONFIG.ENABLE,
	 * so with no other caller AIC1 stays disabled and never delivers IRQs.
	 * Turn it back on now that IPI/domain setup is done. */
	aic1_enable_hw(aic);

	/* FIX (2026-09-13): drop the early-IRQ escape (forces PSR.I on handler
	 * return). Was intended to be cleared after "first enables" but the
	 * caller was never wired up. Without this, CPU stays interrupt-blind. */
	apple_aic1_early_irq_escape = false;

	pr_info("aic,1: %u IRQs, WHOAMI=%u, CONFIG=%#x (EVENT@0x5004), escape=%d\n",
		aic->nr_irq, aic1_read(aic, AIC1_WHOAMI),
		aic1_read(aic, AIC1_CONFIG), apple_aic1_early_irq_escape);

	/* DIAG-2 (2026-09-13): bulk unmask ALL IRQs — MASK register semantics
	 * are set/clr write-only (reading returns 0xffffffff on this HW),
	 * so we can't tell if MASK_CLR actually worked from readback.
	 * Just carpet-bomb: write ~0 to MASK_CLR for all banks. */
	{
		unsigned i, nr_words = DIV_ROUND_UP(aic->nr_irq, 32);
		pr_err("AIC1-DIAG: bulk unmask ALL IRQs (%u banks)\n", nr_words);
		for (i = 0; i < nr_words; i++)
			aic1_write(aic, AIC1_MASK_CLR + i * 4, ~0U);
		/* also target every IRQ at CPU 0 */
		for (i = 0; i < aic->nr_irq; i++)
			aic1_write(aic, AIC1_TARGET_CPU + i * 4, BIT(0));
	}

	/* DIAG (2026-09-13): dump CPU CPSR to check if IRQs are unmasked
	 * at CPU level. If PSR.I bit (bit 7) is set, no IRQ exception
	 * ever fires regardless of AIC1 state. */
	{
		u32 cpsr;
		asm volatile("mrs %0, cpsr" : "=r"(cpsr));
		pr_err("AIC1-DIAG: CPU CPSR=%#x  (I=%u  F=%u)\n",
		       cpsr, !!(cpsr & 0x80), !!(cpsr & 0x40));
	}

	/* DIAG (2026-09-13): fire SW_SET on hwirq 0 for pipeline test
	 * (nothing else uses IRQ 0). EVENT reg MUST show 0x10000 (type=HW num=0). */
	pr_err("AIC1-DIAG: SW-firing hwirq 0 to test delivery pipeline\n");
	{
		u32 e_pre, e_post, cfg_pre, cfg_post;

		cfg_pre = aic1_read(aic, AIC1_CONFIG);
		e_pre = aic1_read(aic, aic1_cpu_event_off());

		aic1_write(aic, AIC1_TARGET_CPU + 0 * 4, BIT(0));
		aic1_write(aic, AIC1_MASK_CLR + 0 * 4, BIT(0));
		aic1_write(aic, AIC1_SW_SET + 0 * 4, BIT(0));
		udelay(100);

		e_post = aic1_read(aic, aic1_cpu_event_off());
		cfg_post = aic1_read(aic, AIC1_CONFIG);

		pr_err("AIC1-DIAG: SW0 cfg pre=%#x post=%#x EVENT pre=%#x post=%#x\n",
		       cfg_pre, cfg_post, e_pre, e_post);
	}

	return 0;
}

/*
 * DIAG (2026-09-13): late_initcall smoke test — runs long after
 * start_kernel()'s local_irq_enable(). Reads CPSR (I bit should be
 * clear now), fires SW_SET on hwirq 0, waits, and reads EVENT +
 * handler counter to prove whether the CPU ever took the exception.
 *
 * Interpretation:
 *   - CPSR.I=1 late  -> local_irq_enable() didn't actually clear it
 *                       (patched raw_local_irq_enable somewhere?)
 *   - CPSR.I=0 late, handler_entries=0, EVENT stuck at 0x10000
 *                    -> AIC1 output line never asserts CPU nIRQ pin
 *                       (HW wiring / missing enable gate)
 *   - CPSR.I=0 late, handler_entries>0 -> pipeline works;
 *                    root cause of dead peripheral IRQs is elsewhere
 *                    (MASK/TARGET readback lies; per-line enable missing)
 */
static int __init aic1_late_smoke(void)
{
	struct apple_aic1 *aic = apple_aic1;
	u32 cpsr_before, cpsr_after;
	unsigned int handler_before, handler_after;

	if (!aic) {
		pr_err("LATE-SMOKE: apple_aic1 not initialized\n");
		return 0;
	}

	asm volatile("mrs %0, cpsr" : "=r"(cpsr_before));
	handler_before = aic1_handler_entries;

	/* EVENT is not read here: a read takes whatever is pending -- a timer
	 * tick, an IPI -- and what it took stays masked. */
	pr_err("LATE-SMOKE: CPSR=%#x (I=%u F=%u) CONFIG=%#x (ENABLE=%u) handler_entries=%u\n",
	       cpsr_before, !!(cpsr_before & 0x80), !!(cpsr_before & 0x40),
	       aic1_read(aic, AIC1_CONFIG),
	       !!(aic1_read(aic, AIC1_CONFIG) & AIC1_CONFIG_ENABLE),
	       handler_before);

	/* Make absolutely sure hwirq 0 is unmasked and targeted at CPU0 */
	aic1_write(aic, AIC1_TARGET_CPU + 0 * 4, BIT(0));
	aic1_write(aic, AIC1_MASK_CLR + 0 * 4, BIT(0));

	pr_err("LATE-SMOKE: firing SW_SET hwirq 0\n");
	aic1_write(aic, AIC1_SW_SET + 0 * 4, BIT(0));

	/* Give plenty of time for an IRQ exception to fire + handler to run.
	 * PMCCNTR clocksource means jiffies don't advance without timer IRQs,
	 * so mdelay uses PMCCNTR loops and stays honest. */
	mdelay(50);

	asm volatile("mrs %0, cpsr" : "=r"(cpsr_after));
	handler_after = aic1_handler_entries;

	pr_err("LATE-SMOKE: after SW_SET+50ms: CPSR=%#x (I=%u F=%u) handler_entries=%u (delta=%u)\n",
	       cpsr_after, !!(cpsr_after & 0x80), !!(cpsr_after & 0x40),
	       handler_after, handler_after - handler_before);

	if (handler_after > handler_before) {
		pr_err("LATE-SMOKE: PASS -- CPU takes AIC1 IRQ exception. Look for per-line enable / MASK readback lying.\n");
	} else if (cpsr_after & 0x80) {
		pr_err("LATE-SMOKE: FAIL -- CPSR.I=1 late in boot; local_irq_enable() didn't take effect.\n");
	} else {
		pr_err("LATE-SMOKE: FAIL -- CPSR.I=0 but no IRQ taken: the AIC output never reached nIRQ.\n");
	}

	/*
	 * No draining here any more.  It used to read EVENT once more "to clean
	 * up", but an EVENT read acknowledges whatever is pending and masks it --
	 * with the AIC timer live, that could swallow a tick, and a swallowed
	 * timer event stays masked, so the tick would simply stop.  The SW_SET
	 * event above has long since been taken by the handler.
	 */
	return 0;
}
late_initcall(aic1_late_smoke);

/* ------------------------------------------------------------ AIC timer -- */

/* Never 0: offset 0x10 from the base is the AIC's own CONFIG, and a stray
 * timer write there would switch the whole controller off. */
static u32 aic1_tmr_win = AIC1_ALIAS_WINDOW;
static unsigned int aic1_tmr_events;
static u64 aic1_tmr_last;
static bool aic1_tmr_registered;
/* Once the probe has seen CPU0's window fire, each CPU runs the timer of its
 * own window, 0x5000 + (cpu << 7), with a clockevent of its own. */
static bool aic1_tmr_percpu;
static DEFINE_PER_CPU(struct clock_event_device, aic1_clkevts);

static inline u32 aic1_tmr_base(void)
{
	return aic1_tmr_percpu ? AIC1_CPU_WINDOW(smp_processor_id()) :
				 aic1_tmr_win;
}

static inline u32 aic1_tmr_read(struct apple_aic1 *aic, u32 reg)
{
	return aic1_read(aic, aic1_tmr_base() + reg);
}

static inline void aic1_tmr_write(struct apple_aic1 *aic, u32 reg, u32 val)
{
	aic1_write(aic, aic1_tmr_base() + reg, val);
}

static u64 aic1_time(struct apple_aic1 *aic)
{
	u32 hi, lo, hi2;

	do {
		hi = aic1_read(aic, AIC1_TIME_HI);
		lo = aic1_read(aic, AIC1_TIME_LO);
		hi2 = aic1_read(aic, AIC1_TIME_HI);
	} while (hi != hi2);

	return ((u64)hi << 32) | lo;
}

static void aic1_tmr_disarm(struct apple_aic1 *aic)
{
	aic1_tmr_write(aic, AIC1_LOCAL_MASK_SET, AIC1_LOCAL_TIMER);
	aic1_tmr_write(aic, AIC1_TMR_CFG,
		       aic1_tmr_read(aic, AIC1_TMR_CFG) & ~AIC1_TMR_CFG_ENABLE);
	aic1_tmr_write(aic, AIC1_TMR_STAT, 1);
}

static void aic1_tmr_arm(struct apple_aic1 *aic, u32 delta)
{
	/* iBoot's order: park the countdown, enable, clear status, load. */
	aic1_tmr_write(aic, AIC1_TMR_CNT, ~0U);
	aic1_tmr_write(aic, AIC1_TMR_CFG,
		       aic1_tmr_read(aic, AIC1_TMR_CFG) | AIC1_TMR_CFG_ENABLE);
	aic1_tmr_write(aic, AIC1_TMR_STAT, 1);
	aic1_tmr_write(aic, AIC1_TMR_CNT, delta);
	aic1_tmr_write(aic, AIC1_LOCAL_MASK_CLR, AIC1_LOCAL_TIMER);
}

/*
 * Hard IRQ context, from aic1_handle_irq.  The event is masked before anything
 * else and only set_next_event unmasks it again, so a timer that refuses to
 * clear stays quiet instead of becoming an interrupt storm.
 */
static void aic1_tmr_event(struct apple_aic1 *aic)
{
	aic1_tmr_events++;
	aic1_tmr_last = aic1_time(aic);
	aic1_tmr_disarm(aic);

	if (aic1_tmr_registered) {
		struct clock_event_device *ce = this_cpu_ptr(&aic1_clkevts);

		if (ce->event_handler)
			ce->event_handler(ce);
	}
}

static int aic1_ce_set_next_event(unsigned long delta,
				  struct clock_event_device *ce)
{
	aic1_tmr_arm(apple_aic1, delta);
	return 0;
}

static int aic1_ce_shutdown(struct clock_event_device *ce)
{
	aic1_tmr_disarm(apple_aic1);
	return 0;
}

/*
 * CPU hotplug STARTING, on the CPU itself with interrupts off: its window's
 * timer set up the way the probe found it working, and its clockevent.
 * Installed before smp_init(), so it runs on CPU0 at once and on CPU1 as CPU1
 * comes up.
 */
static int aic1_tmr_cpu_starting(unsigned int cpu)
{
	struct clock_event_device *ce = per_cpu_ptr(&aic1_clkevts, cpu);
	struct apple_aic1 *aic = apple_aic1;

	if (cpu) {
		aic1_tmr_write(aic, AIC1_TMR_CFG, AIC1_TMR_CFG_IBOOT);
		aic1_tmr_disarm(aic);
	}
	ce->name = "apple-aic1-timer";
	ce->features = CLOCK_EVT_FEAT_ONESHOT;
	/* Above the USB SOF tick (250), which stays registered as a spare. */
	ce->rating = 400;
	ce->set_next_event = aic1_ce_set_next_event;
	ce->set_state_shutdown = aic1_ce_shutdown;
	ce->set_state_oneshot = aic1_ce_shutdown;
	ce->tick_resume = aic1_ce_shutdown;
	ce->cpumask = cpumask_of(cpu);
	clockevents_config_and_register(ce, AIC1_TIMER_HZ, 0xf, 0x7fffffff);
	return 0;
}

static int aic1_tmr_cpu_dying(unsigned int cpu)
{
	aic1_tmr_disarm(apple_aic1);
	return 0;
}

/*
 * Arm a 10 ms shot in one window and wait up to 200 ms of timebase for the
 * event to come back through the dispatcher.  IRQs are on before any initcall;
 * the wait spins on the AIC's own counter, so it needs no working tick.
 */
static bool __init aic1_tmr_try(struct apple_aic1 *aic, u32 win,
				const char *what)
{
	unsigned int before = READ_ONCE(aic1_tmr_events);
	u32 cfg0, cnt_a, cnt_b;
	u64 t0, t;

	aic1_tmr_win = win;
	cfg0 = aic1_tmr_read(aic, AIC1_TMR_CFG);
	aic1_tmr_write(aic, AIC1_TMR_CFG, AIC1_TMR_CFG_IBOOT);

	t0 = aic1_time(aic);
	aic1_tmr_arm(aic, AIC1_TIMER_HZ / 100);
	cnt_a = aic1_tmr_read(aic, AIC1_TMR_CNT);
	do {
		if (READ_ONCE(aic1_tmr_events) != before)
			break;
		cpu_relax();
		t = aic1_time(aic);
	} while (t - t0 < AIC1_TIMER_HZ / 5);
	cnt_b = aic1_tmr_read(aic, AIC1_TMR_CNT);

	if (READ_ONCE(aic1_tmr_events) != before) {
		pr_err("AIC-TIMER: %s window %#x: a 10 ms shot fired after %llu us (CFG was %#x)\n",
		       what, win, div_u64((aic1_tmr_last - t0) * 1000000ULL, AIC1_TIMER_HZ),
		       cfg0);
		return true;
	}

	aic1_tmr_disarm(aic);
	aic1_tmr_write(aic, AIC1_TMR_CFG, cfg0);
	pr_err("AIC-TIMER: %s window %#x: nothing in 200 ms. CFG was %#x, CNT %#x -> %#x, STAT %#x\n",
	       what, win, cfg0, cnt_a, cnt_b, aic1_tmr_read(aic, AIC1_TMR_STAT));
	return false;
}

/*
 * Register only on a timer seen to fire.  Failing leaves the system exactly as
 * it was -- the SOF tick carries on -- so this cannot cost a boot.
 *
 * kernel_init() calls apple_aic1_timer_start() as soon as the AIC is re-armed
 * and interrupts are on (init/main.c, in patches/tree/0001), before
 * workqueue_init() makes the first kernel threads.  That is required, not
 * tidy: kthread_bind() waits in wait_task_inactive(), and if the scheduler
 * has preempted the new thread before it slept, the wait is a one-tick
 * hrtimer sleep.  With no clockevent that sleep never ends.  Whether the
 * thread is preempted depends on timing, so on the J1 the boot hung or not
 * with how slow the early console was (a 2 ms delay per message was enough
 * to pass; earlycon=j1fb's drawing too).  The early_initcall below is the
 * fallback for a kernel without that call.
 *
 * early_initcall: dwc2 decides whether to take Start-of-Frame interrupts
 * when it first initialises the core, at device_initcall, and it asks whether
 * this timer is live; and it must come before smp_init().  Until it runs there
 * is no clockevent at all and jiffies stand still -- harmless on one CPU, but
 * with CPU1 online the first RCU grace period waits for ever and the boot
 * stops here.  Registered first, it hands CPU1 a clockevent of its own through
 * the STARTING callback as CPU1 comes up, the same order as onlining CPU1 by
 * hand.  The AIC is re-armed and interrupts are on before any initcall runs
 * (init/main.c), so the probe below still sees the timer fire.
 */
static bool aic1_tmr_tried __initdata;

int __init apple_aic1_timer_start(void)
{
	struct apple_aic1 *aic = apple_aic1;

	if (!aic || aic1_tmr_tried)
		return 0;
	aic1_tmr_tried = true;

	pr_err("AIC-TIMER: timebase at %#llx; trying the AIC's own timer (recipe from iBEC 12H321)\n",
	       aic1_time(aic));

	if (!aic1_tmr_try(aic, AIC1_ALIAS_WINDOW, "alias") &&
	    !aic1_tmr_try(aic, AIC1_CPU_WINDOW(0), "cpu0")) {
		aic1_tmr_win = AIC1_ALIAS_WINDOW;
		pr_err("AIC-TIMER: FAIL -- no timer event in either window; the tick stays on USB SOF.\n");
		return 0;
	}

	aic1_tmr_registered = true;
	aic1_tmr_percpu = aic1_tmr_win != AIC1_ALIAS_WINDOW;
	if (aic1_tmr_percpu) {
		cpuhp_setup_state(CPUHP_AP_IRQ_APPLE_AIC_STARTING,
				  "irqchip/apple-aic1/timer:starting",
				  aic1_tmr_cpu_starting, aic1_tmr_cpu_dying);
	} else {
		/* The alias fired: one timer, CPU0's. */
		aic1_tmr_cpu_starting(0);
	}
#ifdef CONFIG_ARCH_APPLE_S5L
	{
		/* Tell the USB SOF fallback it is not needed, before dwc2 builds
		 * its interrupt mask -- see apple_sof_clkevt.c. */
		void apple_s5l_real_tick(void);

		apple_s5l_real_tick();
	}
#endif
	pr_err("AIC-TIMER: PASS -- clockevent registered at 24 MHz, %s. The tick no longer needs a USB host.\n",
	       aic1_tmr_percpu ? "one per CPU" : "CPU0 only");
	return 0;
}

#ifdef CONFIG_PM_SLEEP
/*
 * After a suspend that took the SoC's power (arch/arm/mach-apple/pm.c) the
 * AIC is back at its reset values: CONFIG.ENABLE clear, every line masked
 * and routed nowhere, the timer window unconfigured.  Put back what Linux
 * had: routing, IPIs, the enable, CPU0's timer, and every line a driver
 * has unmasked.  A suspend that did not get that far leaves ENABLE set, and
 * the AIC is left alone -- its pending events with it.  (After a real
 * sleep LLB has set ENABLE again: pm.c says so through
 * apple_aic1_power_lost.)
 */
bool apple_aic1_power_lost;	/* set by arch/arm/mach-apple/pm.c */

static void aic1_resume(void)
{
	struct apple_aic1 *aic = apple_aic1;
	bool lost = apple_aic1_power_lost;
	unsigned int hw, n = 0;

	/* LLB's wake path leaves CONFIG.ENABLE set (0x10773, as at boot) with
	 * every line masked, so ENABLE alone cannot tell; pm.c knows when the
	 * SoC really slept */
	apple_aic1_power_lost = false;
	if (!aic || (!lost && (aic1_read(aic, AIC1_CONFIG) & AIC1_CONFIG_ENABLE)))
		return;
	if (aic1_tmr_registered) {
		aic1_tmr_write(aic, AIC1_TMR_CFG, AIC1_TMR_CFG_IBOOT);
		aic1_tmr_disarm(aic);
	}
	apple_aic1_rearm();
	for (hw = 0; hw < aic->nr_irq; hw++) {
		unsigned int virq = irq_find_mapping(aic->domain, hw);
		struct irq_data *d = virq ? irq_get_irq_data(virq) : NULL;

		/* not irqd_irq_disabled(): at syscore time every device line
		 * is still disabled by suspend_device_irqs(), lazily -- it
		 * was never masked -- and resume_device_irqs() then only
		 * clears the flag, without an unmask.  The software mask
		 * state is what the hardware must match. */
		if (d && !irqd_irq_masked(d)) {
			aic1_irq_unmask(d);
			n++;
		}
	}
	pr_info("AIC1: restored after sleep, %u line(s) unmasked again\n", n);
}

static struct syscore_ops aic1_syscore_ops = {
	.resume = aic1_resume,
};
#endif

static int __init aic1_timer_init(void)
{
#ifdef CONFIG_PM_SLEEP
	if (apple_aic1)
		register_syscore_ops(&aic1_syscore_ops);
#endif
	return apple_aic1_timer_start();
}
early_initcall(aic1_timer_init);

IRQCHIP_DECLARE(apple_aic1, "aic,1", aic1_of_init);
IRQCHIP_DECLARE(apple_aic1_vendor, "apple,aic1", aic1_of_init);
