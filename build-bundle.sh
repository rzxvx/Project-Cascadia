#!/bin/bash
set -e

# Self-locating, like every other script here.  This used to be ROOT=/work,
# which only worked because one caller happened to mount the repository at
# /work -- any other mount point, or running it outside a container at all,
# silently read and wrote the wrong tree.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="$ROOT/output"
ZIMAGE="$OUT/zImage-dtb"
BUNDLE="$OUT/staging-bundle.bin"
BOARD="${BOARD:-p105ap}"
BOARD_CFLAGS=""
if [ "$BOARD" = p102ap ]; then
    BOARD_CFLAGS="-DCASCADIA_A6X -DFB_TEXT_W=1536 -DFB_TEXT_H=2048 -DFB_TEXT_STRIDE=8192 -DFB_TEXT_SCANOUT=0xBDB00000u"
    [ "${MARK:-0}" = 1 ] && BOARD_CFLAGS="$BOARD_CFLAGS -DCASCADIA_MARK"
    [ "${KEEPWDT:-0}" = 1 ] && BOARD_CFLAGS="$BOARD_CFLAGS -DCASCADIA_KEEPWDT"
fi

# Найти DTB в zImage-dtb и сгенерировать staging-generated.h
python3 - "$ZIMAGE" "$ROOT/pongo/staging-generated.h" <<'PY'
import struct, sys
from pathlib import Path
z, inc = Path(sys.argv[1]), Path(sys.argv[2])
d = z.read_bytes()
off = d.rfind(bytes.fromhex("d00dfeed"))
if off < 0:
    raise SystemExit("zImage-dtb has no DTB magic")
tot = struct.unpack_from(">I", d, off + 4)[0]
va = 0x80008000 + off
inc.write_text(
    f"/* Auto-generated */\n"
    f"#ifndef STAGING_GENERATED_H\n#define STAGING_GENERATED_H\n"
    f"#define DTB_PHYS {va:#x}u\n"
    f"#define DTB_SIZE {tot:#x}u\n"
    f"#endif\n"
)
print(f"DTB_PHYS {va:#x}  DTB_SIZE {tot:#x}  offset {off:#x}")
PY

# То же для .inc
python3 - "$ZIMAGE" "$ROOT/pongo/staging-generated.inc" <<'PY'
import struct, sys
from pathlib import Path
z, inc = Path(sys.argv[1]), Path(sys.argv[2])
d = z.read_bytes()
off = d.rfind(bytes.fromhex("d00dfeed"))
tot = struct.unpack_from(">I", d, off + 4)[0]
va = 0x80008000 + off
inc.write_text(f"\t.equ\tDTB_PHYS, {va:#x}\n\t.equ\tDTB_SIZE, {tot:#x}\n")
PY

# Собираем linux-boot loader
arm-linux-gnueabihf-gcc -static -nostdlib -nostartfiles -O2 \
    -I "$ROOT/pongo" $BOARD_CFLAGS \
    -fno-builtin -ffreestanding \
    -Wl,--build-id=none \
    -Wl,-T,"$ROOT/pongo/linux-boot.ld" \
    -o "$OUT/linux-boot.elf" \
    "$ROOT/pongo/linux_boot_start.S" \
    "$ROOT/pongo/linux_boot.c"

arm-linux-gnueabihf-objcopy -O binary "$OUT/linux-boot.elf" "$OUT/linux-boot.bin"

lsz=$(stat -c%s "$OUT/linux-boot.bin")
echo "loader: ${lsz} bytes"

# Собираем bundle: loader + pad to 0x8000 + zImage-dtb
cp "$OUT/linux-boot.bin" "$BUNDLE"
pad=$((32768 - lsz))
dd if=/dev/zero bs=1 count=$pad status=none >> "$BUNDLE"
cat "$ZIMAGE" >> "$BUNDLE"

echo "staging-bundle.bin готов: $(stat -c%s "$BUNDLE") bytes"
