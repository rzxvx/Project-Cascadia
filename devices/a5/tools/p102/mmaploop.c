#include <sys/mman.h>
#include <stdio.h>
int main(void){ for (int i = 0; i < 300000; i++) { void *m = mmap(0, 4096, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0); *(volatile char *)m = 1; munmap(m, 4096);} return 0; }
