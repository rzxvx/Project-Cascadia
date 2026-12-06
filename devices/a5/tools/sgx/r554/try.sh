#!/bin/sh
# try.sh [patch...]: reset the GPU, load the images, apply "VA=hexword" patches, kick, report.
D=/sys/kernel/debug/apple-sgx; cd /tmp/rr
echo 0 > $D/boot 2>/dev/null; sleep 0.3; echo 1 > $D/boot; sleep 0.3
for m in "0x87900000 0x11000" "0x88000000 0x851000" "0x87b00000 0x1000" "0x98f00000 0x4000" "0x980b1000 0x43000" "0x9a001000 0x1000"; do echo "map $m" > $D/cmd 2>/dev/null; done
for f in m_*.bin; do va=${f#m_}; va=${va%.bin}; ./gmem w 0x$va $f; done
for p in $PEEKS; do :; done
for p in "$@"; do va=${p%%=*}; v=${p#*=}; printf "$(printf '\\x%s\\x%s\\x%s\\x%s' ${v:6:2} ${v:4:2} ${v:2:2} ${v:0:2})" > /tmp/pw.bin; ./gmem w $va /tmp/pw.bin; done
for n in 3 5 7; do peek w $(printf "%x" $((0x35100a0c + 4*n))) 2680000 >/dev/null; done
dmesg -c > /dev/null
echo "rkick 0x88000000 0x8790e000 0x87b00000 0" > $D/cmd 2>&1 | head -2
sleep 0.5; dmesg | grep -v "Disconnect\|Child conn\|Pubkey\|^$" | tail -8
grep "r CCB" $D/regs
