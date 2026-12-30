/*
 * Driver for I2C-based PMUs found on mobile devices with S5L8940X (Apple A5) SoCs.
 *
 * Copyright (C) 2020 Corellium LLC
 */

#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/of_device.h>
#include <linux/regmap.h>
#include <linux/reboot.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/sysfs.h>
#include <linux/timekeeping.h>
#include <linux/unaligned.h>
#include <linux/gpio/driver.h>
#include <linux/input.h>
#include <linux/apple-pmu-i2c.h>

struct apple_pmu_i2c_info {
    unsigned reg_bits, val_bits;
    unsigned gpio_cfg;      /* GPIO n's configuration register: gpio_cfg + n */
};

static const struct apple_pmu_i2c_info apple_pmu_i2c_d2333_info = { .reg_bits = 16, .val_bits = 8 };
static const struct apple_pmu_i2c_info apple_pmu_i2c_chestnut_info = { .reg_bits = 8, .val_bits = 8 };
/*
 * The PMU on this board is a D1946 -- the ADT node is "pmu,d1946" and the only
 * PMU driver in the 12H321 cache is AppleD1946PMU -- and it takes an 8-bit
 * register address, not 16.  iBoot settles it: its PMU register write (iBEC
 * 2261.30.37, 0xbe6c) builds a two-byte buffer of [reg, value] and calls
 * i2c_write with txlen 2 to address 0x78, and the read beside it uses txlen 1.
 *
 * We had this node on the d2333 profile, so every access sent two address
 * bytes.  Asking for "register 0x020c" put 0x02 on the bus as the register
 * number and 0x0c as data -- which is why every register in 0x00..0xff read
 * back the same byte and why none of the rail writes ever stuck.
 *
 * It also explains the kernelcache offsets, which are all single-byte:
 * _setGPIOFunction uses gpio + 0x61, _setLDO uses ldo + 0x2f with a shared
 * enable at 0x7c.  And it means the ADT's 0x020c and 0x0213 are not addresses
 * at all but flags 0x02 plus an index -- LDO 12 and LDO 19, both inside
 * _setLDO's bounds check of 0x16.
 */
static const struct apple_pmu_i2c_info apple_pmu_i2c_d1946_info = {
    .reg_bits = 8, .val_bits = 8, .gpio_cfg = 0x61,
};
/*
 * The iPad 3's D1974 (ADT "pmu,d1974") takes the same 8-bit addressing and
 * the same GPIO configuration bits, but its GPIO n is at 0x64 + n: the
 * Wi-Fi's REG_ON (GPIO 3) is 0x67, the Bluetooth reset (GPIO 2) 0x66, the
 * touch clock (GPIO 0) 0x64.  Only the GPIOs are taken from here; the
 * D1946's power-off is not checked against this chip.
 */
static const struct apple_pmu_i2c_info apple_pmu_i2c_d1974_info = {
    .reg_bits = 8, .val_bits = 8, .gpio_cfg = 0x64,
};
/*
 * Power-off, the way AppleD1946PMU::_shutdownGated does it (kernelcache
 * 12H321, 0x80ecec80; vtable slot 0x3a4).  In order:
 *
 *   0xd2 = 0                  the backlight's strings off
 *   read 0x01..0x09           the event registers, which clears them, so
 *                             a stale event does not wake it at once
 *   0x12..0x1a = mask table   the events allowed to wake it: iOS's table
 *   0x5b = 0x01               no RTC wake alarm (0x41 with one)
 *   0xa1 = 0
 *   0xaf &= ~0xd0             flags for iBoot; a restart sets 0x90 instead
 *   0x61..0x72: bit 1 off     wake off on every PMU GPIO configured as an
 *                             input (config >= 0x60) -- "cannot turn off GPIO
 *                             wakes" is iOS's message when this fails
 *   0x1b |= 1                 "pmu go stdby": the PMU drops every rail
 *
 * Read on this iPad under Linux before any of it: the masks all 0x00, 0x5b
 * 0x03, 0xaf 0x40, 0x1b 0x00.  iOS's other branch, an external shutdown
 * function, needs function-external_shutdown in the ADT, which P105's PMU
 * does not have.  Hold starts the iPad again, into iOS.
 *
 * All of it but the last write runs in the power-off prepare stage, where
 * regmap may still sleep; the last one runs with interrupts off, straight
 * through the I2C adapter's atomic transfer.
 */
