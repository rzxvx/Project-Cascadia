#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Two stacked edits need one --revert, even when they touch the same line.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
tmp="$(mktemp -d)"
tmp="$(cd "$tmp" && pwd -P)"
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
mkdir -p scripts patches/tree "kernel tree"
cp "$root/scripts/apply-kernel-edits.sh" scripts/
touch "kernel tree/Makefile"
printf 'base\n' >"kernel tree/sample"
printf 'keep\n' >"kernel tree/unrelated"

edit() {
    printf '%s\n' '--- a/sample' '+++ b/sample' '@@ -1 +1 @@' "-$2" "+$3" >"patches/tree/$1.patch"
}
edit 0001 base first
edit 0002 first second

run() {
    bash scripts/apply-kernel-edits.sh --tree "kernel tree" "$@"
}

run
run
[ "$(cat "kernel tree/sample")" = second ]
run --revert
[ "$(cat "kernel tree/sample")" = base ]
[ ! -e "kernel tree/.cascadia-applied-0001.patch" ]
[ ! -e "kernel tree/.cascadia-applied-0002.patch" ]
run --revert
run
[ "$(cat "kernel tree/sample")" = second ]
[ "$(cat "kernel tree/unrelated")" = keep ]
