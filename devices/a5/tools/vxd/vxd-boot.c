/* vxd-boot -- bring up the iPad mini 1's VXD390 video decoder from userspace
 * and boot its firmware, as iOS's AppleVXD390 does (docs/research/p105-vxd.md).
 *
 *   gcc -O2 -o vxd-boot vxd-boot.c          (on the iPad)
 *   vxd-boot [--until N] [--log PATH] [--status] vxd390.fw
 *
 * C, not Python, for one reason: every register access must be a single
 * 32-bit load or store.  The Python tool (vxd-boot.py) wrote through
 * struct.pack_into on an mmap, which on musl is not one store, and the
 * decoder's core hung the bus at the first access after its clocks went on
 * (0x620).  Through volatile uint32_t the same sequence goes through.
 *
 * Steps (--until N stops before step N and prints the status):
 *   1 power: HPERF-NRT, its bridges (iBoot's bridge-settings list 1), VDEC
 *   2 core reset, clocks (0x620), interrupts, MMU off
 *   3 MTX soft reset, message area cleared
 *   4 firmware upload through the MTX's RAM port, read back
 *   5 MTX PC
 *   6 MTX enable, wait for the firmware's signature 0xa5a5a5a5 at 0x2fe0
 * Every line goes to the log (default /var/log/vxd-boot.log) and is fsync'd
 * before the next register access, so a hang still leaves the record.
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PMGR_PS   0x3f101000u
#define VXD       0x38100000u

static volatile uint32_t *ps, *vx, *br_e, *br_f;
static FILE *logf;
static int until = 99;

static void logm(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
    va_start(ap, fmt);
    vfprintf(logf, fmt, ap);
    va_end(ap);
    fprintf(logf, "\n");
    fflush(logf);
    fsync(fileno(logf));
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static uint32_t r(uint32_t o) { return vx[o / 4]; }
static void w(uint32_t o, uint32_t v) { logm("  w %04x = %08x", o, v); vx[o / 4] = v; }
static void wq(uint32_t o, uint32_t v) { vx[o / 4] = v; }

static uint32_t poll(uint32_t o, uint32_t mask, uint32_t want, const char *what)
{
    uint32_t v = 0;
    double t0 = now();
    while (now() - t0 < 0.1) {
        v = r(o);
        if ((v & mask) == want)
            return v;
    }
    logm("timeout: %04x = %08x, wanted %08x under %08x %s", o, v, want, mask, what);
    exit(1);
}

static void status(void)
{
    static const struct { uint32_t o; const char *n; } names[] = {
        {0x000, "MTX_ENABLE"}, {0x008, "MTX_STATUS"}, {0x0f8, "MTX_REG_DATA"},
        {0x0fc, "MTX_REG_REQ"}, {0x108, "RAM_CTRL"}, {0x10c, "RAM_STATUS"},
        {0x200, "MTX_SOFT_RESET"}, {0x600, "CONTROL"}, {0x608, "INT_STATUS"},
        {0x610, "HOST_INT_EN"}, {0x620, "MAN_CLK_EN"}, {0x630, "CORE_ID"},
        {0x640, "CORE_REV"}, {0x680, "MMU_CTRL0"}, {0x6f0, "MTX_DEBUG"},
        {0x2fe0, "fw signature"}, {0x2fe4, "to-host buf"}, {0x2fe8, "to-host rd"},
        {0x2fec, "to-host wr"}, {0x2ff0, "to-mtx buf"}, {0x2ff4, "to-mtx rd"},
        {0x2ff8, "2ff8"}, {0x2ffc, "to-mtx wr"},
    };
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
        logm("  %04x %-15s %08x", names[i].o, names[i].n, r(names[i].o));
}

static void step(int n, const char *msg)
{
    if (n >= until) {
        logm("stopping before step %d", n);
        status();
        exit(0);
    }
    logm("step %d: %s", n, msg);
}

static void power_on(uint32_t idx, const char *name)
{
    volatile uint32_t *p = &ps[idx];
    uint32_t v = *p;
    if ((v & 0xff) != 0xff) {
        *p = (v & ~0x10fu) | 0xf;           /* iOS's _enableDevicePowerGated */
        for (int i = 0; i < 1000 && (*p & 0xf0) != 0xf0; i++)
            usleep(10);
    }
    logm("  %-10s %08x: %08x", name, PMGR_PS + 4 * idx, *p);
    if ((*p & 0xf0) != 0xf0) {
        logm("%s did not come on", name);
        exit(1);
    }
}

