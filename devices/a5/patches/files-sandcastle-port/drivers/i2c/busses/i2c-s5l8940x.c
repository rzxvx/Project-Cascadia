/*
 * I2C bus driver for S5L8940X (Apple A5) SoCs
 *
 * Copyright (C) 2020 Corellium LLC
 *
 * Based on:
 * Copyright (C) 2015 Paradox Innovation Ltd.
 *
 * Controller is definitely derived from PASemi I2C,
 * but that driver is polling and we can do better.
 */

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pinctrl/consumer.h>

#define REG_MTXFIFO             0x00
#define  REG_MTXFIFO_READ       0x00000400
#define  REG_MTXFIFO_STOP       0x00000200
#define  REG_MTXFIFO_START      0x00000100
#define  REG_MTXFIFO_DATA_MASK  0x000000ff
#define REG_MRXFIFO             0x04
#define  REG_MRXFIFO_EMPTY      0x00000100
#define  REG_MRXFIFO_DATA_MASK  0x000000ff
#define REG_FIFOLVL             0x08
#define  REG_FIFOLVL_RX_SHIFT   8
#define  REG_FIFOLVL_RX_MASK    0x0000ff00
#define REG_RESET               0x10
#define  REG_RESET_BIT          0x80000000
#define REG_SMSTA               0x14
#define  REG_SMSTA_XIP          0x10000000   /* transfer in progress (pasemi's name) */
#define  REG_SMSTA_XEN          0x08000000
#define  REG_SMSTA_ERROR        0x00800040
#define  REG_SMSTA_MTN          0x00200000
#define  REG_SMSTA_RXDONE       0x00100000
#define REG_CTL                 0x1c
#define  REG_CTL_REV6_UNK       0x00000800
#define  REG_CTL_ENABLE         0x00000100   /* iBoot writes CTL = clkdiv | 0x100 */
#define  REG_CTL_UNK600         0x00000600   /* and ORs 0x600 in at init */
#define  REG_CTL_MRR            0x00000400
#define  REG_CTL_MTR            0x00000200
#define  REG_CTL_CLKDIV_MASK    0x000000ff
#define REG_IRQMASK             0x18
#define REG_REV                 0x28
#define REG_RDCOUNT             0x2c
#define  REG_RDCOUNT_SHIFT      8
#define  REG_RDCOUNT_MASK       0x0000ff00
#define REG_TBUF                0x30
#define REG_FILTER              0x38
#define  REG_FILTER_DFLT        0x00000200
#define REG_LOCK                0x44

#define DEFAULT_FREQ            100000
/*
 * A write is reported done on XEN, which the controller raises once its FIFO
 * has taken the bytes -- not when they and the STOP are out on the bus; a
 * three-byte PMU write at 100 kHz takes ~300 us on the wire.  Every transfer
 * starts with a controller reset, so a transfer begun right behind a write
 * cut that write off: the PMU's REG_ON for the Wi-Fi chip (0x64) kept its
 * old value whenever the regulator core went on to read the next register
 * ~200 us later (regmap trace, 2026-10-02), and the chip was never powered
 * off.  So a transfer waits for XIP to clear and for this long after the
 * last write.
 */
#define WRITE_GAP_US            1000
#define TIMEOUT_MS              100
#define MTXFIFO_CHUNK           16

struct apple_s5l8940x_i2c {
    struct i2c_adapter adap;
    struct device *dev;
    void __iomem *base;
    struct clk *clk;
    unsigned int frequency;
    struct pinctrl *pctrl;

    unsigned int hw_rev;
    unsigned int clkdiv;
    ktime_t last_write;

    struct i2c_msg *msg;
    unsigned int compl_ptr, tx_ptr;
    int last;
    spinlock_t lock;
    struct mutex mtx;
    struct completion done;
    int error;
};

static void apple_s5l8940x_i2c_continue_write(struct apple_s5l8940x_i2c *i2c, unsigned max)
{
    struct i2c_msg *msg = i2c->msg;
    unsigned endflag = 0;

    while(i2c->tx_ptr < msg->len) {
        if(!max)
            break;
        if(i2c->tx_ptr + 1 == msg->len && i2c->last)
            endflag = REG_MTXFIFO_STOP;
        writel(endflag | msg->buf[i2c->tx_ptr], i2c->base + REG_MTXFIFO);
        i2c->tx_ptr ++;
        max --;
    }
}

