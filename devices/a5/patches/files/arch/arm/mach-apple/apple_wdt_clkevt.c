// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple S5L894x watchdog counter -- CPU frequency calibration.
 *
 * This file used to try to build a clockevent out of the watchdog's bark.  That
 * is a dead end on this silicon, and the negative result is worth keeping:
 *
 *   0x3F103020 is the WHOLE watchdog.  WD0/WD1 at +0x000/+0x010, which later
 *   revisions of this IP have, do not exist here: writes are dropped and reads
 *   return 0.  The ADT's reg = 0x0F103020 size 0x10 was literally the device.
 *
 *   +0x00 CUR_TIME   free-running at 24 MHz, writable
 *   +0x04 BITE_TIME  works: armed with CTRL bit 2 and a 30 s compare, the
 *                    machine reset on schedule -- so the COMPARATOR IS FINE
 *   +0x08 BARK_TIME  second compare
 *   +0x0c CTRL       implemented-bit mask 0x0d; bit 1 is write-1-clear status,
 *                    bit 2 is RESET_EN (proven), bits 0 and 3 stick but do
 *                    nothing observable
 *
 *   Every combination of {compare at +0x04 or +0x08} x {CTRL 0x1, 0x8, 0x9,
 *   0xc} was tried: IRQ_STATUS never latched and AIC hwirq 4 never fired.  The
 *   PMGR gate for the wdt's clock-id 4 reads 0x2ff (on), so it is not gating,
 *   and a scan of all 7168 words of the PMGR window found this counter to be
 *   the only free-running register in the entire 28 KB.  The compare and reset
 *   halves work; the interrupt half simply is not wired on wdt-version 1.
 *
 * What the counter is still good for: it is an exact, known 24 MHz reference,
 * which is precisely what this platform lacked.  PMCCNTR's rate was a hardcoded
 * "fixed 1 GHz guess" that made all wall-clock time wrong.  Measuring PMCCNTR
 * against this counter gives the real CPU frequency, which then feeds both the
 * clocksource and the PMU clockevent.
 *
 * The 24 MHz figure is not a datasheet number: BITE_TIME = 0x2aea5400
 * (719,479,296 ticks) reset the machine in exactly 30 s => 23.98 MHz.
 */

#define pr_fmt(fmt) "apple-wdt: " fmt

#include <linux/clocksource.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/printk.h>
#include <linux/reboot.h>
#include <linux/sched_clock.h>
#include <linux/watchdog.h>

#include <asm/delay.h>
#include <linux/processor.h>

#define WDT_CUR_TIME		0x00
#define WDT_BITE_TIME		0x04
#define WDT_CTRL		0x0c
#define WDT_CTRL_RESET_EN	BIT(2)
#define APPLE_WDT_REF_HZ	24000000UL

static inline u32 apple_pmccntr(void)
{
	u32 v;

	asm volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(v));
	return v;
}

/*
 * The mapping is kept for the lifetime of the system: this counter is the
 * clocksource.  NOTHING writes CUR_TIME any more -- the clockevent attempt that
 * used to zero it on every arm is gone -- so it is a pure free-running counter.
 * Do not poke 0x3F103020 from userspace unless you want to break wall time.
 */
static void __iomem *wdt_base;

static u64 notrace apple_wdt_sched_read(void)
{
	return readl_relaxed(wdt_base + WDT_CUR_TIME);
}

static u64 apple_wdt_cs_read(struct clocksource *cs)
{
	return readl_relaxed(wdt_base + WDT_CUR_TIME);
}

static struct clocksource apple_wdt_cs = {
	.name	= "apple-wdt-24m",
	/* Above pmccntr (250).  PMCCNTR counts CPU cycles and therefore STOPS in
	 * WFI: with it as the clocksource, ktime only advanced while the system
	 * was busy, so sleep(1) took 13 real seconds of mostly-idle time before
	 * the kernel agreed a second had passed.  This counter runs off the 24 MHz
	 * reference and does not care what the core is doing. */
	.rating	= 350,
	.read	= apple_wdt_cs_read,
	.mask	= CLOCKSOURCE_MASK(32),
	.flags	= CLOCK_SOURCE_IS_CONTINUOUS,
};

static unsigned long apple_wdt_delay_read(void)
{
	return readl_relaxed(wdt_base + WDT_CUR_TIME);
}

/* udelay's timer too: one counter for every CPU.  PMCCNTR, which had this job,
 * is each core's own cycle counter -- and not even running on CPU1, whose
 * first udelay would then spin for ever. */
static struct delay_timer apple_wdt_delay = {
	.read_current_timer	= apple_wdt_delay_read,
	.freq			= APPLE_WDT_REF_HZ,
};

