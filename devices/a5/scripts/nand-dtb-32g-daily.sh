#!/usr/bin/env bash
# Daily boot from the Linux volume on the exact 32 GB SanDisk package.
# The block driver permits writes only to the LwVM volume named Linux.
set -euo pipefail
cd "$(dirname "$0")/.."
dtb=dtb/p105ap-nand-32g-daily.dtb
mkdir -p dtb output
dtc -q -I dts -O dtb -i dts dts/p105ap-nand-rw.dts -o "$dtb"
args=$(fdtget "$dtb" /chosen bootargs)
args=$(python3 - "$args" <<'PY'
import sys
w = sys.argv[1].split()
assert w.count('root=/dev/ram0') == 1 and w.count('rw') == 1, w
assert not any(x.startswith(('apple_ppn.', 'apple_ftl.')) for x in w), w
w = [x for x in w if x != 'iomem=relaxed']
w = ['root=/dev/ftl0p2' if x == 'root=/dev/ram0' else x for x in w]
print(' '.join(w), 'apple_ppn.hold_probe=1',
      'apple_ppn.allow_write=1', 'apple_ppn.allow_32g_full_write=1',
      'apple_ppn.test_32g_spare_sb=-1',
      'apple_ftl.auto_mount=0', 'apple_ftl.enable_write=1',
      'apple_ftl.write_volume=Linux')
PY
)
fdtput -t s "$dtb" /chosen bootargs "$args"
test "$(fdtget "$dtb" /soc@30000000/flash-controller@1200000 status)" = disabled
test "$(fdtget "$dtb" /soc@30000000/ppn@1200000 compatible)" = apple,s5l8940x-ppn
test "$(fdtget "$dtb" /chosen bootargs)" = "$args"
cat build/linux/arch/arm/boot/zImage "$dtb" > output/zImage-dtb
[ "${DTB_ONLY:-0}" = 1 ] && { printf '%s\n' "$args"; exit 0; }
test -s output/linux-boot.bin
python3 scripts/assemble.py output/linux-boot.bin output/zImage-dtb \
    build/overlay output/staging-bundle.bin
cp output/linux-boot.bin output/staging-loader.bin
python3 - output/staging-bundle.bin <<'PY'
from pathlib import Path
import sys
b = Path(sys.argv[1]).read_bytes()
assert b.count(b'apple_ppn.allow_32g_full_write=1') == 1
assert b'apple_ppn.allow_32g_test=1' not in b
assert b'apple_ftl.auto_mount=0' in b
assert b'apple_ftl.enable_write=1' in b
assert b'apple_ftl.write_volume=Linux' in b
assert b'root=/dev/ftl0p2' in b
print('verified the 32 GB NAND-root boot arguments in the flashed bundle')
PY
printf '%s\n' "$args"
