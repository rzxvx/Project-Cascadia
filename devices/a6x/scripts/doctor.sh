#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
missing=0
rootfs_ready=0
bootchain_ready=0
bundle_ready=0

ok() { printf 'ok:      %s\n' "$*"; }
need() { printf 'missing: %s\n' "$*"; missing=1; }
note() { printf 'note:    %s\n' "$*"; }

echo 'iPad 4 P103 host and input check'
for tool in bash git python3 curl tar docker; do
    if command -v "$tool" >/dev/null 2>&1; then ok "$tool"; else need "$tool"; fi
done
if command -v docker >/dev/null 2>&1; then
    if docker info >/dev/null 2>&1; then ok 'Docker daemon'; else need 'Docker daemon is unreachable'; fi
fi

for item in \
    config/p103ap.config dts/p103ap.dts initramfs/init \
    initramfs/sbin/p103-stage2 initramfs/usr/bin/cascadia-board \
    tools/z2-boot.c pongo/linux_boot_start.S \
    patches/early/kernel-fbconsole-debug.patch \
    patches/files/arch/arm/mach-apple/apple.c; do
    if [ -s "$ROOT/$item" ]; then ok "$item"; else need "$item"; fi
done

if [ -s "$ROOT/build/firmware/P103.mtprops" ]; then
    ok 'P103.mtprops (IPSW firmware)'
else
    need 'P103.mtprops — run ./cascadia ipad4 firmware'
fi
if [ -s "$ROOT/build/firmware/apple/sgx554.fw" ]; then
    ok 'SGX554 firmware'
else
    need 'SGX554 firmware — run ./cascadia ipad4 firmware'
fi
if [ -s "$ROOT/build/firmware/iBSS.patched" ] \
    && [ -s "$ROOT/build/firmware/iBEC.patched.autogo.dfu" ] \
    && [ -s "$ROOT/build/firmware/iBEC.patched.autogo.plain.dfu" ]; then
    bootchain_ready=1
    ok 'P103 patched DFU and kDFU boot chain'
else
    note 'P103 boot chain missing — run ./cascadia ipad4 bootchain after firmware'
fi
if [ -s "$ROOT/build/touch/mtcal.bin" ]; then
    size="$(wc -c < "$ROOT/build/touch/mtcal.bin" | tr -d ' ')"
    if [ "$size" = 1024 ]; then ok 'panel mtcal.bin (1024 bytes)'; else need "mtcal.bin is $size bytes, expected 1024"; fi
else
    note 'panel mtcal.bin absent; USB/SSH boot is available, touch stays off (from iOS: ./cascadia ipad4 mtcal)'
fi

if [ -s "$ROOT/build/linux/Makefile" ]; then
    version="$(awk -F' = ' '/^VERSION =/{a=$2} /^PATCHLEVEL =/{b=$2} /^SUBLEVEL =/{c=$2} END{print a "." b "." c}' "$ROOT/build/linux/Makefile")"
    if [ "$version" = 6.12.0 ]; then ok 'Linux 6.12.0 source tree'; else need "Linux source is $version, expected 6.12.0"; fi
else
    note 'Linux source tree missing — run ./cascadia ipad4 kernel before build'
fi
if [ -s "$ROOT/build/initramfs-root/init" ] \
    && [ -x "$ROOT/build/initramfs-root/sbin/p103-stage2" ] \
    && [ -x "$ROOT/build/initramfs-root/sbin/z2-boot" ] \
    && [ -x "$ROOT/build/initramfs-root/usr/sbin/dropbear" ] \
    && [ -x "$ROOT/build/initramfs-root/sbin/mount.nfs" ] \
    && [ -s "$ROOT/build/initramfs-root/lib/firmware/P103.mtprops" ]; then
    rootfs_ready=1
    ok 'P103 rootfs assembled (USB/SSH)'
    if [ -s "$ROOT/build/initramfs-root/lib/firmware/mtcal.bin" ]; then
        ok 'touch calibration embedded in rootfs'
    else
        note 'touch calibration not embedded in rootfs'
    fi
else
    note 'P103 rootfs not assembled — run ./cascadia ipad4 rootfs'
fi

if [ -s "$ROOT/output/staging-bundle.bin" ] && [ -s "$ROOT/output/staging-loader.bin" ] \
    && [ "$(cat "$ROOT/output/board" 2>/dev/null)" = p103 ]; then
    bundle_ready=1
    ok 'P103 staging bundle and loader for flash'
else
    note 'flash bundle not built yet — P103 build is the next milestone'
fi
if [ -n "${PWN_TOOL:-}" ]; then
    if command -v "$PWN_TOOL" >/dev/null 2>&1; then
        ok "$PWN_TOOL for clean DFU"
    else
        need "PWN_TOOL=$PWN_TOOL is not executable"
    fi
elif pwner="$(python3 "$ROOT/scripts/ipwnder.py" --status 2>/dev/null)"; then
    ok "$pwner for clean DFU"
else
    if [ "$(uname -s)" = Darwin ]; then
        note 'ipwnder will be downloaded on first DFU boot; run ./cascadia ipad4 pwner to prepare it now'
    else
        note 'install ipwnder and gaster, then set PWN_TOOL and PWN_RESET_TOOL for clean DFU boot'
    fi
fi

pub="${PUBKEY:-}"
if [ -z "$pub" ]; then
    for candidate in "$HOME/.ssh/cascadia.pub" "$HOME/.ssh/id_ed25519.pub" "$HOME/.ssh/id_rsa.pub"; do
        if [ -s "$candidate" ]; then pub="$candidate"; break; fi
    done
fi
if [ -s "$pub" ]; then ok "SSH public key: $pub"; else need 'SSH public key (set PUBKEY=/path/to/key.pub)'; fi

if [ "$missing" = 0 ]; then
    if [ "$rootfs_ready" = 1 ] && [ "$bootchain_ready" = 1 ] && [ "$bundle_ready" = 1 ]; then
        echo 'P103 inputs and build artifacts are ready. Run ./cascadia ipad4 boot --dry-run, then boot.'
    elif [ "$rootfs_ready" = 1 ]; then
        echo 'P103 rootfs is ready. Run ./cascadia ipad4 build.'
    else
        echo 'Ready for ./cascadia ipad4 rootfs.'
    fi
else
    echo 'Resolve the missing items above, then rerun doctor.' >&2
    exit 1
fi
