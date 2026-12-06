/* osbench: cost of the kernel operations an Android userland does constantly.  Prints us (or ns) per operation. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sched.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void pin(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof s, &s); }
int main(void)
{
    int i, N; double t0;
    pin(0);
    N = 1000000; t0 = now(); for (i = 0; i < N; i++) syscall(SYS_getppid);
    printf("null syscall                 %8.0f ns\n", (now() - t0) / N * 1e9);
    N = 1000000; t0 = now(); { struct timespec t; for (i = 0; i < N; i++) clock_gettime(CLOCK_MONOTONIC, &t); }
    printf("clock_gettime                %8.0f ns\n", (now() - t0) / N * 1e9);
    { size_t n = 64u << 20, p; char *b = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      t0 = now(); for (p = 0; p < n; p += 4096) b[p] = 1; printf("anon page fault (zero page)  %8.2f us\n", (now() - t0) / (n / 4096) * 1e6); munmap(b, n); }
    { size_t n = 32u << 20, p; int fd = open("/tmp/osb.tmp", O_RDWR | O_CREAT | O_TRUNC, 0600); char *b;
      ftruncate(fd, n); b = mmap(0, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); for (p = 0; p < n; p += 4096) b[p] = 1;
      munmap(b, n); b = mmap(0, n, PROT_READ, MAP_SHARED, fd, 0);
      t0 = now(); for (p = 0; p < n; p += 4096) (void) *(volatile char *) (b + p);
      printf("file page fault (cached)     %8.2f us\n", (now() - t0) / (n / 4096) * 1e6); munmap(b, n); close(fd); unlink("/tmp/osb.tmp"); }
    N = 100000; t0 = now(); for (i = 0; i < N; i++) { void *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); *(volatile char *) m = 1; munmap(m, 4096); }
    printf("mmap+touch+munmap 4 KB       %8.2f us\n", (now() - t0) / N * 1e6);
    N = 300; t0 = now(); for (i = 0; i < N; i++) { pid_t p = fork(); if (!p) _exit(0); waitpid(p, 0, 0); }
    printf("fork+exit+wait               %8.0f us\n", (now() - t0) / N * 1e6);
    for (int same = 1; same >= 0; same--) {
        int a[2], b[2]; char c = 'x'; pipe(a); pipe(b); N = 20000;
        pid_t p = fork();
        if (!p) { pin(same ? 0 : 1); for (i = 0; i < N; i++) { read(a[0], &c, 1); write(b[1], &c, 1); } _exit(0); }
        t0 = now(); for (i = 0; i < N; i++) { write(a[1], &c, 1); read(b[0], &c, 1); }
        printf("pipe round trip (%s cpu)  %8.1f us\n", same ? "same " : "other", (now() - t0) / N * 1e6); waitpid(p, 0, 0);
    }
    return 0;
}
