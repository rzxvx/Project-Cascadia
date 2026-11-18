/* bprobe SECONDS: log transitions of the input bit of GPIO pins 0..31 (cfg reg bit 0), with the time in ms */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <time.h>
int main(int c, char **v)
{
    int secs = c > 1 ? atoi(v[1]) : 60, m = open("/dev/mem", O_RDONLY | O_SYNC);
    volatile uint32_t *g = mmap(0, 0x1000, PROT_READ, MAP_SHARED, m, 0x3fa00000);
    uint32_t last[32];
    struct timespec a, b;
    long t;

    for (int p = 0; p < 32; p++) last[p] = g[p] & 1;
    printf("start:"); for (int p = 0; p < 32; p++) printf(" %d=%u", p, last[p]); printf("\n"); fflush(stdout);
    clock_gettime(CLOCK_MONOTONIC, &a);
    do {
        for (int p = 0; p < 32; p++) {
            uint32_t x = g[p] & 1;
            if (x != last[p]) {
                clock_gettime(CLOCK_MONOTONIC, &b);
                printf("%ld ms: pin %d -> %u\n", (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000, p, x);
                fflush(stdout);
                last[p] = x;
            }
        }
        usleep(2000);
        clock_gettime(CLOCK_MONOTONIC, &b);
        t = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    } while (t < secs * 1000L);
    return 0;
}
