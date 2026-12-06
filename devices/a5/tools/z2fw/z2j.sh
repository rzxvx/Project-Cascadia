#!/usr/bin/env bash
# z2j.sh ARGS: push z2b/tools if missing, reset pins, run z2b -J ARGS with env passthrough
R=~/Code/scratch/Project-Cascadia
S="ssh -o BatchMode=yes -o ConnectTimeout=8 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@10.55.0.2"
$S 'cat > /tmp/z2b && chmod +x /tmp/z2b' < $R/tools/p102/z2-boot-p102 2>/dev/null
$S 'test -x /tmp/devmem -a -x /tmp/pmu -a -f /tmp/P102.mtprops -a -f /tmp/mtcal.bin' </dev/null 2>/dev/null || {
  $S 'cat > /tmp/devmem && chmod +x /tmp/devmem' < /tmp/tools/devmem 2>/dev/null
  $S 'cat > /tmp/pmu && chmod +x /tmp/pmu' < $R/tools/p102/pmu 2>/dev/null
  $S 'cat > /tmp/P102.mtprops' < ~/Code/scratch/ipad4_hardware_dump/P102.mtprops 2>/dev/null
  $S 'cat > /tmp/mtcal.bin' < ~/Code/scratch/ipad4_hardware_dump/mtcal_p102.bin 2>/dev/null; }
$S "export Z2_ROUND_MS='$Z2_ROUND_MS' Z2_FORCEPOLL='$Z2_FORCEPOLL' Z2_ROUNDS='$Z2_ROUNDS' Z2_GET='$Z2_GET' Z2_PATCH='$Z2_PATCH' Z2_BF='$Z2_BF' Z2_AF='$Z2_AF'; P=/sys/module/spi_s5l8940x/parameters; echo 0 > \$P/cfg_override; echo 4294967295 > \$P/div_override; /tmp/devmem 0x3fa00398 32 0x602 >/dev/null; sleep 0.3; cd /tmp; timeout 60 ./z2b -J -c /tmp/mtcal.bin $*  /tmp/P102.mtprops 2>&1" </dev/null 2>&1 | grep -v Warning
