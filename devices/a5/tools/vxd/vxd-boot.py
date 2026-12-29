#!/usr/bin/env python3
# OBSOLETE -- use vxd-boot.c.  This tool's register accesses (struct.pack_into /
# unpack_from on an mmap of /dev/mem) are not single 32-bit loads/stores on
# musl, and the decoder's core hangs the bus on them once its clocks are on:
# every "hang at 0x620" in docs/research/p105-vxd.md was this, not the
# clocks, power or bridges.  Kept for the record of what was tried.
"""vxd-boot.py -- power the VXD390 video decoder and start its MTX firmware, from userspace.

    python3 vxd-boot.py [-v] [--fill] [--status] vxd390.fw

Runs on the iPad mini (as root, through /dev/mem) and does what AppleVXD390
does at start (docs/research/p105-vxd.md), except that the firmware goes in
by PIO through the MTX's RAM-access registers instead of by DMA, so the
decoder's own MMU does not have to be set up:

  1. PMGR: HPERF-NRT (the media fabric), then VDEC
  2. core reset (0x600), clocks (0x620), MMU and interrupt registers
  3. MTX soft reset, the host<->MTX message area in VEC RAM cleared
  4. text -> code RAM (id 0x10) at 0, data -> data RAM (id 0x18) at its location
  5. MTX PC = 0x80900000, MTX enable
  6. wait for the firmware's signature, 0xa5a5a5a5 at VEC RAM 0x2fe0

--fill also writes the rest of the 0xa000-byte image the kext DMAs
(0xcd fill, 0x10101010 in the last word) into data RAM.  --status only
reads the state and changes nothing.  --until N stops before step N
(2..6 as above).

Every write is first appended to --log (default /root/vxd-boot.log, which
is on the NFS root) and fsynced, so when a write hangs the bus the PC can
read which one it was.
"""
import mmap, os, struct, sys, time

PMGR_PS = 0x3f101000
HPERF_NRT_PS, VDEC_PS = PMGR_PS + 0x2c, PMGR_PS + 0x30
PMGR_CLK = 0x3f100000
MANAGED2, HPERF_NRT_CLK = PMGR_CLK + 0x34, PMGR_CLK + 0x78
VXD = 0x38100000

fd = os.open("/dev/mem", os.O_RDWR | os.O_SYNC)
pm = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=PMGR_PS)
vx = None
verbose = "-v" in sys.argv


def opt(name, default):
    return sys.argv[sys.argv.index(name) + 1] if name in sys.argv else default


UNTIL = int(opt("--until", "99"))
logf = open(opt("--log", "/root/vxd-boot.log"), "a", buffering=1)


def log(msg):
    print(msg, flush=True)
    logf.write(msg + "\n")
    logf.flush()
    os.fsync(logf.fileno())


def step(n, msg):
    if n >= UNTIL:
        log("stopping before step %d" % n)
        status()
        sys.exit(0)
    log("step %d: %s" % (n, msg))


def pr(a):
    return struct.unpack_from("<I", pm, a - PMGR_PS)[0]


def pw(a, v):
    struct.pack_into("<I", pm, a - PMGR_PS, v)


def r(o):
    return struct.unpack_from("<I", vx, o)[0]


def w(o, v, quiet=False):
    if not quiet:
        log("  w %04x = %08x" % (o, v & 0xffffffff))
    struct.pack_into("<I", vx, o, v & 0xffffffff)


def poll(o, mask, want, tries=1000, delay=100e-6, what=""):
    for _ in range(tries):
        v = r(o)
        if v & mask == want:
            return v
        time.sleep(delay)
    raise SystemExit("timeout: %04x = %08x, wanted %08x under mask %08x %s" % (o, v, want, mask, what))


def power_on(a, name):
    v = pr(a)
    if v & 0xff != 0xff:
        # iOS's _enableDevicePowerGated: (v & ~0x10f) | 0xf -- bit 8 cleared
        # (every domain iBoot turned on reads 0x2ff; keeping bit 8 gave 0x1ff)
        pw(a, (v & ~0x10f) | 0xf)
        for _ in range(1000):
            v = pr(a)
            if v & 0xf0 == 0xf0:
                break
            time.sleep(1e-5)
    log("  %-10s %08x: %08x" % (name, a, pr(a)))
    if pr(a) & 0xf0 != 0xf0:
        raise SystemExit(name + " did not come on")


