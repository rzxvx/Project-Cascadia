/* userlat: (1) cache-line ping-pong between the two cores, (2) mmap / touch / munmap split, with and without a second thread. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void pin(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof s, &s); }
static volatile int flag __attribute__((aligned(64)));
static volatile int stop;
#define N 200000
static void *pong(void *a) { pin(1); for (int i = 0; i < N; i++) { while (flag != 1) ; __sync_synchronize(); flag = 0; } return 0; }
static void *spinner(void *a) { pin(1); while (!stop) ; return 0; }
static void split(const char *label)
{
    int i, M = 20000; double t0, a = 0, b = 0, c = 0; void *m[64];
    for (i = 0; i < M; i++) {
        t0 = now(); void *p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        a += now() - t0; t0 = now(); *(volatile char *) p = 1; b += now() - t0; t0 = now(); munmap(p, 4096); c += now() - t0;
    }
    printf("%-28s mmap %5.2f  touch %5.2f  munmap %5.2f us\n", label, a / M * 1e6, b / M * 1e6, c / M * 1e6);
    /* 16 pages in one mapping: per-page munmap cost */
    t0 = now(); for (i = 0; i < 2000; i++) { char *p = mmap(0, 16 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); for (int k = 0; k < 16; k++) p[k * 4096] = 1; munmap(p, 16 * 4096); }
    printf("%-28s 16-page mmap+touch+munmap %6.2f us (%.2f us/page)\n", label, (now() - t0) / 2000 * 1e6, (now() - t0) / 2000 * 1e6 / 16);
    (void) m;
}
int main(void)
{
    pthread_t t; int i; double t0;
    pin(0); flag = 0;
    pthread_create(&t, 0, pong, 0); usleep(100000);
    t0 = now(); for (i = 0; i < N; i++) { flag = 1; while (flag != 0) ; }
    printf("cache-line ping-pong round trip   %6.0f ns\n", (now() - t0) / N * 1e9);
    pthread_join(t, 0);
    pin(0); split("single thread, cpu0");
    pthread_create(&t, 0, spinner, 0); usleep(100000);
    split("2nd thread spinning on cpu1");
    stop = 1; pthread_join(t, 0);
    return 0;
}
