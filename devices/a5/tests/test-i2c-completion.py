#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the A5 I2C transfer path against synthetic registers, with no device."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1] / 'patches/files-sandcastle-port/drivers/i2c/busses/i2c-s5l8940x.c'

STUBS = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef int irqreturn_t;
#define IRQ_HANDLED 1
#define I2C_M_RD 1
#define I2C_M_NOSTART 0x4000
#define msecs_to_jiffies(v) (v)
#define dev_err(...) ((void)0)
#define ktime_get() 5000
#define ktime_us_delta(a,b) ((a)-(b))
#define ktime_get_mono_fast_ns() 5000000ULL
#define div_s64(a,b) ((a)/(b))
#define udelay(n) ((void)(n))
#define reinit_completion(p) (*(p) = 0)
#define complete(p) (++*(p))
#define try_wait_for_completion(p) (*(p) ? (--*(p), 1) : 0)
#define spin_lock_irqsave(p,f) do { (f) = 0; assert(!*(p)); *(p) = 1; } while (0)
#define spin_unlock_irqrestore(p,f) do { (void)(f); assert(*(p)); *(p) = 0; } while (0)
struct i2c_msg { unsigned addr, flags, len; unsigned char *buf; };
struct apple_s5l8940x_i2c {
    unsigned base, clkdiv, hw_rev, tx_ptr, compl_ptr;
    int done, error, last, lock;
    s64 last_write;
    struct i2c_msg *msg;
};
static struct apple_s5l8940x_i2c bus;
static u32 event, status, mask;
enum timing { POLL, IRQ, COLLIDE, LATE, EARLY };
static enum timing when;
static int rx, ack, armed;
static irqreturn_t apple_s5l8940x_i2c_irq(int irq, void *dev_id);
static u32 readl(unsigned reg)
{
    if (reg == REG_SMSTA) {
        u32 sampled = status;
        /* Old IRQ after the next write starts but before it has status. */
        if (when == EARLY && !bus.lock && mask) {
            u32 saved = mask;
            when = POLL;
            apple_s5l8940x_i2c_irq(1, &bus);
            armed = !bus.done && mask == saved;
            status = event;
            return sampled;
        }
        /* Deliver the IRQ just before or just after the poll samples status. */
        if ((when == IRQ || when == COLLIDE) && !bus.lock && (sampled & mask))
            apple_s5l8940x_i2c_irq(1, &bus);
        return when == IRQ ? status : sampled;
    }
    if (reg == REG_FIFOLVL) return rx << REG_FIFOLVL_RX_SHIFT;
    if (reg == REG_MRXFIFO && rx) { rx--; return 0xa5; }
    if (reg == REG_MRXFIFO) return REG_MRXFIFO_EMPTY;
    return 0;
}
static void writel(u32 value, unsigned reg)
{
    if (reg == REG_RESET) rx = status = 0;
    if (reg == REG_SMSTA) status &= ~value;
    if (reg == REG_IRQMASK) mask = value;
    if (reg == REG_LOCK && !value) {
        status = when == EARLY ? 0 : event;
        rx = !!(event & REG_SMSTA_RXDONE);
    }
    /* The combined read polls with IRQMASK off. A pending interrupt
     * from the previous message must leave the new result for that poll. */
    if (reg == REG_MTXFIFO && (value & REG_MTXFIFO_READ) && !bus.lock) {
        status = ack ? REG_SMSTA_RXDONE : REG_SMSTA_MTN;
        rx = ack;
        if (when == LATE) apple_s5l8940x_i2c_irq(1, &bus);
    }
}
"""

CASES = r"""
static int check(u32 first, unsigned len, int expected, enum timing timing)
{
    unsigned char data[17] = {0}, byte = 0;
    struct i2c_msg msg = {0x42, 0, len, data};
    struct i2c_msg access[2] = {{0x42, 0, 1, data}, {0x42, I2C_M_RD, 1, &byte}};
    int bad;
    memset(&bus, 0, sizeof(bus));
    ack = rx = mask = status = 0;
    event = first;
    when = timing;
    if (first == REG_SMSTA_RXDONE) msg = access[1];
    int ret = apple_s5l8940x_i2c_do_xfer(&bus, &msg, 1);
    bad = ret != expected || mask || bus.done || bus.lock;
    if (first == REG_SMSTA_XEN && bus.compl_ptr != len) bad = 1;
    if (first == REG_SMSTA_RXDONE && byte != 0xa5) bad = 1;
    /* A late IRQ from a single read could drain the next byte. */
    ack = 1;
    byte = 0;
    int read_ret = apple_s5l8940x_i2c_do_xfer(&bus, access, 2);
    if (read_ret != 2 || byte != 0xa5 || bus.done || mask || bus.lock) bad = 1;
    event = REG_SMSTA_XEN;
    when = POLL;
    if (apple_s5l8940x_i2c_do_xfer(&bus, access, 1) != 1) bad = 1;
    ack = 0;
    when = timing;
    int nak_ret = apple_s5l8940x_i2c_do_xfer(&bus, access, 2);
    if (nak_ret != -ENXIO || bus.done || mask || bus.lock) bad = 1;
    if (bad) printf("event=%#x len=%u timing=%d result=%d read=%d nak=%d\n",
                    first, len, timing, ret, read_ret, nak_ret);
    return bad;
}
static int next_write(unsigned len, u32 result, int expected)
{
    unsigned char byte = 0;
    struct i2c_msg msg = {0x42, 0, 1, &byte};
    when = POLL;
    event = REG_SMSTA_XEN;
    if (apple_s5l8940x_i2c_do_xfer(&bus, &msg, 1) != 1) return 1;
    msg.len = len;
    armed = 0;
    when = EARLY;
    event = result;
    int ret = apple_s5l8940x_i2c_do_xfer(&bus, &msg, 1);
    if (armed && ret == expected && !mask && !bus.done) return 0;
    printf("early len=%u armed=%d result=%d expected=%d\n", len, armed, ret, expected);
    return 1;
}
int main(void)
{
    int bad = 0, total = 0;
    for (int t = POLL; t <= LATE; t++) {
        bad += check(REG_SMSTA_XEN, 1, 1, t);
        bad += check(REG_SMSTA_XEN, 17, 1, t);
        bad += check(REG_SMSTA_RXDONE, 1, 1, t);
        bad += check(REG_SMSTA_MTN, 1, -ENXIO, t);
        bad += check(REG_SMSTA_ERROR, 1, -EIO, t);
        total += 5;
    }
    bad += check(0, 1, -ETIMEDOUT, POLL);
    bad += check(0, 1, -ETIMEDOUT, LATE);
    for (unsigned len = 0; len <= 1; len++) {
        bad += next_write(len, REG_SMSTA_XEN, 1);
        bad += next_write(len, REG_SMSTA_MTN, -ENXIO);
    }
    total += 6;
    printf("%d failures in %d I2C sequences\n", bad, total);
    return bad != 0;
}
"""


def fixture(source):
    regs = source[source.index('#define REG_MTXFIFO '):source.index('struct apple_s5l8940x_i2c {')]
    body = source[source.index('static void apple_s5l8940x_i2c_continue_write'):
                  source.index('static int apple_s5l8940x_i2c_xfer(')]
    return regs + STUBS + body + CASES


class Completion(unittest.TestCase):
    @unittest.skipUnless(shutil.which('cc'), 'requires a C compiler')
    def test_poll_and_irq(self):
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Werror', '-x', 'c', '-', '-o', 'model'],
                           cwd=tmp, input=fixture(SOURCE.read_text()), check=True, text=True, timeout=30)
            subprocess.run(['./model'], cwd=tmp, check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