def clocks():
    """The core's clocks come from HPERF-NRT-CLK, which selects MANAGED2.
    iBoot leaves MANAGED2 at 0x40000000: bit 30, a change in progress that
    never ends (docs/research/p105-vxd.md).  Start it (0x80000041 is what a
    write leaves in it), leave HPERF-NRT-CLK's select alone, and require
    bit 30 clear on both before the core's clocks go on -- writing 0x620
    with a dead source is what hangs the bus."""
    ck = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE,
                   offset=PMGR_CLK)
    rd = lambda a: struct.unpack_from("<I", ck, a - PMGR_CLK)[0]
    log("  MANAGED2 %08x  HPERF-NRT-CLK %08x" % (rd(MANAGED2), rd(HPERF_NRT_CLK)))
    # MANAGED2 reads 0x40000000 and is running: LPERFS-CLK (0x088, the UART/
    # SPI/I2C fabric) selects it too.  Do not write it.
    for _ in range(1000):
        if not rd(HPERF_NRT_CLK) & 0x40000000:
            break
        time.sleep(1e-3)
    log("  MANAGED2 %08x  HPERF-NRT-CLK %08x" % (rd(MANAGED2), rd(HPERF_NRT_CLK)))
    if rd(HPERF_NRT_CLK) & 0x40000000 or not rd(HPERF_NRT_CLK) >> 31:
        log("clock still changing or off: NOT turning on the core's clocks")
        status()
        sys.exit(1)


def mtx_take():
    """MTX_DEBUG: slave the MTX to the host, wait for GPIO_IN to drop"""
    w(0x6f0, 6)
    poll(0x6f0, 0x18, 0, what="(MTX debug handshake)")
    return r(0x108)


def mtx_give(saved):
    w(0x108, saved)
    w(0x6f0, 4)


def bank_size():
    return 1 << (((r(0x6f0) >> 16) & 0xf) + 2)


def ram_write(ramid, addr, words):
    bank, cur = bank_size(), None
    poll(0x10c, 0xffffffff, 1, what="(RAM access idle)")
    for i, word in enumerate(words):
        a = addr + 4 * i
        rid = ramid + a // bank
        if rid != cur:
            w(0x108, (a & ~3) | (rid << 20) | 2)
            cur = rid
        if i == 0:
            log("  first data word -> 0104")
        w(0x104, word, quiet=True)
        poll(0x10c, 0xffffffff, 1, what="(RAM write @%x)" % a)


def ram_read(ramid, addr, n):
    bank, cur, out = bank_size(), None, []
    for i in range(n):
        a = addr + 4 * i
        rid = ramid + a // bank
        if rid != cur:
            w(0x108, (a & ~3) | (rid << 20) | 3)
            cur = rid
        poll(0x10c, 0xffffffff, 1, what="(RAM read @%x)" % a)
        out.append(r(0x104))
    return out


def mtx_reg_write(reg, val):
    w(0xf8, val)
    w(0xfc, reg)
    poll(0xfc, 0x80000000, 0x80000000, what="(MTX register write)")


def mtx_reg_read(reg):
    w(0xfc, reg | 0x10000)
    poll(0xfc, 0x80000000, 0x80000000, what="(MTX register read)")
    return r(0xf8)


def status():
    names = [(0x000, "MTX_ENABLE"), (0x008, "MTX_STATUS"), (0x0f8, "MTX_REG_DATA"),
             (0x0fc, "MTX_REG_REQ"), (0x108, "RAM_CTRL"), (0x10c, "RAM_STATUS"),
             (0x200, "MTX_SOFT_RESET"), (0x600, "CONTROL"), (0x608, "INT_STATUS"),
             (0x610, "HOST_INT_EN"), (0x620, "MAN_CLK_EN"), (0x630, "CORE_ID"),
             (0x640, "CORE_REV"), (0x680, "MMU_CTRL0"), (0x6f0, "MTX_DEBUG"),
             (0x2fe0, "fw signature"), (0x2fe4, "to-host buf"), (0x2fe8, "to-host rd"),
             (0x2fec, "to-host wr"), (0x2ff0, "to-mtx buf"), (0x2ff4, "to-mtx rd"),
             (0x2ff8, "2ff8"), (0x2ffc, "to-mtx wr")]
    for o, n in names:
        log("  %04x %-15s %08x" % (o, n, r(o)))


