#!/usr/bin/env bash
# The iPad 4 (p102ap) kernel only boots reliably with the early framebuffer console from tools/debug applied: without
# it (or with it silenced, or with it drawn only after the page tables are up) about 5 boots in 6 hang before the USB
# gadget comes up.  With it the boot is 5/5 (MEMORY.md 2026-11-17).  The drawing is invisible (black on black) and the
# colour stripes are off, but the stores still happen: the boot depends on how long the early boot takes, not on the
# pixels.  Apply the series idempotently, in order.
#   apply-p102-boot-debug.sh --tree build/linux
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TREE=build/linux
while [ $# -gt 0 ]; do case "$1" in --tree) TREE="$2"; shift 2 ;; *) echo "unknown argument: $1" >&2; exit 2 ;; esac; done
D="$ROOT/tools/debug"
SERIES="kernel-fbconsole-debug.patch kernel-fbconsole-debug-2-scroll-ioremap.patch kernel-fbconsole-debug-3-quiet-after-fbcon.patch
kernel-fbconsole-debug-4-no-stamps.patch kernel-fbconsole-debug-6-invisible-text.patch"
SETUP="$TREE/arch/arm/kernel/setup.c"
if grep -q "DBG_INK" "$SETUP"; then echo "    boot console patches already applied"; exit 0; fi
if grep -q "dbg_putc" "$SETUP"; then
    echo "error: $SETUP has part of the boot console series applied; restore the files or finish it by hand" >&2; exit 1
fi
for p in $SERIES; do
    patch -p1 -d "$TREE" --forward --no-backup-if-mismatch < "$D/$p" >/dev/null \
        || { echo "error: $p does not apply to $TREE" >&2; exit 1; }
    echo "    applied $p"
done
