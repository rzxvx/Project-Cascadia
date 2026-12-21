#!/usr/bin/env bash
#
# make-inputs-j181.sh (iPad 9 / J181) - the boot inputs, from Apple's CDN.
#
# Usage: IM4M=/path/to/IM4M tools/make-inputs-j181.sh
#
# Same chain as the iPhone 11: the iPad's own iPadOS 16.4 (20E246) iBSS and
# DeviceTree.  The 27.2.1 iBSS does not work for this (it falls through to a
# signed iOS boot).  The iBSS is decrypted with its public key and the
# signature check is patched at 0x2b240 (mov x0, x20 -> mov x0, #0).  The IM4M
# may come from any iPad12,1 SHSH blob (27.2.1's works); it only has to carry
# rdtr, rtsc and rkrn.
# Output: boot/inputs/j181/{iBSS.j181.20E246.sigpatched.raw, IM4M,
#         DeviceTree.j181.rdtr.img4, empty.rtsc.img4}
set -euo pipefail
A13="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INPUTS="$A13/boot/inputs/j181"; mkdir -p "$INPUTS"
IM4M="${IM4M:-$INPUTS/IM4M}"
IPSW_URL="https://updates.cdn-apple.com/2023WinterSeed/fullrestores/032-66018/78CFB965-1355-430C-A742-6300682CC2F7/iPad_10.2_2021_16.4_20E246_Restore.ipsw"
# iBSS AES key, from `ipsw download keys --device iPad12,1 --build 20E246`
IBSS_IV=8f217e079999147b52590bdb36616b5d
IBSS_KEY=6ae0765a39588cbf500879eb3e6156d07bdddac445641dd3d450ba68997dc7d6
IBSS_SHA256=a80715c5d5fd84f3c0ba2b2029848dd52a4f2213ff35c32f507769baf2161e6f   # decrypted, unpatched
DT_SHA256=d0d534417e830203eb5271c48565a2ed953ccb6755d648dcf39f2542b2edeef8
say() { printf '==> %s\n' "$*"; }; fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

say "checking IM4M"
[ -f "$IM4M" ] || fail "no IM4M -- give one from an iPad12,1 SHSH blob: IM4M=/path/to/IM4M"
info=$(ipsw img4 im4m info "$IM4M" 2>&1) || fail "not an IM4M"
printf '%s\n' "$info" | grep -q 'CHIP (ApChipID): 32816$' || fail "not CHIP 0x8030"
printf '%s\n' "$info" | grep -q 'BORD (ApBoardID): 24$'   || fail "not BORD 0x18 (J181)"
for t in rdtr rtsc rkrn; do printf '%s\n' "$info" | grep -q "^ *$t (" || fail "no $t entry"; done
[ "$(realpath "$IM4M")" = "$(realpath "$INPUTS/IM4M")" ] || cp "$IM4M" "$INPUTS/IM4M"

say "downloading the iBSS and DeviceTree from Apple (range requests, ~1 MB)"
python3 -I "$A13/tools/ipsw-partial.py" "$IPSW_URL" \
    Firmware/dfu/iBSS.ipad12p.RELEASE.im4p Firmware/all_flash/DeviceTree.j181ap.im4p -o "$tmp" >/dev/null
ipsw img4 im4p extract --iv "$IBSS_IV" --key "$IBSS_KEY" "$tmp/iBSS.ipad12p.RELEASE.im4p" -o "$tmp/iBSS.raw" >/dev/null
ipsw img4 im4p extract "$tmp/DeviceTree.j181ap.im4p" -o "$tmp/dt.raw" >/dev/null
[ "$(sha256sum < "$tmp/iBSS.raw" | cut -d' ' -f1)" = "$IBSS_SHA256" ] || fail "iBSS checksum mismatch"
[ "$(sha256sum < "$tmp/dt.raw" | cut -d' ' -f1)" = "$DT_SHA256" ] || fail "DeviceTree checksum mismatch"

say "patching the signature check (0x2b240)"
python3 -I -c "
import sys
d=bytearray(open(sys.argv[1],'rb').read()); o=0x2b240
if d[o:o+4]!=bytes.fromhex('e00314aa'): sys.exit('unexpected bytes at 0x2b240: '+d[o:o+4].hex())
d[o:o+4]=bytes.fromhex('000080d2'); open(sys.argv[2],'wb').write(d)" \
    "$tmp/iBSS.raw" "$INPUTS/iBSS.j181.20E246.sigpatched.raw"

say "wrapping the DeviceTree (rdtr) and an empty trust cache (rtsc)"
ipsw img4 create --input "$tmp/dt.raw" --type rdtr --im4m "$INPUTS/IM4M" --output "$INPUTS/DeviceTree.j181.rdtr.img4" >/dev/null
{ printf '\001\0\0\0'; head -c 16 /dev/urandom; printf '\0\0\0\0'; } > "$tmp/empty_trustcache"
ipsw img4 create --input "$tmp/empty_trustcache" --type rtsc --im4m "$INPUTS/IM4M" --output "$INPUTS/empty.rtsc.img4" >/dev/null
ls -l "$INPUTS"
