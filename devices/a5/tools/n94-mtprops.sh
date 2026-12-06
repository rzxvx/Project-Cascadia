#!/usr/bin/env bash
#
# The iPhone 4S's digitizer firmware, out of its own jailbroken iOS.
#
#   ./cascadia n94 mtprops                      the phone booted into iOS, on USB
#   IOS_HOST=192.168.1.20 ./cascadia n94 mtprops the same over Wi-Fi
#   bash tools/n94-mtprops.sh --all             and the Wi-Fi and Bluetooth files too
#
# The 4S's touch controller boots from a firmware image that iOS downloads into
# it at every start, and that image is Apple's: it is not in this repository
# and it is not in the IPSW's boot chain (`./cascadia n94 firmware` fetches four
# files and none of them is this one).  What carries it is one file in the
# iOS rootfs, /usr/share/firmware/multitouch/N94.mtprops -- and a jailbroken
# iOS is reachable, which is where the phone has to be for a flash anyway.
#
# The file is a property list, and the two things the boot needs are in it:
#
#   N1F56,1 -> Constructed Firmware        the image itself, one download
#                                         packet (18 e1 30 01 ...), sent as it is
#                   PreconstructedBootloadPacketType = Z2
#                                         so the bootloader is MTSPIBootloader_Z2
#                                         and z2-boot wants -Z (it picks the
#                                         calibration sequence by that, not by
#                                         the N1 firmware personality)
#
# It goes to build/n94/keep/lib/firmware/, which every ./cascadia n94 build
# lays over the initramfs; stage 2 then boots the chip with it instead of only
# probing.  Nothing Apple's is copied into the repository.
#
# --all also takes what the rest of the bring-up will need, into
# build/n94/firmware/ (not the image, since neither radio is powered yet --
# the combo's rail is PMU GPIO 7, not reversed):
#
#   wifi/uno3.trx, uno3-{m,s,u}.txt   the BCM4330B2 firmware and its three
#                                     NVRAM variants (Murata, SEMCO, USI)
#   BlueTool, bluetooth/*.hcd         iOS's Bluetooth tool, and the patchram
#                                     cut out of it for every UNO3 module
#
# Which module this phone has is not in its DeviceTree (only
# wifi-chipset = 4330 is), and the NVRAM and the patchram are per module, so
# all three are kept: brcmfmac prints the chip's board type when the radio
# comes up, and that picks between boardtype 0x0600 / 0x05ff / 0x05fe.
#
# There is no audio file to take.  The 4S's codec is a CS42L63, and iOS drives
# it by writing registers from AppleCS42L63Audio inside the kernelcache: the
# rootfs has no codec firmware at all, and /System/Library/Audio holds only
# UISounds (.caf ringtones).
#
# Over USB this goes through usbmuxd (tools/ios-ssh.sh, lib/usbmux.py): part of
# macOS, the usbmuxd package on Linux.  One ssh connection is shared by every
# step, so iOS's root password is asked for once (Enter is "alpine", iOS's
# default).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KEEP="$ROOT/build/n94/keep/lib/firmware"
OUT="$ROOT/build/n94/firmware"
ALL=0
for a in "$@"; do
    case $a in
        --all) ALL=1 ;;
        -h|--help) sed -n '2,40p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "error: unknown option $a (--all, or nothing)" >&2; exit 2 ;;
    esac
done

fail() { echo "error: $*" >&2; exit 1; }

. "$ROOT/tools/ios-ssh.sh"
ios_setup n94-mtprops
BOARD_MODEL=iPhone4,1 ios_check_model

# The file is named per board: N94 for this one.  Anything else under that
# directory is another panel's and would be the wrong firmware, so it is
# refused rather than guessed at.
src=$(ios 'ls /usr/share/firmware/multitouch/*.mtprops 2>/dev/null || true')
[ -n "$src" ] || fail "no *.mtprops under /usr/share/firmware/multitouch/ on iOS"
count=$(printf '%s\n' "$src" | wc -l | tr -d ' ')
if [ "$count" -gt 1 ]; then
    # More than one (a panel replaced by another board's?): take the N94 one.
    src=$(printf '%s\n' "$src" | grep -i '/N94' || true)
    [ -n "$src" ] || fail "several mtprops and none is N94: $(printf '%s ' $src)"
fi
echo "==> $src"
ios "cat $src" > "$WORK/N94.mtprops" || fail "reading $src failed"

