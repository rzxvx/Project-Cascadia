#!/usr/bin/env bash
#
# make-inputs-j181.sh (iPad 9 / J181) - the boot inputs from a local 27.2.1 IPSW.
#
# Usage: IM4M=/path/to/IM4M tools/make-inputs-j181.sh /path/to/iPad_10.2_2021_27.2.1_24B156_Restore.ipsw
#
# Unlike the iPhone 11's 16.4 iBSS, this iBSS (mBoot-20457.42.5) is not
# encrypted, so no key is needed.  The signature-check return is patched at
# 0x265ac (mov x0, x20 -> mov x0, #0).  That offset was found by matching the
# function's shape to the iPhone's 0x293d8 and is UNVERIFIED on hardware.
# Output: ../boot/inputs/j181/{iBSS.j181.24B156.sigpatched.raw, IM4M,
#         DeviceTree.j181.rdtr.img4, empty.rtsc.img4}
set -euo pipefail
A13="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INPUTS="$A13/boot/inputs/j181"; mkdir -p "$INPUTS"
IPSW="${1:?usage: make-inputs-j181.sh IPSW}"; IM4M="${IM4M:?set IM4M=/path/to/iPad12,1 IM4M}"
say() { printf '==> %s\n' "$*"; }; fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

say "checking IM4M"
info=$(ipsw img4 im4m info "$IM4M" 2>&1) || fail "not an IM4M"
printf '%s\n' "$info" | grep -q 'CHIP (ApChipID): 32816$' || fail "not CHIP 0x8030"
printf '%s\n' "$info" | grep -q 'BORD (ApBoardID): 24$'   || fail "not BORD 0x18 (J181)"
for t in rdtr rtsc rkrn; do printf '%s\n' "$info" | grep -q "^ *$t (" || fail "no $t entry"; done
cp "$IM4M" "$INPUTS/IM4M"

say "extracting iBSS and DeviceTree from the IPSW"
unzip -o -q "$IPSW" -d "$tmp" Firmware/dfu/iBSS.ipad12p.RELEASE.im4p Firmware/all_flash/DeviceTree.j181ap.im4p
ipsw img4 im4p extract "$tmp/Firmware/dfu/iBSS.ipad12p.RELEASE.im4p" -o "$tmp/iBSS.raw" >/dev/null
ipsw img4 im4p extract "$tmp/Firmware/all_flash/DeviceTree.j181ap.im4p" -o "$tmp/dt.raw" >/dev/null

say "patching the signature check (0x265ac)"
python3 -I -c "
import sys
d=bytearray(open(sys.argv[1],'rb').read()); o=0x265ac
if d[o:o+4]!=bytes.fromhex('e00314aa'): sys.exit('unexpected bytes at 0x265ac: '+d[o:o+4].hex()+' (a different iBSS build?)')
d[o:o+4]=bytes.fromhex('000080d2'); open(sys.argv[2],'wb').write(d)" \
    "$tmp/iBSS.raw" "$INPUTS/iBSS.j181.24B156.sigpatched.raw"

say "wrapping the DeviceTree (rdtr) and an empty trust cache (rtsc)"
ipsw img4 create --input "$tmp/dt.raw" --type rdtr --im4m "$INPUTS/IM4M" --output "$INPUTS/DeviceTree.j181.rdtr.img4" >/dev/null
{ printf '\001\0\0\0'; head -c 16 /dev/urandom; printf '\0\0\0\0'; } > "$tmp/empty_trustcache"
ipsw img4 create --input "$tmp/empty_trustcache" --type rtsc --im4m "$INPUTS/IM4M" --output "$INPUTS/empty.rtsc.img4" >/dev/null
ls -l "$INPUTS"; sha256sum "$INPUTS"/*.raw "$INPUTS"/*.img4
