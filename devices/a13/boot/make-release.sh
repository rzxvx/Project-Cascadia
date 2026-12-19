#!/bin/sh
# make-release.sh TAG - assemble the release archive from this directory and
# ../build/payload: the boot scripts + the prebuilt payload (no Apple files, no
# keys; package.sh adds the user's own when they pack it).
# A13_BOARD=j181 packs the iPad 9 payload instead (t8030-j181.dtb, bootargs-j181.txt).
# Output: devices/a13/build/release/cascadia-<TAG>.tar.gz (+ its SHA256SUMS)
set -eu
TAG=${1:?usage: make-release.sh TAG   e.g. a13-n104-exp1 (a13-j181-exp1)}
cd "$(dirname "$0")"
BOARD=${A13_BOARD:-n104}
P=../build/payload
NAME=cascadia-$TAG
R=../build/release/$NAME
rm -rf "$R" && mkdir -p "$R/payload" "$R/inputs"
cp package.sh boot-from-recovery.sh bootargs.txt repair_lzss_img4.py overlay_cpio.py "$R/"
[ "$BOARD" != j181 ] || cp bootargs-j181.txt "$R/"
cp inputs/README.md "$R/inputs/"
cp "$P/m1n1-idevice.macho" "$P/t8030-$BOARD.dtb" "$P/initramfs.cpio.gz" "$P/Image.gz" "$R/payload/"
cp ../build/kernel.config "$R/payload/kernel.config"
if [ "$BOARD" = j181 ]; then
cat > "$R/README.md" <<EOT
# Cascadia $TAG — Linux on the iPad 9 (Wi-Fi)

Prebuilt payload for iPad12,1 / J181AP. Full instructions, sources and
status: https://github.com/rzxvx/Project-Cascadia/blob/main/devices/a13/docs/ipad9/README.md

1. Make your inputs (the page above) and put them in inputs/j181/.
2. A13_BOARD=j181 sh package.sh   -> out/m1n1-linux.rkrn.img4 (adds your ~/.ssh/*.pub)
3. usbliter8ctl boot inputs/j181/iBSS.j181.20E246.sigpatched.raw
4. A13_BOARD=j181 sh boot-from-recovery.sh
5. ssh root@172.16.42.1

payload/: m1n1 $(cd ../build/m1n1 && git describe --always --dirty 2>/dev/null) (HoolockLinux/m1n1 d5a10ac + devices/a13/m1n1 patches),
Linux $(gzip -dc "$P/Image.gz" | strings | grep -m1 -o 'Linux version [^ ]*' | cut -d' ' -f3) (yhavry/Hoolock-linux t8030 2f2662c + devices/a13/kernel, built with A13_BOARD=j181),
t8030-j181.dtb, initramfs (busybox + dropbear from Debian bookworm, usbphy), kernel.config.
EOT
else
cat > "$R/README.md" <<EOT
# Cascadia $TAG — Linux on the iPhone 11

Prebuilt payload for iPhone12,1 / N104AP. Full instructions, sources and
status: https://github.com/rzxvx/Project-Cascadia/tree/main/a13

1. Make your inputs (inputs/README.md) and put them in inputs/.
2. sh package.sh            -> out/m1n1-linux.rkrn.img4 (adds your ~/.ssh/*.pub)
3. usbliter8ctl boot inputs/iBSS.n104.20E247.sigpatched.raw
4. sh boot-from-recovery.sh
5. ssh root@172.16.42.1     (or: screen /dev/cu.usbmodemN104AP_linux1)

payload/: m1n1 $(cd ../build/m1n1 && git describe --always --dirty 2>/dev/null) (HoolockLinux/m1n1 d5a10ac + devices/a13/m1n1 patch),
Linux $(gzip -dc "$P/Image.gz" | strings | grep -m1 -o 'Linux version [^ ]*' | cut -d' ' -f3) (yhavry/Hoolock-linux t8030 2f2662c + devices/a13/kernel),
t8030-n104.dtb, initramfs (busybox + dropbear from Debian bookworm), kernel.config.
Never mount or write nvme0n1 from Linux: it is the phone's iOS storage.
EOT
fi
if command -v sha256sum >/dev/null; then sha256s() { sha256sum "$@"; }
else sha256s() { shasum -a 256 "$@"; }; fi
(cd "$R" && find . -type f ! -name SHA256SUMS | sort | while read -r f; do sha256s "$f"; done > SHA256SUMS)
(cd ../build/release && tar czf "$NAME.tar.gz" "$NAME" && sha256s "$NAME.tar.gz" > "$NAME.tar.gz.sha256")
ls -la ../build/release
