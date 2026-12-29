#!/bin/sh
# vxdc-test.sh CLIP.h264... -- the driver's C H.264 code against the Python
# model (vxdjob.py): every slice's command words, mode and flags, and the
# output order.  Needs build/firmware/apple/vxd390.fw (format 2).
set -e
here=$(cd "$(dirname "$0")" && pwd)
a5=$here/../..
K=$a5/patches/files/drivers/media/platform/apple
FW=${VXD_FW:-$a5/build/firmware/apple/vxd390.fw}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
cc -O1 -Wall -I"$K" -o "$T/vxdc" "$here/vxdc-test.c" "$K/apple-vxd-h264.c"
python3 -c "import struct,sys;b=open(sys.argv[1],'rb').read();x=struct.unpack_from('<I',b,0x34)[0];open(sys.argv[2],'wb').write(b[x:x+0x410])" "$FW" "$T/vlc.bin"
rc=0
for clip in "$@"; do
    name=$(basename "$clip" .h264)
    VXD_NOPOOL=1 python3 "$here/vxdjob.py" "$clip" "$T/vlc.bin" "$T/$name" >/dev/null
    VXD_VUI=0 "$T/vxdc" "$clip" "$FW" > "$T/$name.c.txt"
    python3 - "$T/$name" "$T/$name.c.txt" "$name" <<'PY' || rc=1
import struct, sys, os
d, ctxt, name = sys.argv[1:4]
py = []
for line in open(os.path.join(d, "plan")):
    f = line.split()
    if f[0] != "job":
        continue
    img = open(os.path.join(d, os.path.basename(f[1])), "rb").read()
    cmd, nb, fl, mode = int(f[2], 16), int(f[3], 16), int(f[4], 16), int(f[5], 16)
    w = struct.unpack_from("<%dI" % (nb // 4), img, cmd - 0x10000000)
    py.append((mode, fl & 0xb, list(w)))
pymap = open(os.path.join(d, "map")).read().split()
pyorder = open(os.path.join(d, "order")).read().split()
cj, corder = [], []
for line in open(ctxt):
    f = line.split()
    if f[0] == "job":
        # job N pic ID mode M flags F words ...
        cj.append((int(f[5], 16), int(f[7], 16), [int(x, 16) for x in f[9:]]))
    elif f[0] == "order":
        corder = f[1:]
bad = 0
if len(cj) != len(py):
    print("%s: %d C jobs, %d Python jobs" % (name, len(cj), len(py))); bad = 1
for n, (a, b) in enumerate(zip(py, cj)):
    if a[0] != b[0] or a[1] != b[1] or a[2] != b[2]:
        bad += 1
        if bad <= 3:
            print("%s job %d: mode %08x/%08x flags %x/%x len %d/%d" % (name, n, a[0], b[0], a[1], b[1], len(a[2]), len(b[2])))
            for k, (x, y) in enumerate(zip(a[2], b[2])):
                if x != y:
                    print("   word %d: py %08x c %08x" % (k, x, y))
if corder != pyorder:
    print("%s: order differs\n  py %s\n  c  %s" % (name, " ".join(pyorder[:20]), " ".join(corder[:20]))); bad += 1
print("%s: %d jobs, %s" % (name, len(py), "SAME" if not bad else "%d DIFFER" % bad))
sys.exit(1 if bad else 0)
PY
done
exit $rc
