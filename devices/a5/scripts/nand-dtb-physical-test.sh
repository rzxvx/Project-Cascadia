#!/usr/bin/env bash
# RAM/NFS boot for the guarded 32 GB SanDisk reserved-block program/erase test.
# The physical driver permits only bank 1 or 7, block 1052 on this package.
set -euo pipefail
cd "$(dirname "$0")/.."
dtb=dtb/p105ap-nand-physical-test.dtb
mkdir -p dtb output
dtc -q -I dts -O dtb -i dts dts/p105ap-nand-rw.dts -o "$dtb"
args=$(fdtget "$dtb" /chosen bootargs)
args=$(python3 - "$args" <<'PY'
import sys
w = sys.argv[1].split()
assert w.count('root=/dev/ram0') == 1 and w.count('rw') == 1, w
assert not any(x.startswith(('apple_ppn.', 'apple_ftl.')) for x in w), w
w = [x for x in w if x != 'iomem=relaxed']
print(' '.join(w), 'apple_ppn.hold_probe=1',
      'apple_ppn.allow_write=1', 'apple_ppn.allow_32g_test=1',
      'apple_ppn.test_32g_spare_sb=-1',
      'apple_ftl.auto_mount=0', 'apple_ftl.enable_write=0')
PY
)
fdtput -t s "$dtb" /chosen bootargs "$args"
test "$(fdtget "$dtb" /soc@30000000/flash-controller@1200000 status)" = disabled
test "$(fdtget "$dtb" /soc@30000000/ppn@1200000 compatible)" = apple,s5l8940x-ppn
test "$(fdtget "$dtb" /chosen bootargs)" = "$args"
cat build/linux/arch/arm/boot/zImage "$dtb" > output/zImage-dtb
printf '%s\n' "$args"
