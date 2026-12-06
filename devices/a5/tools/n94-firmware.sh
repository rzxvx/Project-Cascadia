#!/usr/bin/env bash
#
# The iPhone 4S's Apple files -- what ./cascadia n94 firmware runs.
#
#   bash tools/n94-firmware.sh                    the boot chain, from the four
#                                                 files fetched out of the IPSW
#   IPSW=/path/to/iPhone4,1_8.4.1_12H321_Restore.ipsw bash tools/n94-firmware.sh
#                                                 the same, out of a whole IPSW
#
# Into build/n94/firmware/:
#
#   iBSS.patched                  12H321's iBSS, signature checks off, raw:
#                                 what kloader boots (tools/kdfu.sh)
#   iBEC.patched.autogo.plain.dfu 12H321's iBEC, signature checks off and the
#                                 auto-go hook, plaintext: kDFU leaves the GID
#                                 key locked, so it must have no KBAG
#
# and into build/n94/firmware-12H321/: the stock images, their decrypted
# payloads, Apple's DeviceTree as text (adt.txt) and the kernelcache, for the
# tools that read drivers out of it.
#
# 12H321 is iOS 8.4.1 for the iPhone 4S (iPhone4,1), the build both this
# tree's decryption keys and the audited iBEC hook belong to.  Apple's own
# CDN still serves it (about 1.5 GB).  Only four of its files are needed, so
# without a whole IPSW this fetches just those with HTTP range requests.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
OUT="$ROOT/build/n94/firmware"
PARTIAL="$ROOT/build/n94/ipsw"
IPSW_NAME="iPhone4,1_8.4.1_12H321_Restore.ipsw"
IPSW_URL="https://secure-appldnld.apple.com/ios8.4.1/031-31129-20150812-751A3CB8-3C8F-11E5-A8A5-A91A3A53DB92/$IPSW_NAME"

say()  { printf '==> %s\n' "$*"; }
note() { printf '    %s\n' "$*"; }
fail() { printf 'error: %s\n' "$*" >&2; exit 1; }

mkdir -p "$OUT" "$PARTIAL"

# The four members of the IPSW this needs: the DeviceTree, the two DFU
# images and the kernelcache.
MEMBERS=(
    "Firmware/all_flash/all_flash.n94ap.production/DeviceTree.n94ap.img3"
    "Firmware/dfu/iBSS.n94.RELEASE.dfu"
    "Firmware/dfu/iBEC.n94.RELEASE.dfu"
    "kernelcache.release.n94"
)

ipsw=""
for c in "${IPSW:-}" "$ROOT/$IPSW_NAME" "$REPO/$IPSW_NAME"; do
    [ -n "$c" ] && [ -f "$c" ] && { ipsw=$c; break; }
done

if [ -z "$ipsw" ] && [ ! -s "$PARTIAL/DeviceTree.n94ap.img3" ]; then
    say "the four files the boot chain comes from (Apple's CDN, HTTP range requests)"
    python3 "$REPO/devices/a13/tools/ipsw-partial.py" "$IPSW_URL" \
        "${MEMBERS[@]}" -o "$PARTIAL" \
        || fail "the download stopped; run this again to resume"
fi

# Both steps run in the build image: it carries pycryptodome, capstone and
# iBoot32Patcher, so the result is the same on a macOS and a Linux host.
say "decrypting 12H321 and reading Apple's DeviceTree"
dkr=(docker run --rm)
[ "$(uname -s)" = Linux ] && dkr+=(--user "$(id -u):$(id -g)")
run_in_image() {
    "${dkr[@]}" -v "$ROOT":/cascadia -w /cascadia ${IMAGE:+-e IMAGE="$IMAGE"} \
        "${IMAGE:-cascadia-build}" bash -c "$1"
}
run_in_image "python3 tools/n94-extract-firmware.py" | sed 's/^/    /' \
    || fail "the extraction failed (above)"

say "patching iBSS and iBEC"
run_in_image "python3 tools/n94-build-bootchain.py" | sed 's/^/    /' \
    || fail "the boot chain did not build (above)"

BC="$ROOT/build/n94/bootchain"
cp "$BC/iBSS.sigpatched" "$OUT/iBSS.patched"
cp "$BC/iBEC.autogo.plain.dfu" "$OUT/iBEC.patched.autogo.plain.dfu"
[ "$(od -An -tx1 -N4 "$OUT/iBSS.patched" | tr -d ' \n')" = 0e0000ea ] \
    || fail "iBSS.patched is not a raw iBSS"
note "ok: iBSS.patched, iBEC.patched.autogo.plain.dfu"
ls -l "$OUT"
