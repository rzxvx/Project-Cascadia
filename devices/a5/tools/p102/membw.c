/*
 * membw: peak memory bandwidth with NEON streaming loops, 1 and 2 cores.  read = sum 64 B per step with pld ahead,
 * write = vst1q of a constant, copy = vld/vst.  64 MB buffers (far beyond the 1 MB L2).  Prints GB/s.
 * Build: arm-linux-gnueabihf-gcc -static -O2 -march=armv7-a -mfpu=neon -mfloat-abi=hard membw.c -lpthread
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <arm_neon.h>
#define BYTES (64u << 20)
#define PLD 512
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
struct job { int cpu, mode, reps; uint8_t *a, *b; volatile uint32_t sink; double secs; };
static void *run(void *p)
{
    struct job *j = p; cpu_set_t s; CPU_ZERO(&s); CPU_SET(j->cpu, &s); sched_setaffinity(0, sizeof s, &s);
    uint32x4_t acc = vdupq_n_u32(0), c = vdupq_n_u32(0x01020304);
    double t0 = now(); int r; size_t i;
    for (r = 0; r < j->reps; r++) {
        if (j->mode == 0) {
            for (i = 0; i < BYTES; i += 64) {
                __builtin_prefetch(j->a + i + PLD);
                acc = vaddq_u32(acc, vld1q_u32((uint32_t *) (j->a + i)));
                acc = veorq_u32(acc, vld1q_u32((uint32_t *) (j->a + i + 16)));
                acc = vaddq_u32(acc, vld1q_u32((uint32_t *) (j->a + i + 32)));
                acc = veorq_u32(acc, vld1q_u32((uint32_t *) (j->a + i + 48)));
            }
        } else if (j->mode == 1) {
            for (i = 0; i < BYTES; i += 64) {
                uint32_t *d = (uint32_t *) (j->b + i);
                vst1q_u32(d, c); vst1q_u32(d + 4, c); vst1q_u32(d + 8, c); vst1q_u32(d + 12, c);
            }
        } else {
            for (i = 0; i < BYTES; i += 64) {
                __builtin_prefetch(j->a + i + PLD);
                uint32_t *d = (uint32_t *) (j->b + i); const uint32_t *s2 = (uint32_t *) (j->a + i);
                uint32x4_t x0 = vld1q_u32(s2), x1 = vld1q_u32(s2 + 4), x2 = vld1q_u32(s2 + 8), x3 = vld1q_u32(s2 + 12);
                vst1q_u32(d, x0); vst1q_u32(d + 4, x1); vst1q_u32(d + 8, x2); vst1q_u32(d + 12, x3);
            }
        }
    }
    j->secs = now() - t0; j->sink = vgetq_lane_u32(acc, 0);
    return 0;
}
int main(void)
{
    static const char *nm[] = { "read ", "write", "copy " };
    int mode, n, k;
    uint8_t *a = aligned_alloc(4096, BYTES), *b = aligned_alloc(4096, BYTES), *a2 = aligned_alloc(4096, BYTES), *b2 = aligned_alloc(4096, BYTES);
    memset(a, 1, BYTES); memset(b, 2, BYTES); memset(a2, 3, BYTES); memset(b2, 4, BYTES);
    for (mode = 0; mode < 3; mode++) for (n = 1; n <= 2; n++) {
        struct job j[2] = { { 0, mode, 3, a, b }, { 1, mode, 3, a2, b2 } }; pthread_t t[2];
        for (k = 0; k < n; k++) pthread_create(&t[k], 0, run, &j[k]);
        for (k = 0; k < n; k++) pthread_join(t[k], 0);
        double tot = 0; for (k = 0; k < n; k++) tot += (double) BYTES * 3 / j[k].secs;
        printf("%s %d core%s: %.2f GB/s%s\n", nm[mode], n, n > 1 ? "s" : " ", tot / 1e9, mode == 2 ? " (copied bytes; bus traffic is 2x)" : "");
        fflush(stdout);
    }
    return 0;
}