static void apple_s5l8940x_i2c_continue_read(struct apple_s5l8940x_i2c *i2c)
{
    struct i2c_msg *msg = i2c->msg;
    unsigned num, rxdata;

    num = (readl(i2c->base + REG_FIFOLVL) & REG_FIFOLVL_RX_MASK) >> REG_FIFOLVL_RX_SHIFT;
    while(num --) {
        rxdata = readl(i2c->base + REG_MRXFIFO);
        if(i2c->compl_ptr < msg->len) {
            msg->buf[i2c->compl_ptr] = rxdata;
            i2c->compl_ptr ++;
        }
    }
}

static irqreturn_t apple_s5l8940x_i2c_irq(int irq, void *dev_id)
{
    struct apple_s5l8940x_i2c *i2c = dev_id;
    struct i2c_msg *msg;
    unsigned long flags;
    unsigned status;

    spin_lock_irqsave(&i2c->lock, flags);

    /* Polling can finish before a pending IRQ arrives. Never acknowledge
     * the status of a subsequent polled combined transfer in that IRQ. */
    msg = i2c->msg;
    if(!msg) {
        writel(0, i2c->base + REG_IRQMASK);
        goto out;
    }

    status = readl(i2c->base + REG_SMSTA);
    /* A pending IRQ can also land just after the next message starts.
     * Even a zero-length write must wait for its own XEN or error. */
    if(!(status & (REG_SMSTA_XEN | REG_SMSTA_MTN | REG_SMSTA_ERROR)) &&
       !((msg->flags & I2C_M_RD) && (status & REG_SMSTA_RXDONE)))
        goto out;

    writel(0, i2c->base + REG_IRQMASK);
    writel(status, i2c->base + REG_SMSTA);

    if(status & REG_SMSTA_ERROR) {
        i2c->error = -EIO;
    } else if(status & REG_SMSTA_MTN) {
        i2c->error = -ENXIO;
    } else if(msg->flags & I2C_M_RD) {
        apple_s5l8940x_i2c_continue_read(i2c);
        if(i2c->compl_ptr < msg->len) {
            writel(REG_SMSTA_MTN | REG_SMSTA_RXDONE | REG_SMSTA_ERROR, i2c->base + REG_IRQMASK);
            goto out;
        }
    } else {
        if(status & REG_SMSTA_XEN) {
            i2c->compl_ptr = i2c->tx_ptr;
            if(i2c->tx_ptr < msg->len) {
                writel(1, i2c->base + REG_LOCK);
                apple_s5l8940x_i2c_continue_write(i2c, MTXFIFO_CHUNK);
                writel(0, i2c->base + REG_LOCK);
            }
        }
        if(i2c->compl_ptr < msg->len) {
            writel(REG_SMSTA_MTN | REG_SMSTA_XEN | REG_SMSTA_ERROR, i2c->base + REG_IRQMASK);
            goto out;
        }
    }

    i2c->msg = NULL;
    complete(&i2c->done);
out:
    spin_unlock_irqrestore(&i2c->lock, flags);

    return IRQ_HANDLED;
}

static void apple_s5l8940x_i2c_start_read(struct apple_s5l8940x_i2c *i2c)
{
    struct i2c_msg *msg = i2c->msg;

    writel((readl(i2c->base + REG_RDCOUNT) & ~REG_RDCOUNT_MASK) | (msg->len << REG_RDCOUNT_SHIFT), i2c->base + REG_RDCOUNT);

    if(!(msg->flags & I2C_M_NOSTART))
        writel(REG_MTXFIFO_START | (msg->addr << 1) | 1, i2c->base + REG_MTXFIFO);
    writel(REG_MTXFIFO_READ | (i2c->last ? REG_MTXFIFO_STOP : 0) | msg->len, i2c->base + REG_MTXFIFO);

    writel(REG_SMSTA_MTN | REG_SMSTA_RXDONE | REG_SMSTA_ERROR, i2c->base + REG_IRQMASK);
}

