/*
 * Driver for multi-touch panels found on S5L8940X (Apple A5) SoC-base mobile devices.
 *
 * Copyright (C) 2020 Corellium LLC
 *
 * Based on: surface3_spi.c
 *   Copyright (c) 2016 Red Hat Inc.
 */

#include <linux/kernel.h>

#include <linux/delay.h>
#include <linux/completion.h>
#include <linux/clk.h>
#include <linux/gpio/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/math64.h>
#include <linux/firmware.h>
#include <linux/crc32.h>

struct hxt_metrics {
    int left, right;
    int top, bottom;
};

#define HXT_IOC_MAGIC           'h'
#define HXT_IOC_SET_CS          _IOW(HXT_IOC_MAGIC, 1, __u32)
#define HXT_IOC_RESET           _IO(HXT_IOC_MAGIC, 2)
#define HXT_IOC_READY           _IO(HXT_IOC_MAGIC, 3)
#define HXT_IOC_SETUP_IRQ       _IO(HXT_IOC_MAGIC, 4)
#define HXT_IOC_WAIT_IRQ        _IOW(HXT_IOC_MAGIC, 5, __u32)
#define HXT_IOC_METRICS         _IOW(HXT_IOC_MAGIC, 6, struct hxt_metrics)
#define HXT_IOC_SET_DL          _IOW(HXT_IOC_MAGIC, 7, __u32)

#define MAX_DATA_CHUNK          16384

/* Tracing for the bring-up: every command sent after the firmware upload and
 * the digitizer's answer, every ATTN with the phase it arrived in, every frame
 * read and every touch in it, until the budget runs out.  Off now that it all
 * works; on demand:
 *     echo 300 > /sys/module/apple_z2/parameters/debug */
static int hxt_dbg;
module_param_named(debug, hxt_dbg, int, 0644);
MODULE_PARM_DESC(debug, "lines of boot/report tracing left to print");

/* Off by default: z2-boot keeps the bootload (through /dev/hx-touch) until
 * every board whose device tree describes it has run without it.
 * apple_z2.kload=1 on the kernel command line lets the driver load it. */
static bool hxt_kload;
module_param_named(kload, hxt_kload, bool, 0444);
MODULE_PARM_DESC(kload, "load the Z2 firmware from the kernel when the device tree describes it (default off)");

#define hxt_trace(hxt, fmt, ...) do {                                   \
        if(hxt_dbg > 0) {                                               \
            hxt_dbg--;                                                  \
            dev_info(&(hxt)->spi->dev, fmt, ##__VA_ARGS__);             \
        }                                                               \
    } while(0)

struct hx_touch_data {
    struct mutex mutex;
    struct clk *clk;
    struct spi_device *spi;
    struct miscdevice misc_dev;
    struct gpio_desc *gpiod_reset;
    struct gpio_desc *gpiod_cs;
    struct gpio_desc *gpiod_irq;
    struct gpio_desc *gpiod_dl;
    struct input_dev *input_dev;
    struct regulator *regu_hv;
    struct regulator *regu_core;
    struct regulator *regu_pmuclk;
    struct completion irq_done;
    u32 generation;
    int misc_dev_inuse;
    int ready;
    int virq;
    u8 tx_data[MAX_DATA_CHUNK];
    u8 rx_data[MAX_DATA_CHUNK];
    unsigned rx_size, rx_rdptr;
    struct hxt_metrics metrics;
    struct touchscreen_properties prop;
    unsigned read_tag;
    unsigned nirq, nxfer, nbytes, nframes, nretries;
    /* The kernel bootload (firmware-name in the DT): the files, the board's
     * values (z2-boot -Z's -F, -E, -C, -b, -f), and its state. */
    const char *fw_name, *cal_name;
    u32 fll_mval, exec_addr, cal_addr;
    u8 scan_report[4];
    bool cal_first;
    enum { Z2_BOOT_NONE, Z2_BOOT_LOADING, Z2_BOOT_READY, Z2_BOOT_FAILED } boot;
    u8 boot_pkt[2 + 10 + 0x3f0 + 4];
    u8 d9[64];
};

#define miscdev_to_hxt(md) container_of(md, struct hx_touch_data, misc_dev)

/* A frame's payload, as P105's digitizer sends it and iOS 8.4.1 reads it
 * (logs/ios-mtlog1.txt; docs/research/p105-z2-boot.md): [16] is the number
 * of touches, and from [24] each touch is 30 bytes -- [0] id, [1] state,
 * [4..5] x, [6..7] y (signed, the units of report d9's surface), [12..13]
 * and [14..15] the major and minor width, [16..17] the angle.  States are
 * Apple's path stages: 3 make-touch and 4 touching mean a finger on the
 * glass, anything else is on its way off.  There are no frames without a
 * finger: the last one of a touch carries its lift.
 *
 * The iPad 2's Z2F13 (family 0x13) sends 28 bytes a touch: frames of
 * 24 + 28 n bytes, seen on the K93 2026-11-09, which the 30-byte stride
 * rejected outright.  The record is taken to be the same one without its
 * last field, so the stride comes from the frame and the offsets stay (iOS
 * 8.4.1's Z2F13 firmware sends the 30-byte one again); the first frames with
 * touches are dumped once, with dynamic debug on, so that can be checked. */
