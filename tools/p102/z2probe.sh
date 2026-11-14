#!/usr/bin/env bash
# z2probe.sh BUNDLE [z2-boot args...] : boot BUNDLE, push firmware+cal, run z2-boot -N -p 3, print the key lines.
cd "$(dirname "$0")/../.." || exit 2
B="$1"; shift
BUNDLE="$B" ./tools/p102-run.sh >/dev/null || { echo "boot failed"; exit 1; }
S="ssh -o BatchMode=yes -o ConnectTimeout=8 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@10.55.0.2"
$S 'cat > /tmp/P102.mtprops' < ~/Code/scratch/ipad4_hardware_dump/P102.mtprops 2>/dev/null
$S 'cat > /tmp/mtcal.bin' < ~/Code/scratch/ipad4_hardware_dump/mtcal_p102.bin 2>/dev/null
$S 'cat > /tmp/pmu && chmod +x /tmp/pmu' < tools/p102/pmu 2>/dev/null
$S "cd /tmp; timeout 40 /sbin/z2-boot $* -c /tmp/mtcal.bin -N -p 3 /tmp/P102.mtprops > /tmp/zb.txt 2>&1; grep -E 'HBPP check|idle transfer|boot ATTN|ack |ATTN after' /tmp/zb.txt | head -6 | tr -s ' '; dmesg | grep -E 'controller up' | tail -1" </dev/null 2>&1 | grep -v Warning
