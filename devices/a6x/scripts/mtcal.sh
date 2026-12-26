#!/usr/bin/env bash
# Capture this P103 panel's own touch calibration from its jailbroken iOS.
set -euo pipefail

A6X_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ROOT="$(cd "$A6X_ROOT/../a5" && pwd)"
BOARD_MODEL=iPad3,6
HELPER="$A6X_ROOT/tools/prebuilt/mtcal"
DEST="$A6X_ROOT/build/touch/mtcal.bin"

fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
[ -s "$HELPER" ] || fail "missing $HELPER"
. "$ROOT/tools/ios-ssh.sh"
ios_setup mtcal-p103
ios_check_model

# iOS caches code signatures by vnode; replace the uploaded file rather than
# overwriting an earlier run in place.
ios 'rm -f /tmp/cascadia-mtcal-p103 && cat > /tmp/cascadia-mtcal-p103 && chmod 755 /tmp/cascadia-mtcal-p103' < "$HELPER"
if ! ios /tmp/cascadia-mtcal-p103 > "$WORK/mtcal.bin"; then
    ios rm -f /tmp/cascadia-mtcal-p103 || true
    fail 'the iPad did not return touch calibration'
fi
ios rm -f /tmp/cascadia-mtcal-p103

python3 - "$WORK/mtcal.bin" <<'PY'
from pathlib import Path
import sys
data = Path(sys.argv[1]).read_bytes()
if len(data) != 1024 or not any(data):
    sys.exit('error: P103 mtcal.bin must be 1024 nonzero bytes from this panel')
PY

mkdir -p "$(dirname "$DEST")"
if [ -f "$DEST" ] && ! cmp -s "$WORK/mtcal.bin" "$DEST"; then
    mkdir -p "$A6X_ROOT/build/touch/prev"
    cp "$DEST" "$A6X_ROOT/build/touch/prev/mtcal.bin"
fi
cp "$WORK/mtcal.bin" "$DEST"
printf '==> P103 panel calibration: %s\n' "$DEST"
python3 - "$DEST" <<'PY'
from hashlib import sha256
from pathlib import Path
import sys
path = Path(sys.argv[1])
print(f"    SHA-256: {sha256(path.read_bytes()).hexdigest()}")
PY
echo '    Rebuild the image with ./cascadia ipad4 rootfs && ./cascadia ipad4 build'
