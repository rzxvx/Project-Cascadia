#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host regression test for apple-m2scaler bytesperline / sizeimage overflow (H3).

Compiles the real m2scaler_max_bpl(), m2scaler_calc_sizeimage(), and
m2scaler_try_fmt() logic directly from apple-m2scaler.c and verifies that
adversarial bytesperline values (including 1048580 and U32_MAX) cannot wrap
sizeimage or truncate the 16-bit hardware stride registers.
"""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "patches/files/drivers/media/platform/apple/apple-m2scaler.c"


def extract_fn(text: str, name: str) -> str:
    m = re.search(r"^static [^\n]*\b" + re.escape(name) + r"\(", text, re.M)
    assert m, f"function {name} not found"
    start = text.index("{", m.start())
    end, depth = start + 1, 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[m.start():end]


class M2ScalerBplTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        src = SRC.read_text()
        fmt_struct = re.search(r"struct m2scaler_fmt \{.*?\n\};", src, re.S).group()
        fmt_array = re.search(
            r"static const struct m2scaler_fmt m2scaler_formats\[\] = \{.*?\n\};",
            src,
            re.S,
        ).group()
        harness = r"""
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
#define U32_MAX UINT32_MAX
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define clamp_t(t, val, lo, hi) ((t)(val) < (t)(lo) ? (t)(lo) : ((t)(val) > (t)(hi) ? (t)(hi) : (t)(val)))
#define round_up(x, y) ((((x) - 1U) | ((y) - 1U)) + 1U)
#define round_down(x, y) ((x) & ~((y) - 1U))
#define check_mul_overflow(a, b, d) __builtin_mul_overflow((a), (b), (d))
#define check_add_overflow(a, b, d) __builtin_add_overflow((a), (b), (d))

#define M2SCALER_MIN_W 16U
#define M2SCALER_MIN_H 16U
#define M2SCALER_MAX_W 4096U
#define M2SCALER_MAX_H 4096U

#define V4L2_PIX_FMT_NV12    1
#define V4L2_PIX_FMT_NV16    2
#define V4L2_PIX_FMT_XBGR32  3
#define V4L2_PIX_FMT_ABGR32  4
#define V4L2_PIX_FMT_RGB565  5
#define V4L2_PIX_FMT_YUYV    6

#define SC_FMT_NV12     0x0
#define SC_FMT_NV16     0x2
#define SC_FMT_RGB565   0x4
#define SC_FMT_BGRA8888 0x6
#define SC_FMT_YUYV     0xa

#define V4L2_FIELD_NONE 1
#define V4L2_TYPE_IS_CAPTURE(t) ((t) == 1)
struct file { int unused; };
struct v4l2_fh { int unused; };
struct m2scaler_ctx {
    struct v4l2_fh fh;
    u32 colorspace, ycbcr_enc, quantization;
};
struct v4l2_pix_format {
    u32 width, height, pixelformat, field, bytesperline, sizeimage;
    u32 colorspace, ycbcr_enc, quantization;
};
struct v4l2_format {
    u32 type;
    struct { struct v4l2_pix_format pix; } fmt;
};
#define container_of(p, t, m) ((t *)((char *)(p) - __builtin_offsetof(t, m)))
"""
        harness += fmt_struct + "\n" + fmt_array + "\n"
        for fn in ("m2scaler_find_fmt", "m2scaler_max_bpl",
                   "m2scaler_calc_sizeimage", "m2scaler_try_fmt"):
            harness += extract_fn(src, fn) + "\n"
        harness += r"""
int main(void) {
    struct m2scaler_ctx ctx = {0};
    u32 bpls[] = {0, 1, 15, 64, 4096, 65534, 65535, 65536, 262140, 262144,
                  1048580, 0x7fffffffU, 0xfffffffcU, 0xffffffffU};
    u32 dims[] = {16, 64, 1080, 4096};

    for (size_t fi = 0; fi < ARRAY_SIZE(m2scaler_formats); fi++) {
        const struct m2scaler_fmt *fmt = &m2scaler_formats[fi];
        for (size_t di = 0; di < ARRAY_SIZE(dims); di++) {
            for (size_t bi = 0; bi < ARRAY_SIZE(bpls); bi++) {
                struct v4l2_format f = {0};
                f.type = 1;
                f.fmt.pix.pixelformat = fmt->fourcc;
                f.fmt.pix.width = dims[di];
                f.fmt.pix.height = dims[di];
                f.fmt.pix.bytesperline = bpls[bi];
                assert(m2scaler_try_fmt(NULL, &ctx.fh, &f) == 0);

                u32 bpl = f.fmt.pix.bytesperline;
                u32 w = f.fmt.pix.width;
                u32 h = f.fmt.pix.height;
                u32 sz = f.fmt.pix.sizeimage;

                assert(bpl >= w * fmt->bpp_p0);
                assert(bpl % fmt->bpp_p0 == 0);
                assert((bpl / fmt->bpp_p0) <= 0xffffU);
                if (fmt->num_hw_planes == 2)
                    assert(bpl <= 0xffffU);

                u64 true_sz = (u64)bpl * (u64)h;
                if (fmt->num_hw_planes == 2)
                    true_sz += (u64)bpl * (u64)(h / fmt->chroma_vdiv);
                assert(true_sz <= U32_MAX);
                assert((u64)sz == true_sz);

                /* Exact hardware DMA extent must never exceed sizeimage */
                u32 hw_p0 = (bpl / fmt->bpp_p0) & 0xffffU;
                assert(hw_p0 * fmt->bpp_p0 == bpl);
                u64 hw_extent = (u64)(h - 1U) * (u64)bpl + (u64)w * (u64)fmt->bpp_p0;
                assert(hw_extent <= (u64)sz);
            }
        }
    }
    puts("PASS m2scaler bytesperline/sizeimage bounds");
    return 0;
}
"""
        cls.tmp = tempfile.TemporaryDirectory()
        p = Path(cls.tmp.name)
        (p / "test_bpl.c").write_text(harness)
        cls.exe = p / "test_bpl"
        subprocess.run(
            ["gcc", "-std=gnu11", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Werror",
             "-fsanitize=undefined", "-fno-sanitize-recover=all",
             str(p / "test_bpl.c"), "-o", str(cls.exe)],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_bpl_bounds(self):
        r = subprocess.run([str(self.exe)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
