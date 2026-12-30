// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple S5L8940X (A5) suspend to RAM, the way iOS 8.4.1 sleeps
 * (devices/a5/logs/power/sleep-path.md, kernelcache 12H321):
 *
 *   AppleARMCPU::haltCPU on the boot CPU calls the pmgr's 'Core' function
 *   off for core 0 -- PMGR+0x1210 = 1, platsmp.c's CORE_STOP -- then
 *   ml_arm_sleep: the L2 shut down, "XSOMPSUS" written at +0x80 of the first
 *   page of DRAM, and a spin.  The PMGR takes the SoC down with DRAM in
 *   self-refresh.  A button makes the PMU power it up; LLB sees the marker,
 *   checks iBEC's token at +0x90, clears the marker and jumps to 0: the
 *   reset page's trampoline (platsmp.c), pointed at cpu_resume.
 *
 * What the SoC forgets is put back here (the L2 and its CIF, the cycle
 * counter that is the delay timer, the PMGR power states that were on) and
 * by the AIC's syscore resume.  Drivers that have no resume of their own
 * come back broken: this is the first stage, to see the SoC sleep and wake.
 *
 * If the SoC is still running 2 s after the stop request, the core goes into
 * WFI, where the PMGR powers it off the way it does CPU1 in idle; an
 * interrupt brings it back through the trampoline too.  Should even the WFI
 * fall through, the suspend is undone and fails with EBUSY.
 */
#include <linux/apple-pmu-i2c.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/suspend.h>

#include <asm/cacheflush.h>
#include <asm/cp15.h>
#include <asm/outercache.h>
#include <asm/suspend.h>

#define PMGR_CORE_STOP		0x1210
#define PMGR_CPU_CLK		0x38
#define PMGR_1180		0x1180		/* iOS runs with bit 31 set */
#define PMGR_IDLE_SET		0x1200		/* per-CPU idle mask, set ... */
#define PMGR_IDLE_CLR		0x1204		/* ... and clear */
#define IDLE_CPU0		BIT(1)
#define IDLE_BIT13		BIT(13)		/* set by iOS's PMGR init */
#define SLEEP_MARKER		0x80		/* in the reset page */
#define SLEEP_TOKEN		0x90
#define XSOM			0x4d4f5358	/* "XSOM" */
#define PSUS			0x53555350	/* "PSUS" */

void __iomem *apple_s5l_pmgr(void);
void __iomem *apple_s5l_reset_page(void);
const u8 *apple_s5l_sleep_token(void);	/* sleep_token.c */
extern bool apple_aic1_power_lost;		/* irq-apple-aic1.c */
void apple_s5l_tramp_target(phys_addr_t pa);
void apple_s5l_cpu_resume(void);
phys_addr_t apple_s5l_park_pa(void);
void __iomem *apple_s5l_wdt_counter(void);
void apple_s5l_pmccntr_enable_counter(void);
void apple_s5l_wdt_bite_in(unsigned int secs);

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "apple_pm."

/* how each suspend ended: the SoC slept (LLB cleared the marker), only the
 * core was powered off and back, or nothing happened (undone) */
static unsigned int soc_sleeps, core_resets, aborted;
module_param(soc_sleeps, uint, 0444);

/* for arch/arm/mach-apple/display_pm.c: a real sleep happened if it moved */
unsigned int apple_s5l_soc_sleeps(void)
{
	return READ_ONCE(soc_sleeps);
}
module_param(core_resets, uint, 0444);
module_param(aborted, uint, 0444);
/* ms to spin after the stop request, as ml_arm_sleep does, before the WFI */
static unsigned int spin_ms = 2000;
module_param(spin_ms, uint, 0644);
/* Test markers, both through the watchdog's reset (0 turns one off):
 * sleep_bite_s armed just before the stop request -- the iPad restarts
 * after that long only if the SoC never powered down; resume_bite_s armed
 * first thing on the way back -- a restart then means it woke into Linux. */
static unsigned int sleep_bite_s = 30, resume_bite_s;	/* resume: a test's, off */
module_param(sleep_bite_s, uint, 0644);
module_param(resume_bite_s, uint, 0644);
/* write anything: call off a resume bite that is counting down (the
 * resume is being looked at from the PC) */