/* iBoot's bridge-settings list 1, replayed by iOS whenever HPERF-NRT comes on */
static const uint32_t nrt_bridge[][2] = {
    {0x38e00010, 0x1010}, {0x38e00014, 0x808}, {0x38e00028, 0x1010}, {0x38e0002c, 0x808},
    {0x38e00000, 0x3f3f}, {0x38e00004, 0xf0f},
    {0x38f00408, 0}, {0x38f00408, 0x01000001}, {0x38f00408, 0x02000002}, {0x38f00408, 0x03000003},
    {0x38f0040c, 0}, {0x38f0040c, 0x01000001}, {0x38f0040c, 0x02000002}, {0x38f0040c, 0x03000003},
    {0x38e00048, 0}, {0x38e00018, 3}, {0x38e00030, 3},
};

static void bridges(void)
{
    for (unsigned i = 0; i < sizeof nrt_bridge / sizeof nrt_bridge[0]; i++) {
        uint32_t a = nrt_bridge[i][0];
        volatile uint32_t *b = (a & 0xfff00000) == 0x38e00000 ? br_e : br_f;
        b[(a & 0xfff) / 4] = nrt_bridge[i][1];
    }
    logm("  bridges: list 1 written (%u writes)", (unsigned)(sizeof nrt_bridge / sizeof nrt_bridge[0]));
}

static uint32_t bank_size(void) { return 1u << (((r(0x6f0) >> 16) & 0xf) + 2); }

static void ram_write(uint32_t ramid, uint32_t addr, const uint32_t *words, uint32_t n)
{
    uint32_t bank = bank_size(), cur = ~0u;
    poll(0x10c, ~0u, 1, "(RAM access idle)");
    for (uint32_t i = 0; i < n; i++) {
        uint32_t a = addr + 4 * i, rid = ramid + a / bank;
        if (rid != cur) {
            wq(0x108, (a & ~3u) | (rid << 20) | 2);
            cur = rid;
        }
        wq(0x104, words[i]);
        poll(0x10c, ~0u, 1, "(RAM write)");
    }
}

static uint32_t ram_check(uint32_t ramid, uint32_t addr, const uint32_t *words, uint32_t n)
{
    uint32_t bank = bank_size(), cur = ~0u, bad = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t a = addr + 4 * i, rid = ramid + a / bank;
        if (rid != cur) {
            wq(0x108, (a & ~3u) | (rid << 20) | 3);
            cur = rid;
        }
        poll(0x10c, ~0u, 1, "(RAM read)");
        if (r(0x104) != words[i] && bad++ < 4)
            logm("  differs at %x: %08x, wrote %08x", a, r(0x104), words[i]);
    }
    return bad;
}

static void mtx_reg_write(uint32_t reg, uint32_t val)
{
    wq(0xf8, val);
    wq(0xfc, reg);
    poll(0xfc, 0x80000000, 0x80000000, "(MTX register write)");
}

static uint32_t mtx_reg_read(uint32_t reg)
{
    wq(0xfc, reg | 0x10000);
    poll(0xfc, 0x80000000, 0x80000000, "(MTX register read)");
    return r(0xf8);
}

static volatile uint32_t *map(int fd, uint32_t base, size_t len)
{
    void *p = mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    return p;
}