static void apple_s5l8940x_i2c_start_write(struct apple_s5l8940x_i2c *i2c)
{
    struct i2c_msg *msg = i2c->msg;
    unsigned max = MTXFIFO_CHUNK;
    unsigned endflag = 0;

    if(!(msg->flags & I2C_M_NOSTART)) {
        endflag = (!msg->len && i2c->last) ? REG_MTXFIFO_STOP : 0;
        writel(REG_MTXFIFO_START | endflag | (msg->addr << 1), i2c->base + REG_MTXFIFO);
        max --;
    }

    apple_s5l8940x_i2c_continue_write(i2c, max);

    writel(REG_SMSTA_MTN | REG_SMSTA_XEN | REG_SMSTA_ERROR, i2c->base + REG_IRQMASK);
}

/*
 * A register access is always "write the address, then read the data", and on
 * this controller that has to be ONE transaction.  MTXFIFO words carry
 * START/STOP/READ flags, so a repeated START is just a second START queued
 * behind the address bytes -- the controller executes the whole sequence.
 *
 * Doing it as two transactions fails both ways, and we tried both: end the
 * address write with a STOP and the PMU's register pointer is gone, so every
 * register in 0x00..0xff read back as the same byte; leave the STOP off and
 * wait for the write to complete on its own and the controller rejects the
 * dangling transaction outright.
 */
/*
 * A register access is "write the address, then read the data", and on this
 * controller that is ONE transaction.  This follows iBoot's own routine
 * (iBEC 2261.30.37, 0xbae0), which is the reference for this hardware:
 *
 *      SMSTA   = 0x08200000                 clear XEN | MTN
 *      MTXFIFO = START | (addr << 1)        address write, no STOP
 *      MTXFIFO = <register address bytes>
 *      MTXFIFO = START | (addr << 1) | 1    repeated start, read
 *      MTXFIFO = len | READ | STOP
 *      then pull bytes out of MRXFIFO until it stops reporting EMPTY,
 *      watching MTN for a NAK.
 *
 * Note iBoot never touches RDCOUNT and never waits on RXDONE: the count rides
 * along in the read command word and the data is taken straight from the FIFO.
 * Doing this as two transactions fails both ways, and we measured both -- a
 * STOP after the address loses the PMU's register pointer (every register read
 * back 0xa5), and leaving the STOP off between two separate transfers makes
 * the controller reject the dangling transaction.
 */
static int apple_s5l8940x_i2c_xfer_combined(struct apple_s5l8940x_i2c *i2c,
                                            struct i2c_msg *w, struct i2c_msg *r)
{
    unsigned int i, guard;
    u32 v;

    writel(REG_SMSTA_XEN | REG_SMSTA_MTN, i2c->base + REG_SMSTA);

    writel(REG_MTXFIFO_START | (w->addr << 1), i2c->base + REG_MTXFIFO);
    for(i = 0; i < w->len; i++)
        writel(w->buf[i], i2c->base + REG_MTXFIFO);

    writel(REG_MTXFIFO_START | (r->addr << 1) | 1, i2c->base + REG_MTXFIFO);
    writel(REG_MTXFIFO_READ | REG_MTXFIFO_STOP | r->len, i2c->base + REG_MTXFIFO);

    for(i = 0; i < r->len; i++) {
        guard = TIMEOUT_MS * 100;   /* 10us per turn */
        for(;;) {
            v = readl(i2c->base + REG_MRXFIFO);
            if(!(v & REG_MRXFIFO_EMPTY))
                break;
            if(readl(i2c->base + REG_SMSTA) & REG_SMSTA_MTN) {
                writel(readl(i2c->base + REG_CTL) | REG_CTL_MTR, i2c->base + REG_CTL);
                writel(REG_SMSTA_MTN, i2c->base + REG_SMSTA);
                return -ENXIO;
            }
            if(!guard--) {
                dev_err(i2c->dev, "read stalled at byte %u, SMSTA=%#x\n",
                        i, readl(i2c->base + REG_SMSTA));
                return -ETIMEDOUT;
            }
            udelay(10);
        }
        r->buf[i] = v & REG_MRXFIFO_DATA_MASK;
    }

