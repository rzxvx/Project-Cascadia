#!/bin/sh
# poke.sh DIR OUTVA addr=value ... : like run2.sh, with 32-bit words written after the loads, before the kick
D=/sys/kernel/debug/apple-sgx; cd $1; out=$2; shift 2
echo 0 > $D/boot 2>/dev/null; sleep 0.3; echo 1 > $D/boot; sleep 0.3
P=""
for p in "$@"; do a=${p%%=*}; v=$((${p#*=})); P="$P
printf \"\$(printf '\\\\\\\\x%02x\\\\\\\\x%02x\\\\\\\\x%02x\\\\\\\\x%02x' $((v&255)) $(((v>>8)&255)) $(((v>>16)&255)) $(((v>>24)&255)))\" > /tmp/pk.bin; ./gmem w $a /tmp/pk.bin"
done
awk -v p="$P" '/^dmesg -c/{print p} {print}' rrun.sh | grep -v "echo 1 > \$D/boot" | sh 2>&1 | grep "out md5" >/dev/null
grep -E "r CCB" $D/regs | sed 's/r ctx 0x80053000 //;s/renders.*//' | tr '\n' ' '
grep -E "core0 (BIF_INT|BIF_FAULT)" $D/regs | tr -s ' ' | sed 's/+0x0[0-9a-f]* //g' | tr '\n' ';'; ./gmem r $out 0x4000 - | md5sum | cut -c1-8
