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
 * hardware's own DVC/DPSM machinery is not used.
 *
 * Memory controller (AMC): iOS writes two AMC registers (0x20c and 0x438, ADT
 * properties amc-optmradjen and amc-pwrmntparam) before it leaves the lowest
 * state and puts iBoot's values back before it returns to it.  Doing the same
 * is worth about +4% read bandwidth and -3% DRAM latency (MEMORY.md, 2026-11-15
 * A/B test); the meaning of the fields is not known.  The values come from the
 * "apple,amc-values" property, the second reg window is the AMC page, and the
 * "amc" parameter (sysfs, default on) switches it off again at the next change.  The driver registers as a cooling device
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
#include <linux/moduleparam.h>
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

#define AMC_REG_A	0x20c		/* amc-optmradjen */
#define AMC_REG_B	0x438		/* amc-pwrmntparam */

static void __iomem *sel;
static void __iomem *amc;		/* AMC window, base is physical 0x3f800200 */
static u32 amc_base_off;
static u32 amc_ios[2];			/* the ADT values iOS uses above the lowest state */
static u32 amc_boot[2];			/* what iBoot left, restored at the lowest state */
static bool amc_have;
static bool amc_on = true;
static bool amc_applied;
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

/* iOS order: 0x20c, then 0x438, before the selector write. */
static void apple_cf_amc(bool above_lowest)
{
	bool want = above_lowest && amc_on;

	if (!amc_have || want == amc_applied)
		return;
	writel(want ? amc_ios[0] : amc_boot[0], amc + AMC_REG_A - amc_base_off);
	writel(want ? amc_ios[1] : amc_boot[1], amc + AMC_REG_B - amc_base_off);
	amc_applied = want;
}

static int apple_cf_set_idx(unsigned int idx)
{
	ktime_t t0 = ktime_get();
	u32 v;
	int ret;

	ret = apple_cf_wait_idle();
	if (ret)
		return ret;
	apple_cf_amc(idx != IDX_FIRST);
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

/* amc=0/1 at run time: applies at once, according to the state the CPU is in. */
static int apple_cf_amc_set(const char *val, const struct kernel_param *kp)
{
	bool on;
	int ret = kstrtobool(val, &on);

	if (ret)
		return ret;
	mutex_lock(&apple_cf_lock);
	amc_on = on;
	if (sel && amc_have)
		apple_cf_amc(SEL_IDX(readl(sel)) != IDX_FIRST);
	mutex_unlock(&apple_cf_lock);
	return 0;
}

static const struct kernel_param_ops apple_cf_amc_ops = {
	.set = apple_cf_amc_set,
	.get = param_get_bool,
};
module_param_cb(amc, &apple_cf_amc_ops, &amc_on, 0644);
MODULE_PARM_DESC(amc, "apply iOS's AMC register values above the lowest CPU state (default on)");

static int apple_cf_probe(struct platform_device *pdev)
{
	struct resource res;
	int ret;

	sel = of_iomap(pdev->dev.of_node, 0);
	if (!sel)
		return -ENOMEM;

	/* optional: the AMC page and the two values; without them the driver only does the clock */
	if (!of_address_to_resource(pdev->dev.of_node, 1, &res) &&
	    !of_property_read_u32_array(pdev->dev.of_node, "apple,amc-values", amc_ios, 2)) {
		u32 off = res.start & 0xfff;

		/* the window must cover both registers */
		if (resource_size(&res) + off > AMC_REG_B + 4 && off <= AMC_REG_A) {
			amc = of_iomap(pdev->dev.of_node, 1);
		}
		if (amc) {
			amc_base_off = off;
			amc_boot[0] = readl(amc + AMC_REG_A - off);
			amc_boot[1] = readl(amc + AMC_REG_B - off);
			amc_have = true;
			dev_info(&pdev->dev, "AMC 0x20c %08x (iOS %08x), 0x438 %08x (iOS %08x), %s\n",
				 amc_boot[0], amc_ios[0], amc_boot[1], amc_ios[1],
				 amc_on ? "applied above the lowest state" : "off");
		}
	}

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