#define D1946_EVENTS        0x01
#define D1946_EVENT_MASKS   0x12
#define D1946_NEVENTS       9
#define D1946_STANDBY       0x1b
#define D1946_ALARM_CTRL    0x5b
#define D1946_GPIO_CFG      0x61
#define D1946_NGPIO         18
#define D1946_GPIO_WAKE     0x02
#define D1946_REG_A1        0xa1
#define D1946_BOOT_FLAGS    0xaf
#define D1946_WLED_ENABLE   0xd2

static const u8 d1946_off_masks[D1946_NEVENTS] = {
    0x88, 0xff, 0xff, 0xff, 0xff, 0xff, 0xae, 0xff, 0xff,
};

static int apple_pmu_d1946_power_off_prepare(struct sys_off_data *data)
{
    struct regmap *map = ((struct apple_pmu_i2c *)data->cb_data)->regmap;
    unsigned int i, v;

    regmap_write(map, D1946_WLED_ENABLE, 0);
    for (i = 0; i < D1946_NEVENTS; i++)
        regmap_read(map, D1946_EVENTS + i, &v);
    for (i = 0; i < D1946_NEVENTS; i++)
        regmap_write(map, D1946_EVENT_MASKS + i, d1946_off_masks[i]);
    regmap_write(map, D1946_ALARM_CTRL, 0x01);
    regmap_write(map, D1946_REG_A1, 0);
    regmap_update_bits(map, D1946_BOOT_FLAGS, 0xd0, 0);
    for (i = 0; i < D1946_NGPIO; i++)
        if (!regmap_read(map, D1946_GPIO_CFG + i, &v) && v >= 0x60 && (v & D1946_GPIO_WAKE))
            regmap_write(map, D1946_GPIO_CFG + i, v & ~D1946_GPIO_WAKE);
    return NOTIFY_DONE;
}

static int apple_pmu_d1946_power_off(struct sys_off_data *data)
{
    struct i2c_client *client = to_i2c_client(((struct apple_pmu_i2c *)data->cb_data)->dev);
    int v = i2c_smbus_read_byte_data(client, D1946_STANDBY);

    if (v >= 0)
        i2c_smbus_write_byte_data(client, D1946_STANDBY, v | 0x01);
    mdelay(1000);
    pr_emerg("apple-pmu-i2c: the PMU did not power off (standby %d)\n", v);
    return NOTIFY_DONE;
}

/*
 * Suspend to RAM, the way AppleD1946PMU's quiesce action does it ("pmu go
 * hib"; kernelcache 12H321, 0x80eccd30).  XNU runs quiesce actions when the
 * last CPU goes down, so this is the sleep path as well as hibernation; the
 * PMU's sleep action proper (0x80ecc7d8) only takes the bus.  In order:
 *
 *   read 0x01..0x09           clear the events
 *   0x3f |= 0x80
 *   0x12..0x1a = mask table   the same table as power-off
 *   0xaf = (x & 0x2f) | 0x80  iBoot's flags: bit 7 for a wake, it seems
 *   0x1b |= 2                 unless IOPMSystemSleepType is 7 (deep idle);
 *                             iOS goes on running after it, so it arms the
 *                             PMU rather than cutting the rails at once
 *   0x57..0x5a, 0x5b = 0x41   the RTC wake alarm, when one is set; 0x01 not
 *
 * Its wake action (0x80ecc88c) puts the masks back, clears 0x3f bit 7 and
 * sets 0x1c bit 0 and 0xad bit 0; this puts back what it saved instead.
 * Off unless apple_pmu_i2c.sleep_arm=1: it is still a test.
 */
