// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple S5L8940X / S5L8942X (A5) CPU frequency and DWI voltage scaling driver
 *
 * Scales the dual Cortex-A9 cluster via PMGR CPU_CLK_CFG (0x3f100038) and
 * optionally scales VDD_CPU (D1946 PMU Buck 0) over Apple's DWI serial bus
 * (0x3f700000), using per-chip silicon-binning voltages decoded from the
 * SoC fuses at 0x3f500000..0x3f500004 (matching iBEC and iOS
 * AppleS5L8940XPerformanceController / AppleS5L8940XDWI / AppleD1946PMU).
 */

#include <linux/apple-pmu-i2c.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/reboot.h>
#include <linux/regmap.h>

#define APPLE_CPUFREQ_MAX_OPPS		4

/* PMGR CPU_CLK_CFG (0x3f100038) */
#define PMGR_CPU_CLK_PENDING		BIT(30)

/* DWI controller (0x3f700000) */
#define DWI_CFG				0x00
#define DWI_LOCKOUT			0x04
#define DWI_CTL				0x10
#define DWI_DATA			0x14
#define DWI_STR_DELAY			0x50

#define DWI_CTL_BUSY			BIT(0)
#define DWI_CTL_INIT			0x41
#define DWI_CTL_SEND			0x71
#define DWI_CMD_BUCK0_BASE		0x31000000U
#define DWI_GATED_SENTINEL		0x00010021U

/* D1946 PMU registers (8-bit I2C regmap) */
#define D1946_BUCK0_VSEL		0x29
#define D1946_DWI_BUCK_CTRL		0x3b
#define D1946_DWI_BUCK0_EN		0x01U

/* D1946 Buck 0 DAC: 600 mV + 3.125 mV/step */
#define D1946_BUCK0_MIN_UV		600000U
#define D1946_BUCK0_STEP_UV		3125U
#define D1946_BUCK0_MIN_CODE		0x40U	/* 800 mV */
#define D1946_BUCK0_MAX_CODE		0xd0U	/* 1250 mV */

#define DWI_REFCLK_MHZ			24U
#define CPU_SLEW_DELAY_US		200U
#define POLL_TIMEOUT_US			2000U

/*
 * Base voltages of the fused CPU bins; each fuse step adds 25 mV.  The
 * S5L8940X bases are those of the K93 12H321 iBEC's CPU voltage decode;
 * iBoot's Buck 0 setting at handover (0x29) matches each chip's bases.
 */
struct apple_cpu_fuse_bases {
	unsigned int low_mv;
	unsigned int mid_mv;
	unsigned int high_mv;
};

static const struct apple_cpu_fuse_bases s5l8940x_fuse_bases = {
	.low_mv = 875, .mid_mv = 975, .high_mv = 1075,
};

static const struct apple_cpu_fuse_bases s5l8942x_fuse_bases = {
	.low_mv = 800, .mid_mv = 875, .high_mv = 975,
};

struct apple_cpu_opp {
	unsigned int freq_khz;
	u32 clk_cfg;
	unsigned int mv;
	u8 pmu_code;
};

struct apple_s5l8940x_cpufreq {
	struct device *dev;
	void __iomem *pmgr_cpu;
	void __iomem *dwi;
	void __iomem *fuse;
	struct i2c_client *pmu_client;
	struct regmap *pmu_regmap;

	struct mutex lock;
	struct apple_cpu_opp opps[APPLE_CPUFREQ_MAX_OPPS];
	struct cpufreq_frequency_table freq_table[APPLE_CPUFREQ_MAX_OPPS + 1];
	unsigned int num_opps;
	unsigned int cur_idx;
	unsigned int max_idx;
	u8 cur_code;
	u8 dwi_buck0_orig;
	bool dwi_ready;
	bool dwi_code_unknown;

