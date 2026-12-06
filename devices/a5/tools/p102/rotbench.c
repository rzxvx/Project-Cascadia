/* rotbench: cost of rotating a 32 bpp 2048x1536 shadow buffer 90 degrees into the fb, naive vs tiled. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
#define W 1536   /* shadow (portrait) width  */
#define H 2048   /* shadow (portrait) height */
/* dst is landscape 2048 x 1536: dst(x',y') with x' = H-1-y, y' = x  (rotate CW) */
static void naive(const uint32_t *s, uint32_t *d, int x0, int y0, int w, int h)
{   /* walk the source in row order, scatter into the destination: strided writes */
    for (int y = y0; y < y0 + h; y++)
        for (int x = x0; x < x0 + w; x++)
            d[(size_t)x * H + (H - 1 - y)] = s[(size_t)y * W + x];
}
static void naive_gather(const uint32_t *s, uint32_t *d, int x0, int y0, int w, int h)
{   /* walk the destination in row order, gather from the source: strided reads */
    for (int x = x0; x < x0 + w; x++)
        for (int y = y0 + h - 1; y >= y0; y--)
            d[(size_t)x * H + (H - 1 - y)] = s[(size_t)y * W + x];
}
static void tiled(const uint32_t *s, uint32_t *d, int x0, int y0, int w, int h)
{
    const int T = 16;
    for (int by = y0; by < y0 + h; by += T)
        for (int bx = x0; bx < x0 + w; bx += T) {
            int ye = by + T < y0 + h ? by + T : y0 + h, xe = bx + T < x0 + w ? bx + T : x0 + w;
            for (int x = bx; x < xe; x++)
                for (int y = by; y < ye; y++)
                    d[(size_t)x * H + (H - 1 - y)] = s[(size_t)y * W + x];
        }
}
int main(void){
    size_t n = (size_t)W * H * 4;
    uint32_t *sh = malloc(n); for (size_t i = 0; i < n / 4; i++) sh[i] = i;
    int fd = open("/dev/fb0", O_RDWR);
    uint32_t *fb = mmap(0, n, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    uint32_t *ram = malloc(n);
    struct { const char *nm; void (*f)(const uint32_t*, uint32_t*, int,int,int,int); } fn[] =
        { {"scatter(row-order src)", naive}, {"gather (row-order dst)", naive_gather}, {"tiled 16x16", tiled} };
    int sz[][2] = { {W, H}, {W/4, H/4}, {256, 256} };
    for (int k = 0; k < 3; k++) {
        printf("-- dirty rect %dx%d (%.1f%% of screen)\n", sz[k][0], sz[k][1], 100.0 * sz[k][0] * sz[k][1] / (W * H));
        for (int j = 0; j < 3; j++) {
            double t = now(); int it = 0;
            do { fn[j].f(sh, fb, 0, 0, sz[k][0], sz[k][1]); it++; } while (now() - t < 0.5);
            t = (now() - t) / it;
            double t2 = now(); int it2 = 0;
            do { fn[j].f(sh, ram, 0, 0, sz[k][0], sz[k][1]); it2++; } while (now() - t2 < 0.5);
            t2 = (now() - t2) / it2;
            printf("  %-24s to fb: %7.2f ms   to RAM: %7.2f ms\n", fn[j].nm, t * 1e3, t2 * 1e3);
        }
    }
    return 0;
}
