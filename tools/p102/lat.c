/* lat: dependent-load latency vs working-set size (64 B stride, random order), and the same with a
 * 4 KB stride (one load per page, so TLB misses show up).  L1/L2/DRAM steps tell if the caches work. */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
static double chase(size_t bytes,size_t stride){
    size_t step=stride/sizeof(void*),cnt=bytes/stride; void **p=malloc(bytes); size_t *idx=malloc(cnt*sizeof(size_t));
    for(size_t i=0;i<cnt;i++)idx[i]=i; srand(1); for(size_t i=cnt-1;i>0;i--){size_t j=rand()%(i+1),t=idx[i];idx[i]=idx[j];idx[j]=t;}
    for(size_t i=0;i<cnt;i++)p[idx[i]*step]=&p[idx[(i+1)%cnt]*step];
    void **q=&p[idx[0]*step]; for(int i=0;i<100000;i++)q=(void**)*q;
    int n=1000000; double t=now(); for(int i=0;i<n;i++)q=(void**)*q; t=now()-t;
    if(!q)puts("x"); free(p);free(idx); return t/n*1e9;
}
int main(void){
    size_t kb[]={8,16,32,64,128,256,512,1024,2048,4096,16384};
    printf("size     64B-stride    4KB-stride (ns/load)\n");
    for(unsigned i=0;i<sizeof kb/sizeof *kb;i++){ size_t b=kb[i]<<10;
        printf("%6zuK  %8.1f  %8.1f\n",kb[i],chase(b,64),b>=64*4096?chase(b,4096):0.0); }
    return 0;
}
