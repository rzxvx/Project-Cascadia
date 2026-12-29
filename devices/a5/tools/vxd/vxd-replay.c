/* vxd-replay -- run decode jobs on the VXD390 from memory images made by
 * running iOS's own frame builder under emulation (vxdemu.py, vxdprep.py).
 *
 *   vxd-replay PLAN [OUTPREFIX]
 *
 * PLAN lines (hex numbers):
 *   keep LO HI                                   device range kept between jobs (decoded pictures)
 *   job IMAGE CMD_DVA CMD_BYTES FLAGS MODE Y_DVA C_DVA [LINES]
 *
 * Needs the firmware up (vxd-boot).  Each image is the decoder's view of
 * memory from device address 0x10000000; it is copied to physical POOL2
 * (0x9fb00000, unclaimed RAM above the framebuffer, uncached through
 * /dev/mem), except the keep ranges after the first job, and mapped through
 * the decoder MMU (tables in POOL1, the unclaimed window below the
 * framebuffer).  The firmware gets the INIT message (type 0x80, two work
 * buffers) once, then one type-0x81 message per job; the output planes of
 * each job (STRIDE, default 384, by LINES (default 144) and LINES/2) go to OUTPREFIXn.yuv.
 * Env: SCRATCH=1 aliases every other page of 0x10000000-0x10ffffff to one
 * scratch page instead of leaving it unmapped; NOINIT=1 skips INIT.
 * See docs/research/p105-vxd.md.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define VXD     0x38100000u
#define POOL1   0x9f600000u         /* page tables, scratch page, work buffer 2 */
#define POOL2   0x9fb00000u         /* the image */
#define POOL2_MAX 0x300000u
#define DVA0    0x10000000u
#define WB1     0x9fe00000u         /* 1 MB work buffer (free RAM above the image) */
#define WB2     (POOL1 + 0x40000u)  /* 256 KB work buffer */
#define WB1_DVA 0x00800000u
#define WB2_DVA 0x00c00000u

static volatile uint32_t *vx, *p1, *p2;
static uint32_t mbase, msize, th;

static uint32_t r(uint32_t o) { return vx[o / 4]; }

static double ms_since(struct timespec *t0)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (t.tv_sec - t0->tv_sec) * 1e3 + (t.tv_nsec - t0->tv_nsec) / 1e6;
}

static void dump(const char *when)
{
    printf("%s: INT_STATUS %08x MMU0 %08x fault %08x 69c %08x | to-host rd %x wr %x | to-mtx rd %x wr %x\n",
           when, r(0x608), r(0x680), r(0x68c), r(0x69c), r(0x2fe8), r(0x2fec), r(0x2ff4), r(0x2ffc));
}

static int send(const uint32_t *m, int n)
{
    uint32_t wi = r(0x2ffc);
    if (wi + n > msize) {
        printf("to-mtx ring would wrap (wr %u)\n", wi);
        return 1;
    }
    for (int i = 0; i < n; i++)
        vx[(mbase + 4 * (wi + i)) / 4] = m[i];
    vx[0x2ffc / 4] = wi + n;
    vx[0x80 / 4] = 1;
    return 0;
}

/* wait up to ms for a reply of type want (0 = just wait), print and consume all replies */
static int wait_replies(const char *what, int ms, int want)
{
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    uint32_t hbase = 0x2000 + (th >> 16), hsize = th & 0xffff;
    int got = 0;
    uint32_t rd = r(0x2fe8);
    while (ms_since(&t0) < ms && !got) {
        uint32_t wr = r(0x2fec);
        while (rd != wr) {
            uint32_t w0 = r(hbase + 4 * rd), n = ((w0 & 0xff) + 3) / 4, type = (w0 >> 8) & 0xff;
            printf("  %s reply after %.2f ms, type %02x:", what, ms_since(&t0), type);
            if (!n) { printf(" (zero size)\n"); rd = wr; break; }
            for (uint32_t i = 0; i < n; i++) {
                printf(" %08x", r(hbase + 4 * rd));
                rd = (rd + 1) % hsize;
            }
            printf("\n");
            if (type == (uint32_t)want) got = 1;
        }
    }
    vx[0x2fe8 / 4] = rd;
    vx[0x60c / 4] = 0x4000;             /* clear the message interrupt, as iOS does */
    if (!got && want) dump(what);
    return got;
}

