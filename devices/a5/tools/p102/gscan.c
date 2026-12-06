/* gscan: for every GPIO pin, sample its input bit (cfg reg bit 0) tightly for 250 ms, 4 pins at a time,
 * and print pins that change.  Finds sync/TE-like pulse trains. */
#include <stdio.h>
#include <stdint.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <time.h>
static long ms(struct timespec *a, struct timespec *b){return (b->tv_sec-a->tv_sec)*1000+(b->tv_nsec-a->tv_nsec)/1000000;}
int main(void){
 int m=open("/dev/mem",O_RDWR|O_SYNC);
 volatile uint32_t*g=mmap(0,0x1000,PROT_READ,MAP_SHARED,m,0x3fa00000);
 for(int p=0;p<248;p+=4){
  unsigned edges[4]={0},ones[4]={0},n=0; uint32_t last[4];
  for(int i=0;i<4;i++)last[i]=g[p+i]&1;
  struct timespec a,b;clock_gettime(CLOCK_MONOTONIC,&a);
  do{for(int k=0;k<2000;k++){n++;for(int i=0;i<4;i++){uint32_t v=g[p+i]&1;ones[i]+=v;if(v!=last[i]){edges[i]++;last[i]=v;}}}
   clock_gettime(CLOCK_MONOTONIC,&b);}while(ms(&a,&b)<250);
  for(int i=0;i<4;i++)if(edges[i]&&p+i<248)printf("pin %d cfg %08x edges %u/250ms (%u samples, %u high)\n",p+i,g[p+i],edges[i],n,ones[i]);
 }
 return 0;}
