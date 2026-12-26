#!/usr/bin/env bash
# P103 RAM boot through host checkm8 in DFU, or kDFU from jailbroken iOS.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
FW="$ROOT/build/firmware"
OUT="${FLASH_OUT:-$ROOT/output}"
USB=(python3 "$REPO/lib/appleusb.py")
MODE=dfu
LINK=1
DRY=0
IBSS="${IBSS:-$FW/iBSS.patched}"
IBEC="${IBEC:-}"
BUNDLE="${BUNDLE:-$OUT/staging-bundle.bin}"
LOADER="${LOADER:-$OUT/staging-loader.bin}"
PWN_TOOL="${PWN_TOOL:-}"
PWN_RESET_TOOL="${PWN_RESET_TOOL:-}"

fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
while [ "$#" -gt 0 ]; do
    case "$1" in
        --kdfu) MODE=kdfu; shift ;;
        --ibss|--ibec|--bundle|--loader|--pwner)
            [ "$#" -ge 2 ] || fail "$1 needs a file path"
            case "$1" in
                --ibss) IBSS="$2" ;; --ibec) IBEC="$2" ;;
                --bundle) BUNDLE="$2" ;; --loader) LOADER="$2" ;;
                --pwner) PWN_TOOL="$2" ;;
            esac
            shift 2 ;;
        --no-link) LINK=0; shift ;;
        --dry-run) DRY=1; shift ;;
        *) fail "unknown flash option: $1" ;;
    esac
done
if [ -z "$IBEC" ]; then
    if [ "$MODE" = kdfu ]; then
        IBEC="$FW/iBEC.patched.autogo.plain.dfu"
    else
        IBEC="$FW/iBEC.patched.autogo.dfu"
    fi
fi
[ -s "$IBSS" ] || fail "missing patched iBSS at $IBSS; run ./cascadia ipad4 bootchain"
[ -s "$IBEC" ] || fail "missing patched iBEC at $IBEC; run ./cascadia ipad4 bootchain"
[ -s "$BUNDLE" ] || fail "missing P103 staging bundle at $BUNDLE; the main-tree kernel/build step is still pending (or pass --bundle PATH)"
[ -s "$LOADER" ] || fail "missing matching P103 staging loader at $LOADER; the main-tree build step is still pending (or pass --loader PATH)"
[ "$(od -An -tx1 -N4 "$IBSS" | tr -d ' \n')" = 0e0000ea ] \
    || fail "$IBSS is not a raw patched iBSS image"
bundle_dir="$(cd "$(dirname "$BUNDLE")" && pwd)"
loader_dir="$(cd "$(dirname "$LOADER")" && pwd)"
[ "$bundle_dir" = "$loader_dir" ] || fail 'the bundle and loader must come from the same build directory'
if [ -s "$bundle_dir/board" ] && [ "$(cat "$bundle_dir/board")" != p103 ]; then
    fail "$bundle_dir/board is not p103; refusing to boot a different board's bundle"
fi
python3 - "$BUNDLE" "$LOADER" <<'PY'
from pathlib import Path
import sys
bundle = Path(sys.argv[1])
loader = Path(sys.argv[2]).read_bytes()
with bundle.open('rb') as f:
    if f.read(len(loader)) != loader:
        sys.exit('error: staging bundle does not start with the matching loader')
    f.seek(0)
    if b'apple,p103ap' not in f.read():
        sys.exit('error: staging bundle has no P103 DeviceTree marker')
PY
if [ "$MODE" = kdfu ]; then
    python3 - "$REPO/devices/a5/scripts/img3pack.py" "$IBEC" <<'PY'
import importlib.util, pathlib, sys
spec=importlib.util.spec_from_file_location('i',sys.argv[1])
m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
tags=m.parse_tags(pathlib.Path(sys.argv[2]).read_bytes())
if not any(tag == b'ATAD' for _,tag,_,_ in tags):
    sys.exit('error: kDFU iBEC has no DATA tag')
