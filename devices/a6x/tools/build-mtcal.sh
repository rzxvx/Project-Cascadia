#!/usr/bin/env bash
# Rebuild the armv7 iOS mtcal helper from Cascadia's shared source on a Mac.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
A5="$ROOT/../a5/tools/mtdump"
OUT="$ROOT/tools/prebuilt/mtcal"
[ "$(uname -s)" = Darwin ] || { echo 'error: rebuilding mtcal requires macOS and Xcode' >&2; exit 1; }
command -v ldid >/dev/null 2>&1 || { echo 'error: install ldid to sign mtcal' >&2; exit 1; }
SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
TEMP="$(mktemp -d)"
trap 'rm -rf "$TEMP"' EXIT
clang -arch armv7 -miphoneos-version-min=8.0 -isysroot "$SDK" -marm -Os -Wall \
    -c "$A5/mtcal.c" -o "$TEMP/mtcal.o"
clang -arch armv7 -miphoneos-version-min=8.0 -nostdlib "$TEMP/mtcal.o" \
    "$A5/stubs/libSystem.tbd" "$A5/stubs/IOKit.tbd" "$A5/stubs/CoreFoundation.tbd" \
    -o "$TEMP/mtcal"
ldid -S "$TEMP/mtcal"
mkdir -p "$(dirname "$OUT")"
cp "$TEMP/mtcal" "$OUT"
chmod 755 "$OUT"
shasum -a 256 "$OUT"
