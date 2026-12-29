// SPDX-License-Identifier: GPL-2.0
/*
 * The USB input current limit of the A5/A6X iPads' PMU: register 0x3d on the
 * iPad mini 1's D1946, 0x42 on the iPad 4's D2018 (at the end of this comment).
 *
 * iBEC hands over with 0x3d at 0x02, about 100 mA, and nothing in Linux used
 * to raise it, so the iPad drained on any cable -- measured -386 mA on a
 * host port and -388 mA on a wall charger that charges iOS at +1082 mA.
 * The charger itself is already on: 0x3f and the temperature bands
 * 0x4b..0x53 are left as iBoot set them, and so is the input-suspend pair
 * 0x1b bit 2 / 0x1c bit 7.  This driver only moves the input limit, the
 * way iBEC's own apply step does it (0x9ff0c540 in the 12H321 iBEC):
 *
 *   code = (8 * mA - 600) / 100, then iBEC's correction: below 0x49 as is,
 *   0x49..0x4a -> 0x48, 0x4b..0x6e -> -2, 0x6f..0x72 -> 0x6e, 0x73 and up
 *   -> -4; under 100 mA it is 0x02, and nothing goes above 2100 mA.
 *
 *   Upwards it ramps, 8 codes every 10 ms.  If 0x3d then reads back 0x02
 *   the PMU has dropped the limit itself because VBUS sagged; iBEC and
 *   iOS (AppleD1946PMUPowerSource::handleInterrupt) both treat that as
 *   "this source cannot give more" and back off 8 codes.  So does this.
 *
 * Online is 0x0a bit 6: 0x6b plugged, 0x03 or 0x23 not, the same for a host
 * port and a charger -- telling those apart takes the D+/D- measurement on
 * the PMU's ADC that iBEC makes, which is not here.  Until it is, the
 * target is 1000 mA (Cascadia's choice: iBEC's for a charger it does not
 * know; a Mac's USB-C port gave it with no sag, +752 mA into the battery
 * against +253 at 500), and a source that cannot give it sags: the limit
 * then stays 8 codes under where it sagged until the cable comes out (a
 * cable out and in again within the 1 s poll looks like a sag: 900 mA until
 * the next time).  More
 * has to be asked for by hand: raise max_input_ma, then write
 * input_current_limit.
 *
 * The rules this file keeps:
 *  - The limit (0x3d or 0x42) is the only register it writes.
 *    pmu_chg_write() refuses any other.  It never reads 0x01..0x09: those clear on read.
 *  - It writes nothing until armed (module parameter, default off); until
 *    then it logs what it would do.  Disarming puts back the value it found
 *    at probe.
 *  - Above 45 C on the battery gauge it drops to 100 mA, and stays there
 *    until below 40 C. Missing/failed temperature also selects this fallback.
 *    iBEC's charge table ends at 45 C. This is derating, not charge inhibition.
 *
 * The D2018 (iPad 4, P103AP) is the same scheme with the registers moved: the
 * limit is 0x42, VBUS is 0x0b bit 6.  From the 12H321 P103 iBEC: the apply step
 * is 0xbff0cf60 and the sag check 0xbff0d270 ("limiting USB input current to
 * %d mA").  The code before correction, the ramp and the 0x02 sag value are the
 * D1946's; the correction depends on the chip revision in register 0x00.  The
 * same apply step also writes 0x1f and the charge current 0x44; Linux finds
 * those at 0x00 and 0x3f (its maximum), and they are left alone.
 */
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>
#include <linux/apple-pmu-i2c.h>

#define PMU_REVISION		0x00	/* D2018: selects the code correction */
#define PMU_STATUS_VBUS		BIT(6)	/* in the variant's status register */

#define ILIM_MIN_CODE		0x02	/* < 100 mA; also the PMU's own sag value */
#define ILIM_STEP		8	/* codes per ramp step, 100 mA */
#define ILIM_STEP_MS		10
#define ILIM_HARD_MAX_MA	2100
#define ILIM_DEFAULT_MA		1000

#define POLL_MS			1000
#define HOT_DECI_C		450
#define COOL_DECI_C		400

static bool armed;
module_param(armed, bool, 0644);
MODULE_PARM_DESC(armed, "write the input limit (default off: log only)");

