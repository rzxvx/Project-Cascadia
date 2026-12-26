#!/bin/sh
# tools/desktop/install.sh -- this directory's commands onto the iPad
# (DEVICE=root@10.55.0.2), after labwc/labwc-setup.sh: desktop (and
# whether at boot), rotate, autorotate and rotation-lock in /usr/local/bin.
# The labwc root uses the C autorotate and osk-auto. BOARD=k93 uses the
# shell autorotate, which sets up and updates XFCE's rotation-lock button.
set -eu
D="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$D/../.." && pwd)"
DEVICE="${DEVICE:-root@10.55.0.2}"
OUT="$ROOT/build/desktop"

put() {  # FILE DEST [MODE]
    # shellcheck disable=SC2029
    ssh "$DEVICE" "cat > '$2.new' && chmod ${3:-644} '$2.new' && mv '$2.new' '$2'" < "$1"
}

build_arm() {  # SRC_REL OUT_NAME
    mkdir -p "$OUT"
    docker run --rm --user "$(id -u):$(id -g)" -v "$ROOT":/cascadia -w /cascadia cascadia-build \
        arm-linux-gnueabihf-gcc -static -Os -Wall -Wextra -o "build/desktop/$2" "$1"
    [ -s "$OUT/$2" ] || { echo "install.sh: $2 did not build" >&2; exit 1; }
}

autorotate="$D/autorotate.sh"
if [ "${BOARD:-p105}" != k93 ]; then
    build_arm tools/desktop/autorotate.c autorotate
    build_arm tools/desktop/labwc/osk-auto.c osk-auto
    autorotate="$OUT/autorotate"
fi

ssh "$DEVICE" 'mkdir -p /usr/local/bin /usr/share/applications /etc/xdg/autostart /usr/share/icons/hicolor/scalable/apps'
# BOARD=k93: the iPad 2's root, with XFCE: its `desktop` from before this
# one is desktop-xfce (xfce-setup.sh writes it so), and XFCE's autostart
# entry and panel button for the rotation
if [ "${BOARD:-p105}" = k93 ]; then
    ssh "$DEVICE" 'if [ -f /usr/local/bin/desktop ] && grep -q startxfce4 /usr/local/bin/desktop &&
                      [ ! -e /usr/local/bin/desktop-xfce ]; then
                       mv /usr/local/bin/desktop /usr/local/bin/desktop-xfce; fi'
fi
put "$D/desktop.sh" /usr/local/bin/desktop 755
put "$D/rotate.sh" /usr/local/bin/rotate 755
put "$autorotate" /usr/local/bin/autorotate 755
put "$D/rotation-lock.sh" /usr/local/bin/rotation-lock 755
if [ "${BOARD:-p105}" != k93 ]; then
    put "$OUT/osk-auto" /usr/local/bin/osk-auto 755
fi
if [ "${BOARD:-p105}" = k93 ]; then
    put "$D/rotation-lock.desktop" /usr/share/applications/rotation-lock.desktop
    put "$D/cascadia-autorotate.desktop" /etc/xdg/autostart/cascadia-autorotate.desktop
else
    put "$D/labwc/bt-pair.py" /usr/local/bin/bt-pair 755
fi
for f in "$D"/icons/*.svg; do
    put "$f" "/usr/share/icons/hicolor/scalable/apps/$(basename "$f")"
done
ssh "$DEVICE" 'gtk-update-icon-cache -f -q /usr/share/icons/hicolor 2>/dev/null || true'
if [ "${BOARD:-p105}" = k93 ]; then
    echo "installed on $DEVICE: desktop, rotate, autorotate, rotation-lock; autorotate starts with the next session"
else
    echo "installed on $DEVICE: desktop, rotate, autorotate, rotation-lock, osk-auto; starts with the next session"
fi
