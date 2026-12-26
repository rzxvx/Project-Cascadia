#!/usr/bin/env bash
# Runs in cascadia-build; keeps P103 outputs separate from the A5 tree.
set -euo pipefail
REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
ROOT="$REPO/devices/a6x"
TREE="$ROOT/build/linux"
OUT="$ROOT/output"
LOGS="$ROOT/logs"
JOBS="${JOBS:-4}"

fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
case "$JOBS" in ''|*[!0-9]*) fail 'JOBS must be a positive integer' ;; esac
[ "$JOBS" -gt 0 ] || fail 'JOBS must be positive'
[ "$#" -eq 0 ] || fail 'usage: ./cascadia ipad4 build (set JOBS=N to adjust parallelism)'
mkdir -p "$ROOT/build" "$OUT" "$LOGS" "$ROOT/dtb"
exec 9>"$ROOT/build/.build.lock"
flock -n 9 || fail 'another P103 build is running'

echo '==> applying shared S5L patches and P103 board sources'
python3 "$REPO/devices/a5/scripts/apply-kernel-patches.py" --tree "$TREE" --files-only
bash "$REPO/devices/a5/scripts/apply-kernel-edits.sh" --tree "$TREE"
if [ -d "$REPO/devices/a5/patches/files-sandcastle-port" ]; then
    while IFS= read -r -d '' source; do
        rel="${source#"$REPO/devices/a5/patches/files-sandcastle-port/"}"
        dest="$TREE/$rel"
        mkdir -p "$(dirname "$dest")"
        cmp -s "$source" "$dest" || cp "$source" "$dest"
    done < <(find "$REPO/devices/a5/patches/files-sandcastle-port" -type f -print0)
fi
while IFS= read -r -d '' source; do
    rel="${source#"$ROOT/patches/files/"}"
    dest="$TREE/$rel"
    mkdir -p "$(dirname "$dest")"
    cmp -s "$source" "$dest" || cp "$source" "$dest"
done < <(find "$ROOT/patches/files" -type f -print0)
setup="$TREE/arch/arm/kernel/setup.c"
if ! grep -q DBG_INK "$setup"; then
    grep -q dbg_putc "$setup" && fail 'P103 early console patch is only partly applied'
    for name in kernel-fbconsole-debug.patch kernel-fbconsole-debug-2-scroll-ioremap.patch \
        kernel-fbconsole-debug-3-quiet-after-fbcon.patch kernel-fbconsole-debug-4-no-stamps.patch \
        kernel-fbconsole-debug-6-invisible-text.patch; do
        patch -p1 -d "$TREE" --forward --no-backup-if-mismatch < "$ROOT/patches/early/$name" >/dev/null \
            || fail "P103 early console patch $name did not apply"
    done
fi

echo '==> compiling P103 DeviceTree'
dtc -I dts -O dtb -f "$ROOT/dts/p103ap.dts" -o "$ROOT/dtb/p103ap.dtb"
[ -s "$ROOT/dtb/p103ap.dtb" ] || fail 'P103 DTB is empty'
for marker in apple,p103ap g_cdc.host_addr g_cdc.dev_addr; do
    LC_ALL=C grep -aFq "$marker" "$ROOT/dtb/p103ap.dtb" || fail "DTB lacks $marker"
done

echo '==> configuring Linux 6.12 for P103'
export ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf-
awk -f "$REPO/devices/a5/scripts/check-config-fragment.awk" "$ROOT/config/p103ap.config"
make -C "$TREE" multi_v7_defconfig > "$LOGS/kernel-config.log" 2>&1
"$TREE/scripts/kconfig/merge_config.sh" -m -O "$TREE" \
    "$TREE/.config" "$ROOT/config/p103ap.config" >> "$LOGS/kernel-config.log" 2>&1
fragment="$ROOT/build/initramfs.config"
{
    printf 'CONFIG_INITRAMFS_SOURCE="%s"\n' "$ROOT/build/initramfs-root"
    printf 'CONFIG_INITRAMFS_COMPRESSION_GZIP=y\n'
    printf 'CONFIG_INITRAMFS_ROOT_UID=-1\nCONFIG_INITRAMFS_ROOT_GID=-1\n'
} > "$fragment"
"$TREE/scripts/kconfig/merge_config.sh" -m -O "$TREE" \
    "$TREE/.config" "$fragment" >> "$LOGS/kernel-config.log" 2>&1
make -C "$TREE" olddefconfig >> "$LOGS/kernel-config.log" 2>&1
for symbol in CONFIG_ARCH_APPLE_S5L CONFIG_APPLE_AIC1 CONFIG_USB_DWC2_PERIPHERAL \
              CONFIG_USB_CDC_COMPOSITE CONFIG_BLK_DEV_INITRD CONFIG_NFS_FS CONFIG_NFS_V3; do
    grep -q "^${symbol}=y" "$TREE/.config" || fail "$symbol did not survive Kconfig (see $LOGS/kernel-config.log)"