static void hx_touch_process_report(struct hx_touch_data *hxt, u8 *data, unsigned len)
{
    static unsigned dumped;
    unsigned ntouch, i, finger, state, down, stride;
    u8 *touch;
    long long posx, posy;
    unsigned widthm, widthu;
    s16 angle;
    int slot;

    if(len < 24) {
        input_mt_sync_frame(hxt->input_dev);
        input_sync(hxt->input_dev);
        return;
    }

    ntouch = data[16];
    stride = ntouch ? (len - 24) / ntouch : 30;
    stride = stride >= 30 ? 30 : 28;
    if(len < 24 + ntouch * stride) {
        dev_warn_ratelimited(&hxt->spi->dev, "frame too short for %u touches (%u bytes)\n", ntouch, len);
        return;
    }
    if(ntouch && dumped < 6) {
        dumped++;
        dev_dbg(&hxt->spi->dev, "frame, %u touch(es) of %u bytes: %*ph\n",
                ntouch, stride, min(len, 24u), data);
        for(i = 0; i < ntouch && i < 2; i++)
            dev_dbg(&hxt->spi->dev, "  touch %u: %*ph\n", i, stride, data + 24 + stride * i);
    }

    for(i=0; i<ntouch; i++) {
        touch = data + 24 + stride * i;
        finger = touch[0];
        state = touch[1];
        down = state == 3 || state == 4;
        posx = (s16)(touch[4] | ((unsigned)touch[5] << 8));
        posy = (s16)(touch[6] | ((unsigned)touch[7] << 8));
        widthm = touch[12] | ((unsigned)touch[13] << 8);
        widthu = touch[14] | ((unsigned)touch[15] << 8);
        angle = touch[16] | ((unsigned)touch[17] << 8);

        hxt_trace(hxt, "touch id %u state %u x %lld y %lld w %u/%u\n",
                  finger, state, posx, posy, widthm, widthu);

        posx = div_s64((s64)4096 * (posx - hxt->metrics.left), hxt->metrics.right - hxt->metrics.left);
        posy = div_s64((s64)4096 * (posy - hxt->metrics.top), hxt->metrics.bottom - hxt->metrics.top);
        posx = clamp_val(posx, 0, 4096);
        posy = clamp_val(posy, 0, 4096);
        angle = 0x4000 - angle;

        slot = input_mt_get_slot_by_key(hxt->input_dev, finger);
        if(slot < 0)
            continue;
        input_mt_slot(hxt->input_dev, slot);
        input_mt_report_slot_state(hxt->input_dev, MT_TOOL_FINGER, down);
        if(down) {
            /* the panel's y grows bottom to top -- touchscreen-inverted-y */
            touchscreen_report_pos(hxt->input_dev, &hxt->prop, posx, posy, true);
            input_report_abs(hxt->input_dev, ABS_MT_WIDTH_MAJOR, widthm);
            input_report_abs(hxt->input_dev, ABS_MT_WIDTH_MINOR, widthu);
            input_report_abs(hxt->input_dev, ABS_MT_ORIENTATION, angle);
        }
    }

    input_mt_sync_frame(hxt->input_dev);
    input_sync(hxt->input_dev);
}

static u16 hx_touch_sum16(const u8 *p, unsigned n)
{
    u16 s = 0;

    while(n--)
        s += *p++;
    return s;
}

/* One chip-select window, n bytes each way -- z2-boot's xfer(), whose
 * 1 ms either side of the transfer the chip has been happy with. */
static int hx_touch_xfer(struct hx_touch_data *hxt, const u8 *tx, u8 *rx, unsigned n)
{
    struct spi_transfer xfer = { .tx_buf = tx, .rx_buf = rx, .len = n };
    int ret;

    gpiod_direction_output(hxt->gpiod_cs, 0);
    usleep_range(1000, 1200);
    ret = spi_sync_transfer(hxt->spi, &xfer, 1);
    gpiod_direction_output(hxt->gpiod_cs, 1);
    usleep_range(1000, 1200);
    return ret;
}

/* One line per SPI transfer of the bootload, the same from the misc device
 * (z2-boot) and from the kernel's own bootload, so the two can be compared:
 * length, CRC-32 of what went out and of what came back, the first bytes. */
static void hx_touch_trace_spi(struct hx_touch_data *hxt, const u8 *tx, const u8 *rx, unsigned n)
{
    unsigned m = min(n, 16u);

    hxt_trace(hxt, "spi %u tx %08x rx %08x: %*ph -> %*ph\n", n, crc32_le(~0, tx, n) ^ ~0,
              crc32_le(~0, rx, n) ^ ~0, m, tx, m, rx);
}

#define Z2_MAX_PACKET   1944    /* device info e2: 0x798 */

/* A frame, the way AppleMultitouchZ2SPI reads one (12H321: result length
 * 0x80605be0, result data 0x80605d5c), which the old read -- a 16-byte
 * header, then the rest with no command and no checksum, frames capped at
 * 326 bytes -- was not:
 *   eb seq 00.. csum16([0..13]) at [14..15]    -> eX LL.. csum at [14..15]
 *   eb seq 01 00.. csum16([0..13]) at the end, LL + 5 bytes
 *                                              -> ea seq LL hcsum payload csum
 * the first five answer bytes sum to 0, the payload's sum16 is in the last
 * two; seq goes 1, 2, 1, ... after each good read.  -ENOENT: nothing to read. */
static int hx_touch_read_report(struct hx_touch_data *hxt)
{
    u8 *q = hxt->tx_data, *r = hxt->rx_data;
    unsigned seq = 1 + hxt->read_tag, len, n, plen, tries;
    u16 s;
    int ret;

    /* A query answered with a length, then the data answered with the
     * status again (e1 38 00 eb 01 ..: the chip still on the query) is a
     * frame not ready yet -- ask for the length again and read again, as
     * AppleMultitouchZ2SPI does after a failed read (its +0x823). */
    for(tries = 0; tries < 4; tries++) {
        memset(q, 0, 16);
        q[0] = 0xeb;
        q[1] = seq;
        s = hx_touch_sum16(q, 14);
        q[14] = s;
        q[15] = s >> 8;
        ret = hx_touch_xfer(hxt, q, r, 16);
        if(ret)
            return ret;
        hxt_trace(hxt, "q %u: %16ph\n", seq, r);
        if((r[0] & 0xf0) != 0xe0 || (r[14] | r[15] << 8) != hx_touch_sum16(r, 14))
            continue;
        len = r[1] | r[2] << 8;
        if(!len)
            return -ENOENT;
        if(len > Z2_MAX_PACKET) {
            dev_warn_ratelimited(&hxt->spi->dev, "result length %u, more than %u\n", len, Z2_MAX_PACKET);
            return -EIO;
        }

        n = len + 5;
        memset(q, 0, n);
        q[0] = 0xeb;
        q[1] = seq;
        q[2] = 1;
        s = hx_touch_sum16(q, 14);
        q[n - 2] = s;
        q[n - 1] = s >> 8;
        ret = hx_touch_xfer(hxt, q, r, n);
        if(ret)
            return ret;
        hxt_trace(hxt, "d %u: %16ph (%u)\n", seq, r, n);
        if(r[0] == 0xea || r[0] == 0xeb)
            break;
        hxt->nretries++;
    }
    if(tries == 4) {
        dev_warn_ratelimited(&hxt->spi->dev, "no frame after 4 tries: %5ph\n", r);
        return -EIO;
    }

    plen = r[2] | r[3] << 8;
    if(r[1] != seq || ((r[0] + r[1] + r[2] + r[3] + r[4]) & 0xff) || plen < 2 || plen + 5 > n) {
        dev_warn_ratelimited(&hxt->spi->dev, "bad frame header %5ph (asked %u)\n", r, n);
        return -EIO;
    }
    if(hx_touch_sum16(r + 5, plen - 2) != (r[plen + 3] | r[plen + 4] << 8)) {
        dev_warn_ratelimited(&hxt->spi->dev, "bad frame checksum (%u bytes)\n", plen);
        return -EIO;
    }
    hxt->read_tag = !hxt->read_tag;
    hxt->nframes++;
    hx_touch_process_report(hxt, r + 5, plen - 2);
    return 0;
}

