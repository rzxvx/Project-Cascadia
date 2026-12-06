#!/bin/sh
# run2.sh DIR OUTVA: reset + boot, then DIR/rrun.sh's maps, loads, peeks and rkick, report OUTVA's pixels
D=/sys/kernel/debug/apple-sgx; cd $1
echo 0 > $D/boot 2>/dev/null; sleep 0.3; echo 1 > $D/boot; sleep 0.3
grep -v "echo 1 > \$D/boot" rrun.sh | sh 2>&1 | tail -4
grep -E "core0 (EVENT_STATUS |BIF_INT|BIF_FAULT)" $D/regs | tr -s ' ' | tr '\n' ';'; echo
./gmem r ${2:-0x980b8000} 0x4000 - | od -A x -t x4 -w32 | awk '!seen[$2$3$4$5]++' | head -${3:-6}
