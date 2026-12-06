#!/usr/bin/env bash
#
# Enter kDFU on iPad 4 via kloader over SSH, then upload plain iBEC and Linux staging bundle.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LIK="${LIK:-$HOME/Code/personal/legacy-ios-kit}"
LBIN="$LIK/bin/linux/x86_64"
export LD_LIBRARY_PATH="$LBIN/lib"

IRECOVERY="$LBIN/irecovery"
IPROXY="$LBIN/iproxy"
SSHPASS="$LBIN/sshpass"
SSH="$LBIN/ssh"

KLOADER="$LIK/resources/kloader/kloader"
IBSS="$LIK/saved/iPad3,5/pwnediBSS"
IBEC="${IBEC:-$ROOT/build/firmware-p102/iBEC.patched.autogo.plain.dfu}"
BUNDLE="${BUNDLE:-$ROOT/output/staging-bundle.bin}"

[ -f "$KLOADER" ] || { echo "error: missing kloader at $KLOADER" >&2; exit 1; }
[ -f "$IBSS" ] || { echo "error: missing pwnediBSS at $IBSS" >&2; exit 1; }
[ -f "$IBEC" ] || { echo "error: missing plaintext iBEC at $IBEC" >&2; exit 1; }
[ -f "$BUNDLE" ] || { echo "error: missing staging bundle at $BUNDLE" >&2; exit 1; }

echo "==> 1. Setting up iproxy on port 2222..."
for p in $(pgrep -x iproxy 2>/dev/null || true); do kill -9 $p 2>/dev/null || true; done
sleep 1
"$IPROXY" 2222 22 >/dev/null 2>&1 &
IP_PID=$!
sleep 2

trap 'kill -9 $IP_PID 2>/dev/null || true' EXIT

O="-p 2222 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=8 -o HostKeyAlgorithms=+ssh-rsa -o PubkeyAcceptedAlgorithms=+ssh-rsa -o PubkeyAuthentication=no -o LogLevel=ERROR"

echo "==> 2. Pushing kloader and pwnediBSS to the device..."
push() {  # push LOCAL REMOTE_CMD, retrying: the first connection after iproxy starts is often reset
    for try in 1 2 3 4 5; do
        cat "$1" | "$SSHPASS" -p alpine "$SSH" $O root@127.0.0.1 "$2" && return 0
        echo "    (retry $try)"; sleep 2
    done
    echo "error: could not push $1 to the device over ssh" >&2; exit 1
}
push "$KLOADER" "cat > /tmp/kloader && chmod +x /tmp/kloader"
push "$IBSS" "cat > /tmp/pwnediBSS"

echo "==> 3. Running kloader (device will drop into pwned iBSS mode)..."
# kloader causes the connection to drop as the kernel jumps to iBSS
"$SSHPASS" -p alpine "$SSH" $O root@127.0.0.1 '/tmp/kloader /tmp/pwnediBSS' 2>&1 || true

echo "==> 4. Waiting for device in pwned iBSS mode..."
sleep 3
inkdfu=0
for i in $(seq 1 40); do
    mode=$("$IRECOVERY" -q 2>/dev/null | grep "MODE:" | awk '{print $2}' || true)
    if [ "$mode" = "DFU" ]; then
        echo "    Device re-enumerated in DFU (iBSS)!"
        inkdfu=1
        break
    fi
    sleep 1
done

[ "$inkdfu" = 1 ] || { echo "error: device did not appear in kDFU mode" >&2; exit 1; }

echo "==> 5. Uploading plaintext autogo iBEC..."
"$IRECOVERY" -f "$IBEC"
sleep 4

echo "==> 6. Waiting for Recovery mode..."
inrec=0
for i in $(seq 1 40); do
    mode=$("$IRECOVERY" -q 2>/dev/null | grep "MODE:" | awk '{print $2}' || true)
    if [ "$mode" = "Recovery" ]; then
        echo "    Device is in Recovery mode!"
        inrec=1
        break
    fi
    sleep 1
done

[ "$inrec" = 1 ] || { echo "error: iBEC did not enter Recovery mode" >&2; exit 1; }

[ "${STOP_AT_RECOVERY:-0}" = 1 ] && { echo "==> stopping in Recovery (STOP_AT_RECOVERY=1)"; exit 0; }
echo "==> 7. Uploading staging bundle (Linux kernel + initramfs + DTB)..."
"$IRECOVERY" -f "$BUNDLE"

echo "==> 8. Autogo hook should trigger on bundle completion. Watch the screen!"