	u32 dwi_nclk_div;
	u32 dwi_polarity;
	u32 dwi_lockout_us;
	u32 dwi_str_delay;
	struct notifier_block restart_nb;
	struct notifier_block panic_nb;
	bool notifiers_registered;
};

static struct apple_s5l8940x_cpufreq *g_cpufreq;

static bool dwi_voltage = true;

static u8 d1946_mv_to_code(unsigned int mv)
{
	unsigned int uv = mv * 1000U;
	unsigned int code;

	if (uv <= D1946_BUCK0_MIN_UV)
		return D1946_BUCK0_MIN_CODE;

	code = DIV_ROUND_UP(uv - D1946_BUCK0_MIN_UV, D1946_BUCK0_STEP_UV);
	return clamp_t(unsigned int, code, D1946_BUCK0_MIN_CODE, D1946_BUCK0_MAX_CODE);
}

static unsigned int d1946_code_to_mv(u8 code)
{
	return (D1946_BUCK0_MIN_UV + (unsigned int)code * D1946_BUCK0_STEP_UV) / 1000U;
}

static int apple_dwi_wait_idle(struct apple_s5l8940x_cpufreq *priv)
{
	u32 val;

	return readl_poll_timeout_atomic(priv->dwi + DWI_CTL, val,
					 !(val & DWI_CTL_BUSY), 1, POLL_TIMEOUT_US);
}

static int apple_dwi_send_buck0(struct apple_s5l8940x_cpufreq *priv, u8 code)
{
	int ret;

	ret = apple_dwi_wait_idle(priv);
	if (ret) {
		dev_err(priv->dev, "DWI busy before Buck 0 write (code 0x%02x)\n", code);
		return ret;
	}

	writel(DWI_CMD_BUCK0_BASE | code, priv->dwi + DWI_DATA);
	writel(DWI_CTL_SEND, priv->dwi + DWI_CTL);

	ret = apple_dwi_wait_idle(priv);
	if (ret) {
		priv->dwi_code_unknown = true;
		dev_err(priv->dev, "DWI timeout after Buck 0 write (code 0x%02x)\n", code);
		return ret;
	}

	priv->cur_code = code;
	priv->dwi_code_unknown = false;
	return 0;
}

static int apple_pmgr_set_cpu_clk(struct apple_s5l8940x_cpufreq *priv, u32 clk_cfg)
{
	u32 val;
	int ret;

	writel(clk_cfg, priv->pmgr_cpu);
	ret = readl_poll_timeout_atomic(priv->pmgr_cpu, val,
					!(val & PMGR_CPU_CLK_PENDING), 1, POLL_TIMEOUT_US);
	if (ret)
		dev_err(priv->dev, "PMGR CPU_CLK_CFG timeout (cfg 0x%08x, cur 0x%08x)\n",
			clk_cfg, val);
	return ret;
}

static int apple_s5l8940x_set_opp_locked(struct apple_s5l8940x_cpufreq *priv,
					 unsigned int index, bool use_dwi,
					 bool allow_recovery)
{
	const struct apple_cpu_opp *opp = &priv->opps[index];
	u8 target_code = use_dwi ? opp->pmu_code : priv->opps[priv->max_idx].pmu_code;
	u32 cur_cfg = readl(priv->pmgr_cpu);
	int ret;

	if (priv->dwi_ready && priv->dwi_code_unknown && !allow_recovery)
		return -EIO;

	/* Raise voltage before raising frequency (or confirm rail if unknown) */
	if (priv->dwi_ready && (priv->dwi_code_unknown || target_code > priv->cur_code)) {
		ret = apple_dwi_send_buck0(priv, target_code);
		if (ret)
			return ret;
		udelay(CPU_SLEW_DELAY_US);
	}

	if (cur_cfg != opp->clk_cfg) {
		ret = apple_pmgr_set_cpu_clk(priv, opp->clk_cfg);
		if (ret)
			return ret;
	}
	priv->cur_idx = index;

	/* Lower voltage after lowering frequency */
	if (priv->dwi_ready && target_code < priv->cur_code) {
		ret = apple_dwi_send_buck0(priv, target_code);
		if (ret)
			return ret;
	}

	return 0;
}

