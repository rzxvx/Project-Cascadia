/* membench: memcpy/memset bandwidth and a pointer-chase latency, for judging the A6X's cache/memory setup. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static volatile unsigned sink;
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
int main(void){
    size_t sizes[]={16<<10,128<<10,1<<20,4<<20,32<<20};
    for(unsigned i=0;i<sizeof sizes/sizeof *sizes;i++){
        size_t n=sizes[i]; char *a=malloc(n),*b=malloc(n); memset(a,1,n); memset(b,2,n);
        int reps=(int)((64u<<20)/n); if(reps<4)reps=4;
        double t=now(); for(int r=0;r<reps;r++){ a[r&15]=r; memcpy(b,a,n); sink+=b[(r*7)%n]; } t=now()-t;
        double t2=now(); for(int r=0;r<reps;r++){ memset(b,r,n); sink+=b[(r*13)%n]; } t2=now()-t2;
        printf("%6zu KB: memcpy %6.0f MB/s  memset %6.0f MB/s\n",n>>10,(double)n*reps/t/1e6,(double)n*reps/t2/1e6);
        free(a);free(b);
    }
    /* dependent loads over 32 MB, 64-byte stride shuffled: ns per load */
    size_t n=(32u<<20)/sizeof(void*), step=64/sizeof(void*), cnt=n/step; void **p=malloc(n*sizeof(void*));
    size_t *idx=malloc(cnt*sizeof(size_t)); for(size_t i=0;i<cnt;i++)idx[i]=i; srand(1);
    for(size_t i=cnt-1;i>0;i--){size_t j=rand()%(i+1),t=idx[i];idx[i]=idx[j];idx[j]=t;}
    for(size_t i=0;i<cnt;i++)p[idx[i]*step]=&p[idx[(i+1)%cnt]*step];
    void **q=&p[idx[0]*step]; double t=now(); for(int i=0;i<2000000;i++)q=(void**)*q; t=now()-t;
    printf("32 MB pointer chase: %.0f ns/load (%p)\n",t/2e6*1e9,(void*)q);
    return 0;
}