static int cancel_bite_set(const char *val, const struct kernel_param *kp)
{
	apple_s5l_wdt_bite_in(0);
	pr_info("apple-pm: watchdog bite called off\n");
	return 0;
}
static const struct kernel_param_ops cancel_bite_ops = { .set = cancel_bite_set };
module_param_cb(cancel_bite, &cancel_bite_ops, NULL, 0200);
/* Mark CPU0 idle in the PMGR's per-CPU idle mask (0x1200 set / 0x1204
 * clear: bit 1 CPU0, bit 2 CPU1) before the stop request, the way iOS's CPU
 * idle path does, with the two globals iOS's PMGR init sets (0x1180 bit 31,
 * mask bit 13).  Linux never marks CPU0 idle, so the PMGR may see it busy. */
static bool ios_idle = true;
module_param(ios_idle, bool, 0644);

/* The rest of iOS's PMGR init (0x80b8d8a4) that Linux never does, which
 * iOS re-applies after every wake: 0x1010/14/18 = 0x0014000f (three blocks
 * with no device name, state on plus bits 18 and 20), 0x107c = 0x100000
 * (IOP: bit 20, state off) and 0x2108 = 0x51.  Set only for the sleep, and
 * put back if it returns without one.  Off by default: a test. */
/* iOS's boot CPU does not stop its core for sleep: AppleARMCPU's halt
 * (0x804aaf6c) runs the quiesce actions -- the PMU's arm -- on the boot CPU
 * and enable_core (0x1210) only on the others, then ml_arm_sleep spins.
 * core_stop=0 does the same: no 0x1200/0x1210 writes, spin spin_ms. */
/*
 * iOS's last code before the power goes is a one-instruction `b .`: no data
 * access at all, so DRAM can go into self-refresh under it.  quiet_spin does
 * the same for spin_ms, polling the watchdog's 24 MHz counter (an MMIO
 * read; no stack, no DRAM; PMCCNTR did not work here: build #24 never left it); off = the old udelay() loop, which touches the stack in
 * DRAM with the D-cache off.  flush_first cleans the caches before the PMU's
 * go command instead of after it.  resume_park points the wake jump at the
 * reset page's WFI loop instead of cpu_resume: a diagnostic -- a wake that
 * LLB accepts then stays dark instead of showing the Apple logo.
 */
static bool quiet_spin = true, flush_first, resume_park;
module_param(quiet_spin, bool, 0644);
module_param(flush_first, bool, 0644);
module_param(resume_park, bool, 0644);

static __always_inline void quiet_spin_ms(unsigned int ms, void __iomem *cnt)
{
	u32 ticks = ms * 24000, t0, t1;	/* 24 MHz; spin_ms up to ~178 s */

	if (!ms || !cnt)
		return;
	asm volatile(
	"	ldr	%[t0], [%[cnt]]\n"
	"1:	ldr	%[t1], [%[cnt]]\n"
	"	sub	%[t1], %[t1], %[t0]\n"
	"	cmp	%[t1], %[ticks]\n"
	"	blo	1b\n"
	: [t0] "=&r" (t0), [t1] "=&r" (t1)
	: [cnt] "r" (cnt), [ticks] "r" (ticks)
	: "cc", "memory");
}

static bool core_stop = true;
module_param(core_stop, bool, 0644);

/* iOS's last quiesce action (AppleS5L8940XPerformanceController, priority
 * 90000, 0x80b8c1b0): every device power state still on is set off, but
 * for the ones its device table marks keep-on (the PMU's I2C and DWI, the
 * debug UARTs, CDIO/CDMA).  The indices come in at run time, read from the
 * device tree's device-clocks on the PC: apple_pm.ps_off=0x15,0x17,...
 * Each one the way iOS does it (0x80b8de38): target 0, auto (bit 8) off,
 * then wait for the actual state (bits 7:4) to follow. */
static unsigned int ps_off[0x58];
static unsigned int n_ps_off;
module_param_array(ps_off, uint, &n_ps_off, 0644);
static u32 ps_off_saved[0x58];