static int param_set_dwi_voltage(const char *val, const struct kernel_param *kp)
{
	struct apple_s5l8940x_cpufreq *priv;
	struct kernel_param pending = *kp;
	bool next;
	int ret;

	/* Parse privately so a failed transition leaves the policy retryable. */
	pending.arg = &next;
	ret = param_set_bool(val, &pending);
	if (ret || next == dwi_voltage)
		return ret;

	priv = g_cpufreq;
	if (!priv) {
		dwi_voltage = next;
		return 0;
	}

	mutex_lock(&priv->lock);
	if (priv->dwi_ready)
		ret = apple_s5l8940x_set_opp_locked(priv, priv->cur_idx, next, false);
	if (!ret)
		dwi_voltage = next;
	mutex_unlock(&priv->lock);

	return ret;
}

static const struct kernel_param_ops dwi_voltage_ops = {
	.set = param_set_dwi_voltage,
	.get = param_get_bool,
};
module_param_cb(dwi_voltage, &dwi_voltage_ops, &dwi_voltage, 0644);
MODULE_PARM_DESC(dwi_voltage,
		 "Scale CPU Buck 0 voltage per OPP via DWI (default: Y; N keeps DWI initialized in standby at max-OPP voltage)");

static unsigned int apple_s5l8940x_get_freq(unsigned int cpu)
{
	struct apple_s5l8940x_cpufreq *priv = g_cpufreq;
	u32 cfg;
	unsigned int i;

	if (!priv)
		return 0;

	cfg = readl(priv->pmgr_cpu) & ~PMGR_CPU_CLK_PENDING;
	for (i = 0; i < priv->num_opps; i++) {
		if (priv->opps[i].clk_cfg == cfg)
			return priv->opps[i].freq_khz;
	}

	return priv->opps[priv->max_idx].freq_khz;
}

static int apple_s5l8940x_target_index(struct cpufreq_policy *policy,
				       unsigned int index)
{
	struct apple_s5l8940x_cpufreq *priv = g_cpufreq;
	int ret;

	if (!priv || index >= priv->num_opps)
		return -EINVAL;

	mutex_lock(&priv->lock);
	ret = apple_s5l8940x_set_opp_locked(priv, index, dwi_voltage, false);
	mutex_unlock(&priv->lock);

	return ret;
}

static int apple_s5l8940x_cpu_init(struct cpufreq_policy *policy)
{
	struct apple_s5l8940x_cpufreq *priv = g_cpufreq;

	if (!priv)
		return -ENODEV;

	/* Both Cortex-A9 cores share a single PMGR clock and Buck 0 rail */
	cpumask_setall(policy->cpus);
	policy->freq_table = priv->freq_table;
	policy->cpuinfo.transition_latency = 250000; /* 250 us */

	return 0;
}

static struct cpufreq_driver apple_s5l8940x_cpufreq_driver = {
	.name = "apple-s5l-dvfs",
	.flags = CPUFREQ_NEED_INITIAL_FREQ_CHECK,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = apple_s5l8940x_target_index,
	.get = apple_s5l8940x_get_freq,
	.init = apple_s5l8940x_cpu_init,
	.attr = cpufreq_generic_attr,
};