    return 0;
}

static int apple_s5l8940x_i2c_xfer_msg(struct apple_s5l8940x_i2c *i2c, struct i2c_msg *msg, int first, int last)
{
    unsigned long timeout = msecs_to_jiffies(TIMEOUT_MS);
    unsigned long flags;

    spin_lock_irqsave(&i2c->lock, flags);
    i2c->msg = msg;
    i2c->compl_ptr = 0;
    i2c->tx_ptr = 0;
    /* Honour the real end-of-transaction instead of forcing it on every
     * message.  This used to be hardcoded to 1, so a register read -- write
     * the address, then read the data -- ended the address write with a STOP
     * and began the read with a fresh START.  The PMU's register pointer does
     * not survive that, and every register in the 0x00..0xff bank came back
     * as the same byte (0xa5) no matter which one we asked for.  With last
     * taken per message the address write leaves the bus held and the read
     * follows on a repeated START, which is what a register-addressed device
     * expects.  (The note that used to sit here, that the controller dislikes
     * leaving a transaction hanging, was written while the polling loop was
     * broken and no transfer completed at all.) */
    i2c->last = last;
    i2c->error = 0;

    reinit_completion(&i2c->done);

    writel(1, i2c->base + REG_LOCK);

    if(msg->flags & I2C_M_RD)
        apple_s5l8940x_i2c_start_read(i2c);
    else
        apple_s5l8940x_i2c_start_write(i2c);

    writel(0, i2c->base + REG_LOCK);

    spin_unlock_irqrestore(&i2c->lock, flags);

    /* The transfer is driven by polling: we call the handler ourselves
     * whenever the controller has something to service.  The interrupt does
     * arrive -- i2c0's is hwirq 18, the ADT's 0x12, one for each message armed
     * here (a backlight change is three, a single read one).  It was thought
     * lost while the DTS gave i2c0 hwirq 10, which the ADT gives the scaler.
     * Polling stays because it works with interrupts off: the PMU's power-off
     * writes run that way, and the combined write-then-read above polls with
     * IRQMASK at 0, as iBoot does.  The interrupt runs the same handler under
     * the same lock. Retire the message before signalling completion so
     * the other caller cannot finish it twice or rearm a failed transfer.
     *
     * The condition used to be MTN | RXDONE | ERROR, leaving out XEN.  XEN is
     * exactly the bit a write completes on, so every write to the PMU ran the
     * full 100 ms and was then reported as a timeout with SMSTA = 0x08010118
     * -- XEN set, sitting there ignored.  Wait on XEN as well, and let the
     * handler decide when the message is actually finished: a write longer
     * than one FIFO chunk needs several rounds before it completes. */
    {
        unsigned int poll_us = TIMEOUT_MS * 1000;
        u32 smsta;

        timeout = 0;
        while(poll_us) {
            smsta = readl(i2c->base + REG_SMSTA);
            if(smsta & (REG_SMSTA_XEN | REG_SMSTA_MTN | REG_SMSTA_RXDONE | REG_SMSTA_ERROR))
                apple_s5l8940x_i2c_irq(0, i2c);
            if(try_wait_for_completion(&i2c->done)) {
                timeout = 1;
                break;
            }
            udelay(10);
            poll_us -= 10;
        }
        if(!timeout)
            dev_err(i2c->dev, "transfer timed out, SMSTA=%#x\n",
                    readl(i2c->base + REG_SMSTA));
    }

    if(timeout == 0) {
        spin_lock_irqsave(&i2c->lock, flags);
        i2c->msg = NULL;
        writel(REG_SMSTA_XEN | REG_SMSTA_MTN | REG_SMSTA_ERROR, i2c->base + REG_SMSTA);
        writel(0, i2c->base + REG_IRQMASK);
        writel(REG_RESET_BIT, i2c->base + REG_RESET);
        spin_unlock_irqrestore(&i2c->lock, flags);
        return -ETIMEDOUT;
    }

    return i2c->error;
}

