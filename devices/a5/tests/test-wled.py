#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the A5 backlight callbacks with an in-memory PMU and no device."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

A5 = Path(__file__).resolve().parents[1]
DRIVER = A5 / 'patches/files/drivers/video/backlight/apple-pmu-wled.c'

STUBS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
typedef uint32_t u32;
struct mutex { bool held; };
static void release(struct mutex **m) { assert((*m)->held); (*m)->held = false; }
static struct mutex *take(struct mutex *m) { assert(!m->held); m->held = true; return m; }
#define guard(kind) struct mutex *guarded __attribute__((cleanup(release))) = take
#define BL_CORE_SUSPENDRESUME 1
#define BL_CORE_SUSPENDED 1
#define BL_CORE_FBBLANK 2
struct backlight_device {
    void *data;
    struct { int state, brightness; } props;
};
struct backlight_ops {
    int options;
    int (*update_status)(struct backlight_device *);
    int (*get_brightness)(struct backlight_device *);
};
#define bl_get_data(bl) ((bl)->data)
#define backlight_is_blank(bl) ((bl)->props.state != 0)
#define backlight_get_brightness(bl) (backlight_is_blank(bl) ? 0 : (bl)->props.brightness)

struct regmap {
    unsigned char bytes[256];
    int reads, fail;
    bool fail_write;
    struct mutex *lock;
};
static int regmap_read(struct regmap *m, unsigned reg, unsigned *val)
{
    assert(reg < 256 && m->lock->held);
    if (++m->reads == m->fail)
        return -EIO;
    *val = m->bytes[reg];
    return 0;
}
static int regmap_write(struct regmap *m, unsigned reg, unsigned val)
{
    assert(reg < 256 && val < 256 && m->lock->held);
    if (m->fail_write)
        return -EIO;
    m->bytes[reg] = val;
    return 0;
}
"""

CHECKS = r"""
int main(void)
{
    const struct backlight_ops *ops = &apple_wled_ops;

    for (unsigned base = 0xd0; base <= 0xd3; base += 3) {
        struct regmap map = {0};
        struct apple_wled w = { .map = &map, .level = base, .enable = base + 2, .enables = 0x3f };
        struct backlight_device bl = { .data = &w };

        map.lock = &w.lock;
        for (int v = 0; v <= 2047; v++) {
            bl.props.brightness = v;
            assert(!ops->update_status(&bl));
            assert(ops->get_brightness(&bl) == v);
            bl.props.state = BL_CORE_FBBLANK;
            assert(!ops->update_status(&bl));
            assert(!ops->get_brightness(&bl) && bl.props.brightness == v);
            bl.props.state = 0;
            assert(!ops->update_status(&bl));
            assert(ops->get_brightness(&bl) == v);
        }

        /* The framebuffer flag can remain set after a failed disable. */
        bl.props.state = BL_CORE_FBBLANK;
        map.fail_write = true;
        assert(ops->update_status(&bl) == -EIO);
        assert(ops->get_brightness(&bl) == 2047);
        map.fail_write = false;
        assert(!ops->update_status(&bl));
        assert(!ops->get_brightness(&bl));

        map.reads = 0;
        bl.props.state = BL_CORE_SUSPENDED;
        assert(!ops->get_brightness(&bl) && !map.reads);
        bl.props.state = 0;
        map.bytes[w.enable] = 0xc0;
        assert(!ops->get_brightness(&bl));
        map.bytes[w.enable] = 1;
        map.bytes[base] = 17;
        map.bytes[base + 1] = 0xfa;
        for (int i = 1; i <= 3; i++) {
            map.fail = map.reads + i;
            assert(ops->get_brightness(&bl) == -EIO);
            assert(ops->get_brightness(&bl) == 138);
        }
        assert(!w.lock.held && bl.props.brightness == 2047);
    }
    return 0;
}
"""


class Backlight(unittest.TestCase):
    def test_readback(self):
        cc = os.environ.get('CC', 'cc')
        if not shutil.which(cc):
            self.skipTest('requires a C compiler')
        source = DRIVER.read_text()
        start = source.index('struct apple_wled {')
        end = source.index('static int apple_wled_probe(', start)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'wled'
            subprocess.run([cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            '-x', 'c', '-', '-o', exe], check=True, timeout=30,
                           input=STUBS + source[start:end] + CHECKS, text=True)
            subprocess.run([exe], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
