/* vxdsnap PMGR_VA VXD_VA [SECONDS]: wait for the decoder's power domain (PMGR
 * 0x1030, VDEC) to be on, then dump PMGR's clocks, performance states and
 * 0x2100 block, and the decoder's control registers -- the decoder only
 * while PMGR says VDEC is on (checked just before).  Both VAs must be the
 * IOKit mappings found through their memory descriptors (kscan).  Read only. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <mach/mach.h>
kern_return_t task_for_pid(mach_port_t, int, mach_port_t *);
kern_return_t mach_vm_read_overwrite(vm_map_t, mach_vm_address_t, mach_vm_size_t, mach_vm_address_t, mach_vm_size_t *);
static mach_port_t kt;
static unsigned rd(unsigned a)
{
    unsigned v = 0xdeadbeef; mach_vm_size_t got = 0;
    if (mach_vm_read_overwrite(kt, a, 4, (mach_vm_address_t)(unsigned)&v, &got)) { printf("read %08x failed\n", a); exit(4); }
    return v;
}
static void dump(const char *what, unsigned base, unsigned off, unsigned n, unsigned pmgr)
{
    printf("== %s +%x\n", what, off);
    for (unsigned i = 0; i < n; i++) {
        if (pmgr && (rd(pmgr + 0x1030) & 0xf0) != 0xf0) { printf("\nVDEC went off: stop\n"); exit(5); }
        printf("%s%08x", i % 8 ? " " : (i ? "\n" : ""), rd(base + off + 4 * i));
    }
    printf("\n");
}
int main(int argc, char **argv)
{
    if (argc < 3) return 1;
    unsigned pm = strtoul(argv[1], 0, 0), vx = strtoul(argv[2], 0, 0);
    int secs = argc > 3 ? atoi(argv[3]) : 60;
    if (task_for_pid(mach_task_self(), 0, &kt) || !kt) { printf("no tfp0\n"); return 2; }
    if (rd(pm) != 0xa001a7d1) { printf("%08x is not PMGR (%08x)\n", pm, rd(pm)); return 3; }
    int i;
    for (i = 0; i < secs * 100; i++) {
        if ((rd(pm + 0x1030) & 0xf0) == 0xf0) break;
        usleep(10000);
    }
    if (i == secs * 100) { printf("VDEC never came on (%08x)\n", rd(pm + 0x1030)); return 6; }
    printf("VDEC on after %d ms: ps %08x HPERF-NRT %08x\n", i * 10, rd(pm + 0x1030), rd(pm + 0x102c));
    dump("pmgr clocks", pm, 0, 68, 0);
    dump("pmgr perf", pm, 0x200, 72, 0);
    dump("pmgr 2100", pm, 0x2100, 4, 0);
    dump("pmgr ps", pm, 0x1000, 84, 0);
    dump("vxd core", vx, 0x600, 64, pm);
    dump("vxd mtx", vx, 0x0, 8, pm);
    dump("vxd 2fd0", vx, 0x2fd0, 12, pm);
    return 0;
}