static int max_input_ma = ILIM_DEFAULT_MA;
module_param(max_input_ma, int, 0644);
MODULE_PARM_DESC(max_input_ma, "ceiling for input_current_limit, 100..2100 mA (default 1000)");

struct pmu_chg_variant {
	u8 status;			/* PMU_STATUS_VBUS is here */
	u8 ilim;			/* the only register written */
	bool d2018;			/* the D2018's code correction */
};

struct pmu_chg {
	const struct pmu_chg_variant *v;
	u8 rev;				/* PMU_REVISION, D2018 only */
	struct device *dev;
	struct regmap *map;
	struct power_supply *psy;
	struct delayed_work work;
	struct mutex lock;		/* everything below */
	unsigned int req_ma;		/* asked for: default or input_current_limit */
	u8 probe_code;			/* the limit as iBEC left it */
	u8 last_written;		/* 0 = nothing written while online */
	u8 ceiling;			/* after a sag, until unplugged; 0xff = none */
	bool online;
	bool was_armed;
	bool hot;
	u8 logged_code;			/* last "would set" logged, to say it once */
};

/* The P103 iBEC's correction by chip revision, 0xbff0d00c..0xbff0d07a */
static u8 pmu_chg_d2018_correct(u8 rev, unsigned int code)
{
	unsigned int lo = rev & 0x0f, hi = rev & 0xf0;

	if (lo == 8 || (lo == 9 && hi <= 0x30)) {
		if (code >= 0xaa)
			return code - 8;
		if (code >= 0x72)
			return code - 6;
		if (code >= 0x4a)
			return code - 2;
	} else if (lo >= 9 && rev >= 0x40) {
		if (code >= 0x72)
			return code + 3;
		if (code >= 0x36)
			return code + 2;
		if (code >= 0x16)
			return code + 1;
		/* iBEC goes to 0x01 here; 0x02 stays the least this driver sets */
		return max_t(unsigned int, code - 1, ILIM_MIN_CODE);
	}
	return code;
}

/* iBEC's encoding, 0x9ff0c618..0x9ff0c662 (D1946) */
static u8 pmu_chg_ma_to_code(struct pmu_chg *c, unsigned int ma)
{
	unsigned int code;

	ma = min_t(unsigned int, ma, ILIM_HARD_MAX_MA);
	if (ma < 100)
		return ILIM_MIN_CODE;
	code = (8 * ma - 600) / 100;
	if (c->v->d2018)
		return pmu_chg_d2018_correct(c->rev, code);
	if (code >= 0x73)
		return code - 4;
	if (code > 0x6e)
		return 0x6e;
	if (code >= 0x4b)
		return code - 2;
	if (code > 0x48)
		return 0x48;
	return code;
}

/* The nominal current of a code, for the log only. */
static unsigned int pmu_chg_code_to_ma(u8 code)
{
	return code <= ILIM_MIN_CODE ? 100 : (code * 100 + 600) / 8;
}

static int pmu_chg_write(struct pmu_chg *c, unsigned int reg, u8 val)
{
	int ret;

	if (reg != c->v->ilim) {
		dev_err(c->dev, "refusing PMU write 0x%02x = 0x%02x: only 0x%02x is ours\n",
			reg, val, c->v->ilim);
		return -EPERM;
	}
	ret = regmap_write(c->map, reg, val);
	if (!ret)
		c->last_written = val;
	return ret;
}

static int pmu_chg_read(struct pmu_chg *c, unsigned int reg, u8 *val)
{
	unsigned int v;
	int ret = regmap_read(c->map, reg, &v);

	if (!ret)
		*val = v;
	return ret;
}

static void pmu_chg_sagged(struct pmu_chg *c, u8 at)
{
	c->ceiling = max_t(int, ILIM_MIN_CODE, at - ILIM_STEP);
	dev_warn(c->dev, "VBUS sagged at 0x%02x: limiting USB input current to %u mA until unplugged\n",
		 at, pmu_chg_code_to_ma(c->ceiling));
}