static void ps_off_all(void)
{
	void __iomem *pmgr = apple_s5l_pmgr();
	unsigned int i, t;

	for (i = 0; i < n_ps_off; i++) {
		void __iomem *r = pmgr + 0x1000 + 4 * (ps_off[i] & 0x7f);
		u32 v = readl(r);

		ps_off_saved[i] = v;
		if (!(v & 0xf))
			continue;
		writel(v & 0xfffffef0, r);
		for (t = 0; t < 1000 && (readl(r) & 0xf0); t++)
			udelay(1);
	}
}

static void ps_off_restore(void)
{
	void __iomem *pmgr = apple_s5l_pmgr();
	int i;
	unsigned int t;

	for (i = n_ps_off - 1; i >= 0; i--) {
		void __iomem *r = pmgr + 0x1000 + 4 * (ps_off[i] & 0x7f);
		u32 v = ps_off_saved[i];

		if (!(v & 0xf))
			continue;
		writel((readl(r) & 0xfffffef0) | (v & 0x10f), r);
		for (t = 0; t < 1000 && ((readl(r) >> 4 & 0xf) != (v & 0xf)); t++)
			udelay(1);
	}
}

static bool ios_pmgr;
module_param(ios_pmgr, bool, 0644);

static const struct { u32 off, val; } ios_pmgr_regs[] = {
	{ 0x1010, 0x0014000f }, { 0x1014, 0x0014000f }, { 0x1018, 0x0014000f },
	{ 0x107c, 0x00100000 }, { 0x2108, 0x00000051 },
};
static u32 ios_pmgr_saved[ARRAY_SIZE(ios_pmgr_regs)];

static void __iomem *cif;

/* The PMGR's power states (apple,s5l8940x-pmgr-clk-gate): saved before, the
 * ones that were on turned on again after a sleep, the way the clock driver
 * does it -- target 0xf, then the actual state (bits 7:4) follows. */
struct ps_reg {
	void __iomem *reg;
	u32 saved;
};
static struct ps_reg *ps;
static unsigned int nps;
static u32 cpu_clk_saved;

static bool ps_on(struct ps_reg *p)
{
	u32 v = readl(p->reg);
	unsigned int i;

	if ((v & 0xf) != 0xf)
		writel((v & ~0x10f) | 0xf, p->reg);
	for (i = 0; i < 200; i++) {
		if ((readl(p->reg) & 0xf0) == 0xf0)
			return true;
		udelay(10);
	}
	return false;
}

static void ps_restore(void)
{
	unsigned int i, pass, left = 0;

	for (pass = 0; pass < 2; pass++) {
		left = 0;
		for (i = 0; i < nps; i++)
			if ((ps[i].saved & 0xf) == 0xf && (readl(ps[i].reg) & 0xf0) != 0xf0 &&
			    !ps_on(&ps[i]))
				left++;
		if (!left)
			break;
	}
	if (left)
		pr_err("apple-pm: %u power state(s) did not come back on\n", left);
	/* the CPU's clock, if it was one of the values known to work */
	if (cpu_clk_saved == 0x90011041 || cpu_clk_saved == 0x90011048 ||
	    cpu_clk_saved == 0x90011050 || cpu_clk_saved == 0x9001105f) {
		void __iomem *pmgr = apple_s5l_pmgr();

		if (readl(pmgr + PMGR_CPU_CLK) != cpu_clk_saved)
			writel(cpu_clk_saved, pmgr + PMGR_CPU_CLK);
	}
}

static void l2_on(void)
{
	/* iOS's AppleS5L8940XPL310: the CIF, then the PL310's enable (apple.c) */
	if (cif) {
		writel(1, cif + 0x1020);
		writel(0x80000100, cif + 0x1120);
	}
	outer_resume();
}

/* caches back on for this core: SMP coherency, then SCTLR.C */
static void caches_on(void)
{
	asm volatile(
	"	mrc	p15, 0, r0, c1, c0, 1\n"
	"	orr	r0, r0, #(1 << 6)\n"		/* ACTLR.SMP */
	"	mcr	p15, 0, r0, c1, c0, 1\n"
	"	isb\n"
	"	mrc	p15, 0, r0, c1, c0, 0\n"
	"	orr	r0, r0, #(1 << 2)\n"		/* SCTLR.C */
	"	mcr	p15, 0, r0, c1, c0, 0\n"
	"	isb\n"
	: : : "r0", "memory");
}

