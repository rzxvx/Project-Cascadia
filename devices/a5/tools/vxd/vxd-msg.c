/* vxd-msg -- first host -> firmware message to the VXD390 (step 3 probe).
 *
 *   vxd-msg [--words N] [--flags F] [--seq S] [--no-mmu]
 *
 * Run after vxd-boot has the firmware up (0x2fe0 = a5a5a5a5).  Builds a
 * two-level page table in three locked pages (MSVDX-style guess: directory
 * entry = table phys | 1, table entry = page phys | 1, 4 KB pages, VA bits
 * 31:22 / 21:12), maps one command-buffer page at device VA 0x00400000,
 * sends one type-0x81 message (layout from the kext's builder 0x80613e0c,
 * see docs/research/p105-vxd.md), rings the doorbell (0x80 = 1) and dumps
 * what comes back: to-host ring, INT_STATUS, MMU fault address 0x68c.
 * Pages come from an unclaimed window below the framebuffer (POOL), uncached.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define VXD 0x38100000u
static volatile uint32_t *vx;
static int memfd;

static uint32_t r(uint32_t o) { return vx[o / 4]; }
static void w(uint32_t o, uint32_t v) { printf("  w %04x = %08x\n", o, v); fflush(stdout); vx[o / 4] = v; }

/* pages from an unclaimed, uncached RAM window below the framebuffer
 * (0x9f600000-0x9f6fbfff is not System RAM; iomem=relaxed lets /dev/mem map
 * it, uncached through O_SYNC).  STRICT_DEVMEM refuses Linux's own RAM. */
#define POOL 0x9f600000u
struct page { uint32_t pa; volatile uint32_t *uc; };

static struct page get_page(void)
{
    static uint32_t next = POOL;
    struct page p;
    p.pa = next;
    next += 4096;
    p.uc = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, p.pa);
    if (p.uc == MAP_FAILED) { perror("mmap pool"); exit(1); }
    for (int i = 0; i < 1024; i++)
        p.uc[i] = 0;
    return p;
}

static void dump(const char *when)
{
    printf("%s: INT_STATUS %08x MMU0 %08x MMU1 %08x fault %08x 694 %08x 69c %08x\n", when,
           r(0x608), r(0x680), r(0x684), r(0x68c), r(0x694), r(0x69c));
    printf("  to-host rd %x wr %x | to-mtx rd %x wr %x | 2ff8 %08x 2fd0 %08x %08x\n",
           r(0x2fe8), r(0x2fec), r(0x2ff4), r(0x2ffc), r(0x2ff8), r(0x2fd0), r(0x2fdc));
}

int main(int argc, char **argv)
{
    uint32_t words = 0, flags = 0x2000, seq = 1, mmu = 1;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--words") && i + 1 < argc) words = strtoul(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--flags") && i + 1 < argc) flags = strtoul(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--seq") && i + 1 < argc) seq = strtoul(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "--no-mmu")) mmu = 0;
    }
    memfd = open("/dev/mem", O_RDWR | O_SYNC);
    if (memfd < 0) { perror("/dev/mem"); return 1; }
    vx = mmap(0, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, VXD);
    if (vx == MAP_FAILED) { perror("mmap vxd"); return 1; }
    if (r(0x2fe0) != 0xa5a5a5a5) { printf("firmware not up (2fe0 = %08x)\n", r(0x2fe0)); return 1; }

    struct page dir = get_page(), tab = get_page(), cmd = get_page();
    const uint32_t dva = 0x00400000;
    dir.uc[dva >> 22] = tab.pa | 1;
    tab.uc[(dva >> 12) & 0x3ff] = cmd.pa | 1;
    /* device VA 0: a page of markers, to see whether the firmware touches it */
    struct page tab0 = get_page(), zp = get_page();
    dir.uc[0] = tab0.pa | 1;
    tab0.uc[0] = zp.pa | 1;
    for (int i = 0; i < 1024; i++)
        zp.uc[i] = 0x5a000000 | i;
    for (int i = 0; i < 1024; i++)
        cmd.uc[i] = 0;
    printf("dir %08x table %08x cmd %08x -> device VA %08x\n", dir.pa, tab.pa, cmd.pa, dva);

    uint32_t th = r(0x2fe4), tm = r(0x2ff0);
    uint32_t hbase = 0x2000 + (th >> 16), hsize = th & 0xffff;
    uint32_t mbase = 0x2000 + (tm >> 16), msize = tm & 0xffff;
    printf("to-host ring %04x x%u, to-mtx ring %04x x%u\n", hbase, hsize, mbase, msize);
    dump("before");

    uint32_t msg[5] = {
        0x14 | 0x81 << 8 | (seq & 0xffff) << 16,
        (flags & 0xffff) | words << 16,
        dva,
        mmu ? dir.pa : 0,
        0,
    };
    uint32_t wi = r(0x2ffc);
    if (wi + 5 > msize) { printf("ring would wrap (wr %u); not handled\n", wi); return 1; }
    for (int i = 0; i < 5; i++) {
        printf("  msg[%d] = %08x\n", i, msg[i]);
        vx[(mbase + 4 * (wi + i)) / 4] = msg[i];
    }
    w(0x2ffc, wi + 5);
    w(0x80, 1);

    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint32_t last = r(0x2fec), lastint = r(0x608);
    for (;;) {
        clock_gettime(CLOCK_MONOTONIC, &t);
        double ms = (t.tv_sec - t0.tv_sec) * 1e3 + (t.tv_nsec - t0.tv_nsec) / 1e6;
        if (r(0x2fec) != last || r(0x608) != lastint) {
            printf("change after %.2f ms\n", ms);
            last = r(0x2fec);
            lastint = r(0x608);
            dump("now");
        }
        if (ms > 500) break;
    }
    dump("after 500 ms");
    uint32_t rd = r(0x2fe8), wr = r(0x2fec);
    printf("to-host ring contents (rd %u wr %u):\n", rd, wr);
    for (uint32_t i = 0; i < hsize; i++)
        printf("%s%08x", i % 8 ? " " : (i ? "\n  " : "  "), r(hbase + 4 * i));
    printf("\npage at VA 0, words that changed:");
    for (int i = 0; i < 1024; i++)
        if (zp.uc[i] != (0x5a000000u | i))
            printf(" [%x]=%08x", i * 4, zp.uc[i]);
    printf("\ncommand page first words: %08x %08x %08x %08x\n", cmd.uc[0], cmd.uc[1], cmd.uc[2], cmd.uc[3]);
    return 0;
}
