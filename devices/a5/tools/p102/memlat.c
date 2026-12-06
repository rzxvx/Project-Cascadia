/* memlat ADDR [ADDR...]: cost of a 32-bit read from physical addresses through /dev/mem (device mapping), ns per read.  Read-only. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
int main(int argc, char **argv)
{
    int fd = open("/dev/mem", O_RDONLY | O_SYNC);
    for (int a = 1; a < argc; a++) {
        unsigned long pa = strtoul(argv[a], 0, 0), pg = pa & ~0xfffUL;
        volatile uint32_t *m = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, pg);
        if (m == MAP_FAILED) { perror("mmap"); continue; }
        volatile uint32_t *p = m + ((pa - pg) >> 2); uint32_t x = 0;
        int N = 200000; double t0 = now();
        for (int i = 0; i < N; i++) x += *p;
        double dt = now() - t0;
        printf("read 0x%08lx: %6.0f ns/read  (last %08x)\n", pa, dt / N * 1e9, *p);
        munmap((void *) m, 4096);
    }
    return 0;
}
