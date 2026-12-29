#!/bin/sh
# The decoder bring-up through the core clock enable, every access a single
# 32-bit load/store (audmmio: volatile uint32_t), each step logged and synced
# to NFS before the next.  Same sequence as vxd-boot.py steps 1-2.
export PATH=$PATH:/usr/local/bin
L=/var/log/vxd-c.log
step() { echo "$(date +%T) $1: $2" >> $L; sync; audmmio "$2" >> $L 2>&1; sync; }
echo "== $(date) vxd-c" >> $L
step power-nrt  "m 3f10102c 10f f; p 3f10102c f0 f0; r 3f10102c"
step bridges    "w 38e00010 1010; w 38e00014 808; w 38e00028 1010; w 38e0002c 808; w 38e00000 3f3f; w 38e00004 f0f; w 38f00408 0; w 38f00408 01000001; w 38f00408 02000002; w 38f00408 03000003; w 38f0040c 0; w 38f0040c 01000001; w 38f0040c 02000002; w 38f0040c 03000003; w 38e00048 0; w 38e00018 3; w 38e00030 3"
step power-vdec "m 3f101030 10f f; p 3f101030 f0 f0; r 3f101030"
step reset      "w 38100600 11110100; p 38100600 100 0; w 38100600 0; w 38100610 0; w 3810060c ffffffff; r 38100630; r 38100640"
step clk-on     "w 38100620 ${1:-003e0041}"
step clk-read   "r 38100620"
step next       "w 3810060c 4000; r 3810060c"
echo "== survived" >> $L; sync