/**
 * apple_s5l_wdt_clocksource_init - wall time that survives idle
 *
 * Also takes over sched_clock for the same reason.  sched_clock_register()
 * refuses a lower rate than one already registered, so pmccntr.c must not
 * register it first -- see the comment there.
 */
void __init apple_s5l_wdt_clocksource_init(void)
{
	if (!wdt_base) {
		pr_err("CS: counter not mapped, wall time stays on PMCCNTR (wrong in idle)\n");
		return;
	}

	clocksource_register_hz(&apple_wdt_cs, APPLE_WDT_REF_HZ);
	sched_clock_register(apple_wdt_sched_read, 32, APPLE_WDT_REF_HZ);
	register_current_timer_delay(&apple_wdt_delay);
	pr_err("CS: 24 MHz watchdog counter is now the clocksource, sched_clock and delay timer\n");
}

/**
 * apple_s5l_calibrate_cpu_hz - measure PMCCNTR against the 24 MHz watchdog counter
 *
 * Must run with the cycle counter already enabled.  Returns 0 if the watchdog
 * node is missing, in which case the caller should fall back to its guess.
 */
unsigned long __init apple_s5l_calibrate_cpu_hz(void)
{
	struct device_node *np;
	u32 w0, w1, c0, c1, wd, cd;
	u64 hz;

	np = of_find_compatible_node(NULL, NULL, "apple,s5l8940x-wdt-timer");
	if (!np) {
		pr_err("CALIB: no wdt node; CPU rate stays a guess\n");
		return 0;
	}

	wdt_base = of_iomap(np, 0);
	of_node_put(np);
	if (!wdt_base) {
		pr_err("CALIB: cannot map wdt counter\n");
		return 0;
	}

	/* ~50 ms of reference ticks is plenty and costs nothing at boot. */
	w0 = readl_relaxed(wdt_base + WDT_CUR_TIME);
	c0 = apple_pmccntr();
	while ((u32)(readl_relaxed(wdt_base + WDT_CUR_TIME) - w0) < APPLE_WDT_REF_HZ / 20)
		cpu_relax();
	w1 = readl_relaxed(wdt_base + WDT_CUR_TIME);
	c1 = apple_pmccntr();
	/* deliberately not unmapped: the clocksource lives on this counter */

	wd = w1 - w0;
	cd = c1 - c0;
	if (!wd) {
		pr_err("CALIB: watchdog counter is not running\n");
		return 0;
	}

	hz = mul_u32_u32(cd, APPLE_WDT_REF_HZ);
	do_div(hz, wd);

	pr_err("CALIB: %u CPU cycles per %u ticks of 24 MHz => CPU = %llu Hz\n",
	       cd, wd, hz);

	return (unsigned long)hz;
}

/*
 * Restart: the watchdog's bite, a millisecond from now.  The comparator and
 * RESET_EN are the proven half of this block (the header above): armed this
 * way the machine resets, and iBoot boots whatever it boots on its own --
 * iOS, on an iPad started by kDFU -- with no button pressed.  On the K93 the
 * same two writes from userspace (pongo/k93_user_watchdog.S) brought the
 * iPad back to iOS by themselves.  CUR_TIME is left alone: it is the
 * clocksource, and mdelay() below runs on it.
 */
static int apple_wdt_restart(struct sys_off_data *data)
{
	u32 now = readl_relaxed(wdt_base + WDT_CUR_TIME);

	writel_relaxed(now + APPLE_WDT_REF_HZ / 1000, wdt_base + WDT_BITE_TIME);
	writel(WDT_CTRL_RESET_EN, wdt_base + WDT_CTRL);
	(void)readl(wdt_base + WDT_CTRL);
	mdelay(500);
	pr_emerg("the watchdog did not reset the machine\n");
	return NOTIFY_DONE;
}

/*
 * For pm.c's suspend test: the same bite, secs from now (0: disarmed).
 * Before the stop request it shows a SoC that never slept (the watchdog
 * powers off with the SoC, so it only fires if it did not); first thing on
 * resume, it shows a wake into Linux on an iPad with no display yet.
 */
/* the 24 MHz counter, for pm.c's quiet spin (an MMIO read, no DRAM) */
void __iomem *apple_s5l_wdt_counter(void)
{
	return wdt_base ? wdt_base + WDT_CUR_TIME : NULL;
}

void apple_s5l_wdt_bite_in(unsigned int secs)
{
	if (!wdt_base)
		return;
	if (!secs) {
		writel(0, wdt_base + WDT_CTRL);
		return;
	}
	writel_relaxed(readl_relaxed(wdt_base + WDT_CUR_TIME) + secs * APPLE_WDT_REF_HZ,
		       wdt_base + WDT_BITE_TIME);
	writel(WDT_CTRL_RESET_EN, wdt_base + WDT_CTRL);
	(void)readl(wdt_base + WDT_CTRL);
}

