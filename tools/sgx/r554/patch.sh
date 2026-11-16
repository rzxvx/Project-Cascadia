#!/bin/sh
# patch.sh UKOFF=hex64 ... : write 64-bit words into the microkernel (uk file offsets), then render
D=/sys/kernel/debug/apple-sgx; cd /tmp/rr
echo 0 > $D/boot 2>/dev/null; sleep 0.3; echo 1 > $D/boot; sleep 0.3
for m in "0x87900000 0x11000" "0x88000000 0x851000" "0x87b00000 0x1000" "0x98f00000 0x4000" "0x980b1000 0x43000" "0x9a001000 0x1000"; do echo "map $m" > $D/cmd 2>/dev/null; done
for f in m_*.bin; do va=${f#m_}; va=${va%.bin}; ./gmem w 0x$va $f; done
for n in 3 5 7; do peek w $(printf "%x" $((0x35100a0c + 4*n))) 2680000 >/dev/null; done
for p in "$@"; do
  off=${p%%=*}; v=${p#*=}; va=$(( 0x80000000 + 0x1000 + off ))
  printf "$(printf '\\x%s\\x%s\\x%s\\x%s\\x%s\\x%s\\x%s\\x%s' ${v:14:2} ${v:12:2} ${v:10:2} ${v:8:2} ${v:6:2} ${v:4:2} ${v:2:2} ${v:0:2})" > /tmp/pp.bin
  ./gmem w $va /tmp/pp.bin
done
printf "\357\276\255\336\357\276\255\336" > /tmp/mk.bin; ./gmem w 0x8001f1f0 /tmp/mk.bin
dmesg -c > /dev/null
echo "rkick 0x88000000 0x8790e000 0x87b00000 0" > $D/cmd 2>&1 | head -1
sleep 0.5
grep "r CCB" $D/regs
grep -E "core0 (EVENT_STATUS |BIF_INT|BIF_FAULT)" $D/regs | tr -s ' ' | tr '\n' ';'; echo
./gmem r 0x980b8000 0x4000 - | md5sum | cut -c1-8
