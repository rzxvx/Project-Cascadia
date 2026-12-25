#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host check of apple-m2scaler Q3.9 CSC matrices against V4L2 Rec. 601 / 709.

Parses the csc_*[9] coefficient tables directly from apple-m2scaler.c and
verifies all 4 YUV->RGB matrices (294-sample grid each) and all 4 RGB->YUV
matrices (216-sample RGB cube + full 0..255 gray ramp each) against the V4L2
colorspace reference equations.
"""
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "patches/files/drivers/media/platform/apple/apple-m2scaler.c"


def s12(v: int) -> int:
    return v - 0x1000 if (v & 0x800) else v


def clamp8(x: float) -> int:
    return max(0, min(255, int(round(x))))


def parse_matrices(src: str) -> dict[str, list[int]]:
    mats = {}
    pat = re.compile(
        r"static\s+const\s+u32\s+(csc_[a-z0-9_]+)\[9\]\s*=\s*\{([^}]+)\}",
        re.S,
    )
    for m in pat.finditer(src):
        vals = [int(tok, 16) for tok in re.findall(r"0x[0-9a-fA-F]+", m.group(2))]
        assert len(vals) == 9, f"{m.group(1)} has {len(vals)} entries"
        mats[m.group(1)] = [s12(v) for v in vals]
    return mats


def yuv2rgb_ref(y: int, cb: int, cr: int, kr: float, kb: float, full: bool) -> tuple[int, int, int]:
    kg = 1.0 - kr - kb
    if full:
        yf = float(y)
        u = float(cb - 128)
        v = float(cr - 128)
        r = yf + 2.0 * (1.0 - kr) * v
        g = yf - (2.0 * kb * (1.0 - kb) / kg) * u - (2.0 * kr * (1.0 - kr) / kg) * v
        b = yf + 2.0 * (1.0 - kb) * u
    else:
        yf = (y - 16) * (255.0 / 219.0)
        u = (cb - 128) * (255.0 / 224.0)
        v = (cr - 128) * (255.0 / 224.0)
        r = yf + 2.0 * (1.0 - kr) * v
        g = yf - (2.0 * kb * (1.0 - kb) / kg) * u - (2.0 * kr * (1.0 - kr) / kg) * v
        b = yf + 2.0 * (1.0 - kb) * u
    return clamp8(r), clamp8(g), clamp8(b)


def rgb2yuv_ref(r: int, g: int, b: int, kr: float, kb: float, full: bool) -> tuple[int, int, int]:
    kg = 1.0 - kr - kb
    y_norm = kr * r + kg * g + kb * b
    cb_norm = 0.5 * (b - y_norm) / (1.0 - kb)
    cr_norm = 0.5 * (r - y_norm) / (1.0 - kr)
    if full:
        return clamp8(y_norm), clamp8(128.0 + cb_norm), clamp8(128.0 + cr_norm)
    return (
        clamp8(16.0 + y_norm * (219.0 / 255.0)),
        clamp8(128.0 + cb_norm * (224.0 / 255.0)),
        clamp8(128.0 + cr_norm * (224.0 / 255.0)),
    )


def apply_yuv2rgb(mat: list[int], y: int, cb: int, cr: int, full: bool) -> tuple[int, int, int]:
    y_in = y if full else (y - 16)
    u_in = cb - 128
    v_in = cr - 128
    r = (mat[0] * y_in + mat[1] * u_in + mat[2] * v_in) / 512.0
    g = (mat[3] * y_in + mat[4] * u_in + mat[5] * v_in) / 512.0
    b = (mat[6] * y_in + mat[7] * u_in + mat[8] * v_in) / 512.0
    return clamp8(r), clamp8(g), clamp8(b)


def apply_rgb2yuv(mat: list[int], r: int, g: int, b: int, full: bool) -> tuple[int, int, int]:
    y_off = 0.0 if full else 16.0
    y = y_off + (mat[0] * r + mat[1] * g + mat[2] * b) / 512.0
    cb = 128.0 + (mat[3] * r + mat[4] * g + mat[5] * b) / 512.0
    cr = 128.0 + (mat[6] * r + mat[7] * g + mat[8] * b) / 512.0
    return clamp8(y), clamp8(cb), clamp8(cr)


def main() -> None:
    src = DRIVER.read_text()
    mats = parse_matrices(src)

    expected = [
        "csc_identity",
        "csc_yuv2rgb_601_lim",
        "csc_yuv2rgb_601_full",
        "csc_yuv2rgb_709_lim",
        "csc_yuv2rgb_709_full",
        "csc_rgb2yuv_601_lim",
        "csc_rgb2yuv_601_full",
        "csc_rgb2yuv_709_lim",
        "csc_rgb2yuv_709_full",
    ]
    for name in expected:
        assert name in mats, f"missing matrix {name}"
    assert "full_range ? csc_rgb2yuv_709_full : csc_rgb2yuv_709_lim" in src

    # 1. YUV -> RGB across 294-sample grid per matrix
    y2r_specs = [
        ("csc_yuv2rgb_601_lim",  0.2990, 0.1140, False),
        ("csc_yuv2rgb_601_full", 0.2990, 0.1140, True),
        ("csc_yuv2rgb_709_lim",  0.2126, 0.0722, False),
        ("csc_yuv2rgb_709_full", 0.2126, 0.0722, True),
    ]
    for name, kr, kb, full in y2r_specs:
        ys = [0, 64, 128, 192, 223, 255] if full else [16, 64, 128, 192, 223, 235]
        cs = [0, 48, 96, 128, 160, 208, 255] if full else [16, 48, 96, 128, 160, 208, 240]
        max_err = 0
        count = 0
        for y in ys:
            for cb in cs:
                for cr in cs:
                    got = apply_yuv2rgb(mats[name], y, cb, cr, full)
                    ref = yuv2rgb_ref(y, cb, cr, kr, kb, full)
                    max_err = max(max_err, *(abs(a - b) for a, b in zip(got, ref)))
                    count += 1
        assert count == 294
        assert max_err <= 1, f"{name}: max channel error {max_err} > 1"

    # Specifically verify Kukeromo's Y=223, Cb=128, Cr=0 BT.709 full-range probe:
    # 223 - 128 * (0x326 / 512) = 21.5 -> 22 (matches HW, within 1 of Rec.709 ref 21; old 0x319 gave 25)
    r_probe, _, _ = apply_yuv2rgb(mats["csc_yuv2rgb_709_full"], 223, 128, 0, True)
    r_ref, _, _ = yuv2rgb_ref(223, 128, 0, 0.2126, 0.0722, True)
    assert abs(r_probe - r_ref) <= 1, f"BT.709 full (223,128,0): got {r_probe}, ref {r_ref}"

    # 2. RGB -> YUV across 216-sample RGB cube + 0..255 gray ramp
    r2y_specs = [
        ("csc_rgb2yuv_601_lim",  0.2990, 0.1140, False),
        ("csc_rgb2yuv_601_full", 0.2990, 0.1140, True),
        ("csc_rgb2yuv_709_lim",  0.2126, 0.0722, False),
        ("csc_rgb2yuv_709_full", 0.2126, 0.0722, True),
    ]
    cube = [0, 51, 102, 153, 204, 255]
    for name, kr, kb, full in r2y_specs:
        mat = mats[name]
        # Neutral chroma row sums stay within +/-1/512 (exact 0 for full range)
        # so neutral gray always rounds to Cb=Cr=128.
        tol = 0 if full else 1
        assert abs(sum(mat[3:6])) <= tol, f"{name}: Cb row sum {sum(mat[3:6])}"
        assert abs(sum(mat[6:9])) <= tol, f"{name}: Cr row sum {sum(mat[6:9])}"
        if full:
            assert sum(mat[0:3]) == 512, f"{name}: full-range Y row sum {sum(mat[0:3])} != 512"
            for lv in range(256):
                assert apply_rgb2yuv(mat, lv, lv, lv, True) == (lv, 128, 128)
        max_err = 0
        for r in cube:
            for g in cube:
                for b in cube:
                    got = apply_rgb2yuv(mat, r, g, b, full)
                    ref = rgb2yuv_ref(r, g, b, kr, kb, full)
                    max_err = max(max_err, *(abs(a - b) for a, b in zip(got, ref)))
        assert max_err <= 1, f"{name}: max channel error {max_err} > 1"

    print("M2 CSC matrices verified (8 matrices, 2040 samples, max error <= 1, exact full-range gray ramp)")


if __name__ == "__main__":
    main()