static bool apple_decode_cpu_fuses(struct apple_s5l8940x_cpufreq *priv,
				   const struct apple_cpu_fuse_bases *bases,
				   unsigned int *mv_low,
				   unsigned int *mv_mid,
				   unsigned int *mv_high)
{
	u32 f0 = readl(priv->fuse + 0x0);
	u32 f1 = readl(priv->fuse + 0x4);
	u32 hi = (f0 >> 28) | (f1 << 4);
	u32 mid = (f0 >> 31) | (f1 << 1);

	if ((hi & 0x1ffU) == 0) {
		dev_warn(priv->dev,
			 "silicon fuses unprogrammed (0x%08x 0x%08x); DWI voltage scaling disabled\n",
			 f0, f1);
		return false;
	}

	*mv_low  = bases->low_mv + ((f1 >> 2) & 7U) * 25U;
	*mv_mid  = bases->mid_mv + (mid & 7U) * 25U;
	*mv_high = bases->high_mv + (hi & 7U) * 25U;

	if (*mv_low < 800U || *mv_low > *mv_high || *mv_high > 1250U) {
		dev_warn(priv->dev,
			 "unexpected fused CPU voltages (%u/%u/%u mV); DWI voltage scaling disabled\n",
			 *mv_low, *mv_mid, *mv_high);
		return false;
	}

	return true;
}

static int apple_dwi_init(struct apple_s5l8940x_cpufreq *priv)
{
	unsigned int boot_code = 0, dwi_ctrl = 0;
	u8 high_code;
	u32 ctl, cfg, str_delay_ticks, lockout_ticks;
	int ret;

	ctl = readl(priv->dwi + DWI_CTL);
	if (ctl == DWI_GATED_SENTINEL) {
		dev_warn(priv->dev, "DWI controller appears clock/power gated; running frequency-only\n");
		return -ENODEV;
	}

	ret = regmap_read(priv->pmu_regmap, D1946_BUCK0_VSEL, &boot_code);
	if (ret) {
		dev_warn(priv->dev, "failed to read D1946 Buck 0 VSEL: %d\n", ret);
		return ret;
	}
	ret = regmap_read(priv->pmu_regmap, D1946_DWI_BUCK_CTRL, &dwi_ctrl);
	if (ret) {
		dev_warn(priv->dev, "failed to read D1946 DWI_BUCK_CTRL: %d\n", ret);
		return ret;
	}
	priv->dwi_buck0_orig = dwi_ctrl & D1946_DWI_BUCK0_EN;

	/* Never undervolt the maximum frequency relative to iBoot's Buck 0 setting */
	high_code = priv->opps[priv->max_idx].pmu_code;
	if (boot_code >= D1946_BUCK0_MIN_CODE && boot_code <= D1946_BUCK0_MAX_CODE &&
	    boot_code > high_code) {
		dev_warn(priv->dev,
			 "clamping max OPP code from 0x%02x (%u mV) to iBoot 0x%02x (%u mV)\n",
			 high_code, d1946_code_to_mv(high_code),
			 boot_code, d1946_code_to_mv(boot_code));
		high_code = boot_code;
		priv->opps[priv->max_idx].pmu_code = high_code;
		priv->opps[priv->max_idx].mv = d1946_code_to_mv(high_code);
	}

	cfg = ((priv->dwi_nclk_div - 1U) << 16) | priv->dwi_polarity;
	str_delay_ticks = (priv->dwi_str_delay * DWI_REFCLK_MHZ) / priv->dwi_nclk_div;
	lockout_ticks = priv->dwi_lockout_us * DWI_REFCLK_MHZ;

	writel(cfg, priv->dwi + DWI_CFG);
	writel(str_delay_ticks, priv->dwi + DWI_STR_DELAY);
	writel(lockout_ticks, priv->dwi + DWI_LOCKOUT);
	writel(0, priv->dwi + DWI_DATA);
	writel(DWI_CTL_INIT, priv->dwi + DWI_CTL);

	ret = apple_dwi_wait_idle(priv);
	if (ret) {
		dev_warn(priv->dev, "DWI init handshake timed out\n");
		return ret;
	}

	/* Preload high-OPP code over DWI before switching D1946 Buck 0 to DWI */
	ret = apple_dwi_send_buck0(priv, high_code);
	if (ret)
		return ret;

	ret = regmap_update_bits(priv->pmu_regmap, D1946_DWI_BUCK_CTRL,
				 D1946_DWI_BUCK0_EN, D1946_DWI_BUCK0_EN);
	if (ret) {
		dev_warn(priv->dev, "failed to enable D1946 DWI Buck 0 control: %d\n", ret);
		return ret;
	}

	priv->dwi_ready = true;
	dev_info(priv->dev,
		 "DWI active (D1946 0x29=0x%02x %u mV, 0x3b=0x%02x->0x%02x)\n",
		 boot_code, d1946_code_to_mv(boot_code),
		 dwi_ctrl, dwi_ctrl | D1946_DWI_BUCK0_EN);
	return 0;
}