#define D1946_SLEEP_CTRL    0x3f

static bool sleep_arm;
module_param(sleep_arm, bool, 0644);
MODULE_PARM_DESC(sleep_arm, "arm the D1946 for sleep on suspend to RAM");

/*
 * One PMU GPIO configuration set for the sleep, before anything else (the
 * ADT's gpio-quiesce-defaults: a register, a mask and a value; the new
 * configuration is (x & ~mask) | (value & mask)).  Given at test time, 0 = none.
 */
static unsigned int sleep_gpio_reg, sleep_gpio_mask, sleep_gpio_val;
module_param(sleep_gpio_reg, uint, 0644);
module_param(sleep_gpio_mask, uint, 0644);
module_param(sleep_gpio_val, uint, 0644);
static unsigned int d1946_gpio_saved;
static bool d1946_gpio_set;

/*
 * 0x1c bit 0: AppleD1946PMU::start sets it (0x80ecb9b2) and its wake action
 * sets it again; LLB's cold boot writes 0x1c = 0x10, so it is the OS's to
 * set, and Linux had never set it.  Unnamed; a test for the sleep, off by
 * default.  Writing the parameter sets or clears the bit at once; reading it
 * reads the register.
 */
#define D1946_OS_CTRL       0x1c
static struct regmap *d1946_map;

static int d1946_os_bit_set(const char *val, const struct kernel_param *kp)
{
    bool on;
    int ret = kstrtobool(val, &on);

    if (ret)
        return ret;
    if (!d1946_map)
        return -ENODEV;
    return regmap_update_bits(d1946_map, D1946_OS_CTRL, 0x01, on ? 0x01 : 0);
}

static int d1946_os_bit_get(char *buf, const struct kernel_param *kp)
{
    unsigned int v;

    if (!d1946_map || regmap_read(d1946_map, D1946_OS_CTRL, &v))
        return sysfs_emit(buf, "?\n");
    return sysfs_emit(buf, "%c (0x1c = %02x)\n", v & 1 ? 'Y' : 'N', v);
}

static const struct kernel_param_ops d1946_os_bit_ops = {
    .set = d1946_os_bit_set,
    .get = d1946_os_bit_get,
};
module_param_cb(os_bit, &d1946_os_bit_ops, NULL, 0644);
MODULE_PARM_DESC(os_bit, "PMU 0x1c bit 0, as iOS sets it while running");

/*
 * What woke the iPad: the event registers as resume_early reads them, and how
 * many wakes so far -- "N ee ee ee ee ee ee ee ee ee", for p105-chassis to
 * decide whether to stay up.  Read on a P105 (2026-12-29): 0x01 bit 1 is
 * Hold; 0x01 bits 3, 5, 6 (and bits in 0x05 and 0x09) USB power coming or
 * going; 0x04 bits 4-5 the Smart Cover's two hall sensors (PMU GPIOs 12, 13).
 */
static u8 d1946_wake_ev[D1946_NEVENTS];
static unsigned int d1946_wakes;

static int d1946_wake_events_get(char *buf, const struct kernel_param *kp)
{
    return sysfs_emit(buf, "%u %*ph\n", d1946_wakes, D1946_NEVENTS, d1946_wake_ev);
}

static const struct kernel_param_ops d1946_wake_events_ops = {
    .get = d1946_wake_events_get,
};
module_param_cb(wake_events, &d1946_wake_events_ops, NULL, 0444);
MODULE_PARM_DESC(wake_events, "wakes from suspend to RAM so far, and the PMU's events at the last");

static unsigned int d1946_saved[D1946_NEVENTS + 3];
static bool d1946_armed;
static struct i2c_client *d1946_client;
static int d1946_go_standby = -1;

int (*apple_pmu_sleep_go)(void);
EXPORT_SYMBOL_GPL(apple_pmu_sleep_go);

