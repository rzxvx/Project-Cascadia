#include <stdio.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
int main(){int m=open("/dev/mem",O_RDWR|O_SYNC);volatile uint32_t*g=mmap(0,0x1000,PROT_READ,MAP_SHARED,m,0x3fa00000);
 static unsigned edges[256],ones[256]; unsigned n=0; uint32_t last[256];
 for(int i=0;i<248;i++)last[i]=g[i]&1;
 struct timespec a,b;clock_gettime(CLOCK_MONOTONIC,&a);
 do{for(int k=0;k<200;k++){n++;for(int i=0;i<248;i++){uint32_t v=g[i]&1;ones[i]+=v;if(v!=last[i]){edges[i]++;last[i]=v;}}}
  clock_gettime(CLOCK_MONOTONIC,&b);}while((b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000<1000);
 printf("samples %u\n",n);
 for(int i=0;i<248;i++)if(edges[i])printf("pin %d cfg %08x edges %u ones %u\n",i,g[i],edges[i],ones[i]);
 return 0;}