static void apple_dwi_restore_buck0(struct apple_s5l8940x_cpufreq *priv)
{
	int ret;

	if (!priv->dwi_ready || !priv->pmu_regmap)
		return;

	ret = regmap_update_bits(priv->pmu_regmap, D1946_DWI_BUCK_CTRL,
				 D1946_DWI_BUCK0_EN, priv->dwi_buck0_orig);
	if (ret)
		dev_warn(priv->dev,
			 "failed to restore D1946 DWI Buck 0 control: %d\n", ret);
	priv->dwi_ready = false;
}

static int apple_s5l8940x_cpufreq_emergency_voltage(struct notifier_block *nb,
						    unsigned long action, void *data);

static int apple_s5l8940x_cpufreq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct device_node *pmu_np;
	struct apple_s5l8940x_cpufreq *priv;
	struct resource *res;
	u32 cfgs[APPLE_CPUFREQ_MAX_OPPS];
	u32 freqs[APPLE_CPUFREQ_MAX_OPPS];
	unsigned int mv_low = 0, mv_mid = 0, mv_high = 0;
	bool fuses_valid = false;
	int n_cfgs, n_freqs, ret;
	unsigned int i;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	mutex_init(&priv->lock);

	/*
	 * Use devm_ioremap() on pmgr-cpu and fuse because their surrounding
	 * MMIO windows may be described by other DT nodes.
	 */
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "pmgr-cpu");
	if (!res)
		return dev_err_probe(dev, -EINVAL, "missing pmgr-cpu reg\n");
	priv->pmgr_cpu = devm_ioremap(dev, res->start, resource_size(res));
	if (!priv->pmgr_cpu)
		return -ENOMEM;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dwi");
	if (res) {
		priv->dwi = devm_ioremap(dev, res->start, resource_size(res));
		if (!priv->dwi)
			return -ENOMEM;
	}

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "fuse");
	if (res) {
		priv->fuse = devm_ioremap(dev, res->start, resource_size(res));
		if (!priv->fuse)
			return -ENOMEM;
	}

	n_cfgs = of_property_count_u32_elems(np, "apple,cpu-clk-cfgs");
	n_freqs = of_property_count_u32_elems(np, "apple,cpu-freqs-khz");
	if (n_cfgs <= 0 || n_cfgs != n_freqs || n_cfgs > APPLE_CPUFREQ_MAX_OPPS)
		return dev_err_probe(dev, -EINVAL,
				     "invalid apple,cpu-clk-cfgs/freqs-khz (%d/%d)\n",
				     n_cfgs, n_freqs);

	ret = of_property_read_u32_array(np, "apple,cpu-clk-cfgs", cfgs, n_cfgs);
	if (ret)
		return ret;
	ret = of_property_read_u32_array(np, "apple,cpu-freqs-khz", freqs, n_freqs);
	if (ret)
		return ret;

	priv->num_opps = n_cfgs;
	priv->max_idx = n_cfgs - 1;

	if (priv->fuse) {
		const struct apple_cpu_fuse_bases *bases = device_get_match_data(dev);

		if (bases)
			fuses_valid = apple_decode_cpu_fuses(priv, bases, &mv_low,
							     &mv_mid, &mv_high);
		else
			dev_warn(dev, "no fuse voltage bases for this SoC; DWI voltage scaling disabled\n");
	}

	for (i = 0; i < priv->num_opps; i++) {
		unsigned int mv = 0;

		priv->opps[i].freq_khz = freqs[i];
		priv->opps[i].clk_cfg = cfgs[i];
		if (fuses_valid) {
			if (i == 0)
				mv = mv_low;
			else if (i == priv->max_idx)
				mv = mv_high;
			else
				mv = mv_mid;
			priv->opps[i].mv = mv;
			priv->opps[i].pmu_code = d1946_mv_to_code(mv);
		}
		priv->freq_table[i].driver_data = i;
		priv->freq_table[i].frequency = freqs[i];
	}
	priv->freq_table[priv->num_opps].frequency = CPUFREQ_TABLE_END;

	/* Resolve current OPP from PMGR */
	priv->cur_idx = priv->max_idx;
	{
		u32 cur_cfg = readl(priv->pmgr_cpu) & ~PMGR_CPU_CLK_PENDING;

		for (i = 0; i < priv->num_opps; i++) {
			if (priv->opps[i].clk_cfg == cur_cfg) {
				priv->cur_idx = i;
				break;
			}
		}
	}

	/* Optional DWI + D1946 PMU voltage scaling */
	priv->dwi_nclk_div = 1;
	priv->dwi_polarity = 1;
	priv->dwi_lockout_us = 5;
	priv->dwi_str_delay = 8000;
	of_property_read_u32(np, "apple,dwi-nclk-div", &priv->dwi_nclk_div);
	of_property_read_u32(np, "apple,dwi-polarity", &priv->dwi_polarity);
	of_property_read_u32(np, "apple,dwi-lockout-us", &priv->dwi_lockout_us);
	of_property_read_u32(np, "apple,dwi-str-delay", &priv->dwi_str_delay);
	if (!priv->dwi_nclk_div)
		priv->dwi_nclk_div = 1;

	pmu_np = of_parse_phandle(np, "apple,pmu", 0);
	if (pmu_np && priv->dwi && fuses_valid) {
		struct i2c_client *client = of_find_i2c_device_by_node(pmu_np);
		struct apple_pmu_i2c *pmu;

		of_node_put(pmu_np);
		if (!client)
			return -EPROBE_DEFER;

		pmu = i2c_get_clientdata(client);
		if (!pmu || !pmu->regmap) {
			put_device(&client->dev);
			return -EPROBE_DEFER;
		}

		priv->pmu_client = client;
		priv->pmu_regmap = pmu->regmap;
		ret = apple_dwi_init(priv);
		if (ret)
			dev_warn(dev, "DWI init failed (%d); continuing frequency-only\n", ret);
	} else if (pmu_np) {
		of_node_put(pmu_np);
	}

	g_cpufreq = priv;
	platform_set_drvdata(pdev, priv);

	ret = cpufreq_register_driver(&apple_s5l8940x_cpufreq_driver);
	if (ret) {
		g_cpufreq = NULL;
		mutex_lock(&priv->lock);
		apple_dwi_restore_buck0(priv);
		mutex_unlock(&priv->lock);
		if (priv->pmu_client)
			put_device(&priv->pmu_client->dev);
		return dev_err_probe(dev, ret, "failed to register cpufreq driver\n");
	}

	if (priv->dwi_ready) {
		priv->restart_nb.notifier_call = apple_s5l8940x_cpufreq_emergency_voltage;
		priv->restart_nb.priority = 255;
		priv->panic_nb.notifier_call = apple_s5l8940x_cpufreq_emergency_voltage;
		priv->panic_nb.priority = 255;
		register_restart_handler(&priv->restart_nb);
		atomic_notifier_chain_register(&panic_notifier_list, &priv->panic_nb);
		priv->notifiers_registered = true;
	}

	dev_info(dev, "registered %u OPPs (%u..%u MHz), voltages %u/%u mV, DWI %s\n",
		 priv->num_opps,
		 priv->opps[0].freq_khz / 1000U,
		 priv->opps[priv->max_idx].freq_khz / 1000U,
		 priv->opps[0].mv,
		 priv->opps[priv->max_idx].mv,
		 priv->dwi_ready ? (dwi_voltage ? "enabled" : "standby") : "disabled");

	return 0;
}