/* Read while ATTN stays asserted: the interrupt is on its falling edge, and
 * a frame left unread leaves the line low with no edge to come -- which is
 * also why a failed read does not end the loop while the line is down. */
static void hx_touch_read_all_reports(struct hx_touch_data *hxt)
{
    int i, ret;

    for(i = 0; i < 16; i++) {
        ret = hx_touch_read_report(hxt);
        if(gpiod_get_value(hxt->gpiod_irq) <= 0)
            break;
        if(ret)
            usleep_range(1000, 2000);
    }
}

static irqreturn_t hx_touch_irq_handler(int irq, void *dev_id)
{
    struct hx_touch_data *hxt = dev_id;

    mutex_lock(&hxt->mutex);

    hxt->nirq++;
    hxt_trace(hxt, "ATTN #%u, %s\n", hxt->nirq, hxt->ready ? "reading reports" : "boot phase");
    if(hxt->ready) {
        hx_touch_read_all_reports(hxt);
    } else
        complete(&hxt->irq_done);

    mutex_unlock(&hxt->mutex);

    return IRQ_HANDLED;
}

static int hx_touch_power_on(struct hx_touch_data *hxt)
{
    int ret;

    /* Rails first (over I2C, through the PMU), then reset and chip select,
     * then the 32 kHz clock.  An older note here said reset "clobbers SCL":
     * that was reset being put on GPIO 5, which is not the digitizer's reset
     * at all -- the ADT's 0x0205 is pin 21.  See pinctrl-s5l8940x-gpio.c. */

    /* The ADT's function-clock_enable-pmu, the one enable in the digitizer's
     * bring-up list we used to skip.  It is PMU GPIO0, and the register is not
     * in the LDO range at all: AppleD1946PMU::_setGPIOFunction in the 12H321
     * kernelcache computes it as gpio + 0x61, so GPIO0 is register 0x61.  In
     * that register 0x60 is the direction/enable field, 0x02 is the output
     * level and 0x1d is preserved configuration.  (An earlier note in
     * docs/research had this as 0x200/0x201 -- that is the LDO range, which is
     * why writing there changed nothing.)
     *
     * Without this the Z2 comes up powered and clocked but never runs its
     * bootloader: it drives nothing on MISO, so reads come back as our own TX,
     * and it never pulls ATTN, so hx-touchd times out on the boot IRQ. */
    if(hxt->regu_pmuclk) {
        pr_err("Z2-OPEN: regulator_enable pmuclk (clock_enable-pmu, PMU GPIO0 @ 0x61)\n");
        ret = regulator_enable(hxt->regu_pmuclk);
        pr_err("Z2-OPEN: regu_pmuclk ret=%d\n", ret);
        if(ret)
            return ret;
        usleep_range(5000, 6000);
    }

    pr_err("Z2-OPEN: regulator_enable hv\n");
    ret = regulator_enable(hxt->regu_hv);
    pr_err("Z2-OPEN: regu_hv ret=%d\n", ret);
    if(ret)
        return ret;
    usleep_range(5000, 6000);
    pr_err("Z2-OPEN: regulator_enable core\n");
    ret = regulator_enable(hxt->regu_core);
    pr_err("Z2-OPEN: regu_core ret=%d\n", ret);
    if(ret) {
        regulator_disable(hxt->regu_hv);
        return ret;
    }
    usleep_range(5000, 6000);

    pr_err("Z2-OPEN: reset=0\n");
    gpiod_direction_output(hxt->gpiod_reset, 0);

    pr_err("Z2-OPEN: cs=1\n");
    gpiod_direction_output(hxt->gpiod_cs, 1);

    pr_err("Z2-OPEN: clk_prepare_enable (Cmwp!)\n");
    ret = clk_prepare_enable(hxt->clk);
    pr_err("Z2-OPEN: clk ret=%d\n", ret);
    if(ret < 0)
        return ret;

    usleep_range(2000, 2500);
    pr_err("Z2-OPEN: enable_irq\n");
    enable_irq(hxt->virq);

    hxt->nirq = hxt->nxfer = hxt->nbytes = hxt->nframes = hxt->nretries = 0;
    return 0;
}

static void hx_touch_power_off(struct hx_touch_data *hxt)
{
    disable_irq(hxt->virq);
    gpiod_direction_output(hxt->gpiod_reset, 0);
    usleep_range(2000, 2500);
    gpiod_direction_output(hxt->gpiod_cs, 0);

    clk_disable_unprepare(hxt->clk);

    usleep_range(2000, 2500);
    regulator_disable(hxt->regu_core);
    usleep_range(2000, 2500);
    regulator_disable(hxt->regu_hv);
    if(hxt->regu_pmuclk) {
        usleep_range(2000, 2500);
        regulator_disable(hxt->regu_pmuclk);
    }

    hxt->rx_size = hxt->rx_rdptr = 0;
    hxt->ready = 0;
}

static int hx_touch_misc_dev_open(struct inode *inode, struct file *filp)
{
    struct hx_touch_data *hxt = miscdev_to_hxt(filp->private_data);
    int ret;

    /* The kernel's bootload owns the chip, unless it failed. */
    if(hxt->misc_dev_inuse || hxt->boot == Z2_BOOT_LOADING || hxt->boot == Z2_BOOT_READY)
        return -EBUSY;

    pr_err("Z2-OPEN: enter\n");
    ret = hx_touch_power_on(hxt);
    if(ret)
        return ret;
    hxt->misc_dev_inuse = 1;
    pr_err("Z2-OPEN: done\n");
    return 0;
}

static int hx_touch_misc_dev_release(struct inode *inode, struct file *filp)
{
    struct hx_touch_data *hxt = miscdev_to_hxt(filp->private_data);

    hx_touch_power_off(hxt);
    hxt->misc_dev_inuse = 0;
    return 0;
}

