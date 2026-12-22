#!/usr/bin/env bash
# Run the actual create/resume flow against a mock transport and mock kernel module.
set -eu
src=$(cd "$(dirname "$0")/../tools/nand-volume" && pwd)
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
export MOCK="$t/mock"
state="$t/a5/build/nand-volume"
mkdir -p "$t/a5/tools/nand-volume" "$state/mods" "$MOCK/bin"
cp "$src/nand-volume.sh" "$t/a5/tools/nand-volume/"
# The installer reads the LwVM media size before loading the mock writer.
python3 - "$state/from.bin" <<'PY'
import struct
import sys
from pathlib import Path

header = bytearray(4096)
struct.pack_into('<Q', header, 0x20, 16_000_000_000)
Path(sys.argv[1]).write_bytes(header)
PY
touch "$state/plan.bin" "$state/mods/ppn_lwvmw.ko"
export PATH="$MOCK/bin:$PATH" PYTHON_UNICORN=true YES=1

cat > "$MOCK/bin/ssh" <<'SH'
#!/usr/bin/env bash
shift 5  # the two -o options and the host; ssh passes the rest to the remote shell
case "$*" in
    true|*'p=/sys/module/apple_ppn'*) exit 0 ;;
    'cat > /tmp/'*) cat >/dev/null ;;
    'sh -s -- '*)
        sed "s|/sys/module/ppn_lwvmw|$MOCK/module|g" | /bin/sh -s -- "$4" ;;
    *'insmod /tmp/ppn_lwvmw.ko'*)
        # The original installer sent an inline script to ssh.
        printf '%s\n' "$*" | sed "s|/sys/module/ppn_lwvmw|$MOCK/module|g" | /bin/sh ;;
    *) echo "unexpected ssh command: $*" >&2; exit 1 ;;
esac
SH
cat > "$MOCK/bin/insmod" <<'SH'
#!/bin/sh
case "${4:-dry_run=0}" in
    dry_run=1) value=$CHECK ;;
    dry_run=0) value=$WRITE ;;
    *) exit 1 ;;
esac
printf '%s\n' "${4:-dry_run=0}" >> "$MOCK/loads"
[ ! -d "$MOCK/module" ] || exit 1
[ "$value" != reject ] || exit 1
mkdir -p "$MOCK/module/parameters"
[ "$value" = missing ] || printf '%s\n' "$value" > "$MOCK/module/parameters/result"
SH
cat > "$MOCK/bin/rmmod" <<'SH'
#!/bin/sh
printf '%s\n' unload >> "$MOCK/unloads"
[ "$UNLOAD" != "$(tail -n 1 "$MOCK/loads")" ] || exit 1
rm -r "$MOCK/module"
SH
cat > "$MOCK/bin/dmesg" <<'SH'
#!/bin/sh
echo 'lwvmw: fixture'
if [ "$CHECK" = -5 ]; then
    echo '[ 12.34] sftl: context sb 42 page 3: read error -5'
    echo 'sftl: no usable FTL context (-2)'
    echo 'sftl: unrelated data'
    echo 'unrelated kernel message'
fi
SH
chmod +x "$MOCK/bin/"*

run_case() {
    local name=$1 expect=$2 loads=$3 status=0 written=no
    export CHECK=$4 WRITE=$5 UNLOAD=$6
    rm -rf "$MOCK/module"
    : > "$MOCK/loads"
    : > "$MOCK/unloads"
    if [ "$name" = stale ]; then
        mkdir -p "$MOCK/module/parameters"
        echo 0 > "$MOCK/module/parameters/result"
    fi
    printf 'flow=create\nshrunk_restarted=1\n' > "$state/state"
    bash "$t/a5/tools/nand-volume/nand-volume.sh" create > "$MOCK/log" 2>&1 || status=$?
    if [ "$name" = negative-dry-result ]; then
        grep -Fq 'sftl: context sb 42 page 3: read error -5' "$MOCK/log"
        grep -Fq 'sftl: no usable FTL context (-2)' "$MOCK/log"
        if grep -q 'unrelated' "$MOCK/log"; then exit 1; fi
    fi
    grep -q '^header_written=.' "$state/state" && written=yes
    if [ "$name" = stale ] && { [ ! -d "$MOCK/module" ] || [ -s "$MOCK/unloads" ]; }; then
        echo "unloaded a module that belonged to an earlier run" >&2
        exit 1
    fi
    if [ "$written" != "$expect" ] || [ "$(wc -l < "$MOCK/loads")" -ne "$loads" ] ||
       { [ "$expect" = yes ] && [ "$status" != 0 ]; } ||
       { [ "$expect" = no ] && [ "$status" = 0 ]; }; then
        cat "$MOCK/log" >&2
        echo "failed $name (status=$status, written=$written)" >&2
        exit 1
    fi
}
run_case success             yes 2 0       0       ok
run_case stale               no  0 0       0       ok
run_case rejected-dry-run    no  1 reject  0       ok
run_case missing-dry-result  no  1 missing 0       ok
run_case negative-dry-result no  1 -5      0       ok
run_case check-unload-failed no  1 0       0       dry_run=1
run_case write-load-failed   no  2 0       reject  ok
run_case write-result-lost   no  2 0       missing ok
run_case write-result-empty  no  2 0       ''      ok
run_case write-failed        no  2 0       -5      ok
run_case write-unload-failed no  2 0       0       dry_run=0
echo "All 11 installer header result checks passed"
