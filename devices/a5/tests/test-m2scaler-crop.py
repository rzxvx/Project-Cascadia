#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host check of M2 OUTPUT selection. Needs cc and Linux userspace headers.

Compile the driver's crop functions against an idle/busy queue stub. No
video device, kernel module, buffer mappings or hardware access.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'patches/files/drivers/media/platform/apple/apple-m2scaler.c'

PRELUDE = r"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <linux/videodev2.h>

typedef int32_t s32;
typedef int64_t s64;
typedef uint32_t u32;

struct file;
struct vb2_queue { int busy; };
struct m2scaler_ctx {
    struct { struct vb2_queue *m2m_ctx; } fh;
    struct { u32 width, height; } out_q;
    struct v4l2_rect crop;
};
#define container_of(p, t, field) ((t *)((char *)(p) - offsetof(t, field)))
#define v4l2_m2m_get_vq(q, t) (q)
#define vb2_is_busy(q) ((q)->busy)
#define round_up(x, a) (((x) + (a) - 1u) & ~((a) - 1u))
#define round_down(x, a) ((x) & ~((a) - 1u))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define clamp_t(t, x, lo, hi) min_t(t, max_t(t, x, lo), hi)
"""

TEST = r"""
/* Compare with a search over every allowed extent. At a fixed origin
 * the priority is containment, even alignment, center, then size. */
static void check_extent(s32 start, u32 size, u32 flags)
{
    s64 end = (s64)start + size, distance = INT64_MAX, difference = INT64_MAX;
    u32 result = size;
    int rc = m2scaler_crop_extent(start, &result, 16, 640, flags);

    for (s64 w = 16; w <= 640; w += 2) {
        if ((flags & V4L2_SEL_FLAG_GE) && (start < 0 || w < end))
            continue;
        if ((flags & V4L2_SEL_FLAG_LE) && (start > 0 || w > end))
            continue;
        s64 d = llabs(w - start - end);
        if (d < distance || (d == distance && llabs(w - size) < difference)) {
            distance = d;
            difference = llabs(w - size);
        }
    }
    if (distance == INT64_MAX) {
        assert(rc == -ERANGE);
        return;
    }
    assert(!rc && result >= 16 && result <= 640 && !(result & 1));
    assert(llabs((s64)result - start - end) == distance);
    assert(llabs((s64)result - size) == difference);
}

int main(void)
{
    const s32 offsets[] = { INT32_MIN, -1000, -17, -1, 0, 1, 17, 500, INT32_MAX };
    const u32 flags[] = { 0, V4L2_SEL_FLAG_LE, V4L2_SEL_FLAG_GE,
                          V4L2_SEL_FLAG_LE | V4L2_SEL_FLAG_GE };
    struct vb2_queue q = { 0 };
    struct m2scaler_ctx ctx = { .fh = { &q }, .out_q = { 640, 368 } };
    struct v4l2_selection s = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
        .target = V4L2_SEL_TGT_CROP, .flags = V4L2_SEL_FLAG_LE | V4L2_SEL_FLAG_GE,
        .r = { 0, 0, 640, 360 } };

    ctx.crop = m2scaler_bounds(&ctx);
    assert(!m2scaler_s_selection(NULL, &ctx.fh, &s));
    assert(ctx.out_q.height == 368 && ctx.crop.height == 360);
    s.r.height = 359;
    assert(m2scaler_s_selection(NULL, &ctx.fh, &s) == -ERANGE);
    s.r.height = 320;
    q.busy = 1;
    assert(m2scaler_s_selection(NULL, &ctx.fh, &s) == -EBUSY);
    s.flags = 0;
    assert(!m2scaler_g_selection(NULL, &ctx.fh, &s) && s.r.height == 360);
    s.target = V4L2_SEL_TGT_CROP_DEFAULT;
    assert(!m2scaler_g_selection(NULL, &ctx.fh, &s) && s.r.height == 368);
    s.target = V4L2_SEL_TGT_CROP_BOUNDS;
    assert(!m2scaler_g_selection(NULL, &ctx.fh, &s) && s.r.height == 368);
    s.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    assert(m2scaler_g_selection(NULL, &ctx.fh, &s) == -EINVAL);

    for (size_t i = 0; i < sizeof(offsets)/sizeof(offsets[0]); i++)
        for (size_t j = 0; j < sizeof(flags)/sizeof(flags[0]); j++) {
            for (u32 w = 0; w <= 800; w++)
                check_extent(offsets[i], w, flags[j]);
            check_extent(offsets[i], INT32_MAX, flags[j]);
            check_extent(offsets[i], UINT32_MAX, flags[j]);
        }
    puts("M2 crop selection and 28908 extent requests passed");
    return 0;
}
"""


def main():
    text = DRIVER.read_text()
    limits = [line for line in text.splitlines() if line.startswith('#define M2SCALER_MIN_')]
    start = text.index('static struct v4l2_rect m2scaler_bounds(')
    end = text.index('static int m2scaler_s_fmt(', start)
    source = '\n'.join([PRELUDE, *limits, text[start:end], TEST])
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'crop'
        subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-x', 'c', '-', '-o', exe],
                       input=source, text=True, check=True)
        subprocess.run([exe], check=True)


if __name__ == '__main__':
    main()