static ssize_t hx_touch_misc_dev_write(struct file *filp, const char __user *udata, size_t sz, loff_t *offp)
{
    struct hx_touch_data *hxt = miscdev_to_hxt(filp->private_data);
    struct spi_transfer xfer = { 0 };
    unsigned long retsz;
    int ret;

    mutex_lock(&hxt->mutex);
    if(hxt->ready) {
        mutex_unlock(&hxt->mutex);
        return -EINVAL;
    }

    if(sz > MAX_DATA_CHUNK || sz + hxt->rx_size > MAX_DATA_CHUNK) {
        mutex_unlock(&hxt->mutex);
        return -ENOSPC;
    }

    retsz = copy_from_user(hxt->tx_data, udata, sz);
    if(retsz) {
        mutex_unlock(&hxt->mutex);
        return -EFAULT;
    }

    xfer.tx_buf = hxt->tx_data;
    xfer.rx_buf = hxt->rx_data + hxt->rx_size;
    xfer.len = sz;
    ret = spi_sync_transfer(hxt->spi, &xfer, 1);
    if(ret < 0) {
        dev_warn(&hxt->spi->dev, "spi_sync_transfer returned %d.\n", ret);
        mutex_unlock(&hxt->mutex);
        return ret;
    }

    /* The commands hx-touchd sends once the firmware is in (0xE1..0xEE, 16
     * bytes each) and what comes back; the upload itself is only counted. */
    hx_touch_trace_spi(hxt, hxt->tx_data, hxt->rx_data + hxt->rx_size, sz);
    if(!(sz == 16 && hxt->tx_data[0] >= 0xE0)) {
        hxt->nxfer++;
        hxt->nbytes += sz;
    }

    hxt->rx_size += sz;
    mutex_unlock(&hxt->mutex);
    return sz;
}

static ssize_t hx_touch_misc_dev_read(struct file *filp, char __user *udata, size_t sz, loff_t *offp)
{
    struct hx_touch_data *hxt = miscdev_to_hxt(filp->private_data);
    unsigned long ret;

    mutex_lock(&hxt->mutex);
    if(hxt->ready) {
        mutex_unlock(&hxt->mutex);
        return -EINVAL;
    }

    if(sz > hxt->rx_size - hxt->rx_rdptr)
        sz = hxt->rx_size - hxt->rx_rdptr;
    if(!sz) {
        mutex_unlock(&hxt->mutex);
        return 0;
    }

    ret = copy_to_user(udata, hxt->rx_data + hxt->rx_rdptr, sz);
    if(ret) {
        mutex_unlock(&hxt->mutex);
        return -EFAULT;
    }

    hxt->rx_rdptr += sz;
    if(hxt->rx_rdptr >= hxt->rx_size)
        hxt->rx_size = hxt->rx_rdptr = 0;
    mutex_unlock(&hxt->mutex);
    return sz;
}

static void hx_touch_reset(struct hx_touch_data *hxt)
{
    mutex_lock(&hxt->mutex);
    hxt->ready = 0;
    gpiod_direction_output(hxt->gpiod_cs, 1);
    usleep_range(1000, 1500);
    gpiod_direction_output(hxt->gpiod_reset, 0);
    usleep_range(2000, 2500);
    gpiod_direction_output(hxt->gpiod_reset, 1);
    mutex_unlock(&hxt->mutex);
}

static int hx_touch_ready(struct hx_touch_data *hxt)
{
    if(hxt->ready)
        return -EINVAL;
    gpiod_direction_output(hxt->gpiod_cs, 1);
    if(hxt->gpiod_dl)
        gpiod_direction_output(hxt->gpiod_dl, 0);

    mutex_lock(&hxt->mutex);
    hxt_trace(hxt, "READY after %u ATTN, %u other transfers (%u bytes); metrics x %d..%d y %d..%d\n",
              hxt->nirq, hxt->nxfer, hxt->nbytes, hxt->metrics.left, hxt->metrics.right,
              hxt->metrics.top, hxt->metrics.bottom);
    hxt->ready = 1;
    hx_touch_read_all_reports(hxt);
    mutex_unlock(&hxt->mutex);
    return 0;
}

static long hx_touch_misc_dev_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct hx_touch_data *hxt = miscdev_to_hxt(filp->private_data);
    unsigned long timeout;

    switch(cmd) {
    case HXT_IOC_SET_CS:
        if(hxt->ready)
            return -EINVAL;
        gpiod_direction_output(hxt->gpiod_cs, !arg);
        return 0;
    case HXT_IOC_SET_DL:
        /* 1 asserts enable_download, like SET_CS; the line's polarity
         * is the DT's (active-low on J1). */
        if(hxt->ready)
            return -EINVAL;
        if(!hxt->gpiod_dl)
            return -ENODEV;
        gpiod_direction_output(hxt->gpiod_dl, !!arg);
        return 0;
    case HXT_IOC_RESET:
        hx_touch_reset(hxt);
        return 0;
    case HXT_IOC_READY:
        return hx_touch_ready(hxt);
    case HXT_IOC_SETUP_IRQ:
        if(hxt->ready)
            return -EINVAL;
        reinit_completion(&hxt->irq_done);
        return 0;
    case HXT_IOC_WAIT_IRQ:
        if(hxt->ready)
            return -EINVAL;
        timeout = msecs_to_jiffies(arg);
        timeout = wait_for_completion_timeout(&hxt->irq_done, timeout);
        return timeout ? 0 : -EAGAIN;
    case HXT_IOC_METRICS:
        mutex_lock(&hxt->mutex);
        if(hxt->ready) {
            mutex_unlock(&hxt->mutex);
            return -EINVAL;
        }
        if(copy_from_user(&hxt->metrics, (void __user *)arg, sizeof(hxt->metrics))) {
            mutex_unlock(&hxt->mutex);
            return -EFAULT;
        }
        if(hxt->metrics.left == hxt->metrics.right) {
            hxt->metrics.left = 0;
            hxt->metrics.right = 10000;
        }
        if(hxt->metrics.top == hxt->metrics.bottom) {
            hxt->metrics.top = 0;
            hxt->metrics.bottom = 10000;
        }
        mutex_unlock(&hxt->mutex);
        return 0;
    }
    return -ENOTTY;
}

static const struct file_operations hx_touch_misc_dev_fops = {
    .owner = THIS_MODULE,
    .open = hx_touch_misc_dev_open,
    .release = hx_touch_misc_dev_release,
    .read = hx_touch_misc_dev_read,
    .write = hx_touch_misc_dev_write,
    .unlocked_ioctl = hx_touch_misc_dev_ioctl,
};

/* ---- the Z2 bootload in the kernel -------------------------------------
 *
 * tools/z2-boot.c -Z, step for step and transfer for transfer, for a board
 * whose DT names the firmware: the iPad 2's Z2F13 (MTSPIBootloader_Z2).
 * z2-boot.c describes the HBPP packets and where each step comes from. */

/* One chip-select window, n bytes each way, in pieces of MAX_DATA_CHUNK:
 * z2-boot's xfer(), which writes and reads the misc device that way. */
