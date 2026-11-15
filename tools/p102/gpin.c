/* gpin PIN [ms]: print edge timestamps (us) of a GPIO input bit */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
int main(int c,char**v){int p=atoi(v[1]),dur=c>2?atoi(v[2]):500;
 int m=open("/dev/mem",O_RDWR|O_SYNC);volatile uint32_t*g=mmap(0,0x1000,PROT_READ,MAP_SHARED,m,0x3fa00000);
 struct timespec a,b;clock_gettime(CLOCK_MONOTONIC,&a);uint32_t last=g[p]&1;printf("cfg %08x start %u\n",g[p],last);
 long t;do{uint32_t x=g[p]&1;clock_gettime(CLOCK_MONOTONIC,&b);t=(b.tv_sec-a.tv_sec)*1000000L+(b.tv_nsec-a.tv_nsec)/1000;
  if(x!=last){printf("%ld %u\n",t,x);last=x;}}while(t<dur*1000L);return 0;}
