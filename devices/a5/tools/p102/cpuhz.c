/* cpuhz: CPU clock from a dependent add chain (1 cycle per add on an in-order or OoO core with 1-cycle ALU). */
#include <stdio.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
int main(void){
    for(int k=0;k<3;k++){
        unsigned x=1; double t=now();
        for(long i=0;i<50000000;i++){ __asm__ volatile("add %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1\n\tadd %0,%0,#1":"+r"(x)); }
        t=now()-t; printf("%.0f MHz (8 dependent adds x 50M in %.2f s, x=%u)\n",50e6*8/t/1e6,t,x);
    }
    return 0;
}
