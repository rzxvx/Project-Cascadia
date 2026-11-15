/* kbench: runs the in-kernel copy benchmark in apple_probe.c (results in dmesg). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
int main(void)
{
    size_t n = 4u << 20;
    char *b = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), buf[32];
    int fd = open("/sys/module/apple_probe/parameters/kbench", O_WRONLY);
    if (b == MAP_FAILED || fd < 0) { perror("setup"); return 1; }
    memset(b, 1, n);
    snprintf(buf, sizeof buf, "%lu", (unsigned long) b);
    if (write(fd, buf, strlen(buf)) < 0) { perror("write"); return 1; }
    return 0;
}