# What makes it certainly wrong, rather than what makes it right: the file is a
# property list, and the boot reads those two keys out of it.
grep -q '<key>Constructed Firmware</key>' "$WORK/N94.mtprops" \
    || fail "no 'Constructed Firmware' in it -- not a digitizer image"
grep -q '<key>PreconstructedBootloadPacketType</key>' "$WORK/N94.mtprops" \
    || fail "no 'PreconstructedBootloadPacketType' in it"
personality=$(grep -o '<key>[A-Za-z0-9,]*</key>' "$WORK/N94.mtprops" | head -1 | sed 's/<[^>]*>//g')
packet=$(sed -n 's|.*<key>PreconstructedBootloadPacketType</key>.*<string>\(.*\)</string>.*|\1|p' "$WORK/N94.mtprops" | head -1)
[ -n "$packet" ] || packet=$(sed -n '/PreconstructedBootloadPacketType/{n;s|.*<string>\(.*\)</string>.*|\1|p;}' "$WORK/N94.mtprops" | head -1)
n=$(wc -c < "$WORK/N94.mtprops" | tr -d ' ')
[ "$n" -gt 1024 ] && [ "$n" -lt 1048576 ] || fail "mtprops is $n bytes -- not believable"
echo "    personality ${personality:-?}, bootload packet ${packet:-?}, $n bytes"

mkdir -p "$KEEP"
if [ -f "$KEEP/N94.mtprops" ] && cmp -s "$WORK/N94.mtprops" "$KEEP/N94.mtprops"; then
    echo "    N94.mtprops: unchanged"
else
    if [ -f "$KEEP/N94.mtprops" ]; then
        mkdir -p "$ROOT/build/prev"
        cp "$KEEP/N94.mtprops" "$ROOT/build/prev/N94.mtprops"
        echo "    (the previous one is kept as build/prev/N94.mtprops)"
    fi
    cp "$WORK/N94.mtprops" "$KEEP/N94.mtprops"
    echo "    N94.mtprops -> build/n94/keep/lib/firmware/ (into the image)"
fi

if [ "$ALL" = 1 ]; then
    # The Wi-Fi half of the BCM4330 combo and the Bluetooth patchram's box.
    # Neither is used yet (the combo's rail is PMU GPIO 7, which is not
    # reversed), so they go to build/n94/firmware/ and not into the image.
    mkdir -p "$OUT/wifi"
    for f in /usr/share/firmware/wifi/4330b2/uno3.trx \
             /usr/share/firmware/wifi/4330b2/uno3-m.txt \
             /usr/share/firmware/wifi/4330b2/uno3-s.txt \
             /usr/share/firmware/wifi/4330b2/uno3-u.txt; do
        ios "cat $f" > "$OUT/wifi/$(basename "$f")" || fail "reading $f failed"
        printf '    %-14s %s bytes\n' "$(basename "$f")" "$(wc -c < "$OUT/wifi/$(basename "$f")" | tr -d ' ')"
    done
    ios 'cat /usr/sbin/BlueTool' > "$OUT/BlueTool" || fail "reading BlueTool failed"
    printf '    %-14s %s bytes\n' BlueTool "$(wc -c < "$OUT/BlueTool" | tr -d ' ')"
    # The patchram: BlueTool carries several revisions per module and the
    # extractor refuses to choose, so every distinct image is kept here.
    mkdir -p "$OUT/bluetooth"
    python3 - "$ROOT/scripts/extract-bt-firmware.py" "$OUT/BlueTool" "$OUT/bluetooth" <<'PY'
import hashlib, importlib.util, pathlib, sys
spec = importlib.util.spec_from_file_location("btfw", sys.argv[1])
bt = importlib.util.module_from_spec(spec); spec.loader.exec_module(bt)
data = open(sys.argv[2], "rb").read()
out = pathlib.Path(sys.argv[3])
for maker, tag in (("Murata Module", "murata"), ("SEMCO Module", "semco"), ("USI Module", "usi")):
    imgs = [i for _, i in bt.images(data) if (bt.name(i) or "").endswith(" " + maker)]
    seen = {}
    for i in imgs:
        seen[i] = seen.get(i, 0) + 1
    for n, (img, copies) in enumerate(seen.items()):
        p = out / ("BCM4330B1-%s-%d.hcd" % (tag, n))
        p.write_bytes(img)
        print("    %-28s %6d bytes, %d copies" % (p.name, len(img), copies))
PY
fi

echo
echo "    Next:  ./cascadia n94 build && ./cascadia n94 flash --kdfu"
