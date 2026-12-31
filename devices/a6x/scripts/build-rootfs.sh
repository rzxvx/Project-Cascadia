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
echo '==> adding SSH, network, input, Bluetooth, audio and diagnostic packages'
docker run --rm ${duser[@]+"${duser[@]}"} -v "$REPO":/cascadia "$IMAGE" \
    python3 /cascadia/devices/a5/scripts/apk-unpack.py \
    --repo "$MIRROR/alpine/v${ALPINE_VER%.*}/main/$ALPINE_ARCH" \
    --repo "$MIRROR/alpine/v${ALPINE_VER%.*}/community/$ALPINE_ARCH" \
    --dest /cascadia/devices/a6x/build/apk-unpack \
    --rootfs /cascadia/devices/a6x/build/initramfs-root.part \
    dropbear dropbear-scp busybox-static nfs-utils libtirpc-conf \
    iw wpa_supplicant fbkeyboard font-dejavu bluez dbus \
    alsa-utils i2c-tools eudev
cp -a "$PKGS/." "$STAGE/"
# APK install scripts are intentionally not run by apk-unpack.py.
grep -q '^messagebus:' "$STAGE/etc/group" \
    || echo 'messagebus:x:101:messagebus' >> "$STAGE/etc/group"
grep -q '^messagebus:' "$STAGE/etc/passwd" \
    || echo 'messagebus:x:100:101:messagebus:/dev/null:/sbin/nologin' >> "$STAGE/etc/passwd"
mkdir -p "$STAGE/var/lib/bluetooth" "$STAGE/var/lib/dbus"
find "$STAGE/usr/share/fonts/dejavu" -type f ! -name DejaVuSans.ttf -delete

echo '==> building the A6X touch helpers'
docker run --rm ${duser[@]+"${duser[@]}"} -v "$REPO":/cascadia -w /cascadia "$IMAGE" \
    arm-linux-gnueabihf-gcc -static -Os -o devices/a6x/build/initramfs-root.part/sbin/z2-boot \
    devices/a6x/tools/z2-boot.c
docker run --rm ${duser[@]+"${duser[@]}"} -v "$REPO":/cascadia -w /cascadia "$IMAGE" \
    arm-linux-gnueabihf-gcc -static -Os -Wall -o devices/a6x/build/initramfs-root.part/sbin/touchd \
    devices/a6x/tools/touchd.c

mkdir -p "$STAGE/lib/firmware/apple" "$STAGE/root/.ssh"
cp "$ROOT/build/firmware/P103.mtprops" "$STAGE/lib/firmware/P103.mtprops"
if [ -s "$ROOT/build/touch/mtcal.bin" ]; then
    cp "$ROOT/build/touch/mtcal.bin" "$STAGE/lib/firmware/mtcal.bin"
fi
cp "$ROOT/build/firmware/apple/sgx554.fw" "$STAGE/lib/firmware/apple/sgx554.fw"
if [ -s "$ROOT/build/firmware/apple/vxe380-firmware.bin" ]; then
    cp "$ROOT/build/firmware/apple/vxe380-firmware.bin" "$STAGE/lib/firmware/apple/"
else
    echo '    No video encoder firmware; rerun ./cascadia ipad4 firmware for it.'
fi
if [ -n "${P103_WIFI_MODULE:-}" ] || [ -n "${P103_WIFI_NVRAM:-}" ]; then
    module="${P103_WIFI_MODULE:-}"
    nvram="${P103_WIFI_NVRAM:-}"
    case "$module:$nvram" in
        centennial:heineken-*.txt|randall:randall-*.txt) : ;;
        *) fail 'set P103_WIFI_MODULE=centennial|randall and a matching P103_WIFI_NVRAM filename' ;;
    esac
    case "$nvram" in *[!a-z0-9.-]*|*/*) fail 'invalid P103_WIFI_NVRAM filename' ;; esac
    mac="${P103_WIFI_MAC:-02:10:5a:06:00:03}"
    python3 - "$mac" <<'PY'
import re, sys
if not re.fullmatch(r"(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}", sys.argv[1]):
    sys.exit('error: P103_WIFI_MAC must be a colon-separated six-byte address')
PY
    fw="$ROOT/build/firmware/wifi/$module.trx"
    nv="$ROOT/build/firmware/wifi/$nvram"
    [ -s "$fw" ] && [ -s "$nv" ] || fail "missing $fw or $nv; run ./cascadia ipad4 firmware"
    mkdir -p "$STAGE/lib/firmware/brcm"
    python3 "$REPO/devices/a5/scripts/trx-add-nvram.py" "$fw" "$nv" \
        "$STAGE/lib/firmware/brcm/brcmfmac4334.bin" "$mac"
    printf 'P103_WIFI_MODULE=%s\nP103_WIFI_NVRAM=%s\nP103_WIFI_MAC=%s\n' \
        "$module" "$nvram" "$mac" > "$STAGE/etc/p103-wifi-firmware"
else
    echo '    Wi-Fi firmware not selected; set P103_WIFI_MODULE and P103_WIFI_NVRAM to enable wlan0.'
fi
if [ -n "${P103_BT_MODULE:-}" ]; then
    case "$P103_BT_MODULE" in
        Centennial-Murata|Centennial-TDK|Centennial-USI|Randall-Murata|Randall-USI) : ;;
        *) fail 'invalid P103_BT_MODULE; see build/firmware/bluetooth/BCM4334B0-*.hcd' ;;
    esac
    bt="$ROOT/build/firmware/bluetooth/BCM4334B0-$P103_BT_MODULE.hcd"
    [ -s "$bt" ] || fail "missing $bt; run ./cascadia ipad4 firmware"
    mkdir -p "$STAGE/lib/firmware/brcm"
    cp "$bt" "$STAGE/lib/firmware/brcm/BCM4334B0.hcd"
fi
cp "$pub" "$STAGE/root/.ssh/authorized_keys"
chmod 700 "$STAGE/root/.ssh"
chmod 600 "$STAGE/root/.ssh/authorized_keys"
if [ -d "$BUILD/keep" ]; then
    cp -a "$BUILD/keep/." "$STAGE/"
fi

for path in init sbin/p103-stage2 sbin/z2-boot sbin/touchd usr/sbin/dropbear bin/busybox.static \
            sbin/mount.nfs etc/netconfig lib/firmware/P103.mtprops \
            usr/sbin/iw sbin/wpa_supplicant usr/bin/fbkeyboard \
            usr/share/fonts/dejavu/DejaVuSans.ttf usr/bin/bluetooth usr/bin/wifi \
            usr/lib/bluetooth/bluetoothd usr/bin/aplay usr/sbin/i2cget \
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