/* Interrupts off: i2c_smbus_* goes through the adapter's atomic transfer. */
static int apple_pmu_d1946_sleep_go(void)
{
    int v = i2c_smbus_read_byte_data(d1946_client, D1946_STANDBY);

    if (v < 0)
        return v;
    d1946_go_standby = v;
    return i2c_smbus_write_byte_data(d1946_client, D1946_STANDBY, v | 0x02);
}

/*
 * The D1946's RTC: a seconds counter, 4 bytes little-endian at 0x5d (the
 * wake alarm at 0x57 counts in the same seconds).  iOS reads it as
 * AppleD1946PMU 0x80ecd970 does: the 4 bytes twice, until both agree.  The
 * PMU keeps it through a sleep, where the SoC's 24 MHz counter (Linux's
 * clocksource) stops with the power and timekeeping does not move: the
 * difference is the time to put back, as the RTC class does for a board
 * without a persistent clock (drivers/rtc/class.c, rtc_resume).
 */
#define D1946_RTC		0x5d
static u32 d1946_rtc_suspend;
static bool d1946_rtc_valid;

static int d1946_rtc_read(struct regmap *map, u32 *secs)
{
    u8 a[4], b[4];
    int i;

    for (i = 0; i < 4; i++) {
        if (regmap_bulk_read(map, D1946_RTC, a, 4) ||
            regmap_bulk_read(map, D1946_RTC, b, 4))
            return -EIO;
        if (!memcmp(a, b, 4)) {
            *secs = get_unaligned_le32(a);
            return 0;
        }
    }
    return -EAGAIN;
}

static void d1946_rtc_resume(struct device *dev, struct regmap *map)
{
    struct timespec64 delta = { 0 };
    u32 now;

    if (!d1946_rtc_valid)
        return;
    d1946_rtc_valid = false;
    if (d1946_rtc_read(map, &now) || now < d1946_rtc_suspend)
        return;
    if (timekeeping_rtc_skipresume())
        return;		/* a nonstop clocksource has counted it already */
    delta.tv_sec = now - d1946_rtc_suspend;
    if (!delta.tv_sec)
        return;
    timekeeping_inject_sleeptime64(&delta);
    dev_info(dev, "sleep: %lld s by the PMU's RTC, put back on the clock\n",
             (long long)delta.tv_sec);
}

static int apple_pmu_d1946_suspend_late(struct device *dev)
{
    struct apple_pmu_i2c *pmu = dev_get_drvdata(dev);
    struct regmap *map = pmu->regmap;
    unsigned int i, v, *s = d1946_saved;
    int ret = 0;

    d1946_armed = false;
    d1946_gpio_set = false;
    d1946_rtc_valid = map == d1946_map && !d1946_rtc_read(map, &d1946_rtc_suspend);
    if (!sleep_arm)
        return 0;
    if (sleep_gpio_reg >= D1946_GPIO_CFG && sleep_gpio_reg < D1946_GPIO_CFG + D1946_NGPIO &&
        !regmap_read(map, sleep_gpio_reg, &d1946_gpio_saved)) {
        v = (d1946_gpio_saved & ~sleep_gpio_mask) | (sleep_gpio_val & sleep_gpio_mask);
        if (!regmap_write(map, sleep_gpio_reg, v)) {
            d1946_gpio_set = true;
            dev_info(dev, "sleep: gpio cfg %02x: %02x -> %02x\n",
                     sleep_gpio_reg, d1946_gpio_saved, v);
        }
    }
    for (i = 0; i < D1946_NEVENTS; i++)
        ret |= regmap_read(map, D1946_EVENTS + i, &v);
    for (i = 0; i < D1946_NEVENTS; i++)
        ret |= regmap_read(map, D1946_EVENT_MASKS + i, &s[i]);
    ret |= regmap_read(map, D1946_SLEEP_CTRL, &s[i]);
    ret |= regmap_read(map, D1946_BOOT_FLAGS, &s[i + 1]);
    ret |= regmap_read(map, D1946_STANDBY, &s[i + 2]);
    if (ret) {
        dev_err(dev, "sleep: PMU read failed, not armed\n");
        if (d1946_gpio_set)
            regmap_write(map, sleep_gpio_reg, d1946_gpio_saved);
        d1946_gpio_set = false;
        return 0;
    }
    d1946_armed = true;
    regmap_write(map, D1946_SLEEP_CTRL, s[i] | 0x80);
    for (i = 0; i < D1946_NEVENTS; i++)
        regmap_write(map, D1946_EVENT_MASKS + i, d1946_off_masks[i]);
    regmap_write(map, D1946_BOOT_FLAGS, (s[i + 1] & 0x2f) | 0x80);
    regmap_write(map, D1946_ALARM_CTRL, 0x01);
    /* 0x1b |= 2 is left for the platform's sleep code, which calls it
     * after its marker is in DRAM: the PMU may cut the SoC soon after it */
    d1946_client = to_i2c_client(dev);
    d1946_go_standby = -1;
    apple_pmu_sleep_go = apple_pmu_d1946_sleep_go;
    dev_info(dev, "sleep: armed (3f %02x->%02x, af %02x->%02x, 1b %02x left to the sleep code)\n",
             s[i], s[i] | 0x80, s[i + 1], (s[i + 1] & 0x2f) | 0x80, s[i + 2]);
    return 0;
}