static int apple_s5l8940x_cpufreq_emergency_voltage(struct notifier_block *nb,
						    unsigned long action, void *data)
{
	struct apple_s5l8940x_cpufreq *priv = g_cpufreq;

	if (priv && priv->dwi_ready) {
		/*
		 * Atomic-safe best effort on panic / emergency_restart (which
		 * bypass .shutdown): bump VDD_CPU back to max OPP voltage so
		 * reset/bootrom never starts with the rail left at 900 mV.
		 */
		if (apple_dwi_send_buck0(priv, priv->opps[priv->max_idx].pmu_code) == 0)
			udelay(CPU_SLEW_DELAY_US);
	}
	return NOTIFY_DONE;
}

static void apple_s5l8940x_cpufreq_restore_boot(struct apple_s5l8940x_cpufreq *priv)
{
	int ret;

	if (!priv)
		return;

	mutex_lock(&priv->lock);
	ret = apple_s5l8940x_set_opp_locked(priv, priv->max_idx, false, true);
	if (ret) {
		dev_warn(priv->dev,
			 "failed to restore max OPP before shutdown/remove: %d\n",
			 ret);
		if (priv->dwi_buck0_orig == 0) {
			/*
			 * Returning Buck 0 to I2C restores iBoot's unmodified
			 * VSEL register (safe for all OPPs).
			 */
			apple_dwi_restore_buck0(priv);
			udelay(CPU_SLEW_DELAY_US);
		}
	} else {
		apple_dwi_restore_buck0(priv);
	}
	mutex_unlock(&priv->lock);
}