done
grep -Fq "CONFIG_INITRAMFS_SOURCE=\"$ROOT/build/initramfs-root\"" "$TREE/.config" \
    || fail 'P103 initramfs is not embedded in the kernel config'

echo "==> building P103 zImage with -j$JOBS (log: $LOGS/kernel-build.log)"
make -C "$TREE" -j"$JOBS" zImage > "$LOGS/kernel-build.log" 2>&1 \
    || { tail -50 "$LOGS/kernel-build.log" >&2; fail 'kernel build failed'; }
[ -s "$TREE/arch/arm/boot/zImage" ] || fail 'kernel build produced no zImage'
[ -s "$TREE/vmlinux" ] || fail 'kernel build produced no vmlinux'
cpio="$TREE/usr/initramfs_data.cpio"
[ -s "$cpio" ] || fail 'kernel build did not embed the P103 rootfs'
newer="$(find "$ROOT/build/initramfs-root" -type f -newer "$cpio" -print -quit)"
[ -z "$newer" ] || fail "embedded rootfs is stale relative to $newer"
for marker in 'P103: stage1 start' p103-stage2 P103.mtprops sgx554.fw 10.55.0.2; do
    LC_ALL=C grep -aFq "$marker" "$cpio" || fail "embedded rootfs lacks $marker"
done
owners="$(python3 "$REPO/devices/a5/scripts/cpio-owners.py" "$cpio")"
[ "$(printf '%s\n' "$owners" | sed -n '1p')" = - ] \
    || fail 'embedded rootfs contains files not owned by root'
for stamp in irq_rearm pre_spawn umt_go aic1q34 irq_try; do
    LC_ALL=C grep -aFq "$stamp" "$TREE/vmlinux" || fail "vmlinux lacks boot stamp $stamp"
done
cp "$TREE/arch/arm/boot/zImage" "$OUT/zImage"
cp "$TREE/.config" "$OUT/kernel-config"
cp "$ROOT/dtb/p103ap.dtb" "$OUT/p103ap.dtb"
cat "$OUT/zImage" "$OUT/p103ap.dtb" > "$OUT/zImage-dtb"

echo '==> compiling the P103 A6X loader and staging bundle'
python3 - "$OUT/zImage-dtb" "$ROOT/pongo/staging-generated.inc" "$ROOT/pongo/staging-generated.h" <<'PY'
import struct, sys
from pathlib import Path
data=Path(sys.argv[1]).read_bytes()
offset=data.rfind(bytes.fromhex('d00dfeed'))
if offset < 0: raise SystemExit('error: zImage-dtb has no appended DTB')
size=struct.unpack_from('>I',data,offset+4)[0]
if size < 64 or offset+size != len(data): raise SystemExit('error: appended DTB size mismatch')
Path(sys.argv[2]).write_text(f'\t.equ\tDTB_PHYS, {0x80008000+offset:#x}\n\t.equ\tDTB_SIZE, {size:#x}\n')
Path(sys.argv[3]).write_text(
    '/* Generated by the P103 build. */\n'
    '#ifndef STAGING_GENERATED_H\n#define STAGING_GENERATED_H\n'
    f'#define DTB_PHYS {0x80008000+offset:#x}u\n'
    f'#define DTB_SIZE {size:#x}u\n#endif\n'
)
PY
arm-linux-gnueabihf-gcc -static -nostdlib -nostartfiles -O2 \
    -DCASCADIA_A6X -DFB_TEXT_W=1536 -DFB_TEXT_H=2048 \
    -DFB_TEXT_STRIDE=8192 -DFB_TEXT_SCANOUT=0xBDB00000u \
    -I "$ROOT/pongo" -fno-builtin -ffreestanding \
    -Wl,--build-id=none -Wl,-T,"$ROOT/pongo/linux-boot.ld" \
    -o "$OUT/linux-boot.elf" \
    "$ROOT/pongo/linux_boot_start.S" "$ROOT/pongo/linux_boot.c"
arm-linux-gnueabihf-objcopy -O binary "$OUT/linux-boot.elf" "$OUT/linux-boot.bin"
python3 - "$OUT/linux-boot.bin" "$OUT/zImage-dtb" "$OUT/staging-bundle.bin" <<'PY'
from pathlib import Path
import sys
loader,kernel,out=(Path(p) for p in sys.argv[1:])
body=loader.read_bytes()
if not 0 < len(body) < 0x8000: raise SystemExit('error: P103 loader is too large')
image=kernel.read_bytes()
if len(image) > 0x3f00000: raise SystemExit('error: P103 kernel+DTB exceeds iBEC load limit')
out.write_bytes(body + bytes(0x8000-len(body)) + image)
PY
cp "$OUT/linux-boot.bin" "$OUT/staging-loader.bin"
printf 'p103\n' > "$OUT/board"
echo "==> P103 build ready: $OUT/staging-bundle.bin and $OUT/staging-loader.bin"
ls -lh "$OUT/staging-bundle.bin" "$OUT/staging-loader.bin"
