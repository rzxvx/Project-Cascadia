#!/bin/sh
# Verify the desktop installer selects the labwc and XFCE autorotate variants.
set -eu
A5="$(cd "$(dirname "$0")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

mkdir -p "$TMP/bin" "$TMP/root/devices/a5/tools/desktop/labwc" "$TMP/root/devices/a5/tools/desktop/icons"
cp "$A5/tools/desktop/install.sh" "$TMP/root/devices/a5/tools/desktop/"
cp "$A5/tools/desktop/desktop.sh" "$A5/tools/desktop/rotate.sh" "$A5/tools/desktop/rotation-lock.sh" \
   "$A5/tools/desktop/autorotate.c" "$A5/tools/desktop/autorotate.sh" "$A5/tools/desktop/rotation-lock.desktop" \
   "$A5/tools/desktop/cascadia-autorotate.desktop" "$TMP/root/devices/a5/tools/desktop/"
cp "$A5/tools/desktop/labwc/osk-auto.c" "$A5/tools/desktop/labwc/bt-pair.py" "$TMP/root/devices/a5/tools/desktop/labwc/"
printf '<svg/>\n' > "$TMP/root/devices/a5/tools/desktop/icons/test.svg"

cat > "$TMP/bin/docker" <<'EOF'
#!/bin/sh
# Stub docker: find -o <out> <src> and emit a distinguishable marker file.
[ "$BOARD" = p105 ] || { echo "unexpected Docker build for $BOARD" >&2; exit 1; }
out=""
src=""
while [ $# -gt 0 ]; do
    if [ "$1" = "-o" ]; then
        shift
        out="$1"
    else
        src="$1"
    fi
    shift
done
printf 'BUILT:%s\n' "$src" > "$FAKE_A5/$out"
EOF
chmod +x "$TMP/bin/docker"

cat > "$TMP/bin/ssh" <<'EOF'
#!/bin/sh
# Stub ssh: rewrite /usr/local/bin and /etc/xdg paths into $FAKE_DEST.
shift  # drop DEVICE
cmd=$(printf '%s' "$*" | sed \
    -e "s|/usr/local/bin|$FAKE_DEST/usr/local/bin|g" \
    -e "s|/usr/share|$FAKE_DEST/usr/share|g" \
    -e "s|/etc/xdg|$FAKE_DEST/etc/xdg|g")
sh -c "$cmd"
EOF
chmod +x "$TMP/bin/ssh"

run_case() {
    board=$1
    dest="$TMP/dest-$board"
    rm -rf "$dest" "$TMP/root/devices/a5/build"
    mkdir -p "$dest"
    PATH="$TMP/bin:$PATH" FAKE_A5="$TMP/root/devices/a5" FAKE_DEST="$dest" \
        BOARD="$board" DEVICE="stub@test" \
        sh "$TMP/root/devices/a5/tools/desktop/install.sh" >/dev/null

    [ -x "$dest/usr/local/bin/autorotate" ]
    [ -x "$dest/usr/local/bin/desktop" ]
    [ -x "$dest/usr/local/bin/rotate" ]
    [ -x "$dest/usr/local/bin/rotation-lock" ]
    if [ "$board" = "p105" ]; then
        grep -qx 'BUILT:tools/desktop/autorotate.c' "$dest/usr/local/bin/autorotate"
        grep -qx 'BUILT:tools/desktop/labwc/osk-auto.c' "$dest/usr/local/bin/osk-auto"
        [ -x "$dest/usr/local/bin/osk-auto" ]
        cmp "$A5/tools/desktop/labwc/bt-pair.py" "$dest/usr/local/bin/bt-pair"
        [ -x "$dest/usr/local/bin/bt-pair" ]
        [ ! -e "$dest/etc/xdg/autostart/cascadia-autorotate.desktop" ]
    else
        cmp "$A5/tools/desktop/autorotate.sh" "$dest/usr/local/bin/autorotate"
        [ ! -e "$dest/usr/local/bin/osk-auto" ]
        [ ! -e "$dest/usr/local/bin/bt-pair" ]
        grep -Fxq 'Exec=/usr/local/bin/autorotate' "$dest/etc/xdg/autostart/cascadia-autorotate.desktop"
        [ -f "$dest/usr/share/applications/rotation-lock.desktop" ]
    fi
}

run_case p105
run_case k93
echo "PASS: test-desktop-install.sh (p105 + k93)"