int main(int argc, char **argv)
{
    const char *fwpath = 0, *logpath = "/var/log/vxd-boot.log";
    int want_status = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--until") && i + 1 < argc) until = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) logpath = argv[++i];
        else if (!strcmp(argv[i], "--status")) want_status = 1;
        else fwpath = argv[i];
    }
    logf = fopen(logpath, "a");
    if (!logf) { perror(logpath); return 1; }
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("/dev/mem"); return 1; }
    ps = map(fd, PMGR_PS, 0x1000);
    br_e = map(fd, 0x38e00000, 0x1000);
    br_f = map(fd, 0x38f00000, 0x1000);
    vx = map(fd, VXD, 0x8000);

    logm("== vxd-boot (C)");
    logm("step 1: power");
    power_on(0x2c / 4, "HPERF-NRT");
    bridges();
    power_on(0x30 / 4, "VDEC");
    if (want_status) { status(); return 0; }

    /* the firmware file (scripts/extract-vxd-firmware.py): "VXD390FW", version,
     * text offset/size, data offset/size, data location, PC */
    if (!fwpath) { logm("no firmware file"); return 1; }
    FILE *f = fopen(fwpath, "rb");
    if (!f) { perror(fwpath); return 1; }
    static uint8_t fw[1 << 20];
    size_t fwlen = fread(fw, 1, sizeof fw, f);
    fclose(f);
    uint32_t h[7];
    if (fwlen < 0x80 || memcmp(fw, "VXD390FW", 8)) { logm("%s: not a VXD390FW file", fwpath); return 1; }
    memcpy(h, fw + 8, sizeof h);
    uint32_t toff = h[1], tsize = h[2], doff = h[3], dsize = h[4], dloc = h[5], pc = h[6];
    if (toff + tsize > fwlen || doff + dsize > fwlen) { logm("firmware file truncated"); return 1; }
    uint32_t nt = (tsize + 3) / 4, nd = (dsize + 3) / 4;
    uint32_t *text = calloc(nt, 4), *data = calloc(nd, 4);
    memcpy(text, fw + toff, tsize);
    memcpy(data, fw + doff, dsize);
    logm("firmware: text 0x%x, data 0x%x at 0x%x, pc %08x", tsize, dsize, dloc, pc);

    step(2, "core reset, clocks");
    w(0x600, 0x11110100);
    poll(0x600, 0x100, 0, "(core reset)");
    w(0x600, 0);
    w(0x610, 0);
    w(0x60c, 0xffffffff);
    logm("  CORE_ID %08x CORE_REV %08x", r(0x630), r(0x640));
    w(0x620, 0x003e0041);
    logm("  read back 0620 = %08x", r(0x620));
    w(0x60c, 0x4000);
    w(0x680, 0);
    w(0x6d4, 4);
    w(0x690, 0);
    w(0x2fdc, 0);

    step(3, "MTX reset, message area cleared");
    w(0x200, 1);
    w(0x2fe0, 0); w(0x2fe8, 0); w(0x2fec, 0); w(0x2ff4, 0); w(0x2ffc, 0);
    w(0x2ff8, 8);

    step(4, "upload");
    w(0x6f0, 6);                            /* MTX_DEBUG: the host takes the MTX */
    poll(0x6f0, 0x18, 0, "(MTX debug handshake)");
    uint32_t saved = r(0x108);
    logm("  RAM bank 0x%x bytes, RAM_CTRL was %08x", bank_size(), saved);
    double t0 = now();
    ram_write(0x10, 0, text, nt);
    ram_write(0x18, dloc, data, nd);
    logm("  %u words in %.3f s", nt + nd, now() - t0);
    uint32_t bad = ram_check(0x10, 0, text, nt) + ram_check(0x18, dloc, data, nd);
    logm("  read back: %s (%u words differ)", bad ? "BAD" : "ok", bad);
    if (bad) return 1;

    step(5, "PC");
    mtx_reg_write(5, pc);
    uint32_t got = mtx_reg_read(5);
    wq(0x108, saved);
    w(0x6f0, 4);                            /* give the MTX back */
    logm("  PC = %08x", got);

    step(6, "MTX enable");
    w(0x0, 1);
    t0 = now();
    while (now() - t0 < 2) {
        if (r(0x2fe0) == 0xa5a5a5a5) {
            logm("firmware up after %.1f ms", 1000 * (now() - t0));
            break;
        }
        usleep(1000);
    }
    if (r(0x2fe0) != 0xa5a5a5a5)
        logm("NO signature after 2 s");
    status();
    return 0;
}