static int apple_s5l_sleep(unsigned long arg)
{
	void __iomem *page = apple_s5l_reset_page();
	void __iomem *cnt = apple_s5l_wdt_counter();	/* before the caches go */
	const u8 *token = apple_s5l_sleep_token();
	unsigned int i;

	/* IRQs are off already (suspend_enter); mask FIQs too, so nothing can
	 * vector into DRAM once the caches are off */
	local_fiq_disable();

	apple_s5l_tramp_target(resume_park ? apple_s5l_park_pa() :
			       __pa_symbol(apple_s5l_cpu_resume));
	if (token) {
		/* LLB's token, where iBEC would have left it (sleep_token.c) */
		for (i = 0; i < 4; i++)
			writel_relaxed(get_unaligned_le32(token + 4 * i),
				       page + SLEEP_TOKEN + 4 * i);
	}
	writel_relaxed(XSOM, page + SLEEP_MARKER);
	writel_relaxed(PSUS, page + SLEEP_MARKER + 4);
	dsb(st);

	/* iOS's order: the PMU armed last (its quiesce action, run as the boot
	 * CPU goes down), then the marker, the cache shutdown and the stop.
	 * The marker is in DRAM already (the page is mapped uncached), so a
	 * PMU that cuts the SoC soon after is fine; the I2C transfer runs
	 * here, with the caches still on. */
	if (flush_first) {
		flush_cache_all();
		outer_flush_all();
	}
	if (apple_pmu_sleep_go)
		apple_pmu_sleep_go();

	/* ml_arm_sleep's CacheShutdown: the L2 cleaned and off, then L1 */
	flush_cache_all();
	outer_flush_all();
	outer_disable();
	v7_exit_coherency_flush(all);

	apple_s5l_wdt_bite_in(sleep_bite_s);
	if (core_stop) {
		if (ios_idle)
			writel(IDLE_CPU0, apple_s5l_pmgr() + PMGR_IDLE_SET);
		writel(BIT(0), apple_s5l_pmgr() + PMGR_CORE_STOP);
	}
	dsb(sy);
	if (quiet_spin)
		quiet_spin_ms(spin_ms, cnt);
	else
		for (i = 0; i < spin_ms; i++)
			udelay(1000);
	wfi();

	/* still here: nothing powered off */
	caches_on();
	local_fiq_enable();
	return 1;
}

