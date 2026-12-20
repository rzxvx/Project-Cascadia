#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the M2 scaler's STREAMON check against host queue stubs."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

SOURCE = (Path(__file__).resolve().parents[1] /
          'patches/files/drivers/media/platform/apple/apple-m2scaler.c')

STUBS = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>

enum { V4L2_BUF_TYPE_VIDEO_CAPTURE = 1, V4L2_BUF_TYPE_VIDEO_OUTPUT = 2 };
struct vb2_queue { unsigned int type; bool streaming; void *drv_priv; };
struct queues { struct vb2_queue src, dst; };
struct size { unsigned int width, height; };
struct m2scaler_ctx {
    struct { struct queues *m2m_ctx; } fh;
    struct size out_q, crop, cap_q;
};
#define V4L2_TYPE_IS_OUTPUT(t) ((t) == V4L2_BUF_TYPE_VIDEO_OUTPUT)
#define vb2_get_drv_priv(q) ((q)->drv_priv)
#define vb2_is_streaming(q) ((q)->streaming)
#define v4l2_m2m_get_src_vq(m) (&(m)->src)
#define v4l2_m2m_get_dst_vq(m) (&(m)->dst)
'''

CASES = r'''
static void check(struct size coded, struct size crop, struct size cap)
{
    /* Compare against the unmasked register values, independently per axis. */
    unsigned int h = (crop.width << 16) / cap.width;
    unsigned int v = (crop.height << 16) / cap.height;
    int expected = (h > 0x7ffff || v > 0x70000) ? -ERANGE : 0;

    for (int order = 0; order < 2; order++) {
        struct queues q;
        struct m2scaler_ctx ctx = { { &q }, coded, crop, cap };
        q.src = (struct vb2_queue){ V4L2_BUF_TYPE_VIDEO_OUTPUT, false, &ctx };
        q.dst = (struct vb2_queue){ V4L2_BUF_TYPE_VIDEO_CAPTURE, false, &ctx };
        struct vb2_queue *first = order ? &q.src : &q.dst;
        struct vb2_queue *second = order ? &q.dst : &q.src;

        /* The idle queue can still negotiate a different format. */
        assert(m2scaler_prepare_streaming(first) == 0);
        first->streaming = true;
        assert(m2scaler_prepare_streaming(second) == expected);
        assert(first->streaming && !second->streaming);
        if (expected) {
            /* Renegotiate the idle queue and retry without restarting the first. */
            if (second == &q.dst)
                ctx.cap_q = crop;
            else
                ctx.out_q = ctx.crop = cap;
            assert(m2scaler_prepare_streaming(second) == 0);
        }
    }
}

int main(void)
{
    struct size coded = { M2SCALER_MAX_W, M2SCALER_MAX_H };
    struct size small = { M2SCALER_MIN_W, M2SCALER_MIN_H };

    check(coded, coded, small);
    check(small, small, coded);
    /* Padded height (368/52 > 7) would fail, visible height (360/52 <= 7) fits. */
    check((struct size){640, 368}, (struct size){640, 360},
          (struct size){82, 52});
    /* Exact 7.00x vertical passes; 7.02x vertical fails. */
    check((struct size){1280, 700}, (struct size){1280, 700},
          (struct size){162, 100});
    check((struct size){1280, 702}, (struct size){1280, 702},
          (struct size){162, 100});
    for (int delta = -2; delta <= 2; delta += 2) {
        for (unsigned int w = M2SCALER_MIN_W; w * 8 + delta <= coded.width; w += 2)
            check(coded, (struct size){w * 8 + delta, 32}, (struct size){w, 32});
        for (unsigned int h = M2SCALER_MIN_H; h * 7 + delta <= coded.height; h += 2)
            check(coded, (struct size){32, h * 7 + delta}, (struct size){32, h});
        for (unsigned int h = M2SCALER_MIN_H; h * 8 + delta <= coded.height; h += 2)
            check(coded, (struct size){32, h * 8 + delta}, (struct size){32, h});
    }
    return 0;
}
'''


class Ratio(unittest.TestCase):
    def test_streamon_both_orders(self):
        src = SOURCE.read_text()
        ops = re.search(r'static const struct vb2_ops m2scaler_qops = \{.*?\n\};', src, re.S)
        self.assertIsNotNone(ops)
        self.assertRegex(ops.group(), r'\.prepare_streaming\s*=\s*m2scaler_prepare_streaming,')
        for queue, kind in [('src', 'OUTPUT'), ('dst', 'CAPTURE')]:
            self.assertIn(f'{queue}_vq->type = V4L2_BUF_TYPE_VIDEO_{kind};', src)
            self.assertIn(f'{queue}_vq->ops = &m2scaler_qops;', src)
        func = re.search(r'^static int m2scaler_prepare_streaming\(.*?\n\}', src, re.S | re.M)
        self.assertIsNotNone(func)
        limits = re.findall(r'^#define M2SCALER_(?:MIN|MAX)_[WH]\s+\d+U', src, re.M)
        self.assertEqual(len(limits), 4)
        program = '\n'.join([STUBS, *limits, func.group(), CASES])
        with tempfile.TemporaryDirectory() as tmp:
            test = Path(tmp) / 'ratio'
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-x', 'c', '-', '-o', test], input=program, text=True, check=True)
            subprocess.run([test], check=True)


if __name__ == '__main__':
    unittest.main()
