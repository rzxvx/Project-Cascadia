"""vxdemu.py -- run AppleVXD390's H.264 frame builder (iOS 8.4.1 kernelcache)
under unicorn to see the command buffers it makes for a given stream.

  KC841=kernelcache.macho PYTHONPATH=<capstone/unicorn>:tools/iosgpu \
      python3 vxdemu.py STREAM.h264 OUT.pkl

STREAM.h264 is Annex B; it is fed as SPS+PPS through the decoder's +0x8 and one
frame at a time through +0xc(obj, data, len, id, output buffer, aux buffer).
OUT.pkl holds each submit's request and a snapshot of the decoder's memory
(device addresses from 0x10000000) at submit time.  vxdcmd.py decodes the
command streams; vxdprep.py turns the snapshots into vxd-replay jobs.  The
kext code is only read from the local kernelcache, never redistributed.
See docs/research/p105-vxd.md.
"""
import sys, struct
import kctool as k
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE, UC_HOOK_MEM_UNMAPPED, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import *

uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
uc.reg_write(UC_ARM_REG_C1_C0_2, uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xf << 20))   # CPACR: cp10/11
uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)                                         # VFP/NEON on
PG = 0x1000
# kernelcache segments
for nm, va, vs, fo, fs in k.SEGS:
    if vs == 0 or va < 0x80000000: continue
    a, e = va & ~(PG - 1), (va + vs + PG - 1) & ~(PG - 1)
    try: uc.mem_map(a, e - a)
    except UcError: pass
    uc.mem_write(va, k.D[fo:fo + min(fs, vs)])
HEAP, HEAPSZ = 0xb0000000, 0x04000000
DEV, DEVSZ = 0xa0000000, 0x08000000
STACK = 0xc0000000
END = 0xc8000000
uc.mem_map(HEAP, HEAPSZ); uc.mem_map(DEV, DEVSZ); uc.mem_map(STACK - 0x100000, 0x100000); uc.mem_map(END, PG)
heap = [HEAP]; dev = [DEV]; nbuf = [0]
def alloc(n, zero=True):
    a = heap[0]; heap[0] += (n + 15) & ~15; return a
def r(reg): return uc.reg_read(reg)
def rd(a): return struct.unpack("<I", uc.mem_read(a, 4))[0]
def wr(a, v): uc.mem_write(a, struct.pack("<I", v & 0xffffffff))
def arg(i): return r([UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3][i]) if i < 4 else rd(r(UC_ARM_REG_SP) + 4 * (i - 4))
def ret(v=0):
    uc.reg_write(UC_ARM_REG_R0, v & 0xffffffff)
    uc.reg_write(UC_ARM_REG_PC, r(UC_ARM_REG_LR))

