#!/bin/sh
# vxdjob-test.sh CLIP.h264 VLC.bin -- decode CLIP on the iPad's VXD390 with our own front end
# and command builder (vxdjob.py), compare every picture with ffmpeg.  Linux on the iPad
# (root@10.55.0.2) with /root/vxd-boot, /root/vxd-replay and /root/vxd390.fw.
set -e
clip=$1 vlc=$2
here=$(cd "$(dirname "$0")" && pwd)
work=${VXD_WORK:-$(mktemp -d)}
ipad=${IPAD:-root@10.55.0.2}
name=$(basename "$clip" .h264)
python3 "$here/vxdjob.py" "$clip" "$vlc" "$work/$name" "/root/vxdjobs/$name"
read W H STRIDE <<X
$(python3 -c "
import sys; sys.path.insert(0, '$here'); import h264hdr as hh
_, s, _ = hh.parse_stream(open('$clip', 'rb').read()); s = list(s.values())[0]
W = 16 * (s['pic_width_in_mbs_minus1'] + 1); H = 16 * (s['pic_height_in_map_units_minus1'] + 1)
print(W, H, (W + 63) & ~63)")
X
ssh "$ipad" "rm -rf /root/vxdjobs/$name; mkdir -p /root/vxdjobs/$name"
for f in "$work/$name"/*; do ssh "$ipad" "cat > /root/vxdjobs/$name/$(basename "$f")" < "$f"; done
ssh "$ipad" "/root/vxd-boot /root/vxd390.fw | grep -E 'firmware up|NO sig'; STRIDE=$STRIDE /root/vxd-replay /root/vxdjobs/$name/plan /root/vxdjobs/$name/out" | grep -E "reply|no completion" | sort | uniq -c
n=$(grep -c '^job' "$work/$name/plan")
ssh "$ipad" "cd /root/vxdjobs/$name && cat \$(i=0; while [ \$i -lt $n ]; do echo out\$i.yuv; i=\$((i+1)); done)" > "$work/$name/all.yuv"
ffmpeg -v error -y -i "$clip" -f rawvideo -pix_fmt nv12 "$work/$name/ref.nv12"
ffprobe -v error -select_streams v -show_entries stream=width,height -of csv=p=0 "$clip" > "$work/$name/disp"
python3 - "$work/$name" "$STRIDE" "$H" <<'PY'
import sys
d, S, L = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
W, H = map(int, open(d + "/disp").read().split(","))
jobpic = list(map(int, open(d + "/map").read().split()))
order = list(map(int, open(d + "/order").read().split()))
allj = open(d + "/all.yuv", "rb").read(); js = S * L * 3 // 2
last = {p: j for j, p in enumerate(jobpic)}          # a picture is done after its last slice
ref = open(d + "/ref.nv12", "rb").read(); fs = W * H * 3 // 2
bad = 0
for k, p in enumerate(order):
    hw = allj[last[p] * js:(last[p] + 1) * js]
    Y = b"".join(hw[r*S:r*S+W] for r in range(H)); C = b"".join(hw[S*L + r*S:S*L + r*S + W] for r in range(H // 2))
    rf = ref[k*fs:(k+1)*fs]
    dy = sum(a != b for a, b in zip(Y, rf[:W*H])); dc = sum(a != b for a, b in zip(C, rf[W*H:]))
    bad += dy + dc
    print("frame %d (picture %d): luma %d/%d differ, chroma %d/%d differ" % (k, p, dy, W*H, dc, W*H//2))
print("BIT-EXACT" if not bad and len(order) * fs == len(ref) else "MISMATCH")
PY
