#!/usr/bin/env bash
# The NAND install's device tree, swapped into output/zImage-dtb (run in the
# build image, from the a5 directory: ./cascadia a5 build does it when
# build/install.conf says disk=nand).
#
# dts/p105ap-nand-rw.dts is p105ap.dts with the raw h2fmi node off and the PPN
# controller on.  Its command line is p105ap.dts's with root=/dev/ftl0pN (p2
# on the iPad mini, p3 on the iPhone 4S, whose p2 is Apple's HFS marker) and
# the write gates open for the LwVM volume "Linux" only; stage 1
# (initramfs/sbin/p105-nand-root) mounts it, and falls back to NFS / RAM when
# there is no Linux volume yet, leaving the NAND unmounted.
set -euo pipefail
cd "$(dirname "$0")/.."
Z=output/zImage-dtb
# The board decides which trees are swapped: p105 (the iPad mini) by default,
# n94 for the iPhone 4S -- same swap, its own dts/n94ap-nand-rw.dts.
case "${BOARD:-p105}" in
    n94) SRC=dts/n94ap-nand-rw.dts;  DTB=dtb/n94ap-nand.dtb;  ROOTDEV=root=/dev/ftl0p3 ;;
    *)   SRC=dts/p105ap-nand-rw.dts; DTB=dtb/p105ap-nand.dtb; ROOTDEV=root=/dev/ftl0p2 ;;
esac
mkdir -p dtb
rm -f "$DTB"
dtc -q -I dts -O dtb -i dts "$SRC" -o "$DTB"
args=$(fdtget "$DTB" /chosen bootargs)
args=$(python3 - "$args" "${N94_WRITE:-0}" "$ROOTDEV" <<'PY'
import sys
w = sys.argv[1].split()
write = sys.argv[2] == '1'
rootdev = sys.argv[3]
assert w.count('root=/dev/ram0') == 1 and w.count('rw') == 1, w
assert not any(x.startswith(('apple_ppn.', 'apple_ftl.')) for x in w), w
# no iomem=relaxed: /dev/mem may not reach the controller apple_ppn holds
w = [x for x in w if x != 'iomem=relaxed']
# The FTL mounts read-only unless the image is built for writing: mounting
# with enable_write asks the controller to open its write gate, and while the
# iPhone 4S's profile is unconfirmed on media that gate stays shut, which
# would otherwise fail the whole mount.  N94_WRITE=1 opens it.
tail = 'apple_ppn.hold_probe=1 apple_ppn.allow_write=1 apple_ftl.auto_mount=0 apple_ftl.enable_write=1 apple_ftl.write_volume=Linux apple_pmu_charger.armed=1 net.ifnames=0'
if False:
    tail += ' apple_ftl.enable_write=1 apple_ftl.write_volume=Linux'
print(' '.join(rootdev if x == 'root=/dev/ram0' else x for x in w),
      tail)
PY
)
fdtput -t s "$DTB" /chosen bootargs "$args"
test "$(fdtget "$DTB" /soc@30000000/flash-controller@1200000 status)" = disabled || \
    { echo "error: $DTB: the H2FMI node is not disabled" >&2; exit 1; }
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
echo "NAND device tree: $args"
