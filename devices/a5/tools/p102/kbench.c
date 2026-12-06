/* kbench [ipi CPU]: runs the in-kernel benchmarks in apple_probe.c (results in dmesg).
 *   kbench          copy benchmark (4 MB user buffer address handed to the kernel)
 *   kbench time     cost of ktime_get_ns() and of a bare read of the 24 MHz counter
 *   kbench ipi 0    IPI round trip from CPU 0 to the other CPU (this process pinned to CPU 0) */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
#include <sys/mman.h>
int main(int argc, char **argv)
{
    size_t n = 4u << 20;
    char *b = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), buf[32];
    int fd = open("/sys/module/apple_probe/parameters/kbench", O_WRONLY);
    if (b == MAP_FAILED || fd < 0) { perror("setup"); return 1; }
    if (argc > 1 && !strcmp(argv[1], "time")) {
        if (write(fd, "time", 4) < 0) { perror("write"); return 1; }
        return 0;
    }
    if (argc > 2 && !strcmp(argv[1], "ipi")) {
        cpu_set_t s; CPU_ZERO(&s); CPU_SET(atoi(argv[2]), &s);
        if (sched_setaffinity(0, sizeof s, &s)) { perror("affinity"); return 1; }
        if (write(fd, "ipi", 3) < 0) { perror("write"); return 1; }
        return 0;
    }
    memset(b, 1, n);
    snprintf(buf, sizeof buf, "%lu", (unsigned long) b);
    if (write(fd, buf, strlen(buf)) < 0) { perror("write"); return 1; }
    return 0;
}