static int z2_xfer(struct hx_touch_data *hxt, const u8 *tx, u8 *rx, size_t n)
{
    struct spi_transfer xfer = { .tx_buf = hxt->tx_data, .rx_buf = hxt->rx_data };
    size_t off, c;
    int ret = 0;

    gpiod_direction_output(hxt->gpiod_cs, 0);
    usleep_range(1000, 1200);
    for(off = 0; off < n && !ret; off += c) {
        c = min_t(size_t, n - off, MAX_DATA_CHUNK);
        memcpy(hxt->tx_data, tx + off, c);
        xfer.len = c;
        ret = spi_sync_transfer(hxt->spi, &xfer, 1);
        hx_touch_trace_spi(hxt, hxt->tx_data, hxt->rx_data, c);
        if(!ret && rx)
            memcpy(rx + off, hxt->rx_data, c);
    }
    gpiod_direction_output(hxt->gpiod_cs, 1);
    usleep_range(1000, 1200);
    return ret;
}

/* A transfer with chip select off, so the controller drives the clock to
 * its idle level (z2-boot's write and read of 4 bytes between the resets). */
static void z2_idle_xfer(struct hx_touch_data *hxt)
{
    struct spi_transfer xfer = { .tx_buf = hxt->tx_data, .rx_buf = hxt->rx_data, .len = 4 };

    memset(hxt->tx_data, 0, 4);
    spi_sync_transfer(hxt->spi, &xfer, 1);
    hx_touch_trace_spi(hxt, hxt->tx_data, hxt->rx_data, 4);
}

static void z2_arm_attn(struct hx_touch_data *hxt)
{
    reinit_completion(&hxt->irq_done);
}

static bool z2_wait_attn(struct hx_touch_data *hxt, unsigned ms)
{
    return wait_for_completion_timeout(&hxt->irq_done, msecs_to_jiffies(ms)) != 0;
}

static void z2_put32(u8 *p, u32 v)
{
    p[0] = v >> 8; p[1] = v; p[2] = v >> 24; p[3] = v >> 16;
}

static int z2_atn_ack(struct hx_touch_data *hxt, u16 *st)
{
    static const u8 tx[2] = { 0x1a, 0xa1 };
    u8 rx[2];
    int ret = z2_xfer(hxt, tx, rx, 2);

    if(!ret)
        *st = rx[0] << 8 | rx[1];
    return ret;
}

static int z2_long_atn_ack(struct hx_touch_data *hxt, u32 *v)
{
    static const u8 tx[8] = { 0x1a, 0xa1, 0x18, 0xe1, 0x18, 0xe1, 0x18, 0xe1 };
    u8 rx[8];
    int ret = z2_xfer(hxt, tx, rx, 8);

    if(!ret)
        *v = (u32)rx[4] << 24 | (u32)rx[5] << 16 | (u32)rx[2] << 8 | rx[3];
    return ret;
}

static bool z2_status_word(u16 w)
{
    return w == 0x18e1 || w == 0x1aa1 || w == 0x1f01 || w == 0x4879 ||
           w == 0x4969 || w == 0x4ad1 || w == 0x4bc1;
}

static bool z2_hbpp_check(struct hx_touch_data *hxt)
{
    u8 tx[16] = { 0x1a, 0xa1 }, rx[16];
    int i;

    for(i = 2; i < 16; i += 2) {
        tx[i] = 0x18;
        tx[i + 1] = 0xe1;
    }
    if(z2_xfer(hxt, tx, rx, 16))
        return false;
    return z2_status_word(rx[0] << 8 | rx[1]) && z2_status_word(rx[2] << 8 | rx[3]);
}

static int z2_reg_read(struct hx_touch_data *hxt, u32 addr, u32 *v)
{
    u8 p[8] = { 0x1c, 0x73 };
    u16 c;
    int ret;

    z2_put32(p + 2, addr);
    c = hx_touch_sum16(p + 2, 4);
    p[6] = c >> 8; p[7] = c;
    z2_arm_attn(hxt);
    ret = z2_xfer(hxt, p, NULL, 8);
    if(ret)
        return ret;
    z2_wait_attn(hxt, 20);
    ret = z2_long_atn_ack(hxt, v);
    hxt_trace(hxt, "read %08x = %08x\n", addr, *v);
    return ret;
}

static int z2_reg_write(struct hx_touch_data *hxt, u32 addr, u32 val, u32 mask)
{
    u8 p[16] = { 0x1e, 0x33 };
    u16 c, st = 0;
    int ret;

    z2_put32(p + 2, addr);
    z2_put32(p + 6, mask);
    z2_put32(p + 10, val);
    c = hx_touch_sum16(p + 2, 12);
    p[14] = c >> 8; p[15] = c;
    z2_arm_attn(hxt);
    ret = z2_xfer(hxt, p, NULL, 16);
    if(ret)
        return ret;
    z2_wait_attn(hxt, 20);
    ret = z2_atn_ack(hxt, &st);
    hxt_trace(hxt, "write %08x <- %08x (mask %08x): ack %04x\n", addr, val, mask, st);
    return ret ?: st == 0x4ad1 ? 0 : -EIO;
}

/* DATA packets of at most 0x3f0 bytes, each answered by ATN_ACK 4bc1, up to
 * five tries each; the length padded to whole words with zeros. */
static int z2_download(struct hx_touch_data *hxt, u32 addr, const u8 *src, size_t len)
{
    size_t alen = (len + 3) & ~(size_t)3, off, chunk, i, k;
    u8 *pkt = hxt->boot_pkt, *o = pkt + 2, w[4];
    u32 dsum;
    u16 st = 0;
    int tries, ret;

    for(off = 0; off < alen; off += chunk) {
        chunk = min_t(size_t, alen - off, 0x3f0);
        pkt[0] = 0x18; pkt[1] = 0xe1;
        o[0] = 0x30; o[1] = 0x01;
        o[2] = chunk >> 10; o[3] = chunk >> 2;
        z2_put32(o + 4, addr + off);
        o[8] = hx_touch_sum16(o + 2, 6) >> 8; o[9] = hx_touch_sum16(o + 2, 6);
        dsum = 0;
        for(i = 0; i < chunk; i += 4) {
            memset(w, 0, 4);
            k = off + i + 4 <= len ? 4 : len > off + i ? len - off - i : 0;
            memcpy(w, src + off + i, k);
            z2_put32(o + 10 + i, (u32)w[3] << 24 | (u32)w[2] << 16 | w[1] << 8 | w[0]);
            dsum += o[10 + i] + o[11 + i] + o[12 + i] + o[13 + i];
        }
        z2_put32(o + 10 + chunk, dsum);
        for(tries = 0; tries < 5; tries++) {
            z2_arm_attn(hxt);
            ret = z2_xfer(hxt, pkt, NULL, chunk + 16);
            if(ret)
                return ret;
            z2_wait_attn(hxt, 200);
            ret = z2_atn_ack(hxt, &st);
            if(ret)
                return ret;
            if(st == 0x4bc1)
                break;
        }
        if(st != 0x4bc1) {
            dev_err(&hxt->spi->dev, "download to %08x: ack %04x after 5 tries\n", addr + (u32)off, st);
            return -EIO;
        }
    }
    return 0;
}

