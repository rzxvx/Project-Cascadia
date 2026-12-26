#!/usr/bin/env bash
# Fetch a separate, unmodified Linux source tree for the P103 build.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TREE="$ROOT/build/linux"
TAG="v6.12"
URL="https://github.com/torvalds/linux.git"

fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
version() {
    [ -f "$1/Makefile" ] || return 1
    awk -F' = ' '/^VERSION =/{a=$2} /^PATCHLEVEL =/{b=$2} /^SUBLEVEL =/{c=$2} END{if(a && b && c != "") print a "." b "." c}' "$1/Makefile"
}

command -v git >/dev/null 2>&1 || fail "git is required to fetch Linux"
if [ -e "$TREE" ] || [ -L "$TREE" ]; then
    found="$(version "$TREE")" || fail "$TREE exists but is not a kernel tree"
    [ "$found" = 6.12.0 ] || fail "$TREE is Linux $found; P103 is pinned to Linux 6.12.0"
    printf '==> Linux %s already present at %s\n' "$found" "$TREE"
    exit 0
fi

mkdir -p "$ROOT/build"
if [ -n "${KERNEL_SRC:-}" ]; then
    source_tree="$(python3 -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$KERNEL_SRC")"
    found="$(version "$source_tree")" || fail "$source_tree is not a kernel tree"
    [ "$found" = 6.12.0 ] || fail "$source_tree is Linux $found; P103 is pinned to Linux 6.12.0"
    ln -s "$source_tree" "$TREE"
    printf '==> using Linux %s at %s\n' "$found" "$source_tree"
    exit 0
fi

printf '==> fetching Linux %s into %s\n' "$TAG" "$TREE"
git -c advice.detachedHead=false clone --depth 1 --branch "$TAG" "$URL" "$TREE"
found="$(version "$TREE")" || fail "the clone did not produce a kernel tree"
[ "$found" = 6.12.0 ] || fail "cloned Linux $found, expected 6.12.0"
printf '==> Linux %s ready at %s\n' "$found" "$TREE"
