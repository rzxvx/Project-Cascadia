/* vxdwatch PMGR_VA VXD_VA [WAIT_S] [WATCH_S]: wait for VDEC (PMGR 0x1030) to
 * come on, then for WATCH_S seconds sample, whenever VDEC is on, the power
 * states 0x1000-0x104c, clocks 0x38/0x78, and (checking VDEC before each word)
 * the decoder's 0x600-0x63c, 0x680-0x69c, 0x2fe0.  Prints each sample that
 * differs from the last.  Read only; VAs from kscan. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/time.h>
#include <mach/mach.h>
kern_return_t task_for_pid(mach_port_t, int, mach_port_t *);
kern_return_t mach_vm_read_overwrite(vm_map_t, mach_vm_address_t, mach_vm_size_t, mach_vm_address_t, mach_vm_size_t *);
/* this SDK's libSystem stub lacks the mem* routines: local ones */
static int same(const unsigned *a, const unsigned *b, int n) { while (n--) if (*a++ != *b++) return 0; return 1; }
static mach_port_t kt; static unsigned pm, vx;
static unsigned rd(unsigned a)
{
    unsigned v = 0; mach_vm_size_t got = 0;
    if (mach_vm_read_overwrite(kt, a, 4, (mach_vm_address_t)(unsigned)&v, &got)) { printf("read %08x failed\n", a); exit(4); }
    return v;
}
static int von(void) { return (rd(pm + 0x1030) & 0xf0) == 0xf0; }
static double now(void) { struct timeval t; gettimeofday(&t, 0); return t.tv_sec + t.tv_usec / 1e6; }
#define NS (20 + 2 + 16 + 8 + 1)
int main(int argc, char **argv)
{
    if (argc < 3) return 1;
    pm = strtoul(argv[1], 0, 0); vx = strtoul(argv[2], 0, 0);
    double wait = argc > 3 ? atof(argv[3]) : 300, watch = argc > 4 ? atof(argv[4]) : 20;
    setvbuf(stdout, 0, _IOLBF, 0);
    if (task_for_pid(mach_task_self(), 0, &kt) || !kt) { printf("no tfp0\n"); return 2; }
    if (rd(pm) != 0xa001a7d1) { printf("not PMGR\n"); return 3; }
    double t0 = now();
    while (!von()) { if (now() - t0 > wait) { printf("VDEC never on\n"); return 6; } usleep(2000); }
    double t1 = now(); printf("VDEC on at %.3f s\n", t1 - t0);
    unsigned last[NS] = {0}, s[NS]; int samples = 0, printed = 0;
    while (now() - t1 < watch && printed < 60) {
        if (!von()) { usleep(500); continue; }
        int n = 0, ok = 1;
        for (unsigned o = 0x1000; o < 0x1050; o += 4) s[n++] = rd(pm + o);
        s[n++] = rd(pm + 0x38); s[n++] = rd(pm + 0x78);
        unsigned vo[] = {0x600,0x604,0x608,0x60c,0x610,0x614,0x618,0x61c,0x620,0x624,0x628,0x62c,0x630,0x634,0x638,0x63c,
                         0x680,0x684,0x688,0x68c,0x690,0x694,0x698,0x69c,0x2fe0};
        /* the decoder itself is NOT read unless VXDWATCH_DECODER is set: iOS
         * gates VDEC within milliseconds, a read racing that hangs the SoC
         * (it reset iOS once).  PMGR is always powered. */
        for (unsigned i = 0; i < sizeof vo / 4; i++) {
            if (!getenv("VXDWATCH_DECODER")) { s[n++] = 0; continue; }
            if (!von()) { ok = 0; break; } s[n++] = rd(vx + vo[i]);
        }
        samples++;
        if (!ok) continue;
        if (!same(s, last, NS)) {
            printed++;
            printf("t=%.3f ps:", now() - t1);
            for (int i = 0; i < 20; i++) printf(" %03x", s[i] & 0xfff);
            printf("\n  clk 38=%08x 78=%08x\n  vxd600:", s[20], s[21]);
            for (int i = 22; i < 38; i++) printf(" %08x", s[i]);
            printf("\n  vxd680:");
            for (int i = 38; i < 46; i++) printf(" %08x", s[i]);
            printf("  2fe0=%08x\n", s[46]);
            for (int i = 0; i < NS; i++) last[i] = s[i];
        }
    }
    printf("%d samples, %d printed\n", samples, printed);
    return 0;
}