/* Ramp the limit from cur up to target, 8 codes every 10 ms, watching for a sag. */
static void pmu_chg_ramp(struct pmu_chg *c, u8 cur, u8 target)
{
	while (cur < target) {
		u8 next = min_t(int, cur + ILIM_STEP, target), rb;

		if (pmu_chg_write(c, c->v->ilim, next))
			return;
		msleep(ILIM_STEP_MS);
		if (pmu_chg_read(c, c->v->ilim, &rb))
			return;
		if (rb == ILIM_MIN_CODE && next > ILIM_MIN_CODE) {
			pmu_chg_sagged(c, next);
			if (c->ceiling < next)
				pmu_chg_write(c, c->v->ilim, c->ceiling);
			return;
		}
		if (rb != next) {
			dev_warn(c->dev, "0x%02x reads 0x%02x after writing 0x%02x; stopping the ramp\n",
				 c->v->ilim, rb, next);
			return;
		}
		cur = rb;
	}
}

static bool pmu_chg_battery_hot(struct pmu_chg *c)
{
	union power_supply_propval t;
	struct power_supply *bat = power_supply_get_by_name("battery");

	if (!bat) {
		c->hot = true;
		return true;
	}
	if (power_supply_get_property(bat, POWER_SUPPLY_PROP_TEMP, &t)) {
		/* Missing temperature is not permission to raise the input limit.
		 * Keep the existing hysteresis before accepting a cool sample again.
		 * The minimum input profile is derating, not proven charge cutoff.
		 */
		c->hot = true;
	} else {
		if (!c->hot && t.intval > HOT_DECI_C) {
			c->hot = true;
			dev_warn(c->dev, "battery at %d.%d C: input limited to 100 mA\n",
				 t.intval / 10, t.intval % 10);
		} else if (c->hot && t.intval < COOL_DECI_C) {
			c->hot = false;
			dev_info(c->dev, "battery back to %d.%d C\n", t.intval / 10, t.intval % 10);
		}
	}
	power_supply_put(bat);
	return c->hot;
}

static u8 pmu_chg_target(struct pmu_chg *c)
{
	unsigned int ma = min_t(unsigned int, c->req_ma,
				clamp(READ_ONCE(max_input_ma), 100, ILIM_HARD_MAX_MA));
	u8 code = pmu_chg_ma_to_code(c, ma);

	if (c->ceiling != 0xff)
		code = min(code, c->ceiling);
	if (pmu_chg_battery_hot(c))
		code = ILIM_MIN_CODE;
	return code;
}

static void pmu_chg_work(struct work_struct *w)
{
	struct pmu_chg *c = container_of(to_delayed_work(w), struct pmu_chg, work);
	bool is_armed = READ_ONCE(armed), online, changed = false;
	u8 st, cur, target;

	mutex_lock(&c->lock);
	if (c->was_armed && !is_armed) {
		if (pmu_chg_write(c, c->v->ilim, c->probe_code))
			goto out; /* Leave restoration pending for the next poll. */
		dev_info(c->dev, "disarmed: 0x%02x back to 0x%02x\n", c->v->ilim, c->probe_code);
		c->last_written = 0;
		c->logged_code = 0;
		c->was_armed = false;
		goto out;
	}
	if (pmu_chg_read(c, c->v->status, &st) || pmu_chg_read(c, c->v->ilim, &cur))
		goto out;
	online = st & PMU_STATUS_VBUS;
	changed = online != c->online;
	c->online = online;
	if (changed) {
		/* a source's sag is that source's: a new cable starts afresh */
		c->ceiling = 0xff;
		if (online)
			c->last_written = 0;	/* a new session: a low limit now is not a sag */
	}

	if (!online)
		goto out;

	target = pmu_chg_target(c);
	if (!is_armed) {
		if (cur != target && target != c->logged_code) {
			dev_info(c->dev, "disarmed: would set 0x%02x 0x%02x -> 0x%02x (%u mA)\n",
				 c->v->ilim, cur, target, pmu_chg_code_to_ma(target));
			c->logged_code = target;
		}
		goto out;
	}
	c->was_armed = true;

	/* steady state: the PMU dropped what we set, so the source sagged */
	if (cur == ILIM_MIN_CODE && c->last_written > ILIM_MIN_CODE) {
		pmu_chg_sagged(c, c->last_written);
		target = min(target, c->ceiling);
	}
	if (cur < target)
		pmu_chg_ramp(c, cur, target);
	else if (cur > target)
		pmu_chg_write(c, c->v->ilim, target);
out:
	mutex_unlock(&c->lock);
	if (changed)
		power_supply_changed(c->psy);
	schedule_delayed_work(&c->work, msecs_to_jiffies(POLL_MS));
}

