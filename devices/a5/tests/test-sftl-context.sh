#!/usr/bin/env bash
# Host tests for a5. No root, PPN data, kernel tree or write path required.
set -eu
cd "$(dirname "$0")"
src=../patches/files/drivers/mtd/nand/apple
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${CC:-cc}" -std=c11 -Wall -Wextra -O2 -I"$src" test-sftl-context.c \
    "$src/sftl_mount.c" "$src/sftl_map.c" -o "$tmp/read-context"
"$tmp/read-context" >"$tmp/log" || { cat "$tmp/log" >&2; exit 1; }
grep -Fq 'no usable FTL context (-2)' "$tmp/log"
grep -Fq 'context sb 42 unusable (-5)' "$tmp/log"
for i in {0..10}; do
    grep -Fq "context sb 42 page $i: read error -5" "$tmp/log"
done
grep -Fq 'context sb 42 page 3: status 0x45' "$tmp/log"
grep -Fq 'context sb 42 LBA 16: metadata mismatch' "$tmp/log"
grep -Fq 'context sb 42 tree LBA 0: ingest failed (-5)' "$tmp/log"
grep 'synthetic context checks passed' "$tmp/log"
