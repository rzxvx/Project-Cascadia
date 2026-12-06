#!/bin/sh
# vtry.sh "w0 w1 ..." : replace the VDM stream with the given hex words, then try.sh
D=/sys/kernel/debug/apple-sgx
rm -f /tmp/vdm.bin; for w in $1; do v=$w; printf "$(printf '\\x%s\\x%s\\x%s\\x%s' ${v:6:2} ${v:4:2} ${v:2:2} ${v:0:2})" >> /tmp/vdm.bin; done
cp /tmp/rr/m_98f00000.bin /tmp/rr/m_98f00000.orig 2>/dev/null
dd if=/tmp/vdm.bin of=/tmp/rr/m_98f00000.bin bs=1 conv=notrunc 2>/dev/null
sh /tmp/try.sh | tail -3
grep -E "core0 (EVENT_STATUS|BIF_INT|BIF_FAULT)|MASTER_BIF_(INT|FAULT)" $D/regs
