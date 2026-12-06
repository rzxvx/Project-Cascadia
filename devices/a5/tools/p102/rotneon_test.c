/*
 * rotneon_test [fb]: checks shrot32neon_core.h against a per-pixel reference (random sizes, boxes, 90 and 270, scalar and
 * NEON), then times a full 2048x1536 frame.  With "fb" it also does a few unaligned NEON stores into the mmap'd /dev/fb0
 * (4 pixels of garbage on screen) to find out whether the framebuffer mapping tolerates them.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <sys/mman.h>
#include "../desktop/shadow-tiled/shrot32neon_core.h"

static uint32_t *dst; static int dW; /* dest width in pixels (= source height H) */
static uint32_t *row_fn(void *ctx, int row, int col) { (void) ctx; return dst + (size_t) row * dW + col; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec * 1e-6; }

int main(int argc, char **argv)
{
    int bad = 0, cases = 0, it;
    srand(1);
    for (it = 0; it < 400; it++) {
        int W = 1 + rand() % 70, H = 1 + rand() % 70, m, n;
        int x1 = rand() % W, y1 = rand() % H, x2 = x1 + 1 + rand() % (W - x1), y2 = y1 + 1 + rand() % (H - y1);
        uint32_t *src = malloc((size_t) W * H * 4), *ref = malloc((size_t) W * H * 4), *got = malloc((size_t) W * H * 4);
        for (n = 0; n < W * H; n++) src[n] = rand() * 2654435761u;
        for (m = 0; m < 2; m++) {
            int neon, x, y;
            memset(ref, 0, (size_t) W * H * 4);
            for (y = y1; y < y2; y++) for (x = x1; x < x2; x++)
                ref[(size_t) (m ? x : W - 1 - x) * H + (m ? H - 1 - y : y)] = src[(size_t) y * W + x];
            for (neon = 0; neon < 2; neon++) {
                memset(got, 0, (size_t) W * H * 4); dst = got; dW = H;
                if (rot_box(src, W, x1, y1, x2, y2, W, H, m, row_fn, 0, neon) || memcmp(ref, got, (size_t) W * H * 4)) {
                    if (bad++ < 5) printf("MISMATCH W=%d H=%d box %d,%d-%d,%d mode %d neon %d\n", W, H, x1, y1, x2, y2, m ? 270 : 90, neon);
                }
                cases++;
            }
        }
        free(src); free(ref); free(got);
    }
    printf("correctness: %d cases, %d mismatches\n", cases, bad);
    {
        int W = 2048, H = 1536, m, neon, r;
        uint32_t *src = malloc((size_t) W * H * 4); dst = malloc((size_t) W * H * 4); dW = H;
        memset(src, 1, (size_t) W * H * 4); memset(dst, 2, (size_t) W * H * 4);
        for (m = 0; m < 2; m++) for (neon = 0; neon < 2; neon++) {
            double t0 = now();
            for (r = 0; r < 5; r++) rot_box(src, W, 0, 0, W, H, W, H, m, row_fn, 0, neon);
            printf("full frame %d deg %s: %.1f ms\n", m ? 270 : 90, neon ? "NEON  " : "scalar", (now() - t0) / 5);
        }
    }
    if (argc > 1 && !strcmp(argv[1], "fb")) {
        int fd = open("/dev/fb0", O_RDWR); size_t len = 2048 * 1536 * 4;
        uint8_t *fb = mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        uint32_t px[4] = { 0xff00ff00, 0xff00ff00, 0xff00ff00, 0xff00ff00 };
        int off;
        if (fb == MAP_FAILED) { perror("mmap"); return 1; }
        for (off = 4; off <= 12; off += 4) {
            fflush(stdout);
            vst1q_u32((uint32_t *) (fb + 1000000 * 4 + off), vld1q_u32(px));
            printf("unaligned vst1q at +%d: ok\n", off);
        }
    }
    return bad != 0;
}