static int z2_execute(struct hx_touch_data *hxt, u32 addr)
{
    u8 p[12] = { 0x1d, 0x53 };
    u16 c;

    z2_put32(p + 2, addr);
    z2_put32(p + 6, 1);
    c = hx_touch_sum16(p + 2, 8);
    p[10] = c >> 8; p[11] = c;
    return z2_xfer(hxt, p, NULL, 12);
}

/* A 16-byte command with its sum16, little-endian, in the last two bytes. */
static int z2_cmd(struct hx_touch_data *hxt, const u8 *in, u8 *r)
{
    u8 b[16];
    u16 s;

    memcpy(b, in, 16);
    s = hx_touch_sum16(b, 14);
    b[14] = s; b[15] = s >> 8;
    return z2_xfer(hxt, b, r, 16);
}

/* GET report as AppleMultitouchZ2SPI's control read does it: a stage-0
 * command, then stage 1 carrying the answer (z2-boot's ios_get). */
static void z2_get(struct hx_touch_data *hxt, u8 id, unsigned len, bool lng)
{
    u8 c[16] = { lng ? 0xe7 : 0xe6, id, 0, len }, r[16], b[64], a[64];
    u16 s = c[0] + id + len;
    unsigned n = lng ? len + 5 : 16;

    c[14] = s; c[15] = s >> 8;
    if(z2_xfer(hxt, c, r, 16) || n > sizeof(b))
        return;
    memset(b, 0, n);
    memcpy(b, c, 4);
    b[2] = 1;
    b[n - 2] = s; b[n - 1] = s >> 8;
    if(z2_xfer(hxt, b, a, n))
        return;
    if(id == 0xd9)
        memcpy(hxt->d9, a, n);
}

static void z2_set(struct hx_touch_data *hxt, u8 id, const u8 *data, u8 len)
{
    u8 c[16] = { 0xe4, id, len }, r[16];

    memcpy(c + 3, data, len);
    z2_cmd(hxt, c, r);
    memset(c, 0, 16);           /* a clean e1 00, as iOS sends it */
    c[0] = 0xe1;
    z2_cmd(hxt, c, r);
}

/* The surface from report d9, as z2-boot hands it over with METRICS: a
 * Z2F13's d9 carries width and height only, so the surface is 0..w, 0..h. */
static void z2_metrics(struct hx_touch_data *hxt)
{
    const u8 *d = hxt->d9;
    struct hxt_metrics m = { 0, 0, 0, 0 };

    if(d[0] == 0xe7 && d[1] == 0xd9 && d[2] == 0) {
        int w = d[3] | d[4] << 8, h = d[7] | d[8] << 8;

        m.left = (s16)(d[11] | d[12] << 8);
        m.top = (s16)(d[13] | d[14] << 8);
        m.right = (s16)(d[15] | d[16] << 8);
        m.bottom = (s16)(d[17] | d[18] << 8);
        if(w > 0 && h > 0 && !(m.right > m.left && m.bottom > m.top &&
                               m.left > -w / 4 && m.right < w + w / 4 &&
                               m.top > -h / 4 && m.bottom < h + h / 4)) {
            m.left = 0; m.right = w;
            m.top = 0; m.bottom = h;
        }
    }
    if(m.left == m.right) {
        m.left = 0;
        m.right = 10000;
    }
    if(m.top == m.bottom) {
        m.top = 0;
        m.bottom = 10000;
    }
    mutex_lock(&hxt->mutex);
    hxt->metrics = m;
    mutex_unlock(&hxt->mutex);
}

/* MTSPIBootloader_Z2::performCalibSeq: unless the chip reads back version
 * 0x5a020028, fll-mval and three fixed writes; then the calibration
 * request, 65 ms, its ATN_ACK.  Errors are logged and passed over, as
 * z2-boot does. */
static void z2_calib_seq(struct hx_touch_data *hxt)
{
    static const u8 req[2] = { 0x1f, 0x01 };
    u8 res[2];
    u32 ver = 0;
    u16 st;

    z2_reg_read(hxt, 0x10008ffc, &ver);
    if(ver != 0x5a020028) {
        z2_reg_write(hxt, 0x10001c04, hxt->fll_mval, 0x1fff);
        z2_reg_write(hxt, 0x10001c08, 0x840000, 0xff0000);
        z2_reg_write(hxt, 0x1000300c, 5, 0x85);
        z2_reg_write(hxt, 0x1000304c, 0x20, 0xffffffff);
    }
    z2_arm_attn(hxt);
    z2_xfer(hxt, req, res, 2);
    msleep(65);
    z2_wait_attn(hxt, 100);
    z2_atn_ack(hxt, &st);
}

/* The post-boot dialogue iOS has (logs/ios-mtlog1.txt): device info, the
 * GETs, then bf and af twice, which start the scan. */
static void z2_start_scan(struct hx_touch_data *hxt)
{
    static const u8 af[1] = { 0 };
    u8 c[16] = { 0xe2 }, res[16];

    z2_cmd(hxt, c, res);
    z2_cmd(hxt, c, res);
    z2_get(hxt, 0xd1, 1, false);
    z2_get(hxt, 0xd3, 12, true);
    z2_get(hxt, 0xd0, 8, false);
    z2_get(hxt, 0xa1, 6, false);
    z2_get(hxt, 0xd9, 16, true);
    z2_set(hxt, 0xbf, hxt->scan_report, 4);
    z2_set(hxt, 0xaf, af, 1);
    z2_set(hxt, 0xbf, hxt->scan_report, 4);
    z2_set(hxt, 0xaf, af, 1);
}

