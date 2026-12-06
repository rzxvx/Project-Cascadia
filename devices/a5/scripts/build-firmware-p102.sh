#!/usr/bin/env bash
#
# Build the boot chain (iBSS/iBEC) for the iPad 4 (p102ap / S5L8955X / A6X).
# Based on scripts/build-firmware.sh, but limited to the bootloaders.
#
# Pinned to iOS 8.4.1 / 12H321 for iPad3,5.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IPSW="${IPSW:-$ROOT/ipad35.ipsw}"
OUT="$ROOT/build/firmware-p102"

# Public firmware keys for iPad3,5 / 12H321.
IBSS_IV="fba6d9aaec7237891c80390e6ffa88bf"
IBSS_KEY="92909dca9bfdb9193131f9ad9b628b1a4971b1cbab52c0ddd114a6253fad96c0"
IBEC_IV="e0215af209f1de638d82fc2f0850b7e1"
IBEC_KEY="7f4ebb46f7b6f5936bc7a3af20b389adc923d69db0b4bcae58ac728502bbb8fb"

BOOTARGS="${BOOTARGS:-cs_enforcement_disable=1 debug=0x14}"

fail() { echo "error: $*" >&2; exit 1; }

[ -f "$IPSW" ] || fail "no IPSW at $IPSW -- pass IPSW=/path/to/iPad3,5_8.4.1_12H321_Restore.ipsw"

PATCHER="${PATCHER:-/usr/local/bin/iBoot32Patcher}"
command -v "$PATCHER" >/dev/null 2>&1 || [ -x "$PATCHER" ] \
    || fail "no iBoot32Patcher at $PATCHER -- rebuild the image: docker rmi cascadia-build"

mkdir -p "$OUT"

build_one() {
    local name="$1" iv="$2" key="$3"
    echo "==> $name: extract, decrypt, patch"
    unzip -o -j "$IPSW" "Firmware/dfu/${name}.p102.RELEASE.dfu" -d "$OUT" >/dev/null \
        || fail "$name not found in $IPSW -- is this an iPad3,5 8.4.1 IPSW?"
    python3 "$ROOT/scripts/img3decrypt.py" \
        "$OUT/${name}.p102.RELEASE.dfu" "$OUT/${name}.dec" "$iv" "$key"
    "$PATCHER" "$OUT/${name}.dec" "$OUT/${name}.patched" -b "$BOOTARGS" >/dev/null
}

build_one iBSS "$IBSS_IV" "$IBSS_KEY"
python3 "$ROOT/scripts/verify-ibss-clean.py" "$OUT/iBSS.patched"

build_one iBEC "$IBEC_IV" "$IBEC_KEY"
echo "==> iBEC: auto-go hook (A6X)"
python3 "$ROOT/scripts/patch-ibec-autogo-p102.py" "$OUT/iBEC.dec" "$OUT/iBEC.autogo"
echo "==> iBEC: repack as img3 (encrypted -- the checkm8 route)"
python3 "$ROOT/scripts/img3encrypt.py" \
    "$OUT/iBEC.p102.RELEASE.dfu" "$OUT/iBEC.autogo" \
    "$OUT/iBEC.patched.autogo.dfu" "$IBEC_IV" "$IBEC_KEY"
echo "==> iBEC: repack as img3 (plaintext -- the kDFU route)"
python3 "$ROOT/scripts/img3pack.py" \
    "$OUT/iBEC.p102.RELEASE.dfu" "$OUT/iBEC.autogo" \
    "$OUT/iBEC.patched.autogo.plain.dfu"

echo
ls -l "$OUT/iBSS.patched" "$OUT/iBEC.patched.autogo.dfu" "$OUT/iBEC.patched.autogo.plain.dfu"
