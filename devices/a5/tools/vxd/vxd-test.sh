#!/bin/sh
# vxd-test.sh CLIP.h264 W H STRIDE NPIC -- emulate iOS's frame builder on CLIP, replay the
# jobs on the iPad's VXD390 (Linux, root@10.55.0.2, /root/vxd-boot and /root/vxd-replay
# built there, firmware at /root/vxd390.fw) and compare every frame with ffmpeg.
# Needs KC841 (12H321 kernelcache) and PYTHONPATH with capstone+unicorn and tools/iosgpu.
set -e
clip=$1 W=$2 H=$3 STRIDE=$4 NPIC=${5:-4}
here=$(cd "$(dirname "$0")" && pwd)
work=${VXD_WORK:-$(mktemp -d)}
ipad=${IPAD:-root@10.55.0.2}
name=$(basename "$clip" .h264)
VXD_W=$W VXD_H=$H VXD_STRIDE=$STRIDE VXD_NPIC=$NPIC python3 "$here/vxdemu.py" "$clip" "$work/$name.pkl" | grep dumped
python3 "$here/vxdprep.py" "$work/$name.pkl" "$work/$name" "/root/vxdjobs/$name" > /dev/null
ssh "$ipad" "mkdir -p /root/vxdjobs/$name"
for f in "$work/$name"/*; do ssh "$ipad" "cat > /root/vxdjobs/$name/$(basename "$f")" < "$f"; done
ssh "$ipad" "/root/vxd-boot /root/vxd390.fw | grep -E 'firmware up|NO sig'; STRIDE=$STRIDE /root/vxd-replay /root/vxdjobs/$name/plan /root/vxdjobs/$name/out" | grep -E "reply|no completion"
n=$(grep -c '^job' "$work/$name/plan")
i=0; while [ $i -lt $n ]; do ssh "$ipad" "cat /root/vxdjobs/$name/out$i.yuv" > "$work/$name/out$i.yuv"; i=$((i+1)); done
ffmpeg -v error -y -i "$clip" -f rawvideo -pix_fmt nv12 "$work/$name/ref.nv12"
python3 - "$work/$name" "$W" "$H" "$STRIDE" "$n" <<'PY'
import sys
d, W, H, S, n = sys.argv[1], *map(int, sys.argv[2:])
L = (H + 15) & ~15
ref = open(d + "/ref.nv12", "rb").read(); fs = W * H * 3 // 2
bad = 0
for k in range(n):
    hw = open("%s/out%d.yuv" % (d, k), "rb").read()
    Y = b"".join(hw[r*S:r*S+W] for r in range(H)); C = b"".join(hw[S*L + r*S:S*L + r*S + W] for r in range(H // 2))
    rf = ref[k*fs:(k+1)*fs]
    dy = sum(a != b for a, b in zip(Y, rf[:W*H])); dc = sum(a != b for a, b in zip(C, rf[W*H:]))
    bad += dy + dc
    print("frame %d: luma %d/%d differ, chroma %d/%d differ" % (k, dy, W*H, dc, W*H//2))
print("BIT-EXACT" if not bad else "MISMATCH")
PY