static int apple_pmu_d1946_resume_early(struct device *dev)
{
    struct apple_pmu_i2c *pmu = dev_get_drvdata(dev);
    struct regmap *map = pmu->regmap;
    unsigned int i, v, ev[D1946_NEVENTS], *s = d1946_saved;

    apple_pmu_sleep_go = NULL;
    if (map == d1946_map)
        d1946_rtc_resume(dev, map);
    if (!d1946_armed)
        return 0;
    d1946_armed = false;
    regmap_read(map, D1946_STANDBY, &v);
    dev_info(dev, "sleep: the sleep code %s 0x1b (it read %d)\n",
             d1946_go_standby < 0 ? "did not write" : "wrote", d1946_go_standby);
    for (i = 0; i < D1946_NEVENTS; i++) {
        regmap_read(map, D1946_EVENTS + i, &ev[i]);
        d1946_wake_ev[i] = ev[i];
    }
    d1946_wakes++;
    dev_info(dev, "sleep: back (1b %02x; events %02x %02x %02x %02x %02x %02x %02x %02x %02x)\n",
             v, ev[0], ev[1], ev[2], ev[3], ev[4], ev[5], ev[6], ev[7], ev[8]);
    regmap_write(map, D1946_STANDBY, s[D1946_NEVENTS + 2]);
    regmap_write(map, D1946_BOOT_FLAGS, s[D1946_NEVENTS + 1]);
    for (i = 0; i < D1946_NEVENTS; i++)
        regmap_write(map, D1946_EVENT_MASKS + i, s[i]);
    regmap_write(map, D1946_SLEEP_CTRL, s[D1946_NEVENTS]);
    if (d1946_gpio_set)
        regmap_write(map, sleep_gpio_reg, d1946_gpio_saved);
    d1946_gpio_set = false;
    return 0;
}

static const struct dev_pm_ops apple_pmu_i2c_pm_ops = {
    LATE_SYSTEM_SLEEP_PM_OPS(apple_pmu_d1946_suspend_late, apple_pmu_d1946_resume_early)
};

/*
 * The PMU's GPIOs, as far as Linux needs them: outputs, their level in bit 1
 * of each pin's configuration register, 0x61 + n.  The ADT names them by
 * that n -- the Wi-Fi chip's REG_ON is GPIO 3 (0x64), the Bluetooth chip's
 * GPIO 2 (0x63) -- and iBoot leaves both configured as outputs, low (0x09).
 * A pin configured as an input (0x60 and up) stays one, unless the device
 * tree lists it in apple,gpio-output-config (pairs of pin and output
 * configuration with the level bit clear): iOS 8.4.1 leaves the iPad 2
 * codec's reset, GPIO 13, as an input (0xc8) and drives it as 0x0a.
 */
