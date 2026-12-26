#!/usr/bin/env bash
#
# This iPad's own touch calibration, from its own iOS.  Optional.
#
#   ./cascadia a5 mtcal                       iPad booted into its jailbroken iOS, on USB
#   ./cascadia k93 mtcal                      same for the iPad 2 Wi-Fi
#   IOS_HOST=192.168.1.20 ./cascadia a5 mtcal the same over Wi-Fi
#
# The calibration is per panel: iBoot copies it out of syscfg (MtCl) at every
# boot, and a running iOS is the only place to read it (tools/mtdump/mtcal.c).
# This saves the panel's calibration in the selected board's keep directory.
# The next build lays it over the default calibration in the image.  The
# digitizer's firmware is not fetched here: ./cascadia a5 firmware takes it out
# of the IPSW.
#
# Over USB this goes through usbmuxd (tools/ios-ssh.sh, lib/usbmux.py):
# part of macOS, the usbmuxd package on Linux.  One ssh connection is shared
# by every step, so iOS's root password is asked for once (Enter is "alpine",
# iOS's default).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KEEP_ROOT="${BOARD_KEEP:-$ROOT/build/keep}"
KEEP="$KEEP_ROOT/lib/firmware"
PREV="${KEEP_ROOT%/*}/prev"
TARGET=a5
[ "${BOARD:-p105}" != k93 ] || TARGET=k93
HELPER="$ROOT/tools/mtdump/prebuilt/mtcal"

fail() { echo "error: $*" >&2; exit 1; }

[ -f "$HELPER" ] || fail "no $HELPER -- it is in the repository; a partial checkout?"

. "$ROOT/tools/ios-ssh.sh"
ios_setup mtcal
ios_check_model

# rm before writing: iOS caches a binary's signature by vnode, and a file
# rewritten in place is killed on sight ("Killed: 9").
ios 'rm -f /tmp/mtcal && cat > /tmp/mtcal && chmod 755 /tmp/mtcal' < "$HELPER"
ios /tmp/mtcal > "$WORK/mtcal.bin" || fail "mtcal failed on the iPad (its message is above)"
ios rm -f /tmp/mtcal

# The calibration is a blob with no header to check, so only what would make
# it certainly wrong is refused: nothing, too much, or all zeros -- the last
# being what a panel iBoot found no MtCl for would carry.
n=$(wc -c < "$WORK/mtcal.bin" | tr -d ' ')
[ "$n" -gt 0 ] && [ "$n" -le 65536 ] || fail "calibration is $n bytes -- not believable"
od -An -tx1 "$WORK/mtcal.bin" | tr -d ' \n' | grep -q '[1-9a-f]' || fail "calibration is all zeros"

if cmp -s "$WORK/mtcal.bin" "$ROOT/initramfs/lib/firmware/mtcal.bin"; then
    echo "==> the same calibration as the default one: this is that iPad"
fi
mkdir -p "$KEEP"
if [ -f "$KEEP/mtcal.bin" ] && cmp -s "$WORK/mtcal.bin" "$KEEP/mtcal.bin"; then
    echo "==> mtcal.bin: unchanged ($n bytes)"
else
    # Another iPad, or a replaced panel: the old one is kept, not lost -- and
    # outside the keep directory, all of which goes into the image.
    if [ -f "$KEEP/mtcal.bin" ]; then
        mkdir -p "$PREV"
        cp "$KEEP/mtcal.bin" "$PREV/mtcal.bin"
        echo "    (the previous one is kept as ${PREV#"$ROOT/"}/mtcal.bin)"
    fi
    cp "$WORK/mtcal.bin" "$KEEP/mtcal.bin"
    echo "==> mtcal.bin: $n bytes -> ${KEEP#"$ROOT/"}/"
fi
echo
echo "    Include it in the next image:  ./cascadia $TARGET build"
