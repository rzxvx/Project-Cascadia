/* fbbench: write speed of an mmap'd /dev/fb0 (what Xorg's fbdev does) vs ordinary RAM. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
int main(void){
    size_t n = 2048UL*1536*4; /* 12 MB */
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) { perror("fb0"); return 1; }
    unsigned char *fb = mmap(0, n, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap"); return 1; }
    unsigned char *ram = malloc(n); memset(ram, 0x55, n);
    double t; int i;
    t = now(); for (i = 0; i < 5; i++) memcpy(fb, ram, n); t = now() - t;
    printf("memcpy RAM -> fb : %6.0f MB/s\n", 5.0*n/t/1e6);
    t = now(); for (i = 0; i < 5; i++) memset(fb, i, n); t = now() - t;
    printf("memset fb        : %6.0f MB/s\n", 5.0*n/t/1e6);
    t = now(); for (i = 0; i < 2; i++) memcpy(ram, fb, n); t = now() - t;
    printf("memcpy fb -> RAM : %6.0f MB/s\n", 2.0*n/t/1e6);
    unsigned char *ram2 = malloc(n); memset(ram2, 1, n);
    t = now(); for (i = 0; i < 5; i++) memcpy(ram2, ram, n); t = now() - t;
    printf("memcpy RAM -> RAM: %6.0f MB/s\n", 5.0*n/t/1e6);
    return 0;
}