#define D1946_GPIO_IS_INPUT(cfg)    ((cfg) >= 0x60)
#define D1946_GPIO_LEVEL            0x02

struct apple_pmu_gpio {
    struct gpio_chip gc;
    struct apple_pmu_i2c *pmu;
    unsigned int cfg_base;
};

static int apple_pmu_gpio_cfg(struct gpio_chip *gc, unsigned int n, unsigned int *cfg)
{
    struct apple_pmu_gpio *g = gpiochip_get_data(gc);

    return regmap_read(g->pmu->regmap, g->cfg_base + n, cfg);
}

static int apple_pmu_gpio_get_direction(struct gpio_chip *gc, unsigned int n)
{
    unsigned int cfg;
    int ret = apple_pmu_gpio_cfg(gc, n, &cfg);

    if (ret)
        return ret;
    return D1946_GPIO_IS_INPUT(cfg) ? GPIO_LINE_DIRECTION_IN : GPIO_LINE_DIRECTION_OUT;
}

static int apple_pmu_gpio_get(struct gpio_chip *gc, unsigned int n)
{
    unsigned int cfg;
    int ret = apple_pmu_gpio_cfg(gc, n, &cfg);

    return ret ? ret : !!(cfg & D1946_GPIO_LEVEL);
}

static void apple_pmu_gpio_set(struct gpio_chip *gc, unsigned int n, int val)
{
    struct apple_pmu_gpio *g = gpiochip_get_data(gc);

    regmap_update_bits(g->pmu->regmap, g->cfg_base + n, D1946_GPIO_LEVEL,
                       val ? D1946_GPIO_LEVEL : 0);
}

/* The output configuration the device tree gives pin n, or 0 for none. */
static unsigned int apple_pmu_gpio_output_cfg(struct gpio_chip *gc, unsigned int n)
{
    struct apple_pmu_gpio *g = gpiochip_get_data(gc);
    struct device_node *np = g->pmu->dev->of_node;
    int i, cnt = of_property_count_u32_elems(np, "apple,gpio-output-config");
    u32 pin, cfg;

    for (i = 0; i + 1 < cnt; i += 2) {
        if (of_property_read_u32_index(np, "apple,gpio-output-config", i, &pin) ||
            of_property_read_u32_index(np, "apple,gpio-output-config", i + 1, &cfg))
            break;
        if (pin == n && !D1946_GPIO_IS_INPUT(cfg))
            return cfg & ~D1946_GPIO_LEVEL;
    }
    return 0;
}

static int apple_pmu_gpio_direction_output(struct gpio_chip *gc, unsigned int n, int val)
{
    struct apple_pmu_gpio *g = gpiochip_get_data(gc);
    unsigned int cfg, out;
    int ret = apple_pmu_gpio_cfg(gc, n, &cfg);

    if (ret)
        return ret;
    if (D1946_GPIO_IS_INPUT(cfg)) {
        out = apple_pmu_gpio_output_cfg(gc, n);
        if (!out)
            return -EPERM;
        return regmap_write(g->pmu->regmap, g->cfg_base + n,
                            out | (val ? D1946_GPIO_LEVEL : 0));
    }
    apple_pmu_gpio_set(gc, n, val);
    return 0;
}

static int apple_pmu_gpio_direction_input(struct gpio_chip *gc, unsigned int n)
{
    return apple_pmu_gpio_get_direction(gc, n) == GPIO_LINE_DIRECTION_IN ? 0 : -EPERM;
}

