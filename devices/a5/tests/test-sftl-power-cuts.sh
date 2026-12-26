#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Host cc only. --quick samples padding cuts and reduces low-spare cycles.
# --sanitize runs that sample with ASan and UBSan.
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ap=../patches/files/drivers/mtd/nand/apple
mode=
case "$#:${1:-}" in
    0:) set -- -O2 ;;
    1:--quick) mode=--quick; set -- -O2 ;;
    1:--sanitize)
        mode=--quick
        set -- -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
            -fno-sanitize-recover=all
        # Apple Clang's ASan does not support leak detection on macOS.
        case "$(uname -s)" in
            Darwin) detect_leaks=0 ;;
            *) detect_leaks=1; set -- "$@" -no-pie ;;
        esac
        export ASAN_OPTIONS=${ASAN_OPTIONS:-quarantine_size_mb=24:detect_leaks=$detect_leaks}
        ;;
    *) echo "usage: $0 [--quick|--sanitize]" >&2; exit 2;;
esac
"${CC:-cc}" -std=c11 "$@" -I"$ap" \
    sftl-power-cuts.c sftl-pressure.c "$ap"/sftl_format.c "$ap"/sftl_map.c \
    "$ap"/sftl_mount.c "$ap"/sftl_write.c -o "$tmp/cuts"

for suite in cuts retry pressure; do
    case "$suite" in
        cuts) lba=3906265; generation=1 ;;
        *) lba=2100053; generation=2 ;;
    esac
    status=0
    "$tmp/cuts" "$suite" --negative-control >/dev/null 2>"$tmp/negative" || status=$?
    if [ "$status" -ne 1 ] ||
       ! grep -Fqx "unexpected bytes at lba=$lba wanted generation=$generation" "$tmp/negative" ||
       grep -Eq 'Sanitizer|runtime error:' "$tmp/negative"; then
        echo "Expected $suite to reject a changed byte at LBA $lba" >&2
        cat "$tmp/negative" >&2
        exit 1
    fi
    echo "PASS $suite detected a changed byte at LBA $lba"
    "$tmp/cuts" "$suite" ${mode:+"$mode"} >/dev/null
done
