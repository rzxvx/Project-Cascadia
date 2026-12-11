#!/bin/sh
# Geometry and byte-count checks without loading a kernel module or reading NAND.
set -eu
script=$(cd "$(dirname "$0")/.." && pwd)/tools/nand-dump/dump.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

check() {
    printf '%s\n' "$1" > "$tmp/caus"
    printf '%s\n' "$2" > "$tmp/blocks"
    printf '%s\n' "$3" > "$tmp/mlc_pages"
    printf '%s\n' "$4" > "$tmp/raw_page_bytes"
    PPNDUMP_GEOMETRY_DIR="$tmp" sh "$script" --plan /unused > "$tmp/out"
    grep -q "expected raw data and status: $5 bytes" "$tmp/out"
}

check 2 1064 256 16448 17921777664
check 2 2128 256 16448 35843555328
check 4 1064 256 16448 35843555328
check 2 2088 128 8224 8792985600
printf '%s\n' 9000 > "$tmp/raw_page_bytes"
if PPNDUMP_GEOMETRY_DIR="$tmp" sh "$script" --plan /unused >/dev/null 2>&1; then
    echo 'unsupported raw page was accepted' >&2
    exit 1
fi
echo 'NAND dump geometry planning: PASS'