static int apple_pmu_gpio_register(struct apple_pmu_i2c *pmu, unsigned int cfg_base)
{
    struct apple_pmu_gpio *g = devm_kzalloc(pmu->dev, sizeof(*g), GFP_KERNEL);
    struct gpio_chip *gc;

    if (!g)
        return -ENOMEM;
    g->pmu = pmu;
    g->cfg_base = cfg_base;
    gc = &g->gc;
    gc->label = "apple-pmu-gpio";
    gc->parent = pmu->dev;
    gc->owner = THIS_MODULE;
    gc->base = -1;
    gc->ngpio = D1946_NGPIO;
    gc->can_sleep = true;
    gc->get_direction = apple_pmu_gpio_get_direction;
    gc->direction_input = apple_pmu_gpio_direction_input;
    gc->direction_output = apple_pmu_gpio_direction_output;
    gc->get = apple_pmu_gpio_get;
    gc->set = apple_pmu_gpio_set;
    return devm_gpiochip_add_data(pmu->dev, gc, g);
}

/*
 * The Smart Cover: two hall-effect sensors (the ADT's button_halleffect and
 * button_halleffect1, on PMU GPIOs 13 and 12) whose levels the PMU shows in a
 * status register.  apple,cover-status = <register mask>: the cover is closed
 * when every bit of the mask reads 0.  On the P105, 0x0d and 0x30 (read
 * 2026-12-29: 0x7e open, 0x4e closed).  An SW_LID switch, "Smart Cover",
 * polled once a second while something has it open; the poller is frozen
 * for a sleep and reports the cover as it is after the wake.
 */
struct apple_pmu_cover {
    struct regmap *map;
    u32 reg, mask;
};

static void apple_pmu_cover_poll(struct input_dev *in)
{
    struct apple_pmu_cover *cv = input_get_drvdata(in);
    unsigned int v;

    if (regmap_read(cv->map, cv->reg, &v))
        return;
    input_report_switch(in, SW_LID, (v & cv->mask) == 0);
    input_sync(in);
}

static int apple_pmu_cover_register(struct apple_pmu_i2c *pmu, struct device_node *np)
{
    struct apple_pmu_cover *cv;
    struct input_dev *in;
    u32 reg, mask;
    int ret;

    if (of_property_read_u32_index(np, "apple,cover-status", 0, &reg) ||
        of_property_read_u32_index(np, "apple,cover-status", 1, &mask) || !mask)
        return 0;
    cv = devm_kzalloc(pmu->dev, sizeof(*cv), GFP_KERNEL);
    in = devm_input_allocate_device(pmu->dev);
    if (!cv || !in)
        return -ENOMEM;
    cv->map = pmu->regmap;
    cv->reg = reg;
    cv->mask = mask;
    in->name = "Smart Cover";
    in->phys = "apple-pmu/cover";
    in->id.bustype = BUS_I2C;
    input_set_capability(in, EV_SW, SW_LID);
    input_set_drvdata(in, cv);
    ret = input_setup_polling(in, apple_pmu_cover_poll);
    if (ret)
        return ret;
    input_set_poll_interval(in, 1000);
    return input_register_device(in);
}

static const struct of_device_id apple_pmu_i2c_of_match[] = {
    { .compatible = "apple,pmu-d1974", .data = &apple_pmu_i2c_d1974_info },
    { .compatible = "apple,pmu-d1946", .data = &apple_pmu_i2c_d1946_info },
    { .compatible = "apple,pmu-d2333", .data = &apple_pmu_i2c_d2333_info },
    { .compatible = "apple,pmu-chestnut", .data = &apple_pmu_i2c_chestnut_info },
    { },
};