static int pmu_chg_get(struct power_supply *psy, enum power_supply_property psp,
		       union power_supply_propval *val)
{
	struct pmu_chg *c = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = c->online;
		return 0;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = c->req_ma * 1000;
		return 0;
	default:
		return -EINVAL;
	}
}

static int pmu_chg_set(struct power_supply *psy, enum power_supply_property psp,
		       const union power_supply_propval *val)
{
	struct pmu_chg *c = power_supply_get_drvdata(psy);
	int ma = val->intval / 1000;

	if (psp != POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT)
		return -EINVAL;
	if (ma < 100 || ma > clamp(READ_ONCE(max_input_ma), 100, ILIM_HARD_MAX_MA))
		return -ERANGE;
	mutex_lock(&c->lock);
	c->req_ma = ma;
	c->logged_code = 0;
	mutex_unlock(&c->lock);
	mod_delayed_work(system_wq, &c->work, 0);
	return 0;
}

static int pmu_chg_writeable(struct power_supply *psy, enum power_supply_property psp)
{
	return psp == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT;
}

static enum power_supply_property pmu_chg_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
};

static char *pmu_chg_supplied_to[] = { "battery" };

static const struct power_supply_desc pmu_chg_desc = {
	.name = "apple-pmu-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = pmu_chg_props,
	.num_properties = ARRAY_SIZE(pmu_chg_props),
	.get_property = pmu_chg_get,
	.set_property = pmu_chg_set,
	.property_is_writeable = pmu_chg_writeable,
};

static int pmu_chg_probe(struct platform_device *pdev)
{
	struct apple_pmu_i2c *pmu = dev_get_drvdata(pdev->dev.parent);
	struct power_supply_config cfg = {};
	struct pmu_chg *c;
	u8 st;
	int ret;

	c = devm_kzalloc(&pdev->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = &pdev->dev;
	c->map = pmu->regmap;
	c->v = of_device_get_match_data(&pdev->dev);
	if (!c->v)
		return -ENODEV;
	c->req_ma = ILIM_DEFAULT_MA;
	c->ceiling = 0xff;
	mutex_init(&c->lock);

	if (c->v->d2018 && pmu_chg_read(c, PMU_REVISION, &c->rev))
		return -EIO;
	if (pmu_chg_read(c, c->v->ilim, &c->probe_code) || pmu_chg_read(c, c->v->status, &st))
		return -EIO;
	c->online = st & PMU_STATUS_VBUS;

	cfg.drv_data = c;
	cfg.of_node = pdev->dev.of_node;
	cfg.supplied_to = pmu_chg_supplied_to;
	cfg.num_supplicants = ARRAY_SIZE(pmu_chg_supplied_to);
	c->psy = devm_power_supply_register(&pdev->dev, &pmu_chg_desc, &cfg);
	if (IS_ERR(c->psy))
		return PTR_ERR(c->psy);
	platform_set_drvdata(pdev, c);

	ret = devm_delayed_work_autocancel(&pdev->dev, &c->work, pmu_chg_work);
	if (ret)
		return ret;
	schedule_delayed_work(&c->work, msecs_to_jiffies(POLL_MS));
	dev_info(&pdev->dev, "0x%02x = 0x%02x (%u mA) at probe, VBUS %s, %s\n",
		 c->v->ilim, c->probe_code, pmu_chg_code_to_ma(c->probe_code),
		 c->online ? "on" : "off", armed ? "armed" : "disarmed (log only)");
	return 0;
}

static const struct pmu_chg_variant pmu_chg_d1946 = { .status = 0x0a, .ilim = 0x3d };
static const struct pmu_chg_variant pmu_chg_d2018 = { .status = 0x0b, .ilim = 0x42, .d2018 = true };

static const struct of_device_id pmu_chg_of_match[] = {
	{ .compatible = "apple,pmu-d1946-charger", .data = &pmu_chg_d1946 },
	{ .compatible = "apple,pmu-d2018-charger", .data = &pmu_chg_d2018 },
	{ }
};
MODULE_DEVICE_TABLE(of, pmu_chg_of_match);

static struct platform_driver pmu_chg_driver = {
	.probe = pmu_chg_probe,
	.driver = {
		.name = "apple-pmu-charger",
		.of_match_table = pmu_chg_of_match,
	},
};
module_platform_driver(pmu_chg_driver);

MODULE_DESCRIPTION("Apple D1946/D2018 PMU USB input current limit");
MODULE_LICENSE("GPL");
