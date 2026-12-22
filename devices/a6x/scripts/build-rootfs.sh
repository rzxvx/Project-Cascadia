#!/usr/bin/env bash
# Assemble the P103 RAM rootfs without writing to the A5 build directory.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
BUILD="$ROOT/build"
OUT="$BUILD/initramfs-root"
STAGE="$BUILD/initramfs-root.part"
PKGS="$BUILD/apk-unpack"
ALPINE_VER=3.24.1
ALPINE_ARCH=armhf
MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org}"
TARBALL="alpine-minirootfs-${ALPINE_VER}-${ALPINE_ARCH}.tar.gz"
URL="$MIRROR/alpine/v${ALPINE_VER%.*}/releases/$ALPINE_ARCH/$TARBALL"
IMAGE="${IMAGE:-cascadia-build}"

fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
for tool in curl tar docker python3; do
    command -v "$tool" >/dev/null 2>&1 || fail "$tool is required"
done
docker info >/dev/null 2>&1 || fail 'Docker daemon is unreachable'
[ -s "$ROOT/build/firmware/P103.mtprops" ] || fail 'run ./cascadia ipad4 firmware first'
[ -s "$ROOT/build/firmware/apple/sgx554.fw" ] || fail 'missing SGX554 firmware; rerun ./cascadia ipad4 firmware'
python3 - "$ROOT/build/firmware/P103.mtprops" "$ROOT/build/touch/mtcal.bin" <<'PY'
import hashlib, pathlib, sys
fw, cal = map(pathlib.Path, sys.argv[1:])
if hashlib.sha256(fw.read_bytes()).hexdigest() != '2d3c60af96fe72f30b8be5ebe0400a9379fb9825eb2bfca4beaee1536aec2e1f':
    sys.exit('error: P103.mtprops does not match the P103 12H321 firmware')
if cal.exists() and cal.stat().st_size != 1024:
    sys.exit('error: mtcal.bin must be the 1024-byte calibration from this panel')
PY

pub="${PUBKEY:-}"
if [ -z "$pub" ]; then
    for candidate in "$HOME/.ssh/cascadia.pub" "$HOME/.ssh/id_ed25519.pub" "$HOME/.ssh/id_rsa.pub"; do
        if [ -s "$candidate" ]; then pub="$candidate"; break; fi
    done
fi
[ -s "$pub" ] || fail 'no SSH public key; set PUBKEY=/path/to/key.pub'
case "$(cat "$pub")" in ssh-*|ecdsa-*|sk-*) : ;; *) fail "$pub is not an OpenSSH public key" ;; esac

mkdir -p "$BUILD/cache"
if [ ! -s "$BUILD/cache/$TARBALL" ]; then
    echo "==> downloading Alpine $ALPINE_VER armhf minirootfs"
    curl -fL --connect-timeout 30 --retry 3 -o "$BUILD/cache/$TARBALL.part" "$URL" \
        || fail "download stopped; rerun ./cascadia ipad4 rootfs"
    mv "$BUILD/cache/$TARBALL.part" "$BUILD/cache/$TARBALL"
fi

echo '==> assembling P103 Alpine rootfs'
rm -rf "$STAGE"
mkdir -p "$STAGE"
tar -xzf "$BUILD/cache/$TARBALL" -C "$STAGE"
cp -a "$ROOT/rootfs/alpine/." "$STAGE/"
cp -a "$ROOT/initramfs/." "$STAGE/"
chmod 755 "$STAGE/init" "$STAGE/sbin/p103-stage2" "$STAGE/usr/bin/cascadia-board"
sed 's|^root:[^:]*:|root::|' "$STAGE/etc/shadow" > "$STAGE/etc/shadow.new"
cat "$STAGE/etc/shadow.new" > "$STAGE/etc/shadow"
rm "$STAGE/etc/shadow.new"
date -u '+%Y-%m-%d %H:%M:%S' > "$STAGE/etc/build-date"

# Use the existing cross-tool image and pure-data APK resolver, targeting only
# the A6X staging tree. No target ARM binary is executed on the host.
IMAGE="$IMAGE" bash "$REPO/devices/a5/cascadia" image >/dev/null
duser=()
[ "$(uname -s)" = Linux ] && duser=(--user "$(id -u):$(id -g)")
echo '==> adding SSH and RAM console packages'
docker run --rm ${duser[@]+"${duser[@]}"} -v "$REPO":/cascadia "$IMAGE" \
    python3 /cascadia/devices/a5/scripts/apk-unpack.py \
    --repo "$MIRROR/alpine/v${ALPINE_VER%.*}/main/$ALPINE_ARCH" \
    --dest /cascadia/devices/a6x/build/apk-unpack \
    --rootfs /cascadia/devices/a6x/build/initramfs-root.part \
    dropbear dropbear-scp busybox-static nfs-utils libtirpc-conf
cp -a "$PKGS/." "$STAGE/"

echo '==> building the A6X Z2 touch helper'
docker run --rm ${duser[@]+"${duser[@]}"} -v "$REPO":/cascadia -w /cascadia "$IMAGE" \
    arm-linux-gnueabihf-gcc -static -Os -o devices/a6x/build/initramfs-root.part/sbin/z2-boot \
    devices/a6x/tools/z2-boot.c

mkdir -p "$STAGE/lib/firmware/apple" "$STAGE/root/.ssh"
cp "$ROOT/build/firmware/P103.mtprops" "$STAGE/lib/firmware/P103.mtprops"
if [ -s "$ROOT/build/touch/mtcal.bin" ]; then
    cp "$ROOT/build/touch/mtcal.bin" "$STAGE/lib/firmware/mtcal.bin"
fi
cp "$ROOT/build/firmware/apple/sgx554.fw" "$STAGE/lib/firmware/apple/sgx554.fw"
cp "$pub" "$STAGE/root/.ssh/authorized_keys"
chmod 700 "$STAGE/root/.ssh"
chmod 600 "$STAGE/root/.ssh/authorized_keys"
if [ -d "$BUILD/keep" ]; then
    cp -a "$BUILD/keep/." "$STAGE/"
fi

for path in init sbin/p103-stage2 sbin/z2-boot usr/sbin/dropbear bin/busybox.static \
            sbin/mount.nfs etc/netconfig lib/firmware/P103.mtprops \
            root/.ssh/authorized_keys; do
    [ -s "$STAGE/$path" ] || fail "missing $path in the assembled rootfs"
done
rm -rf "$OUT"
mv "$STAGE" "$OUT"
echo "==> P103 RAM rootfs ready at $OUT"
if [ -s "$OUT/lib/firmware/mtcal.bin" ]; then
    echo '    Firmware, panel calibration and SSH public key are embedded for the next kernel build.'
else
    echo '    Firmware and SSH public key are embedded. Touch stays off until this panel mtcal.bin is supplied.'
fi
