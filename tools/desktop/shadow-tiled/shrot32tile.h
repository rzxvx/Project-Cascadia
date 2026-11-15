/*
 * Cache-friendly 32 bpp 90/270 degree shadow rotation (replaces shrotpack.h for these two cases).
 *
 * shrotpack.h walks one destination row at a time and reads the source with a stride of a whole shadow row, so on a
 * machine with ~150 ns DRAM latency (Apple A6X) nearly every source read misses the cache: measured 369 ms per full
 * 2048x1536 frame.  Doing the same copy in 16x16 tiles keeps the source tile in L1: 24 ms (tools/p102/rotbench.c).
 * Same output, same window() contract (one call per destination row piece).
 */
#ifdef HAVE_DIX_CONFIG_H
#include <dix-config.h>
#endif

#include <stdlib.h>

#include    <X11/X.h>
#include    "scrnintstr.h"
#include    "windowstr.h"
#include    <X11/fonts/font.h>
#include    "dixfontstr.h"
#include    <X11/fonts/fontstruct.h>
#include    "mi.h"
#include    "regionstr.h"
#include    "globals.h"
#include    "gcstruct.h"
#include    "shadow.h"
#include    "fb.h"

#define TILE 16

void
FUNC(ScreenPtr pScreen, shadowBufPtr pBuf)
{
    RegionPtr damage = DamageRegion(pBuf->pDamage);
    PixmapPtr pShadow = pBuf->pPixmap;
    int nbox = RegionNumRects(damage);
    BoxPtr pbox = RegionRects(damage);
    FbBits *shaBits;
    CARD32 *shaBase;
    FbStride shaStride;
    int shaBpp;
    _X_UNUSED int shaXoff, shaYoff;

    fbGetDrawable(&pShadow->drawable, shaBits, shaStride, shaBpp, shaXoff,
                  shaYoff);
    shaBase = (CARD32 *) shaBits;
    shaStride = shaStride * sizeof(FbBits) / sizeof(CARD32);

    while (nbox--) {
        int x1 = pbox->x1, y1 = pbox->y1, x2 = pbox->x2, y2 = pbox->y2;
        int bx, by, k, j;

        pbox++;
        for (by = y1; by < y2; by += TILE) {
            int bh = (y2 - by < TILE) ? y2 - by : TILE;

            for (bx = x1; bx < x2; bx += TILE) {
                int bw = (x2 - bx < TILE) ? x2 - bx : TILE;

                for (k = 0; k < bw; k++) {
                    int sx = bx + k;
                    CARD32 winSize;
                    CARD32 *win, *sha;
                    FbStride step;
                    int row, col0;

#if ROTATE == 90
                    row = pScreen->width - sx - 1;
                    col0 = by;
                    sha = shaBase + by * shaStride + sx;
                    step = shaStride;
#else /* 270 */
                    row = sx;
                    col0 = pScreen->height - by - bh;
                    sha = shaBase + (by + bh - 1) * shaStride + sx;
                    step = -shaStride;
#endif
                    win = (CARD32 *) (*pBuf->window) (pScreen, row,
                                                      col0 * sizeof(CARD32),
                                                      SHADOW_WINDOW_WRITE,
                                                      &winSize,
                                                      pBuf->closure);
                    if (!win)
                        return;
                    for (j = 0; j < bh; j++) {
                        win[j] = *sha;
                        sha += step;
                    }
                }
            }
        }
    }
}
