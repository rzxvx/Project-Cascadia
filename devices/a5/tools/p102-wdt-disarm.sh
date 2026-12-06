#!/usr/bin/env bash
# Disarm the KEEPWDT=1 safety watchdog (CTRL @ 0x3f10302c <- 0) on a running p102 Linux.
# Never touch CUR_TIME (0x3f103020): it is the kernel clocksource.
S="ssh -o BatchMode=yes -o ConnectTimeout=8 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@${P102_IP:-10.55.0.2}"
$S 'cat > /tmp/devmem && chmod +x /tmp/devmem' < "$(dirname "$0")/../build/devmem-arm" 2>/dev/null \
  || $S 'cat > /tmp/devmem && chmod +x /tmp/devmem' < ${DEVMEM:-/tmp/tools/devmem}
$S '/tmp/devmem 0x3f10302c 32 0 && /tmp/devmem 0x3f10302c 32' </dev/null
