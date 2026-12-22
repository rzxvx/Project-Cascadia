// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple S5L8955X (A6X) on-die temperature sensors -> thermal zones.
 *
 * Two sensors ("PMGR SOC Die Temp Sensor0/1", ADT compatible
 * tempsensor,s5l8945x) share one register window at 0x3f10c000; sensor N is
 * at offset N * 0x40:
 *
 *   +0x00 CTL0   bit 0 = run.  iBoot leaves it clear (0x000184f0).
 *   +0x04 CTL1, +0x08 CTL2   configuration, left as iBoot set it
 *   +0x0c fuse calibration word (not used by iOS' conversion either)
 *   +0x10 last sample          raw
 *   +0x14 max (high half) / min (low half) raw since start
 *   +0x18 running sum of samples (32 bit, wraps)
 *   +0x1c running sample count   (32 bit, wraps)
 *
 * Raw samples are in 1/64 degree C: iOS' AppleEmbeddedTempSensor logs
 * raw * 100 * 0.015625 as centi-degrees, and the value tracks load on this
 * device (about 41 C idle at 595 MHz, +1 C under a two-core load).
 *
 * The sample rate is about 1 kHz, so the temperature reported to the thermal
 * core is the average over the interval since the previous read (sum and
 * count deltas), which is stable and immune to single-sample noise.
 */
#include <linux/err.h>
#include <linux/io.h>
#include <linux/init.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>

#define TS_CTL0		0x00
#define  TS_CTL0_RUN	BIT(0)
#define TS_LAST		0x10
#define TS_SUM		0x18
#define TS_CNT		0x1c

#define TS_STRIDE	0x40
#define TS_NSENSORS	2

/* Fewer samples than this (about 16 ms) is too little to average. */
#define TS_MIN_SAMPLES	16
/* Beyond this the 32 bit sum may have wrapped more than once: use LAST. */
#define TS_MAX_SAMPLES	1000000

/* Anything outside this is a broken reading, not a temperature. */
#define TS_MIN_MC	(-40000)
#define TS_MAX_MC	150000

struct apple_ts;

struct apple_ts_sensor {
	struct apple_ts *ts;
	void __iomem *base;
	struct mutex lock;
	u32 last_sum;
	u32 last_cnt;
	bool primed;
	int last_mc;
	bool have_last;
};

struct apple_ts {
	struct apple_ts_sensor s[TS_NSENSORS];
};

static int apple_ts_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct apple_ts_sensor *s = thermal_zone_device_priv(tz);
	u32 sum, cnt, dsum, dcnt;
	int mc, ret = 0;

	mutex_lock(&s->lock);

	/* Something (suspend, a reset of the block) stopped it: restart. */
	if (!(readl(s->base + TS_CTL0) & TS_CTL0_RUN)) {
		writel(readl(s->base + TS_CTL0) | TS_CTL0_RUN, s->base + TS_CTL0);
		s->primed = false;
		ret = -EAGAIN;
		goto out;
	}

	sum = readl(s->base + TS_SUM);
	cnt = readl(s->base + TS_CNT);

	if (!s->primed) {
		s->last_sum = sum;
		s->last_cnt = cnt;
		s->primed = true;
		if (!cnt) {
			ret = -EAGAIN;
			goto out;
		}
		/* First read: the average since the sensor started. */
		dsum = sum;
		dcnt = cnt;
	} else {
		dsum = sum - s->last_sum;
		dcnt = cnt - s->last_cnt;
		if (dcnt < TS_MIN_SAMPLES) {
			if (!s->have_last) {
				ret = -EAGAIN;
				goto out;
			}
			*temp = s->last_mc;
			goto out;
		}
		s->last_sum = sum;
		s->last_cnt = cnt;
	}

	if (dcnt > TS_MAX_SAMPLES)
		mc = (int)(((s64)readl(s->base + TS_LAST) * 1000) >> 6);
	else
		mc = (int)(div_u64((u64)dsum * 1000, dcnt) >> 6);

	if (mc < TS_MIN_MC || mc > TS_MAX_MC) {
		ret = -EIO;
		goto out;
	}
	s->last_mc = mc;
	s->have_last = true;
	*temp = mc;
out:
	mutex_unlock(&s->lock);
	return ret;
}

static const struct thermal_zone_device_ops apple_ts_ops = {
	.get_temp = apple_ts_get_temp,
};

static int apple_ts_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_ts *ts;
	void __iomem *base;
	int i, registered = 0;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	for (i = 0; i < TS_NSENSORS; i++) {
		struct apple_ts_sensor *s = &ts->s[i];
		struct thermal_zone_device *tz;

		s->ts = ts;
		s->base = base + i * TS_STRIDE;
		mutex_init(&s->lock);
		writel(readl(s->base + TS_CTL0) | TS_CTL0_RUN, s->base + TS_CTL0);

		tz = devm_thermal_of_zone_register(dev, i, s, &apple_ts_ops);
		if (IS_ERR(tz)) {
			dev_warn(dev, "sensor %d: no thermal zone (%ld)\n", i,
				 PTR_ERR(tz));
			continue;
		}
		registered++;
	}
	dev_info(dev, "%d thermal zone(s) registered\n", registered);
	return registered ? 0 : -ENODEV;
}

static const struct of_device_id apple_ts_of_match[] = {
	{ .compatible = "apple,s5l8955x-tempsensor" },
	{ }
};

static struct platform_driver apple_ts_driver = {
	.probe = apple_ts_probe,
	.driver = {
		.name = "apple-s5l-tempsensor",
		.of_match_table = apple_ts_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(apple_ts_driver);
