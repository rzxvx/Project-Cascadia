#!/bin/sh
# bp.sh UKOFF... : self-loop breakpoints at microkernel offsets (file offset in uk554.bin), then render
D=/sys/kernel/debug/apple-sgx; cd /tmp/rr
echo 0 > $D/boot 2>/dev/null; sleep 0.3; echo 1 > $D/boot; sleep 0.3
for m in "0x87900000 0x11000" "0x88000000 0x851000" "0x87b00000 0x1000" "0x98f00000 0x4000" "0x980b1000 0x43000" "0x9a001000 0x1000"; do echo "map $m" > $D/cmd 2>/dev/null; done
for f in m_*.bin; do va=${f#m_}; va=${va%.bin}; ./gmem w 0x$va $f; done
for n in 3 5 7; do peek w $(printf "%x" $((0x35100a0c + 4*n))) 2680000 >/dev/null; done
for off in "$@"; do
  idx=$(( (off + 0x1000) / 8 )); va=$(( 0x80000000 + 0x1000 + off ))
  printf "$(printf '\\x%02x\\x%02x\\x%02x\\x%02x\\x00\\x00\\x00\\xf8' $((idx&255)) $(((idx>>8)&255)) 0 0)" > /tmp/bp.bin
  ./gmem w $va /tmp/bp.bin
done
dmesg -c > /dev/null
echo "rkick 0x88000000 0x8790e000 0x87b00000 0" > $D/cmd 2>&1 | head -1
sleep 0.5
grep "r CCB" $D/regs
grep -E "core0 (EVENT_STATUS |BIF_INT|BIF_FAULT)" $D/regs | tr -s ' ' | tr '\n' ';'; echo