/* The transfer itself: polled, so it runs with interrupts off as well. */
static int apple_s5l8940x_i2c_do_xfer(struct apple_s5l8940x_i2c *i2c, struct i2c_msg *msgs, int num)
{
    int i, ret;

    {
        s64 since = ktime_us_delta(ktime_get(), i2c->last_write);
        unsigned int spin = WRITE_GAP_US;

        if (since >= 0 && since < WRITE_GAP_US)
            udelay(WRITE_GAP_US - since);
        while ((readl(i2c->base + REG_SMSTA) & REG_SMSTA_XIP) && spin--)
            udelay(1);
    }

    /* iBoot (iBEC 2261.30.37, i2c_init at 0xb9dc and the baud setup at 0xbaa0)
     * leaves this register at clkdiv | 0x100 | 0x600.  We were writing bare
     * clkdiv -- 0x800 only applies from rev 6 and this core is rev 1 -- so the
     * controller ran without whatever those bits enable. */
    writel(i2c->clkdiv | REG_CTL_ENABLE | REG_CTL_UNK600 |
           (i2c->hw_rev >= 6 ? REG_CTL_REV6_UNK : 0), i2c->base + REG_CTL);
    writel(REG_SMSTA_XEN | REG_SMSTA_MTN | REG_SMSTA_ERROR, i2c->base + REG_SMSTA);
    writel(0, i2c->base + REG_IRQMASK);
    writel(REG_RESET_BIT, i2c->base + REG_RESET);
    writel(readl(i2c->base + REG_FILTER) | REG_FILTER_DFLT, i2c->base + REG_FILTER);

    if(num == 2 && !(msgs[0].flags & I2C_M_RD) && (msgs[1].flags & I2C_M_RD) &&
       msgs[0].addr == msgs[1].addr) {
        ret = apple_s5l8940x_i2c_xfer_combined(i2c, &msgs[0], &msgs[1]);
        return ret ? ret : num;
    }

    for(i=0; i<num; i++) {
        ret = apple_s5l8940x_i2c_xfer_msg(i2c, &msgs[i], i == 0, i == num - 1);
        if(!(msgs[i].flags & I2C_M_RD))
            i2c->last_write = ktime_get();
        if(ret)
            return ret;
    }

    return num;
}

static int apple_s5l8940x_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
    struct apple_s5l8940x_i2c *i2c = adap->algo_data;
    int ret;

    /* An early version returned from inside the transfer with this still
     * held, so the very next transfer blocked for good and the boot stopped
     * dead right after the first failed PMU access: one lock, one unlock. */
    mutex_lock(&i2c->mtx);
    ret = apple_s5l8940x_i2c_do_xfer(i2c, msgs, num);
    mutex_unlock(&i2c->mtx);
    return ret;
}

/* Power-off: the PMU's last writes happen with interrupts off and the other
 * CPU stopped, where the mutex cannot be taken (and nobody else can hold the
 * bus).  The transfer polls anyway, so it is the same code without the lock. */
static int apple_s5l8940x_i2c_xfer_atomic(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
    return apple_s5l8940x_i2c_do_xfer(adap->algo_data, msgs, num);
}

static int apple_s5l8940x_i2c_init_hw(struct apple_s5l8940x_i2c *i2c)
{
    unsigned long clk_rate = clk_get_rate(i2c->clk);
    unsigned int clkdiv;

    /* The pinmux hack that used to live here forced pins 4 and 5, which are
     * not this bus: the ADT puts I2C0 on 0x0604 and 0x0605, linear pins 52
     * and 53, and a dump of the pad registers shows iBoot already leaves both
     * muxed to the peripheral (PERIPH set, 0x621).  Writing pins 4,5 only
     * clobbered two unrelated pads. */

    clkdiv = DIV_ROUND_UP(clk_rate, 16 * i2c->frequency);
    if(clkdiv < 4)
        clkdiv = 4;
    if(clkdiv > 255) {
        dev_err(i2c->dev, "can't set bus speed of %u Hz\n", i2c->frequency);
        return -EINVAL;
    }

    i2c->hw_rev = readl(i2c->base + REG_REV);
    i2c->clkdiv = clkdiv;
    dev_err(i2c->dev, "Hx I2C core rev %d, clkdiv %d.\n", i2c->hw_rev, i2c->clkdiv);

    return 0;
}

