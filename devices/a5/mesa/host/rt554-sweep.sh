#!/bin/sh
# rt554-sweep.sh OUTTOP SIZE... : run tools/iosgpu/rtemu554.py (four pipes) for each WxH into
# OUTTOP/WxH, for mesa/host/rt554-test.py --dir OUTTOP.
#   KC841=kernel.bin [PAYLOAD=tri.pay] mesa/host/rt554-sweep.sh /tmp/sweep 64x64 300x200 ...
# KC841 is the decompressed iOS 8.4.1 kernel of the iPad 4; PAYLOAD the 57 words of the
# GL driver's render payload (tools/sgx/r554/findrender.py), default /tmp/r554/tri.pay.
here=$(cd "$(dirname "$0")" && pwd)
export PAYLOAD=${PAYLOAD:-/tmp/r554/tri.pay} KC841=$(readlink -f "${KC841:?KC841=kernel.bin}")
top=$1; shift
for sz in "$@"; do
  w=${sz%x*}; h=${sz#*x}; d=$top/$sz; mkdir -p "$d"
  python3 - "$w" "$h" "$d" <<'P'
import os, sys
w, h, d = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
p = open(os.environ['PAYLOAD']).read().split()
p[46], p[47] = '%08x' % w, '%08x' % h
open(d + '/payload.txt', 'w').write(' '.join(p))
P
  (cd "$d" && RT_GPU_BASE=0x87c00000 uv run --with unicorn --with capstone python \
      "$here/../../tools/iosgpu/rtemu554.py" "$w" "$h" 1 4 payload.txt > out.txt 2>&1
   ls rt_*_blk3d.bin >/dev/null 2>&1 && echo "$sz ok" || { echo "$sz FAIL"; tail -3 out.txt; })
done