# iBoot's bridge-settings list 1 (iBEC 0x9ff427ec, copied into the pmgr
# node's bridge-settings): iOS replays it each time HPERF-NRT is turned on,
# since the power-up resets the bridges between the fabric and the media
# blocks.  (map 2 = 0x38e00000, map 3 = 0x38f00000; docs/research/p105-vxd.md)
NRT_BRIDGE = [
    (0x38e00010, 0x00001010), (0x38e00014, 0x00000808),
    (0x38e00028, 0x00001010), (0x38e0002c, 0x00000808),
    (0x38e00000, 0x00003f3f), (0x38e00004, 0x00000f0f),
    (0x38f00408, 0x00000000), (0x38f00408, 0x01000001),
    (0x38f00408, 0x02000002), (0x38f00408, 0x03000003),
    (0x38f0040c, 0x00000000), (0x38f0040c, 0x01000001),
    (0x38f0040c, 0x02000002), (0x38f0040c, 0x03000003),
    (0x38e00048, 0x00000000), (0x38e00018, 0x00000003),
    (0x38e00030, 0x00000003),
]


def bridges():
    maps = {}
    for base in (0x38e00000, 0x38f00000):
        maps[base] = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED,
                               mmap.PROT_READ | mmap.PROT_WRITE, offset=base)
    rd = lambda a: struct.unpack_from("<I", maps[a & ~0xfff], a & 0xfff)[0]
    seen = sorted(set(a for a, _ in NRT_BRIDGE))
    log("  bridges before: " + " ".join("%x=%x" % (a, rd(a)) for a in seen))
    for a, v in NRT_BRIDGE:
        log("  w %08x = %08x" % (a, v))
        struct.pack_into("<I", maps[a & ~0xfff], a & 0xfff, v)
    log("  bridges after:  " + " ".join("%x=%x" % (a, rd(a)) for a in seen))


def nrt_clock_source():
    """HPERF-NRT-CLK (0x078) boots at a0000013: iBEC's clock table (entry
    0x1d, parents [0, 3, 4, 5] = ref, PLL@0x10, PLL@0x18, PLL@0x20) makes
    that select 2 = PLL@0x18 (513 MHz) / 0x13, about 27 MHz: running, but slow.
    (Select 3 is PLL@0x20, which is off: switching to it wedges the mux.)
    This moves it to select 1 = PLL@0x10 (200 MHz) / 2 = 100 MHz, before
    anything on the fabric is powered: disabled while switching, then
    enabled, each time requiring bit 30 to clear."""
    ck = mmap.mmap(fd, 0x1000, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE,
                   offset=PMGR_CLK)
    rd = lambda: struct.unpack_from("<I", ck, 0x78)[0]
    log("  HPERF-NRT-CLK %08x  (HPERF-RT-CLK %08x)" % (rd(), struct.unpack_from("<I", ck, 0x6c)[0]))
    if rd() == 0x90000002:
        return
    for v in (rd() & 0x7fffffff, 0x10000002, 0x90000002):
        log("  w HPERF-NRT-CLK = %08x" % v)
        struct.pack_into("<I", ck, 0x78, v)
        for _ in range(1000):
            if not rd() & 0x40000000:
                break
            time.sleep(1e-4)
        log("    -> %08x" % rd())
        if rd() & 0x40000000:
            raise SystemExit("HPERF-NRT-CLK stuck changing: stop (reboot to undo)")


def ios_globals():
    """The two PMGR registers that differ between a Linux boot and iOS with
    the decoder running (p105-vxd-ios-playback.txt; everything on the
    decoder's power and clock path is identical).  iOS's controller writes
    both once at start-up (apply, 0x80b8d8a4): 0x1180 |= bit 31, and
    0x2108 = 0x51 (Linux boots with 0xf0)."""
    g = mmap.mmap(fd, 0x3000, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE,
                  offset=0x3f101000)
    rd = lambda o: struct.unpack_from("<I", g, o)[0]
    log("  0x1180 %08x  0x2108 %08x" % (rd(0x180), rd(0x1108)))
    log("  w 0x1180 = %08x" % (rd(0x180) | 0x80000000))
    struct.pack_into("<I", g, 0x180, rd(0x180) | 0x80000000)
    log("  w 0x2108 = 00000051")
    struct.pack_into("<I", g, 0x1108, 0x51)
    log("  0x1180 %08x  0x2108 %08x" % (rd(0x180), rd(0x1108)))


