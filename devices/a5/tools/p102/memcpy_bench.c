/*
 * memcpy_bench: memcpy/memset variants on the A6X (Swift).  Sizes from L1 to DRAM, aligned and src+1 misaligned.
 * Variants: libc (musl), ldm (ARM ldm/stm 32 B + pld), neonN_P (NEON N bytes per iteration, pld P bytes ahead).
 * Build: arm-linux-gnueabihf-gcc -static -O2 -march=armv7-a -mfpu=neon -mfloat-abi=hard memcpy_bench.c -o memcpy_bench
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <arm_neon.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
typedef void *(*cpy_fn)(void *, const void *, size_t);

static void tail(uint8_t *d, const uint8_t *s, size_t n) { while (n--) *d++ = *s++; }

#define NEON_CPY(NAME, BLK, PLD)                                                             \
static void *NAME(void *dst, const void *src, size_t n)                                      \
{                                                                                            \
    uint8_t *d = dst; const uint8_t *s = src;                                                \
    while (n >= BLK) {                                                                       \
        __builtin_prefetch(s + PLD);                                                         \
        if (BLK == 128) __builtin_prefetch(s + PLD + 64);                                    \
        uint8x16_t a = vld1q_u8(s), b = vld1q_u8(s + 16), c = vld1q_u8(s + 32), e = vld1q_u8(s + 48); \
        vst1q_u8(d, a); vst1q_u8(d + 16, b); vst1q_u8(d + 32, c); vst1q_u8(d + 48, e);       \
        if (BLK == 128) {                                                                    \
            uint8x16_t f = vld1q_u8(s + 64), g = vld1q_u8(s + 80), h = vld1q_u8(s + 96), i = vld1q_u8(s + 112); \
            vst1q_u8(d + 64, f); vst1q_u8(d + 80, g); vst1q_u8(d + 96, h); vst1q_u8(d + 112, i); \
        }                                                                                    \
        s += BLK; d += BLK; n -= BLK;                                                        \
    }                                                                                        \
    tail(d, s, n);                                                                           \
    return dst;                                                                              \
}
NEON_CPY(neon64_192, 64, 192)
NEON_CPY(neon64_384, 64, 384)
NEON_CPY(neon64_768, 64, 768)
NEON_CPY(neon128_384, 128, 384)
NEON_CPY(neon128_768, 128, 768)
NEON_CPY(neon128_1536, 128, 1536)

/* ARM ldm/stm, 32 bytes per step, pld 256 ahead (what a cortex-a15/a9 style memcpy does) */
static void *ldm_cpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst; const uint8_t *s = src;
    if ((((uintptr_t) d | (uintptr_t) s) & 3) == 0) {
        while (n >= 32) {
            asm volatile("pld [%1, #256]\n\tldmia %1!, {r3-r10}\n\tstmia %0!, {r3-r10}"
                         : "+r"(d), "+r"(s) :: "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "memory");
            n -= 32;
        }
    }
    tail(d, s, n);
    return dst;
}

static void *libc_cpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }

struct v { const char *name; cpy_fn f; };
static const struct v vs[] = {
    { "libc", libc_cpy }, { "ldm", ldm_cpy }, { "neon64_192", neon64_192 }, { "neon64_384", neon64_384 },
    { "neon64_768", neon64_768 }, { "neon128_384", neon128_384 }, { "neon128_768", neon128_768 }, { "neon128_1536", neon128_1536 },
};
#define NV (sizeof vs / sizeof vs[0])

static double bench(cpy_fn f, uint8_t *d, const uint8_t *s, size_t n)
{
    size_t reps = (size_t) (256u << 20) / n; /* ~256 MB moved per measurement */
    if (reps < 4) reps = 4;
    f(d, s, n); f(d, s, n);
    double t0 = now(); size_t r;
    for (r = 0; r < reps; r++) f(d, s, n);
    return (double) n * reps / (now() - t0) / 1e9;
}

/* memset */
static void *neon_set(void *dst, int c, size_t n)
{
    uint8_t *d = dst; uint8x16_t v = vdupq_n_u8((uint8_t) c);
    while (n >= 64) { vst1q_u8(d, v); vst1q_u8(d + 16, v); vst1q_u8(d + 32, v); vst1q_u8(d + 48, v); d += 64; n -= 64; }
    while (n--) *d++ = (uint8_t) c;
    return dst;
}

int main(void)
{
    static const size_t sizes[] = { 64, 256, 1024, 4096, 16384, 65536, 262144, 1u << 20, 4u << 20, 32u << 20 };
    size_t BYTES = 33u << 20, i, k;
    uint8_t *a = aligned_alloc(4096, BYTES), *b = aligned_alloc(4096, BYTES);
    memset(a, 1, BYTES); memset(b, 2, BYTES);
    printf("memcpy GB/s (copied bytes)\n%10s", "size");
    for (k = 0; k < NV; k++) printf(" %12s", vs[k].name);
    printf("\n");
    for (int mis = 0; mis < 2; mis++) {
        printf("-- src %s\n", mis ? "misaligned (+1)" : "aligned");
        for (i = 0; i < sizeof sizes / sizeof *sizes; i++) {
            printf("%10zu", sizes[i]);
            for (k = 0; k < NV; k++) printf(" %12.2f", bench(vs[k].f, b, a + mis, sizes[i]));
            printf("\n"); fflush(stdout);
        }
    }
    printf("memset GB/s\n%10s %12s %12s\n", "size", "libc", "neon64");
    for (i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        size_t n = sizes[i], reps = (256u << 20) / n, r; double t0, t1, t2;
        if (reps < 4) reps = 4;
        t0 = now(); for (r = 0; r < reps; r++) memset(b, (int) r, n);
        t1 = now(); for (r = 0; r < reps; r++) neon_set(b, (int) r, n);
        t2 = now();
        printf("%10zu %12.2f %12.2f\n", n, (double) n * reps / (t1 - t0) / 1e9, (double) n * reps / (t2 - t1) / 1e9);
    }
    return 0;
}