static u32 apple_s5l8940x_i2c_func(struct i2c_adapter *adap)
{
    return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm apple_s5l8940x_i2c_algorithm = {
    .master_xfer    = apple_s5l8940x_i2c_xfer,
    .master_xfer_atomic = apple_s5l8940x_i2c_xfer_atomic,
    .functionality  = apple_s5l8940x_i2c_func,
};

static int apple_s5l8940x_i2c_probe(struct platform_device *pdev)
{
    struct device_node *np = pdev->dev.of_node;
    struct apple_s5l8940x_i2c *i2c;
    struct resource *r;
    int ret = 0, irq;

    i2c = devm_kzalloc(&pdev->dev, sizeof(struct apple_s5l8940x_i2c), GFP_KERNEL);
    if(!i2c)
        return -ENOMEM;

    if(of_property_read_u32(pdev->dev.of_node, "clock-frequency", &i2c->frequency))
        i2c->frequency = DEFAULT_FREQ;

    i2c->dev = &pdev->dev;
    platform_set_drvdata(pdev, i2c);

    spin_lock_init(&i2c->lock);
    mutex_init(&i2c->mtx);
    init_completion(&i2c->done);

    i2c->clk = devm_clk_get(&pdev->dev, NULL);
    if(IS_ERR(i2c->clk))
        return PTR_ERR(i2c->clk);

    r = platform_get_resource(pdev, IORESOURCE_MEM, 0);
    i2c->base = devm_ioremap_resource(&pdev->dev, r);
    if(IS_ERR(i2c->base))
        return PTR_ERR(i2c->base);

    irq = platform_get_irq(pdev, 0);
    if(irq < 0)
        return irq;

    ret = devm_request_irq(&pdev->dev, irq, apple_s5l8940x_i2c_irq, 0, dev_name(&pdev->dev), i2c);
    if(ret < 0)
        return ret;

    strscpy(i2c->adap.name, "Hx I2C adapter", sizeof(i2c->adap.name));
    i2c->adap.owner = THIS_MODULE;
    i2c->adap.algo = &apple_s5l8940x_i2c_algorithm;
    i2c->adap.dev.parent = &pdev->dev;
    i2c->adap.dev.of_node = np;
    i2c->adap.algo_data = i2c;

    ret = apple_s5l8940x_i2c_init_hw(i2c);
    if(ret)
        return ret;

    ret = clk_prepare_enable(i2c->clk);
    if(ret < 0)
        return ret;

    i2c->pctrl = devm_pinctrl_get_select_default(i2c->dev);

    ret = i2c_add_adapter(&i2c->adap);
    if(ret < 0) {
        clk_disable_unprepare(i2c->clk);
        return ret;
    }

    return 0;
}

static void apple_s5l8940x_i2c_remove(struct platform_device *pdev)
{
    struct apple_s5l8940x_i2c *i2c = platform_get_drvdata(pdev);

    i2c_del_adapter(&i2c->adap);
    clk_disable_unprepare(i2c->clk);
}

static const struct of_device_id apple_s5l8940x_i2c_match[] = {
    { .compatible = "apple,s5l8940x-i2c" },
    { },
};
MODULE_DEVICE_TABLE(of, apple_s5l8940x_i2c_match);

static struct platform_driver apple_s5l8940x_i2c_driver = {
    .probe   = apple_s5l8940x_i2c_probe,
    .remove  = apple_s5l8940x_i2c_remove,
    .driver  = {
        .name  = "hx-i2c",
        .of_match_table = apple_s5l8940x_i2c_match,
    },
};
module_platform_driver(apple_s5l8940x_i2c_driver);

MODULE_DESCRIPTION("S5L8940X (Apple A5) SoC I2C master driver");
MODULE_LICENSE("GPL v2");
