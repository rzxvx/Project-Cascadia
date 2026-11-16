#!/bin/sh
# sweep554.sh OUTTOP SIZE... : rtemu554 for each WxH at 4 cores
top=$1; shift
for sz in "$@"; do
  w=${sz%x*}; h=${sz#*x}; d=$top/$sz; mkdir -p $d
  python3 - $w $h $d <<'P'
import sys
w,h,d=int(sys.argv[1]),int(sys.argv[2]),sys.argv[3]
p=open('${PAYLOAD:-/tmp/r554/tri.pay}').read().split()
p[46],p[47]='%08x'%w,'%08x'%h
open(d+'/payload.txt','w').write(' '.join(p))
P
  (cd $d; RT_GPU_BASE=0x87c00000 KC841=${KC841:?kernel.bin} uv run --with unicorn --with capstone python $(dirname $0)/../../tools/iosgpu/rtemu554.py $w $h 1 4 payload.txt > out.txt 2>&1; ls rt_*_blk3d.bin >/dev/null 2>&1 && echo "$sz ok" || { echo "$sz FAIL"; tail -3 out.txt; })
done