import os
W, H = int(os.environ.get("VXD_W", 176)), int(os.environ.get("VXD_H", 144))
# picture layout handed to the kext: luma at +0, chroma at +PSTRIDE*PH, side area after.
# VXD_STRIDE=384 matches the hardware's linear output (mode bit 28 clear); the default
# 256 is what the first runs used.
PSTRIDE, PH = int(os.environ.get("VXD_STRIDE", 256)), (H + 15) & ~15
NPIC = int(os.environ.get("VXD_NPIC", 16))
PICSIZE = max(0x10000, (PSTRIDE * PH * 3 // 2 + 0x8000 + 0xfff) & ~0xfff)
bufs = {}      # device buffers handed out: desc ptr -> (va, size, id)
def devbuf(size, out):
    """fill a 0x4c-byte buffer descriptor as 0x80614224 does: +0 mapped VA,
    +4 kernel VA, +8 device (decoder MMU) address, +0x14/+0x18 size,
    +0x3c a 0x1c-byte record (+4 map object, +8 ?, +0xc device address)"""
    nbuf[0] += 1; i = nbuf[0]
    al = (size + 0xfff) & ~0xfff
    va = dev[0]; dev[0] += al
    dva = 0x10000000 + (va - DEV)
    for w in range(0x4c // 4):
        wr(out + 4 * w, 0xdd000000 | i << 12 | 4 * w)
    rec = alloc(0x1c)
    for w in range(7):
        wr(rec + 4 * w, 0xee000000 | i << 12 | 4 * w)
    wr(rec + 0xc, dva); wr(rec + 0x10, size)
    wr(out, dva); wr(out + 4, va); wr(out + 8, dva)
    wr(out + 0x14, size); wr(out + 0x18, al); wr(out + 0x3c, rec)
    wr(out + 0x1c, 0); wr(out + 0x20, PSTRIDE * PH)     # plane offsets: luma, chroma (NV12)
    wr(out + 0x24, PSTRIDE)                             # bytes per row: block 0x103c's 2nd value = EXTENDED_ROW_STRIDE (cmd 0x40, bits 15:6)
    bufs[i] = (va, dva, size, out)
    print("  devbuf #%d size %x desc %08x va %08x dva %08x" % (i, size, out, va, dva))
    return i

def stub(a):
    n = (a - 0x806280fc) // 16
    if a == 0x8062837c: uc.mem_write(arg(0), b"\0" * arg(1)); return ret(0)
    if a == 0x806283fc: uc.mem_write(arg(0), bytes(uc.mem_read(arg(1), arg(2)))); return ret(arg(0))
    if a == 0x8062840c: uc.mem_write(arg(0), bytes([arg(1) & 0xff]) * arg(2)); return ret(arg(0))
    if a in (0x8062815c, 0x8062835c):
        p = alloc(arg(0)); uc.mem_write(p, b"\0" * arg(0)); return ret(p)
    if a == 0x806283ec:          # memcmp
        x, y = bytes(uc.mem_read(arg(0), arg(2))), bytes(uc.mem_read(arg(1), arg(2)))
        return ret(0 if x == y else 1)
    if a in (0x8062810c, 0x806280fc, 0x8062813c, 0x8062814c, 0x8062833c): return ret(0)
    if a == 0x8062836c: raise SystemExit("stack check failed at lr %08x" % r(UC_ARM_REG_LR))
    if a == 0x8062823c: return ret(0x9f600000)
    if a == 0x8062838c:
        for i in (0, 1):
            if arg(i): wr(arg(i), 0)
        return ret(0)
    print("  stub %08x (#%d) r0-3 %08x %08x %08x %08x lr %08x" % (a, n, arg(0), arg(1), arg(2), arg(3), r(UC_ARM_REG_LR)))
    ret(0)

regs = []
subs = []
def hook_code(uc_, a, size, ud):
    if 0x806280fc <= a < 0x80628440 and (a - 0x806280fc) % 16 == 0:
        return stub(a)
    if a == 0x80622920:          # decoder-visible allocation (ctx, alloc, 0, size, flags, 1, out)
        devbuf(max(arg(2), arg(3)), arg(6)); return ret(0)
    if a == 0x80624038:          # per-slice builder: snapshot its three inputs
        ctx = rd(arg(0) + 0x2de8)
        if STORES and not hooked:          # VXD_STORES=1: log stores into the structures from now on
            hooked.append(1)
            PIC, SLC = rd(ctx + 0x348), rd(ctx + 0x34c)
            print("structs: pic %08x slice %08x" % (PIC, SLC))
            def stores(uc_, access, a, size, val, ud):
                base, name = (PIC, "pic") if PIC <= a < PIC + 0x100 else (SLC, "slice")
                print("  STORE %-5s +%03x/%d = %x  pc %08x" % (name, a - base, size, val & ((1 << (8 * size)) - 1), r(UC_ARM_REG_PC)))
            uc.hook_add(UC_HOOK_MEM_WRITE, stores, begin=PIC, end=PIC + 0xff)
            uc.hook_add(UC_HOOK_MEM_WRITE, stores, begin=SLC, end=SLC + 0x36f)
        slices.append({"pic": bytes(uc.mem_read(rd(ctx + 0x348), 0x100)),
                       "slice": bytes(uc.mem_read(rd(ctx + 0x34c), 0x370)),
                       "scal": bytes(uc.mem_read(rd(ctx + 0x350), 0x200)),
                       "sps": bytes(uc.mem_read(rd(arg(0) + 0x188), 0x960)), "pps": bytes(uc.mem_read(rd(arg(0) + 0x18c), 0x1b0)),
                       "nslice": rd(ctx + 0x3d4), "sub": len(subs)})
    if TRACE and a in EMITTERS:  # VXD_TRACE=1: every command-stream encoder call and its caller
        print("  EMIT %-6s lr %08x  %08x %08x %08x" % (EMITTERS[a], r(UC_ARM_REG_LR) & ~1, arg(1), arg(2), arg(3)))
    if a == 0x80614f88:          # register write (obj, off, val)
        regs.append(("w", arg(1), arg(2))); print("  REG w %04x = %08x" % (arg(1), arg(2))); return ret(0)
    if a == 0x80614f68:
        regs.append(("r", arg(1))); print("  REG r %04x" % arg(1)); return ret(0)
    if a == 0x8061638c:          # session submit (session, request 0x61c, out)
        q = arg(1); w = struct.unpack("<%dI" % (0x61c // 4), uc.mem_read(q, 0x61c))
        subs.append((w, bytes(uc.mem_read(DEV, dev[0] - DEV))))
        print("  SUBMIT request %08x:" % q)
        nz = [(i, x) for i, x in enumerate(w) if x]
        print("   " + " ".join("+%x=%08x" % (4 * i, x) for i, x in nz[:60]))
        return ret(0)
    if a == 0x80613e0c:
        print("  SUBMIT r0 %08x r1 %08x r2 %08x r3 %08x" % (arg(0), arg(1), arg(2), arg(3))); return ret(0)
    if a in watch: print("  -> %08x %s  r0-3 %08x %08x %08x %08x" % (a, watch[a], arg(0), arg(1), arg(2), arg(3)))

TRACE = os.environ.get("VXD_TRACE") == "1"
slices = []
STORES, hooked = os.environ.get("VXD_STORES") == "1", []
EMITTERS = {0x806172bc: "reg", 0x80617250: "word", 0x80617240: "blk", 0x80617278: "blkend",
            0x8061721c: "a-op", 0x806171f4: "e-op", 0x806172a8: "start", 0x80617294: "end", 0x806171b4: "side"}
watch = {0x806172a8: "stream start", 0x80617294: "stream end", 0x806178fc: "nal parse", 0x8061b1b0: "picture"}

def bad(uc_, access, a, size, val, ud):
    print("UNMAPPED %s %08x size %d at pc %08x lr %08x" % ({19: "read", 20: "write", 21: "fetch"}.get(access, access), a, size, r(UC_ARM_REG_PC), r(UC_ARM_REG_LR)))
    return False
uc.hook_add(UC_HOOK_CODE, hook_code)
uc.hook_add(UC_HOOK_MEM_UNMAPPED, bad)

def call(fn, *args):
    sp = STACK - 0x1000 - 4 * max(0, len(args) - 4)
    for i, v in enumerate(args):
        if i < 4: uc.reg_write([UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3][i], v)
        else: wr(sp + 4 * (i - 4), v)
    uc.reg_write(UC_ARM_REG_SP, sp)
    uc.reg_write(UC_ARM_REG_LR, END | 1)
    try:
        uc.emu_start(fn | 1, END)
    except UcError as e:
        print("emu error %s at pc %08x lr %08x" % (e, r(UC_ARM_REG_PC), r(UC_ARM_REG_LR)))
        print("  r0-r12", " ".join("%08x" % r(x) for x in [UC_ARM_REG_R0 + i for i in range(13)]))
        raise SystemExit(1)
    return r(UC_ARM_REG_R0)

# ---- the stream: Annex B -> SPS/PPS -> avcC, frames -> 4-byte length prefixed
d = open(sys.argv[1], "rb").read()
nals, i = [], 0
starts = []
while True:
    j = d.find(b"\0\0\1", i)
    if j < 0: break
    starts.append(j + 3); i = j + 3
for n, s in enumerate(starts):
    e = (starts[n + 1] - 3) if n + 1 < len(starts) else len(d)
    nal = d[s:e]
    while nal.endswith(b"\0"): nal = nal[:-1]
    nals.append(nal)
sps = [x for x in nals if x[0] & 0x1f == 7][0]; pps = [x for x in nals if x[0] & 0x1f == 8][0]
avcc = bytes([1, sps[1], sps[2], sps[3], 0xff, 0xe1]) + struct.pack(">H", len(sps)) + sps + b"\1" + struct.pack(">H", len(pps)) + pps
# one frame = the SEIs before it + every slice NAL up to the next slice with
# first_mb_in_slice == 0 (ue(v) == 0 <=> the first bit after the NAL header is 1)
frames, cur, pend = [], b"", b""
for x in nals:
    t = x[0] & 0x1f
    if t in (1, 5):
        if x[1] & 0x80 and cur:
            frames.append(cur); cur = b""
        cur += pend + struct.pack(">I", len(x)) + x; pend = b""
    elif t == 6:
        pend += struct.pack(">I", len(x)) + x
if cur: frames.append(cur)

sess = alloc(0x2000); uc.mem_write(sess, b"\0" * 0x2000)
obj = alloc(0x2df4); uc.mem_write(obj, b"\0" * 0x2df4)
comp = alloc(0x100000)
print("session %08x object %08x compressed %08x" % (sess, obj, comp))
print("== constructor"); print(" ->", hex(call(0x80621c00, obj, sess, W, H, 0)))
vt = rd(obj)
print("vtable %08x" % vt)
print("== +0x30"); print(" ->", hex(call(rd(vt + 0x30), obj)))
for i in list(range(NPIC)) + [0x80]:
    print("== +0x1c picture buffer %d" % i, hex(call(rd(vt + 0x1c), obj, i, PICSIZE if i < 0x80 else 0x10000)))
    ctx = rd(obj + 0x2de8); pic = rd(rd(ctx + 0x3c) + 4 * i)
    print("   record %08x:" % pic, " ".join("%08x" % rd(pic + 4 * w) for w in range(0x6c // 4)))
ctx = rd(obj + 0x2de8); comp = rd(rd(rd(ctx + 0x3c) + 0x200) + 8)

print("compressed data in slot 128's buffer at %08x" % comp)
setup = struct.pack(">I", len(sps)) + sps + struct.pack(">I", len(pps)) + pps
uc.mem_write(comp, setup)
print("== +0x8 setup (SPS+PPS %d bytes, 4-byte lengths)" % len(setup)); print(" ->", hex(call(rd(vt + 0x8), obj, comp, len(setup) | 4 << 24)))
for n, f in enumerate(frames):
    uc.mem_write(comp, f)
    print("== frame %d (%d bytes) +0xc" % (n, len(f)))
    print(" ->", hex(call(rd(vt + 0xc), obj, comp, len(f), n, n % NPIC, n % NPIC)))     # (id, output buffer, aux buffer): obj+4, +8 (0x8061af76), +0xc

import pickle
out = {"slices": slices, "W": W, "H": H, "stride": PSTRIDE, "npic": NPIC, "picsize": PICSIZE, "subs": [x[0] for x in subs], "snaps": [x[1] for x in subs], "bufs": bufs, "dev": bytes(uc.mem_read(DEV, dev[0] - DEV))}
pickle.dump(out, open(sys.argv[2] if len(sys.argv) > 2 else "vxdemu.pkl", "wb"))
print("dumped", len(subs), "submits")