static int z2_boot_sequence(struct hx_touch_data *hxt, const struct firmware *fw,
                            const struct firmware *cal)
{
    u16 st;
    int ret;

    hx_touch_reset(hxt);
    z2_idle_xfer(hxt);
    usleep_range(1000, 1200);
    z2_arm_attn(hxt);
    hx_touch_reset(hxt);
    if(!z2_wait_attn(hxt, 500))
        hxt_trace(hxt, "no boot ATTN in 500 ms\n");
    if(!z2_hbpp_check(hxt)) {
        dev_err(&hxt->spi->dev, "the digitizer is not in HBPP\n");
        return -ENODEV;
    }

    if(hxt->cal_first) {
        ret = z2_download(hxt, hxt->cal_addr, cal->data, cal->size);
        if(ret)
            return ret;
    }
    z2_arm_attn(hxt);
    ret = z2_xfer(hxt, fw->data, NULL, fw->size);
    if(ret)
        return ret;
    z2_wait_attn(hxt, 200);
    ret = z2_atn_ack(hxt, &st);
    if(ret)
        return ret;
    if(st != 0x4bc1) {
        dev_err(&hxt->spi->dev, "firmware not accepted: ack %04x\n", st);
        return -EIO;
    }
    if(!hxt->cal_first) {
        ret = z2_download(hxt, hxt->cal_addr, cal->data, cal->size);
        if(ret)
            return ret;
    }

    z2_calib_seq(hxt);

    /* enable_download is let go with EXECUTE: held after it, the Z2F13
     * falls back into HBPP */
    z2_arm_attn(hxt);
    ret = z2_execute(hxt, hxt->exec_addr);
    if(hxt->gpiod_dl)
        gpiod_direction_output(hxt->gpiod_dl, 0);
    if(ret)
        return ret;
    msleep(40);
    z2_wait_attn(hxt, 200);

    z2_start_scan(hxt);
    z2_metrics(hxt);
    return hx_touch_ready(hxt);
}

static int z2_boot(struct hx_touch_data *hxt, const struct firmware *fw, const struct firmware *cal)
{
    int ret;

    ret = hx_touch_power_on(hxt);
    if(ret)
        return ret;
    if(hxt->gpiod_dl)
        gpiod_direction_output(hxt->gpiod_dl, 1);
    ret = z2_boot_sequence(hxt, fw, cal);
    if(ret) {
        if(hxt->gpiod_dl)
            gpiod_direction_output(hxt->gpiod_dl, 0);
        hx_touch_power_off(hxt);
    }
    return ret;
}

static void z2_fw_loaded(const struct firmware *fw, void *context)
{
    struct hx_touch_data *hxt = context;
    struct device *dev = &hxt->spi->dev;
    const struct firmware *cal = NULL;
    int ret = -ENOENT;

    if(!fw)
        dev_err(dev, "%s not found\n", hxt->fw_name);
    else
        ret = request_firmware(&cal, hxt->cal_name, dev);
    if(!ret)
        ret = z2_boot(hxt, fw, cal);

    if(ret) {
        hxt->boot = Z2_BOOT_FAILED;
        dev_err(dev, "Z2 bootload failed (%d); /dev/hx-touch is free for z2-boot\n", ret);
    } else {
        hxt->boot = Z2_BOOT_READY;
        dev_info(dev, "Z2 firmware loaded (%zu bytes, calibration %zu), surface x %d..%d y %d..%d\n",
                 fw->size, cal->size, hxt->metrics.left, hxt->metrics.right,
                 hxt->metrics.top, hxt->metrics.bottom);
    }
    release_firmware(cal);
    release_firmware(fw);
}

/* firmware-name = firmware, calibration; and the board's values.  Without
 * firmware-name the bootload stays in userspace, as before. */
static void hx_touch_parse_boot(struct hx_touch_data *hxt)
{
    struct device_node *np = hxt->spi->dev.of_node;

    if(!hxt_kload || of_property_read_string_index(np, "firmware-name", 0, &hxt->fw_name))
        return;
    if(of_property_read_string_index(np, "firmware-name", 1, &hxt->cal_name) ||
       of_property_read_u32(np, "apple,fll-mval", &hxt->fll_mval) ||
       of_property_read_u32(np, "apple,exec-addr", &hxt->exec_addr) ||
       of_property_read_u32(np, "apple,cal-addr", &hxt->cal_addr) ||
       of_property_read_u8_array(np, "apple,scan-report", hxt->scan_report, 4)) {
        dev_err(&hxt->spi->dev, "firmware-name without the Z2 bootload's values; leaving it to userspace\n");
        return;
    }
    hxt->cal_first = of_property_read_bool(np, "apple,cal-first");
    hxt->boot = Z2_BOOT_LOADING;
}

/* none (userspace bootload), loading, ready or failed: stage 2 reads it to
 * decide whether to start z2-boot. */
static ssize_t z2_boot_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    static const char * const names[] = { "none", "loading", "ready", "failed" };
    struct hx_touch_data *hxt = spi_get_drvdata(to_spi_device(dev));

    return sysfs_emit(buf, "%s\n", names[hxt->boot]);
}
static DEVICE_ATTR_RO(z2_boot);

static struct attribute *hx_touch_attrs[] = {
    &dev_attr_z2_boot.attr,
    NULL
};
ATTRIBUTE_GROUPS(hx_touch);

static int hx_touch_spi_create_touch_input(struct hx_touch_data *hxt)
{
    struct input_dev *input;
    int ret;

    input = devm_input_allocate_device(&hxt->spi->dev);
    if(!input)
        return -ENOMEM;

    hxt->input_dev = input;

    input_set_abs_params(input, ABS_MT_POSITION_X, 0, 4096, 0, 0);
    input_abs_set_res(input, ABS_MT_POSITION_X, 1);
    input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 4096, 0, 0);
    input_abs_set_res(input, ABS_MT_POSITION_Y, 1);
    input_set_abs_params(input, ABS_MT_WIDTH_MAJOR, 0, 65535, 0, 0);
    input_set_abs_params(input, ABS_MT_WIDTH_MINOR, 0, 65535, 0, 0);
    input_set_abs_params(input, ABS_MT_ORIENTATION, -32768, 32767, 0, 0);
    touchscreen_parse_properties(input, true, &hxt->prop);
    input_mt_init_slots(input, 10, INPUT_MT_DIRECT);

    input->name = "S5L8940X Capacitive TouchScreen";
    input->phys = "input/ts";
    input->id.bustype = BUS_SPI;
    input->id.vendor = 0x05ac;
    input->id.product = 0x0001;
    input->id.version = 0x0000;

    ret = input_register_device(input);
    if(ret) {
        dev_err(&hxt->spi->dev, "failed to register input device: %d.", ret);
        return ret;
    }

    return 0;
}

