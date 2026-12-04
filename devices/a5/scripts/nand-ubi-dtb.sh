#!/usr/bin/env bash
# Linux-only UBI/UBIFS device tree, swapped into output/zImage-dtb (run inside
# the cascadia-build container from devices/a5).
set -euo pipefail
cd "$(dirname "$0")/.."
Z=output/zImage-dtb
DTB=dtb/p105ap-ubi.dtb
mkdir -p dtb
rm -f "$DTB"
dtc -q -I dts -O dtb -i dts dts/p105ap-nand-rw.dts -o "$DTB"
args=$(fdtget "$DTB" /chosen bootargs)
args=$(python3 - "$args" <<'PY'
import sys
w = sys.argv[1].split()
assert w.count('root=/dev/ram0') == 1 and w.count('rw') == 1, w
assert not any(x.startswith(('apple_ppn.', 'apple_ftl.', 'ubi.')) for x in w), w
w = [x for x in w if x != 'iomem=relaxed']
print(' '.join('root=ubi0:rootfs' if x == 'root=/dev/ram0' else x for x in w),
      'apple_ppn.hold_probe=1 apple_ppn.allow_write=1 apple_ftl.auto_mount=0',
      'apple_ftl.mtd_area=ftl apple_ftl.mtd_slc=1 apple_ftl.mtd_write=1',
      'apple_ftl.mtd_confirm=ubi-only apple_ftl.mtd_verify=0 ubi.fm_autoconvert=1')
PY
)
fdtput -t s "$DTB" /chosen bootargs "$args"
test "$(fdtget "$DTB" /soc@30000000/flash-controller@1200000 status)" = disabled
test "$(fdtget "$DTB" /soc@30000000/ppn@1200000 compatible)" = apple,s5l8940x-ppn
python3 - "$Z" "$DTB" <<'PY'
import struct, sys
z, dtb = sys.argv[1], sys.argv[2]
d = open(z, 'rb').read()
off = d.rfind(bytes.fromhex('d00dfeed'))
assert off > 0, 'no DTB in ' + z
assert off + struct.unpack_from('>I', d, off + 4)[0] == len(d), 'the DTB is not the tail of ' + z
open(z, 'wb').write(d[:off] + open(dtb, 'rb').read())
PY
echo "UBI device tree: $args"