if any(tag == b'GABK' for _,tag,_,_ in tags):
    sys.exit('error: kDFU needs a plaintext iBEC without KBAG')
PY
fi
printf 'P103 flash: %s\n  iBSS: %s\n  iBEC: %s\n  bundle: %s\n  loader: %s\n' \
    "$MODE" "$IBSS" "$IBEC" "$BUNDLE" "$LOADER"
if [ "$MODE" = dfu ]; then
    if [ -z "$PWN_TOOL" ]; then
        PWN_TOOL="$(python3 "$ROOT/scripts/ipwnder.py")"
    fi
    command -v "$PWN_TOOL" >/dev/null 2>&1 \
        || fail "no $PWN_TOOL; use ./cascadia ipad4 pwner or pass --pwner PATH"
    PWN_TOOL="$(python3 -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$(command -v "$PWN_TOOL")")"
    if [ -z "$PWN_RESET_TOOL" ]; then
        if [ "$(uname -s)" = Darwin ]; then
            PWN_RESET_TOOL="$(python3 "$ROOT/scripts/ipwnder.py" --gaster)"
        else
            PWN_RESET_TOOL=gaster
        fi
    fi
    command -v "$PWN_RESET_TOOL" >/dev/null 2>&1 \
        || fail "no USB reset tool $PWN_RESET_TOOL; set PWN_RESET_TOOL=/path/to/gaster"
    printf '  pwner: %s -pv\n  USB reset: %s reset\n' "$PWN_TOOL" "$PWN_RESET_TOOL"
fi
[ "$DRY" = 0 ] || { echo 'Dry run: no USB action taken.'; exit 0; }

"${USB[@]}" mode >/dev/null || fail 'pyusb/libusb is not ready'
if [ "$MODE" = dfu ]; then
    "${USB[@]}" wait DFU 30 || fail 'put the iPad 4 into clean DFU and retry'
    "${USB[@]}" query | grep -Eq '^CPID: 0x0*8955$' \
        || fail 'DFU device is not A6X (CPID 0x8955)'
    mkdir -p "$ROOT/build/tools"
    (cd "$ROOT/build/tools" && "$PWN_TOOL" -pv)
    "$PWN_RESET_TOOL" reset
    "${USB[@]}" wait DFU 30 || fail 'ipwnder did not leave the iPad in pwned DFU'
    post_pwn="$("${USB[@]}" query)"
    if grep -q '^PWND:' <<<"$post_pwn"; then
        "${USB[@]}" boot-pwned "$IBSS"
        sleep 2
        "${USB[@]}" wait DFU 30 || fail 'patched iBSS did not return in DFU'
    elif grep -q '^IBFL: 0x1B$' <<<"$post_pwn"; then
        echo '  ipwnder loaded its iBSS; continuing with patched iBEC'
    else
        fail "ipwnder returned DFU without a pwned iBSS (USB info: ${post_pwn//$'\n'/, })"
    fi
else
    KDFU_IBSS="$IBSS" BOARD_FW="$FW" BOARD_MODEL=iPad3,6 \
        bash "$REPO/devices/a5/tools/kdfu.sh"
fi
"${USB[@]}" wait DFU 30 || fail 'patched iBSS did not return in DFU'
"${USB[@]}" send "$IBEC"
sleep 1
"${USB[@]}" wait Recovery 15 || fail 'P103 iBEC did not come up in Recovery'
"${USB[@]}" send "$BUNDLE"
# iBEC's autogo hook starts the bundle when its upload finishes. The loader is
# the bundle's prefix (checked above), not a second USB payload.
if [ "$LINK" = 1 ]; then
    if [ -t 0 ] || sudo -n true 2>/dev/null; then
        BOARD=p103 CASCADIA_DEVICE_ROOT="$ROOT" \
            bash "$REPO/devices/a5/tools/host-link.sh" \
            || echo 'note: USB link is not up yet; retry ./cascadia ipad4 link' >&2
    else
        echo 'note: Linux was sent; run ./cascadia ipad4 link in a terminal to set the host USB address' >&2
    fi
fi