static int apple_pmu_i2c_probe(struct i2c_client *i2c)
{
    struct device_node *node = i2c->dev.of_node, *child;
    const struct of_device_id *of_id;
    const struct apple_pmu_i2c_info *info;
    struct apple_pmu_i2c *pmu;
    int ret;

    pmu = devm_kzalloc(&i2c->dev, sizeof(*pmu), GFP_KERNEL);
    if(!pmu)
        return -ENOMEM;

    of_id = of_match_device(apple_pmu_i2c_of_match, &i2c->dev);
    if(!of_id) {
        dev_err(&i2c->dev, "failed to match device.\n");
        return -ENODEV;
    }
    info = of_id->data;

    pmu->dev = &i2c->dev;
    i2c_set_clientdata(i2c, pmu);

    pmu->config.reg_bits = info->reg_bits;
    pmu->config.val_bits = info->val_bits;
    pmu->config.max_register = (1u << pmu->config.reg_bits) - 1u;

    pmu->regmap = devm_regmap_init_i2c(i2c, &pmu->config);
    if(IS_ERR(pmu->regmap)) {
        ret = PTR_ERR(pmu->regmap);
        dev_err(&i2c->dev, "failed to create regmap: %d.\n", ret);
        return ret;
    }

    /* Bring-up: with the bus finally working, dump the chip once.  This is
     * cheap now -- it only cost eighteen seconds of boot back when every
     * transfer ran into the 100 ms timeout.
     *
     * What we are looking for: the ADT calls power_ana and power_ldo with
     * 0x020c and 0x0213, which this tree reads as register addresses.  Both
     * read 0x00 and stay 0x00 after a write, which is how a register that
     * does not exist behaves.  AppleD1946PMU::_setLDO takes an LDO *index*
     * (bounds-checked at 0x16) whose voltage register is index + 0x2f, with
     * a shared enable bit at 0x7c for a few of them; read as index + flags,
     * 0x20c and 0x213 are LDO 12 and LDO 19, both in range -- so the real
     * registers would be 0x3b and 0x42.  The dump settles it. */
    {
        static const struct { unsigned first, last; } banks[] = {
            { 0x00, 0xff },
        };
        unsigned b, r, c;
        char line[80];

        for (b = 0; b < ARRAY_SIZE(banks); b++)
            for (r = banks[b].first; r <= banks[b].last; r += 16) {
                int n = 0;
                for (c = 0; c < 16 && r + c <= banks[b].last; c++) {
                    unsigned int v = 0;
                    n += scnprintf(line + n, sizeof(line) - n, "%s%02x",
                                   c ? " " : "",
                                   regmap_read(pmu->regmap, r + c, &v) ? 0xff : (v & 0xff));
                }
                dev_info(&i2c->dev, "PMU %03x: %s\n", r, line);
            }
    }

    if (info == &apple_pmu_i2c_d1946_info)
        d1946_map = pmu->regmap;

    if (info == &apple_pmu_i2c_d1946_info && of_device_is_system_power_controller(node)) {
        ret = devm_register_sys_off_handler(&i2c->dev, SYS_OFF_MODE_POWER_OFF_PREPARE,
                                            SYS_OFF_PRIO_DEFAULT,
                                            apple_pmu_d1946_power_off_prepare, pmu);
        if (!ret)
            ret = devm_register_sys_off_handler(&i2c->dev, SYS_OFF_MODE_POWER_OFF,
                                                SYS_OFF_PRIO_DEFAULT,
                                                apple_pmu_d1946_power_off, pmu);
        if (ret)
            dev_warn(&i2c->dev, "no power-off: %d\n", ret);
    }

    if (info->gpio_cfg && of_property_read_bool(node, "gpio-controller")) {
        ret = apple_pmu_gpio_register(pmu, info->gpio_cfg);
        if (ret)
            dev_warn(&i2c->dev, "no GPIOs: %d\n", ret);
    }

    ret = apple_pmu_cover_register(pmu, node);
    if (ret)
        dev_warn(&i2c->dev, "no Smart Cover switch: %d\n", ret);

    for_each_child_of_node(node, child)
        of_platform_device_create(child, NULL, &i2c->dev);

    return 0;
}

static struct i2c_driver apple_pmu_i2c_driver = {
    .driver = {
        .name = "apple-pmu-i2c",
        .of_match_table = of_match_ptr(apple_pmu_i2c_of_match),
        .pm = pm_sleep_ptr(&apple_pmu_i2c_pm_ops),
    },
    .probe = apple_pmu_i2c_probe,
};

static int __init apple_pmu_i2c_init(void)
{
    return i2c_add_driver(&apple_pmu_i2c_driver);
}

subsys_initcall(apple_pmu_i2c_init);
