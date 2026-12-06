#!/usr/bin/env bash
# One debug iteration, fully automatic when the loader is built with KEEPWDT=1:
#   wait for iOS+SSH -> kDFU chain -> upload bundle -> photo -> wait for watchdog reset back to iOS.
#
#   CAMERA_CMD='adb shell ... && adb pull ...'   command that saves a photo to "$SHOT"
#   SHOT=/tmp/shot.jpg   BUNDLE=output/staging-bundle.bin   IBEC=build/firmware-p102/iBEC.nt.plain.dfu
#   SHOT_DELAY=4         seconds after upload before the photo
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"; cd "$ROOT"
export PATH="$HOME/.local/bin:$PATH"
L=${LIK:-$HOME/Code/personal/legacy-ios-kit}/bin/linux/x86_64; export LD_LIBRARY_PATH=$L/lib
IR=$L/irecovery
SHOT="${SHOT:-/tmp/shot-$(date +%H%M%S).jpg}"
export IBEC="${IBEC:-$ROOT/build/firmware-p102/iBEC.nand.plain.dfu}" BUNDLE="${BUNDLE:-$ROOT/output/staging-bundle.bin}"
now() { date +%s; }

echo "[cycle] waiting for iOS (05ac:12ab)"
LINUX_SSH="${LINUX_SSH:-root@10.55.0.2}"
rebooted=0
for i in $(seq 1 90); do lsusb | grep -q 05ac:12ab && break
  # Linux still running from the last test: ask it to reboot (watchdog reset -> iBoot -> iOS)
  if [ "$rebooted" = 0 ] && lsusb | grep -q 0525:a4aa; then
    echo "[cycle] Linux is up: rebooting it"
    timeout 15 ssh -o BatchMode=yes -o ConnectTimeout=5 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
      "$LINUX_SSH" reboot </dev/null >/dev/null 2>&1; rebooted=1
  fi
  lsusb | grep -q 05ac:1281 && { timeout 10 $IR -c reboot >/dev/null 2>&1; }
  sleep 5; done
lsusb | grep -q 05ac:12ab || { echo "[cycle] FAIL: iPad never reached iOS"; exit 2; }
sleep 35   # let SpringBoard + sshd come up

echo "[cycle] kDFU chain + upload"
timeout 300 ./tools/kdfu-boot-p102.sh 2>&1 | tr '\r' '\n' | grep -v '%' | tail -3
T0=$(now)
lsusb | grep -q 05ac:1281 || { echo "[cycle] FAIL: not in Recovery after upload"; exit 3; }

sleep "${SHOT_DELAY:-4}"
if [ -n "${CAMERA_CMD:-}" ]; then
  echo "[cycle] photo -> $SHOT"; SHOT="$SHOT" bash -c "$CAMERA_CMD" 2>&1 | tail -2
else
  echo "[cycle] (no CAMERA_CMD: take the photo yourself now)"
fi

[ "${NOWAIT:-0}" = 1 ] && { echo "[cycle] done (NOWAIT): Linux running; the next dbg-cycle.sh run reboots it over SSH (reboot -> watchdog reset -> iOS)"; exit 0; }
echo "[cycle] waiting for watchdog reset -> iOS"
for i in $(seq 1 90); do lsusb | grep -q 05ac:12ab && break; sleep 3; done
if lsusb | grep -q 05ac:12ab; then echo "[cycle] iOS back $(( $(now)-T0 ))s after upload"; else echo "[cycle] iPad not back on USB after $(( $(now)-T0 ))s (stuck at logo? needs Power+Home)"; exit 4; fi