static void apple_s5l8940x_cpufreq_shutdown(struct platform_device *pdev)
{
	apple_s5l8940x_cpufreq_restore_boot(platform_get_drvdata(pdev));
}

static void apple_s5l8940x_cpufreq_remove(struct platform_device *pdev)
{
	struct apple_s5l8940x_cpufreq *priv = platform_get_drvdata(pdev);

	if (priv->notifiers_registered) {
		atomic_notifier_chain_unregister(&panic_notifier_list, &priv->panic_nb);
		unregister_restart_handler(&priv->restart_nb);
		priv->notifiers_registered = false;
	}
	cpufreq_unregister_driver(&apple_s5l8940x_cpufreq_driver);
	apple_s5l8940x_cpufreq_restore_boot(priv);
	g_cpufreq = NULL;
	if (priv->pmu_client)
		put_device(&priv->pmu_client->dev);
}

static const struct of_device_id apple_s5l8940x_cpufreq_of_match[] = {
	{ .compatible = "apple,s5l8942x-cpufreq", .data = &s5l8942x_fuse_bases },
	{ .compatible = "apple,s5l8940x-cpufreq", .data = &s5l8940x_fuse_bases },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_s5l8940x_cpufreq_of_match);

static struct platform_driver apple_s5l8940x_cpufreq_platdrv = {
	.probe = apple_s5l8940x_cpufreq_probe,
	.remove = apple_s5l8940x_cpufreq_remove,
	.shutdown = apple_s5l8940x_cpufreq_shutdown,
	.driver = {
		.name = "apple-s5l8940x-cpufreq",
		.of_match_table = apple_s5l8940x_cpufreq_of_match,
	},
};
module_platform_driver(apple_s5l8940x_cpufreq_platdrv);

MODULE_DESCRIPTION("Apple S5L8940X/S5L8942X CPU frequency and DWI voltage scaling driver");
MODULE_LICENSE("GPL");