static int apple_s5l_pm_enter(suspend_state_t state)
{
	void __iomem *page = apple_s5l_reset_page();
	unsigned int i;
	u32 r1180, idle_mask;
	bool marker;
	int ret;

	if (!page || !apple_s5l_pmgr())
		return -ENODEV;
	for (i = 0; i < nps; i++)
		ps[i].saved = readl(ps[i].reg);
	cpu_clk_saved = readl(apple_s5l_pmgr() + PMGR_CPU_CLK);
	r1180 = readl(apple_s5l_pmgr() + PMGR_1180);
	idle_mask = readl(apple_s5l_pmgr() + PMGR_IDLE_SET);
	if (ios_idle) {
		writel(r1180 | BIT(31), apple_s5l_pmgr() + PMGR_1180);
		writel(IDLE_BIT13, apple_s5l_pmgr() + PMGR_IDLE_SET);
		pr_info("apple-pm: 0x1180 %#x -> %#x, idle mask %#x -> %#x (+CPU0 at the stop)\n",
			r1180, readl(apple_s5l_pmgr() + PMGR_1180), idle_mask,
			readl(apple_s5l_pmgr() + PMGR_IDLE_SET));
	}

	if (ios_pmgr) {
		for (i = 0; i < ARRAY_SIZE(ios_pmgr_regs); i++) {
			ios_pmgr_saved[i] = readl(apple_s5l_pmgr() + ios_pmgr_regs[i].off);
			writel(ios_pmgr_regs[i].val, apple_s5l_pmgr() + ios_pmgr_regs[i].off);
		}
		pr_info("apple-pm: iOS PMGR init: 1010 %#x->%#x 107c %#x->%#x 2108 %#x->%#x\n",
			ios_pmgr_saved[0], readl(apple_s5l_pmgr() + 0x1010),
			ios_pmgr_saved[3], readl(apple_s5l_pmgr() + 0x107c),
			ios_pmgr_saved[4], readl(apple_s5l_pmgr() + 0x2108));
	}

	if (n_ps_off) {
		ps_off_all();
		pr_info("apple-pm: %u power states set off, iOS's quiesce\n", n_ps_off);
	}

	ret = cpu_suspend(0, apple_s5l_sleep);
	/* resumed or not, the sleep marker goes; the resume one, only if this
	 * came back from a power-off */
	apple_s5l_wdt_bite_in(ret ? 0 : resume_bite_s);

	/* the delay timer first: everything after may udelay */
	apple_s5l_pmccntr_enable_counter();
	marker = readl_relaxed(page + SLEEP_MARKER) == XSOM;
	writel_relaxed(0, page + SLEEP_MARKER);
	writel_relaxed(0, page + SLEEP_MARKER + 4);
	l2_on();
	if (ios_idle) {
		/* CPU0 runs again; the globals back to Linux's values */
		writel(IDLE_CPU0, apple_s5l_pmgr() + PMGR_IDLE_CLR);
		if (!(idle_mask & IDLE_BIT13))
			writel(IDLE_BIT13, apple_s5l_pmgr() + PMGR_IDLE_CLR);
		writel(r1180, apple_s5l_pmgr() + PMGR_1180);
	}

	/* back on either way: after a real sleep LLB left its own states */
	if (n_ps_off)
		ps_off_restore();
	if (ios_pmgr && (ret || marker))
		for (i = 0; i < ARRAY_SIZE(ios_pmgr_regs); i++)
			writel(ios_pmgr_saved[i], apple_s5l_pmgr() + ios_pmgr_regs[i].off);

	if (ret) {
		aborted++;
		pr_err("apple-pm: the SoC did not sleep, nor the core power off\n");
		return -EBUSY;
	}
	if (marker) {
		core_resets++;
		pr_info("apple-pm: back -- the core was powered off, the SoC was not\n");
	} else {
		soc_sleeps++;
		/* the AIC is back at LLB's values, ENABLE set but every line
		 * masked: its syscore resume must not take ENABLE as "no
		 * sleep" (irq-apple-aic1.c) */
		apple_aic1_power_lost = true;
		ps_restore();
		pr_info("apple-pm: back from sleep (LLB cleared the marker)\n");
	}
	return 0;
}

static int apple_s5l_pm_valid(suspend_state_t state)
{
	return state == PM_SUSPEND_MEM;
}

static const struct platform_suspend_ops apple_s5l_pm_ops = {
	.valid	= apple_s5l_pm_valid,
	.enter	= apple_s5l_pm_enter,
};

static int __init apple_s5l_pm_init(void)
{
	struct device_node *np;
	unsigned int n = 0;

	if (!of_machine_is_compatible("apple,s5l8940x") &&
	    !of_machine_is_compatible("apple,s5l8942x"))
		return 0;
	if (!apple_s5l_reset_page() || !apple_s5l_pmgr()) {
		pr_warn("apple-pm: no reset page or PMGR: no suspend\n");
		return 0;
	}
	np = of_find_compatible_node(NULL, NULL, "arm,pl310-cache");
	if (np && of_device_is_available(np))
		cif = of_iomap(np, 1);
	of_node_put(np);

	for_each_compatible_node(np, NULL, "apple,s5l8940x-pmgr-clk-gate")
		n++;
	ps = kcalloc(n, sizeof(*ps), GFP_KERNEL);
	if (ps)
		for_each_compatible_node(np, NULL, "apple,s5l8940x-pmgr-clk-gate") {
			void __iomem *r = of_iomap(np, 0);

			if (r && nps < n)
				ps[nps++].reg = r;
		}
	suspend_set_ops(&apple_s5l_pm_ops);
	pr_info("apple-pm: suspend to RAM through the PMGR's core stop (%u power states kept)\n",
		nps);
	return 0;
}
late_initcall(apple_s5l_pm_init);