static uint8_t img[POOL2_MAX];

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s PLAN [OUTPREFIX]\n", argv[0]);
        return 2;
    }
    const char *outp = argc > 2 ? argv[2] : "/root/vxd-out";
    uint32_t stride = getenv("STRIDE") ? strtoul(getenv("STRIDE"), 0, 0) : 384;
    int scratch = getenv("SCRATCH") != 0;

    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("/dev/mem"); return 1; }
    vx = mmap(0, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, VXD);
    p1 = mmap(0, 0x10000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, POOL1);
    p2 = mmap(0, POOL2_MAX, PROT_READ | PROT_WRITE, MAP_SHARED, fd, POOL2);
    volatile uint32_t *w1 = mmap(0, 0x100000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, WB1);
    volatile uint32_t *w2 = mmap(0, 0x40000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, WB2);
    if (vx == MAP_FAILED || p1 == MAP_FAILED || p2 == MAP_FAILED || w1 == MAP_FAILED || w2 == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    if (r(0x2fe0) != 0xa5a5a5a5) { printf("firmware not up (2fe0 = %08x)\n", r(0x2fe0)); return 1; }

    /* page tables: POOL1+0 directory; VA 0 -> scratch page +0x3000 (the firmware writes there);
     * 0x10000000-0x10ffffff via tables +0x1000, +0x6000..+0x8000; work buffers via +0x4000, +0x5000 */
    for (int i = 0; i < 0x10000 / 4; i++) p1[i] = 0;
    p1[0] = (POOL1 + 0x2000) | 1;
    p1[0x2000 / 4] = (POOL1 + 0x3000) | 1;
    for (int t = 0; t < 4; t++) {
        uint32_t tab = t ? POOL1 + 0x5000 + t * 0x1000 : POOL1 + 0x1000;
        p1[(DVA0 >> 22) + t] = tab | 1;
        for (uint32_t i = 0; i < 1024; i++) {
            uint32_t off = (t * 1024 + i) * 0x1000;
            p1[(tab - POOL1) / 4 + i] = off < POOL2_MAX ? (POOL2 + off) | 1 : scratch ? (POOL1 + 0xa000) | 1 : 0;
        }
    }
    for (int i = 0; i < 1024; i++) p1[0xa000 / 4 + i] = 0x5c5c5c5c;
    for (int i = 0; i < 0x100000 / 4; i++) w1[i] = 0;
    for (int i = 0; i < 0x40000 / 4; i++) w2[i] = 0;
    p1[WB1_DVA >> 22] = (POOL1 + 0x4000) | 1;
    p1[WB2_DVA >> 22] = (POOL1 + 0x5000) | 1;
    for (uint32_t i = 0; i < 0x100; i++) p1[0x4000 / 4 + i] = (WB1 + i * 0x1000) | 1;
    for (uint32_t i = 0; i < 0x40; i++) p1[0x5000 / 4 + i] = (WB2 + i * 0x1000) | 1;
    vx[0x694 / 4] = POOL1;              /* MMU bank 0 directory, as iOS's loader sets it (0x80616f6a) */

    mbase = 0x2000 + (r(0x2ff0) >> 16); msize = r(0x2ff0) & 0xffff;
    th = r(0x2fe4);
    dump("start");
    if (!getenv("NOINIT")) {
        /* iOS: 0x80616eb0 -- size 0x14, type 0x80, the two buffers, 0x100 | 256K >> 12 << 16 */
        uint32_t init[5] = { 0x14 | 0x80 << 8, WB1_DVA, WB2_DVA, 0x100 | (0x40000 >> 12) << 16, 0 };
        if (getenv("INIT3")) init[3] = strtoul(getenv("INIT3"), 0, 16);   /* experiments */
        if (getenv("INIT4")) init[4] = strtoul(getenv("INIT4"), 0, 16);
        if (send(init, 5)) return 1;
        wait_replies("INIT", 50, 0);
    }

    FILE *pf = fopen(argv[1], "r");
    if (!pf) { perror(argv[1]); return 1; }
    char line[512];
    uint32_t keep[8][2], nkeep = 0;
    int job = 0;
    while (fgets(line, sizeof line, pf)) {
        char path[256];
        uint32_t lo, hi, cmd, cmdbytes, flags, mode, y, c, lines = 144;
        if (sscanf(line, "keep %x %x", &lo, &hi) == 2 && nkeep < 8) {
            keep[nkeep][0] = lo; keep[nkeep][1] = hi; nkeep++;
            continue;
        }
        if (sscanf(line, "job %255s %x %x %x %x %x %x %x", path, &cmd, &cmdbytes, &flags, &mode, &y, &c, &lines) < 7)
            continue;
        FILE *f = fopen(path, "rb");
        if (!f) { perror(path); return 1; }
        memset(img, 0, sizeof img);
        size_t n = fread(img, 1, sizeof img, f);
        int more = fgetc(f) != EOF;
        fclose(f);
        if (more) { printf("%s: larger than the %#x-byte pool\n", path, POOL2_MAX); return 1; }
        /* copy the image; keep ranges only on the first job, painted grey */
        for (uint32_t i = 0; i < POOL2_MAX / 4; i++) {
            uint32_t va = DVA0 + i * 4;
            int kept = 0;
            for (uint32_t k = 0; k < nkeep; k++)
                if (va >= keep[k][0] && va < keep[k][1]) kept = 1;
            if (kept && job) continue;
            p2[i] = kept ? 0x80808080 : i < (n + 3) / 4 ? ((uint32_t *)img)[i] : 0;
        }
        printf("job %d: %s (%zu bytes), cmd %08x+%x, flags %x, mode %08x, out %08x/%08x\n",
               job, path, n, cmd, cmdbytes, flags, mode, y, c);
        uint32_t msg[5] = { 0x14 | 0x81 << 8 | (job + 1) << 16, (flags & 0xffff) | (cmdbytes / 4) << 16, cmd, POOL1, mode };
        if (send(msg, 5)) return 1;
        if (!wait_replies("job", 1000, 0xc0)) printf("  no completion\n");

        char op[300];
        snprintf(op, sizeof op, "%s%d.yuv", outp, job);
        FILE *o = fopen(op, "wb");
        uint32_t ch = 0;
        for (uint32_t i = 0; i < stride * lines / 4; i++) {
            uint32_t v = p2[(y - DVA0) / 4 + i];
            ch += v != 0x80808080;
            fwrite(&v, 4, 1, o);
        }
        for (uint32_t i = 0; i < stride * lines / 2 / 4; i++) {
            uint32_t v = p2[(c - DVA0) / 4 + i];
            fwrite(&v, 4, 1, o);
        }
        fclose(o);
        printf("  output: %u of %u luma words not grey, saved %s\n", ch, stride * lines / 4, op);
        job++;
    }
    if (scratch) {
        uint32_t c = 0;
        for (int i = 0; i < 1024; i++) c += p1[0xa000 / 4 + i] != 0x5c5c5c5c;
        printf("scratch page: %u words changed\n", c);
    }
    dump("end");
    return 0;
}