static int hx_touch_spi_probe(struct spi_device *spi)
{
    struct hx_touch_data *hxt;
    struct miscdevice *misc_dev;
    int ret;

    spi->bits_per_word = 8;
    spi->mode = SPI_MODE_0;
    ret = spi_setup(spi);
    if(ret)
        return ret;

    hxt = devm_kzalloc(&spi->dev, sizeof(*hxt), GFP_KERNEL);
    if(!hxt)
        return -ENOMEM;

    mutex_init(&hxt->mutex);
    init_completion(&hxt->irq_done);

    hxt->spi = spi;
    spi_set_drvdata(spi, hxt);

    hxt->regu_hv = devm_regulator_get(&spi->dev, "hv");
    if(IS_ERR(hxt->regu_hv)) {
        if(PTR_ERR(hxt->regu_hv) == -EPROBE_DEFER)
            return PTR_ERR(hxt->regu_hv);
        dev_warn(&spi->dev, "touch panel may not function, missing 'hv-supply': %ld.", PTR_ERR(hxt->regu_hv));
        hxt->regu_hv = NULL;
    }

    hxt->regu_core = devm_regulator_get(&spi->dev, "core");
    if(IS_ERR(hxt->regu_core)) {
        if(PTR_ERR(hxt->regu_core) == -EPROBE_DEFER)
            return PTR_ERR(hxt->regu_core);
        dev_warn(&spi->dev, "touch panel may not function, missing 'core-supply': %ld.", PTR_ERR(hxt->regu_core));
        hxt->regu_core = NULL;
    }

    hxt->regu_pmuclk = devm_regulator_get(&spi->dev, "pmuclk");
    if(IS_ERR(hxt->regu_pmuclk)) {
        if(PTR_ERR(hxt->regu_pmuclk) == -EPROBE_DEFER)
            return PTR_ERR(hxt->regu_pmuclk);
        dev_warn(&spi->dev, "no 'pmuclk-supply' (ADT clock_enable-pmu): %ld.", PTR_ERR(hxt->regu_pmuclk));
        hxt->regu_pmuclk = NULL;
    }

    hxt->gpiod_reset = devm_gpiod_get_index(&spi->dev, "reset", 0, 0);
    if(IS_ERR(hxt->gpiod_reset)) {
        if(PTR_ERR(hxt->gpiod_reset) != -EPROBE_DEFER)
            dev_err(&spi->dev, "failed to get 'reset-gpios': %ld\n", PTR_ERR(hxt->gpiod_reset));
        return PTR_ERR(hxt->gpiod_reset);
    }

    hxt->gpiod_cs = devm_gpiod_get_index(&spi->dev, "cs", 0, 0);
    if(IS_ERR(hxt->gpiod_cs)) {
        if(PTR_ERR(hxt->gpiod_cs) != -EPROBE_DEFER)
            dev_err(&spi->dev, "failed to get 'cs-gpios': %ld\n", PTR_ERR(hxt->gpiod_cs));
        return PTR_ERR(hxt->gpiod_cs);
    }

    hxt->gpiod_irq = devm_gpiod_get_index(&spi->dev, "irq", 0, 0);
    if(IS_ERR(hxt->gpiod_irq)) {
        if(PTR_ERR(hxt->gpiod_irq) != -EPROBE_DEFER)
            dev_err(&spi->dev, "failed to get 'irq-gpios': %ld\n", PTR_ERR(hxt->gpiod_irq));
        return PTR_ERR(hxt->gpiod_irq);
    }

    hxt->gpiod_dl = devm_gpiod_get_optional(&spi->dev, "download", GPIOD_OUT_LOW);
    if(IS_ERR(hxt->gpiod_dl)) {
        if(PTR_ERR(hxt->gpiod_dl) != -EPROBE_DEFER)
            dev_err(&spi->dev, "failed to get 'download-gpios': %ld\n", PTR_ERR(hxt->gpiod_dl));
        return PTR_ERR(hxt->gpiod_dl);
    }

    hxt->clk = devm_clk_get(&spi->dev, NULL);
    if(IS_ERR(hxt->clk))
        return PTR_ERR(hxt->clk);

    hxt->virq = gpiod_to_irq(hxt->gpiod_irq);
    if(hxt->virq < 0) {
        dev_err(&spi->dev, "IRQ GPIO is not usable as an IRQ: %d.\n", hxt->virq);
        return hxt->virq;
    }

    if(of_property_read_u32_index(spi->dev.of_node, "generation", 0, &hxt->generation))
        hxt->generation = 2;

    hxt->metrics.left = 0;
    hxt->metrics.right = 10000;
    hxt->metrics.top = 0;
    hxt->metrics.bottom = 10000;

    gpiod_direction_output(hxt->gpiod_reset, 0);
    gpiod_direction_output(hxt->gpiod_cs, 0);

    ret = hx_touch_spi_create_touch_input(hxt);
    if(ret)
        return ret;

    ret = devm_request_threaded_irq(&spi->dev, hxt->virq, NULL, hx_touch_irq_handler, IRQF_TRIGGER_FALLING | IRQF_ONESHOT, "apple-z2", hxt);
    if(ret)
        return ret;
    disable_irq(hxt->virq);

    hx_touch_parse_boot(hxt);

    misc_dev = &hxt->misc_dev;
    misc_dev->minor = MISC_DYNAMIC_MINOR;
    misc_dev->name = "hx-touch";
    misc_dev->fops = &hx_touch_misc_dev_fops;
    ret = misc_register(misc_dev);
    if(ret) {
        dev_err(&spi->dev, "failed to register control device: %d.\n", ret);
        return ret;
    }

    /* Asynchronous: the files may be in an initramfs not unpacked yet. */
    if(hxt->boot == Z2_BOOT_LOADING) {
        ret = request_firmware_nowait(THIS_MODULE, FW_ACTION_UEVENT, hxt->fw_name, &spi->dev,
                                      GFP_KERNEL, hxt, z2_fw_loaded);
        if(ret) {
            hxt->boot = Z2_BOOT_FAILED;
            dev_err(&spi->dev, "Z2 bootload not started: %d\n", ret);
        }
    }

    return 0;
}

static const struct of_device_id hx_touch_of_match[] = {
    { .compatible = "apple,z2-multitouch" },
    { },
};

static struct spi_driver hx_touch_spi_driver = {
    .driver = {
        .name = "apple-z2",
        .of_match_table = of_match_ptr(hx_touch_of_match),
        .dev_groups = hx_touch_groups,
    },
    .probe = hx_touch_spi_probe,
};

module_spi_driver(hx_touch_spi_driver);

MODULE_DESCRIPTION("S5L8940X multi-touch driver");
MODULE_AUTHOR("Corellium LLC");
MODULE_LICENSE("GPL v2");
