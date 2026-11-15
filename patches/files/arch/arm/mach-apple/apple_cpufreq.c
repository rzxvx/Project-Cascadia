// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple S5L8955X (A6X) CPU frequency scaling through the PMGR performance-state
 * selector.
 *
 * 0x3f101700 selects the performance state of the two performance domains
 * (iOS AppleS5L8950XPerformanceController::setPerformanceState).  Domain 1 is
 * the CPU: three 3-bit copies of the index in bits [14:12], [18:16] and
 * [22:20], where index = state + 2, and bit 31 is "busy".  The PERF_STATE
 * table that iBoot leaves in PMGR (0x3f100400 + 0x20 * k) holds the clock
 * configuration of each index, and the PMGR hardware raises or lowers the CPU
 * buck (PMU register 0x2f, 3.125 mV per step) itself: no PLL or voltage code
 * is needed here.  Verified on an iPad 4 (see MEMORY.md, 2026-11-15):
 *
 *   index 2  600 MHz  850 mV     index 4  1200 MHz  1075 mV
 *   index 3 1008 MHz 1000 mV     index 5  1392 MHz  1150 mV
 *
 * There is one clock for both cores, so one policy covers them.  The PMGR
 * hardware's own DVC/DPSM machinery and the memory-controller writes iOS does
 * around a change are not used.  The driver registers as a cooling device
 * (CPUFREQ_IS_COOLING_DEV) so the passive trip of the thermal zones lowers the
 * clock; the critical trip still powers the board off.
 */
#define pr_fmt(fmt) "apple-cpufreq: " fmt

#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>

#define SEL_BUSY	BIT(31)
#define SEL_REQ_ALL	BIT(25)
#define SEL_CPU_MASK	(GENMASK(14, 12) | GENMASK(18, 16) | GENMASK(22, 20))
#define SEL_IDX(v)	(((v) >> 20) & 7)
#define SEL_FIELDS(i)	(((i) << 12) | ((i) << 16) | ((i) << 20))
#define IDX_FIRST	2

static struct cpufreq_frequency_table apple_cf_table[] = {
	{ .driver_data = 2, .frequency = 600000 },
	{ .driver_data = 3, .frequency = 1008000 },
	{ .driver_data = 4, .frequency = 1200000 },
	{ .driver_data = 5, .frequency = 1392000 },
	{ .frequency = CPUFREQ_TABLE_END },
};

static void __iomem *sel;
static DEFINE_MUTEX(apple_cf_lock);
static u32 worst_busy_us;

static int apple_cf_wait_idle(void)
{
	ktime_t t0 = ktime_get();

	while (readl(sel) & SEL_BUSY) {
		if (ktime_to_us(ktime_sub(ktime_get(), t0)) > 20000)
			return -ETIMEDOUT;
		cpu_relax();
	}
	return 0;
}

static int apple_cf_set_idx(unsigned int idx)
{
	ktime_t t0 = ktime_get();
	u32 v;
	int ret;

	ret = apple_cf_wait_idle();
	if (ret)
		return ret;
	v = readl(sel);
	v = (v | SEL_REQ_ALL) & ~SEL_CPU_MASK;
	v |= SEL_FIELDS(idx);
	writel(v, sel);
	ret = apple_cf_wait_idle();
	if (!ret) {
		u32 us = ktime_to_us(ktime_sub(ktime_get(), t0));

		if (us > worst_busy_us) {
			worst_busy_us = us;
			pr_info("transition to index %u took %u us (slowest so far)\n", idx, us);
		}
	}
	return ret;
}

static unsigned int apple_cf_get(unsigned int cpu)
{
	unsigned int idx = SEL_IDX(readl(sel));

	if (idx < IDX_FIRST || idx >= IDX_FIRST + ARRAY_SIZE(apple_cf_table) - 1)
		return 0;
	return apple_cf_table[idx - IDX_FIRST].frequency;
}

static int apple_cf_target_index(struct cpufreq_policy *policy, unsigned int index)
{
	int ret;

	mutex_lock(&apple_cf_lock);
	ret = apple_cf_set_idx(apple_cf_table[index].driver_data);
	mutex_unlock(&apple_cf_lock);
	if (ret)
		pr_err("switch to %u kHz failed (%d), selector %08x\n",
		       apple_cf_table[index].frequency, ret, readl(sel));
	return ret;
}

static int apple_cf_init(struct cpufreq_policy *policy)
{
	unsigned int cur = apple_cf_get(policy->cpu);

	if (!cur) {
		pr_err("selector %08x is not at a known CPU state\n", readl(sel));
		return -EINVAL;
	}
	policy->freq_table = apple_cf_table;
	policy->cpuinfo.transition_latency = 500 * NSEC_PER_USEC;
	policy->cur = cur;
	/* One clock for both cores. */
	cpumask_setall(policy->cpus);
	return 0;
}

static struct cpufreq_driver apple_cf_driver = {
	.name		= "apple-s5l-cpufreq",
	.flags		= CPUFREQ_NEED_INITIAL_FREQ_CHECK | CPUFREQ_IS_COOLING_DEV,
	.init		= apple_cf_init,
	.verify		= cpufreq_generic_frequency_table_verify,
	.target_index	= apple_cf_target_index,
	.get		= apple_cf_get,
	.attr		= cpufreq_generic_attr,
};

/* Go back to the lowest state before the machine restarts or powers off. */
static int apple_cf_reboot(struct notifier_block *nb, unsigned long ev, void *p)
{
	mutex_lock(&apple_cf_lock);
	apple_cf_set_idx(IDX_FIRST);
	mutex_unlock(&apple_cf_lock);
	return NOTIFY_DONE;
}

static struct notifier_block apple_cf_reboot_nb = { .notifier_call = apple_cf_reboot };

static int apple_cf_probe(struct platform_device *pdev)
{
	int ret;

	sel = of_iomap(pdev->dev.of_node, 0);
	if (!sel)
		return -ENOMEM;

	ret = cpufreq_register_driver(&apple_cf_driver);
	if (ret) {
		iounmap(sel);
		return dev_err_probe(&pdev->dev, ret, "cpufreq_register_driver\n");
	}
	register_reboot_notifier(&apple_cf_reboot_nb);
	dev_info(&pdev->dev, "4 states, 600 to 1392 MHz, selector %08x\n", readl(sel));
	return 0;
}

static const struct of_device_id apple_cf_of_match[] = {
	{ .compatible = "apple,s5l8955x-cpufreq" },
	{ }
};

static struct platform_driver apple_cf_platform_driver = {
	.probe = apple_cf_probe,
	.driver = {
		.name = "apple-s5l-cpufreq",
		.of_match_table = apple_cf_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(apple_cf_platform_driver);
