#!/usr/bin/env bash
# Check the real space query and installer with a simulated iOS HFS report.
set -eu
src=$(cd "$(dirname "$0")/../tools/nand-volume" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ROOT="$tmp/a5"
INSTALL_CONF="$ROOT/build/install.conf"
IMAGE=unused
mkdir -p "$ROOT/tools/nand-volume" "$ROOT/build/nand-volume" "$tmp/bin"
cp "$src/nand-volume.sh" "$src/lwvm.py" "$ROOT/tools/nand-volume/"
printf '#!/bin/sh\nexit 1\n' > "$tmp/bin/ssh"
chmod +x "$tmp/bin/ssh"
export PATH="$tmp/bin:$PATH"
touch "$ROOT/build/nand-volume/cascadia-hfs"
chmod +x "$ROOT/build/nand-volume/cascadia-hfs"
# Use the real backup-lba calculation against matching synthetic header copies.
export MOCK_HEADER="$tmp/header.bin" MOCK_BUILD=12H321 MOCK_BACKUP=4095
make_header() {
    python3 - "$MOCK_HEADER" "$1" <<'PY'
import struct
import sys
import zlib
from pathlib import Path

header = bytearray(4096)
header[:16] = bytes.fromhex('6a9088cf8afd630ae351e24887e0b98b')
struct.pack_into('<Q', header, 0x20, int(sys.argv[2]))
struct.pack_into('<I', header, 0x2c, zlib.crc32(header))
Path(sys.argv[1]).write_bytes(header)
PY
}
make_header 16000000000
cat > "$ROOT/tools/ios-ssh.sh" <<'SH'
ios_setup() { :; }
ios_check_model() { :; }
ios() {
    case "$1" in
        'sysctl -n kern.osversion') echo "$MOCK_BUILD" ;;
        'dd if=/dev/rdisk0 bs=4096 count=1 2>/dev/null'|\
        "dd if=/dev/rdisk0 bs=4096 skip=$MOCK_BACKUP count=1 2>/dev/null") cat "$MOCK_HEADER" ;;
        'cat > /tmp/cascadia-hfs '*) : ;;
        '/tmp/cascadia-hfs info')
            printf 'signature=HX\nblocksize=4096\nattributes=0x2000\ntotal=%s\nfree=%s\n' "$TOTAL" "$FREE"
            printf 'alt_signature=HX\nalt_total=%s\n' "$TOTAL" ;;
        *) exit 1 ;;
    esac
}
SH
. "$src/install-steps.sh"
fail() { echo "$*" >&2; exit 1; }
note() { :; }

space() {
    local got
    export TOTAL=$1 FREE=$2
    got=$(NV space)
    [ "$got" = "max_gib=$3" ] || fail "total=$1 free=$2 gave $got, expected $3 GiB"
}

# Synthetic 12.5 GiB Data with 12 GiB free, plus whole-GiB boundaries.
g=262144
space $((12*g+g/2)) $((12*g)) 10
space $((13*g)) $((12*g)) 11
space $((13*g-17)) $((12*g)) 10
space $((13*g-1)) $((12*g)) 10
space $((13*g)) $((12*g-1)) 10
space $((12*g)) $((5*g)) 4
space $((12*g)) $((5*g-1)) 3
space $((12*g)) 0 0
space $((2*g-1)) $((2*g-1)) 0
for bad in '' -1 invalid; do
    if TOTAL=$bad FREE=0 NV space >/dev/null 2>&1; then fail "accepted total='$bad'"; fi
    if TOTAL=$((12*g+g/2)) FREE=$bad NV space >/dev/null 2>&1; then fail "accepted free='$bad'"; fi
done

if TOTAL=$((12*g+g/2)) FREE=$((12*g+g/2+1)) NV space >/dev/null 2>&1; then fail "free exceeds total"; fi

# A saved answer is just a default until creation starts.
export TOTAL=$((12*g+g/2)) FREE=$((12*g))
printf 'disk=nand\nnand_size=11\n' > "$INSTALL_CONF"
if (NAND_SIZE=11 install_nand_size) </dev/null 2>"$tmp/error"; then fail "accepted 11 GiB"; fi
grep -q '4 to 10' "$tmp/error"
[ "$(NAND_SIZE= install_nand_size </dev/null)" = 8 ]
[ "$(NAND_SIZE=10 install_nand_size </dev/null)" = 10 ]
[ "$(NAND_SIZE= install_nand_size </dev/null)" = 10 ]
if (FREE=$((5*g-1)) NAND_SIZE= install_nand_size) </dev/null 2>"$tmp/error"; then fail "accepted 3 GiB"; fi
grep -q "needs 4 at least" "$tmp/error"
for flow in create done-create; do
    echo "flow=$flow" > "$NVS/state"
    # Data may already be smaller. Resumption must keep the original size.
    [ "$(TOTAL=$((2*g+g/2)) FREE=$g NAND_SIZE=4 install_nand_size </dev/null)" = 10 ]
done

# The same Data minimum applies to iOS 9 on 32 GB, with a different backup LBA.
MOCK_BUILD=13G36
if NV space >/dev/null 2>&1; then fail "accepted 13G36 on 16 GB"; fi
make_header 32000000000
MOCK_BACKUP=8191
space $((27*g+g/2)) $((27*g)) 25
space $((27*g)) $((5*g-1)) 3
echo "NAND size checks passed"