/*
 * A safety net for the way there: a restart goes through every driver's
 * shutdown first, and one that hangs (seen once on the iPad 2, 2026-11-09:
 * no console, no ssh, still on the bus) leaves the machine dead until
 * someone holds the buttons.  So the bite is armed 10 s ahead before any of
 * that runs; the restart handler then brings it forward to 1 ms.
 */
static int apple_wdt_reboot_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	if (action == SYS_RESTART) {
		u32 now = readl_relaxed(wdt_base + WDT_CUR_TIME);

		writel_relaxed(now + 10 * APPLE_WDT_REF_HZ, wdt_base + WDT_BITE_TIME);
		writel(WDT_CTRL_RESET_EN, wdt_base + WDT_CTRL);
		pr_info("restart: the watchdog will reset the machine in 10 s at the latest\n");
	}
	return NOTIFY_DONE;
}

static struct notifier_block apple_wdt_reboot_nb = {
	.notifier_call = apple_wdt_reboot_notify,
	.priority = INT_MAX,		/* before anything else gets to hang */
};

#if IS_REACHABLE(CONFIG_WATCHDOG_CORE)
/*
 * /dev/watchdog on the same bite.  CUR_TIME is the clocksource, so a ping
 * moves BITE_TIME ahead of it instead of restarting the count.  The counter
 * wraps every 2^32 / 24 MHz = 178.9 s, which bounds the timeout.
 */
static int apple_wdt_ping(struct watchdog_device *wdd)
{
	writel(readl_relaxed(wdt_base + WDT_CUR_TIME) + wdd->timeout * APPLE_WDT_REF_HZ,
	       wdt_base + WDT_BITE_TIME);
	return 0;
}

static int apple_wdt_start(struct watchdog_device *wdd)
{
	apple_wdt_ping(wdd);
	writel(WDT_CTRL_RESET_EN, wdt_base + WDT_CTRL);
	return 0;
}

static int apple_wdt_stop(struct watchdog_device *wdd)
{
	writel(0, wdt_base + WDT_CTRL);
	return 0;
}

static int apple_wdt_set_timeout(struct watchdog_device *wdd, unsigned int timeout)
{
	wdd->timeout = timeout;
	if (watchdog_active(wdd))
		apple_wdt_ping(wdd);
	return 0;
}

static const struct watchdog_info apple_wdt_info = {
	.options	= WDIOF_SETTIMEOUT | WDIOF_KEEPALIVEPING | WDIOF_MAGICCLOSE,
	.identity	= "Apple S5L8940X watchdog",
};

static const struct watchdog_ops apple_wdt_ops = {
	.owner		= THIS_MODULE,
	.start		= apple_wdt_start,
	.stop		= apple_wdt_stop,
	.ping		= apple_wdt_ping,
	.set_timeout	= apple_wdt_set_timeout,
};

static struct watchdog_device apple_wdt_dev = {
	.info		= &apple_wdt_info,
	.ops		= &apple_wdt_ops,
	.timeout	= 60,
	.min_timeout	= 1,
	.max_timeout	= 170,
};

/* Only the iPad 2 has run this; the other boards keep restart alone. */
static void __init apple_wdt_device_init(void)
{
	int ret;

	if (!of_machine_is_compatible("apple,k93ap"))
		return;
	/*
	 * A bite armed before this kernel (a kexec from a kernel whose
	 * watchdog was open) is still pending: report the watchdog as
	 * running. Let the core handle keepalives so a diagnostic boot
	 * with watchdog.handle_boot_enabled=0 keeps its original deadline.
	 */
	if (readl(wdt_base + WDT_CTRL) & WDT_CTRL_RESET_EN)
		set_bit(WDOG_HW_RUNNING, &apple_wdt_dev.status);
	ret = watchdog_register_device(&apple_wdt_dev);
	if (ret)
		pr_err("no watchdog device: %d\n", ret);
}
#else
static inline void apple_wdt_device_init(void) { }
#endif

static int __init apple_wdt_restart_init(void)
{
	struct sys_off_handler *h;

	if (!wdt_base)
		return 0;
	apple_wdt_device_init();
	register_reboot_notifier(&apple_wdt_reboot_nb);
	h = register_sys_off_handler(SYS_OFF_MODE_RESTART, SYS_OFF_PRIO_DEFAULT,
				     apple_wdt_restart, NULL);
	if (IS_ERR(h))
		pr_err("no restart handler: %ld\n", PTR_ERR(h));
	else
		pr_info("restart through the watchdog's bite\n");
	return 0;
}
device_initcall(apple_wdt_restart_init);
