/* Xorg glue for shrot32neon_core.h: 32 bpp 90/270 degree shadow rotation, NEON, tiled. See README.md. */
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

#include "shrot32neon_core.h"

struct rotctx {
    ScreenPtr pScreen;
    shadowBufPtr pBuf;
};

static uint32_t *
rot_window(void *ctx, int row, int col)
{
    struct rotctx *c = ctx;
    CARD32 winSize;

    return (uint32_t *) (*c->pBuf->window) (c->pScreen, row, col * sizeof(CARD32),
                                            SHADOW_WINDOW_WRITE, &winSize, c->pBuf->closure);
}

void
FUNC(ScreenPtr pScreen, shadowBufPtr pBuf)
{
    RegionPtr damage = DamageRegion(pBuf->pDamage);
    PixmapPtr pShadow = pBuf->pPixmap;
    int nbox = RegionNumRects(damage);
    BoxPtr pbox = RegionRects(damage);
    FbBits *shaBits;
    FbStride shaStride;
    int shaBpp;
    _X_UNUSED int shaXoff, shaYoff;
    struct rotctx c = { pScreen, pBuf };

    fbGetDrawable(&pShadow->drawable, shaBits, shaStride, shaBpp, shaXoff, shaYoff);
    shaStride = shaStride * sizeof(FbBits) / sizeof(CARD32);

    while (nbox--) {
        if (rot_box((const uint32_t *) shaBits, shaStride, pbox->x1, pbox->y1, pbox->x2, pbox->y2,
                    pScreen->width, pScreen->height, ROTATE == 270, rot_window, &c, 1))
            return;
        pbox++;
    }
}