def main():
    global vx
    args, skip = [], False
    for a in sys.argv[1:]:
        if skip:
            skip = False
        elif a in ("--until", "--log", "--clk"):
            skip = True
        elif not a.startswith("-"):
            args.append(a)
    log("step 1: power")
    if "--ios-globals" in sys.argv:
        ios_globals()
    if "--nrt-clk" in sys.argv:
        nrt_clock_source()
    power_on(HPERF_NRT_PS, "HPERF-NRT")
    if "--no-bridges" not in sys.argv:
        bridges()
    power_on(VDEC_PS, "VDEC")
    vx = mmap.mmap(fd, 0x8000, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE, offset=VXD)
    if "--status" in sys.argv:
        status()
        return
    fw = open(args[0], "rb").read()
    (magic, ver, toff, tsize, doff, dsize, dloc, pc) = struct.unpack_from("<8s7I", fw)
    assert magic == b"VXD390FW" and ver == 1, "not a vxd390.fw"
    text = list(struct.unpack_from("<%dI" % ((tsize + 3) // 4), fw.ljust(toff + tsize + 3, b"\0"), toff))
    data = list(struct.unpack_from("<%dI" % ((dsize + 3) // 4), fw.ljust(doff + dsize + 3, b"\0"), doff))
    log("firmware: text 0x%x, data 0x%x at 0x%x, pc %08x" % (tsize, dsize, dloc, pc))

    step(2, "core reset, clocks")
    w(0x600, 0x11110100)
    poll(0x600, 0x100, 0, what="(core reset)")
    w(0x600, 0)
    w(0x610, 0)
    w(0x60c, 0xffffffff)
    log("  CORE_ID %08x CORE_REV %08x" % (r(0x630), r(0x640)))
    clocks()
    w(0x620, int(opt("--clk", "0x003e0041"), 0))
    log("  read back 0620 = %08x" % r(0x620))
    w(0x60c, 0x4000)
    w(0x680, 0)
    w(0x6d4, 4)
    w(0x690, 0)
    w(0x2fdc, 0)

    step(3, "MTX reset, message area cleared")
    w(0x200, 1)
    for o in (0x2fe0, 0x2fe8, 0x2fec, 0x2ff4, 0x2ffc):
        w(o, 0)
    w(0x2ff8, 8)

    step(4, "upload")
    saved = mtx_take()
    log("  RAM bank 0x%x bytes, RAM_CTRL was %08x" % (bank_size(), saved))
    t0 = time.time()
    ram_write(0x10, 0, text)
    if "--fill" in sys.argv:
        ram_write(0x18, 0, [0xcdcdcdcd] * (dloc // 4))
        ram_write(0x18, dloc, data)
        end = dloc + 4 * len(data)
        ram_write(0x18, end, [0xcdcdcdcd] * ((0xa000 - 4 - end) // 4) + [0x10101010])
    else:
        ram_write(0x18, dloc, data)
    log("  %d words in %.2f s" % (len(text) + len(data), time.time() - t0))
    bad = [i for i, (a, b) in enumerate(zip(ram_read(0x10, 0, len(text)), text)) if a != b]
    bad += [("d", i) for i, (a, b) in enumerate(zip(ram_read(0x18, dloc, len(data)), data)) if a != b]
    log("  read back:", "ok" if not bad else "%d words differ, first %s" % (len(bad), bad[:4]))
    step(5, "PC")
    mtx_reg_write(5, pc)
    got = mtx_reg_read(5)
    mtx_give(saved)
    log("  PC = %08x" % got)

    step(6, "MTX enable")
    w(0x0, 1)
    t0 = time.time()
    while time.time() - t0 < 2:
        if r(0x2fe0) == 0xa5a5a5a5:
            log("firmware up after %.1f ms" % (1000 * (time.time() - t0)))
            break
        time.sleep(0.001)
    else:
        log("NO signature after 2 s")
    status()


main()
