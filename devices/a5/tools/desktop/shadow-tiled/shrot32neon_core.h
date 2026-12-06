/*
 * 32 bpp 90/270 degree rotation core: 16x16 cache tiles, transposed in 4x4 blocks with NEON.
 * No X headers, so tools/p102/rotneon_test.c can check it against a per-pixel reference on the device.
 *
 * Source: shadow buffer, `stride` pixels per row.  Destination rows come from a callback (Xorg's
 * pBuf->window), asked once per destination row piece and tile, so the same code serves a linear
 * framebuffer or a plain array.  Needs arm_neon.h (-mfpu=neon), so this module only loads on NEON CPUs.
 */
#ifndef SHROT32NEON_CORE_H
#define SHROT32NEON_CORE_H
#include <stdint.h>
#include <stddef.h>
#include <arm_neon.h>

#ifndef ROT_TW
#define ROT_TW 8                /* tile width (source pixels = destination rows) */
#endif
#ifndef ROT_TH
#define ROT_TH 32               /* tile height */
#endif

/* pointer to destination pixel (row, col), or NULL */
typedef uint32_t *(*rot_row_fn)(void *ctx, int row, int col);

/*
 * sha: first source row of the tile at its first column; step: pixels from one source row to the next (negative for
 * 270).  wins[k], k < bw: destination row k of the tile, already at the tile's first column.  wins[k][j] = sha[j*step+k]
 */
static inline void
rot_tile(const uint32_t *sha, ptrdiff_t step, int bw, int bh, uint32_t **wins, int use_neon)
{
    int k = 0, j, i;

    if (use_neon) {
#ifdef ROT_JOUTER
        /* walk 4 source rows at a time across the whole tile width: with an 8 KB row stride (= the L1 way size) all
         * tile rows land in the same cache sets, so only a few rows may be live at once */
        for (j = 0; j + 4 <= bh; j += 4) {
            for (k = 0; k + 4 <= bw; k += 4) {
                const uint32_t *p = sha + (ptrdiff_t) j * step + k;
                uint32x4_t v0 = vld1q_u32(p);
                uint32x4_t v1 = vld1q_u32(p + step);
                uint32x4_t v2 = vld1q_u32(p + 2 * step);
                uint32x4_t v3 = vld1q_u32(p + 3 * step);
                uint32x4x2_t t0 = vtrnq_u32(v0, v1);
                uint32x4x2_t t1 = vtrnq_u32(v2, v3);

                vst1q_u32(wins[k] + j, vcombine_u32(vget_low_u32(t0.val[0]), vget_low_u32(t1.val[0])));
                vst1q_u32(wins[k + 1] + j, vcombine_u32(vget_low_u32(t0.val[1]), vget_low_u32(t1.val[1])));
                vst1q_u32(wins[k + 2] + j, vcombine_u32(vget_high_u32(t0.val[0]), vget_high_u32(t1.val[0])));
                vst1q_u32(wins[k + 3] + j, vcombine_u32(vget_high_u32(t0.val[1]), vget_high_u32(t1.val[1])));
            }
            for (i = k; i < bw; i++)
                for (int jj = j; jj < j + 4; jj++)
                    wins[i][jj] = sha[(ptrdiff_t) jj * step + i];
        }
        for (; j < bh; j++)
            for (i = 0; i < bw; i++)
                wins[i][j] = sha[(ptrdiff_t) j * step + i];
        return;
#else
        for (; k + 4 <= bw; k += 4) {
            uint32_t *w0 = wins[k], *w1 = wins[k + 1], *w2 = wins[k + 2], *w3 = wins[k + 3];

            for (j = 0; j + 4 <= bh; j += 4) {
                const uint32_t *p = sha + (ptrdiff_t) j * step + k;
                uint32x4_t v0 = vld1q_u32(p);
                uint32x4_t v1 = vld1q_u32(p + step);
                uint32x4_t v2 = vld1q_u32(p + 2 * step);
                uint32x4_t v3 = vld1q_u32(p + 3 * step);
                uint32x4x2_t t0 = vtrnq_u32(v0, v1);
                uint32x4x2_t t1 = vtrnq_u32(v2, v3);

                vst1q_u32(w0 + j, vcombine_u32(vget_low_u32(t0.val[0]), vget_low_u32(t1.val[0])));
                vst1q_u32(w1 + j, vcombine_u32(vget_low_u32(t0.val[1]), vget_low_u32(t1.val[1])));
                vst1q_u32(w2 + j, vcombine_u32(vget_high_u32(t0.val[0]), vget_high_u32(t1.val[0])));
                vst1q_u32(w3 + j, vcombine_u32(vget_high_u32(t0.val[1]), vget_high_u32(t1.val[1])));
            }
            for (; j < bh; j++)
                for (i = 0; i < 4; i++)
                    wins[k + i][j] = sha[(ptrdiff_t) j * step + k + i];
        }
#endif
    }
    for (; k < bw; k++)
        for (j = 0; j < bh; j++)
            wins[k][j] = sha[(ptrdiff_t) j * step + k];
}

/* Rotate the damage box [x1,x2) x [y1,y2) of the shadow (W x H pixels).  Returns 0, or -1 if fn gave NULL. */
static inline int
rot_box(const uint32_t *src, ptrdiff_t stride, int x1, int y1, int x2, int y2,
        int W, int H, int mode270, rot_row_fn fn, void *ctx, int use_neon)
{
    int bx, by, k;
    uint32_t *wins[ROT_TW];

    for (by = y1; by < y2; by += ROT_TH) {
        int bh = (y2 - by < ROT_TH) ? y2 - by : ROT_TH;

        for (bx = x1; bx < x2; bx += ROT_TW) {
            int bw = (x2 - bx < ROT_TW) ? x2 - bx : ROT_TW;

            for (k = 0; k < bw; k++) {
                int sx = bx + k;

                wins[k] = mode270 ? fn(ctx, sx, H - by - bh) : fn(ctx, W - sx - 1, by);
                if (!wins[k])
                    return -1;
            }
            if (mode270)
                rot_tile(src + (ptrdiff_t) (by + bh - 1) * stride + bx, -stride, bw, bh, wins, use_neon);
            else
                rot_tile(src + (ptrdiff_t) by * stride + bx, stride, bw, bh, wins, use_neon);
        }
    }
    return 0;
}
#endif
