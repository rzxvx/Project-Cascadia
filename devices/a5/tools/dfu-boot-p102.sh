#!/usr/bin/env bash
#
# Boot Linux on the iPad 4 straight from DFU, with no iOS in the loop.
#   1. wait for the boot ROM in DFU (05ac:1227; Power+Home 10 s, release Power, hold Home ~5 s)
#   2. litera1n -p (checkm8 for A6), gaster reset
#   3. send the patched iBSS, then the same plain iBEC and staging bundle as tools/kdfu-boot-p102.sh
# Nothing here writes to the NAND.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LBIN="${LIK:-$HOME/Code/personal/legacy-ios-kit}/bin/linux/x86_64"; export LD_LIBRARY_PATH="$LBIN/lib"
IR="$LBIN/irecovery"; GASTER="$LBIN/gaster"
IBSS="${IBSS:-${LIK:-$HOME/Code/personal/legacy-ios-kit}/saved/iPad3,5/pwnediBSS.dfu}"
IBEC="${IBEC:-$ROOT/build/firmware-p102/iBEC.nand.plain.dfu}"
BUNDLE="${BUNDLE:-$ROOT/output/staging-bundle.bin}"
WAIT="${WAIT:-600}"
for f in "$IBSS" "$IBEC" "$BUNDLE"; do [ -f "$f" ] || { echo "missing $f"; exit 1; }; done
mode() { "$IR" -q 2>/dev/null | awk '/MODE:/{print $2}'; }
waitmode() { for i in $(seq 1 "$2"); do [ "$(mode)" = "$1" ] && return 0; sleep 1; done; return 1; }

echo "[dfu] waiting for DFU (up to ${WAIT}s)"
waitmode DFU "$WAIT" || { echo "[dfu] FAIL: never saw DFU"; exit 2; }
"$IR" -q 2>/dev/null | grep -E "CPID|PWND|MODE" 
# A6 (what Legacy-iOS-Kit does for CPID 8950/8955): litera1n -p, gaster reset, then the iBSS.  gaster pwn alone is for A7+.
LIT="${LIK:-$HOME/Code/personal/legacy-ios-kit}/saved/kuroutadori_linux-x86_64/bin/litera1n"
# One run, no short timeout: killing litera1n mid-exploit leaves the ROM in a state that needs a fresh DFU (or wedges USB).
echo "[dfu] litera1n -p (log /tmp/litera1n.log)"
RA1N_ABORT_TIMEOUT="${RA1N_ABORT_TIMEOUT:-1000000}" timeout 600 "$LIT" -p -v > /tmp/litera1n.log 2>&1 < /dev/null; rc=$?
echo "[dfu] litera1n exit $rc"
[ "$rc" = 0 ] || [ "$rc" = 30 ] || { echo "[dfu] FAIL: pwn failed; re-enter DFU and rerun"; exit 2; }
sleep 1
"$IR" -q 2>/dev/null | grep -E "PWND|MODE"
echo "[dfu] gaster reset"; timeout 30 "$GASTER" reset 2>&1 | tail -2; sleep 1
echo "[dfu] sending iBSS"
timeout 60 "$IR" -f "$IBSS" 2>&1 | tail -2
sleep 3
waitmode DFU 30 || { echo "[dfu] FAIL: iBSS did not come back as DFU (mode=$(mode))"; exit 3; }
echo "[dfu] sending iBEC"
timeout 60 "$IR" -f "$IBEC" 2>&1 | tail -2
sleep 4
waitmode Recovery 40 || { echo "[dfu] FAIL: iBEC did not reach Recovery (mode=$(mode))"; exit 4; }
echo "[dfu] sending bundle"
timeout 120 "$IR" -f "$BUNDLE" 2>&1 | tr '\r' '\n' | grep -v '%' | tail -2
echo "[dfu] uploaded; waiting for Linux"
for i in $(seq 1 60); do ping -c1 -W1 10.55.0.2 >/dev/null 2>&1 && { echo "[dfu] Linux is up at 10.55.0.2"; exit 0; }; sleep 3; done
echo "[dfu] FAIL: no Linux after upload"; exit 5
