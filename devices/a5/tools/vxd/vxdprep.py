"""vxdprep.py PKL OUTDIR [REMOTEDIR] -- turn vxdemu.py's submits into vxd-replay jobs.

Each picture slot i (16 x 0x10000 from 0x101b2000; luma at +0, chroma at +0x9000
as the emulated kext laid them out) gets linear output at stride 384: luma stays
at slot+0 (384*144 = 0xd800, up to the slot's side area at +0xd800), chroma moves
to CH0 + i*0x7000 in free mapped space, and every command-stream reference to the
old chroma address is rewritten.  Mode bit 28 (tiled output) is cleared.
"""
import os, pickle, struct, sys
d = pickle.load(open(sys.argv[1], "rb")); out = sys.argv[2]
remote = sys.argv[3] if len(sys.argv) > 3 else "/root/vxdjobs"
os.makedirs(out, exist_ok=True)
PIC0 = 0x101b2000
NPIC, PICSIZE, STRIDE, H = d.get("npic", 16), d.get("picsize", 0x10000), d.get("stride", 256), d.get("H", 144)
LINES = (H + 15) & ~15
# stride 256 (the first runs): chroma must move, see above.  Stride 384: the
# emulator already laid the pictures out for linear output, nothing moves.
# Since descriptor +0x24 carries the row stride (EXTENDED_ROW_STRIDE), the
# kext's own layout is right as is: nothing moves and mode bit 28
# (USE_EXT_ROW_STRIDE) stays set.  VXD_RELOCATE=1 restores the old
# workaround (stride 384, bit 28 clear) for snapshots made before that fix.
relocate = os.environ.get("VXD_RELOCATE") == "1"
CH0, CHSZ = 0x102d8000, 0x7000                 # CH0: past the largest 176x144 image
NCH = (0x10300000 - CH0) // CHSZ
plan = ["keep %08x %08x" % (PIC0, PIC0 + NPIC * PICSIZE)]
if relocate:
    plan.append("keep %08x %08x" % (CH0, CH0 + NCH * CHSZ))
for n, img in enumerate(d["snaps"]):
    img = bytearray(img)
    req = d["subs"][n]
    hoff = req[3] - 0x10000000
    h = struct.unpack_from("<9I", img, hoff)
    assert h[2] == 0xabcdefab
    # iOS sends 0x4004 on the first job and 0x2000 after; 0x4000 asks the firmware
    # for a completion message (type 0xc0), so it is kept on every job here
    flags = (0x4004 if n == 0 else 0x4000) | 0x10 | h[5]
    mode, size, cmd = (h[6] & ~0x10000000 if relocate else h[6]), h[7], h[8]
    words = list(struct.unpack_from("<%dI" % (size // 4), img, cmd - 0x10000000))
    y = c = None
    for k, v in enumerate(words if relocate else []):
        if PIC0 <= v < PIC0 + NPIC * 0x10000 and (v - PIC0) % 0x10000 == 0x9000:
            i = (v - PIC0) // 0x10000
            assert i < NCH, "slot %d has no chroma room" % i
            words[k] = CH0 + i * CHSZ
    # the output planes: block 0x1000's 4th and 5th values (luma, chroma)
    for k, v in enumerate(words):
        if v == 0x500a1000:                     # block 0x1000, 10 values
            y, c = words[k + 4], words[k + 5]
            break
    struct.pack_into("<%dI" % len(words), img, cmd - 0x10000000, *words)
    open(os.path.join(out, "f%d.img" % n), "wb").write(img)
    plan.append("job %s/f%d.img %08x %x %x %08x %08x %08x %x" % (remote, n, cmd, size, flags, mode, y, c, LINES))
open(os.path.join(out, "plan"), "w").write("\n".join(plan) + "\n")
print("\n".join(plan))
