# Runs ON THE iPad, NFS root and ./cascadia a5 net on (or, unchanged, inside the
# root ./cascadia a5 desktop-root builds on the host):
#   ssh root@10.55.0.2 sh -s < tools/desktop/xfce-setup.sh
# then, on the glass or over ssh:
#   desktop xfce            (or desktop-xfce; plain `desktop` is the
#                            Wayland desktop where labwc is set up:
#                            tools/desktop/labwc/labwc-setup.sh)
#
# XFCE with touch, as walked on the iPad on 2026-09-25 -- all software
# rendered on the CPU: the GPU's driver has no OpenGL yet, so X cannot use
# it (docs/research/p105-mesa.md is the plan for that).  About 280
# packages, ~490 MB on the NFS root, ~6 minutes over the cable.  Running it
# again changes nothing that is already right.
#
# xfwm4 as Alpine has it composites fullscreen games too; the patched one
# that leaves them out is built and installed from the host:
# tools/desktop/xfwm4/build.sh install (docs/research/p105-mesa.md, M40).
#
# What each piece is for:
#   xorg-server, xf86-video-fbdev   X on /dev/fb0 -- there is no DRM driver
#   xf86-input-libinput, eudev      touch.  Xorg finds input devices through
#                                   udev only; stage 2 starts eudev at boot
#                                   when it is installed.  libinput keeps the
#                                   touchscreen multitouch, so GTK can scroll
#                                   by swiping
#   touchegg                        a two-finger tap is a right click: libinput
#                                   has no long-press for touchscreens, and
#                                   evdev's EmulateThirdButton never runs for
#                                   one that reports multitouch axes -- X
#                                   emulates the pointer from touches itself
#   svkbd                           the on-screen keyboard inside X (fbkeyboard
#                                   draws straight onto the framebuffer, over
#                                   X).  A button on the top panel shows and
#                                   hides it.  Ctrl is the "^" key
#   xinit                           startxfce4 needs it and nothing pulls it in
#   xrandr, xinput                  the screen's turn and the touch screen's
#                                   with it (rotate, autorotate: install.sh)
#
# Not used, although older recipes have them: setup-xorg-base (alpine-conf,
# which also drags in openrc), xf86-video-vesa (x86 only; for armv7 it does not
# exist, and one missing name fails the whole apk add), xf86-input-evdev (see
# touchegg above).
set -e

# XFCE by its parts, not the xfce4 meta package: the meta pulls in tumbler (file
# thumbnails), and tumbler alone drags in WebKit, GStreamer, FFmpeg, a speech
# synthesizer, poppler and gnome-keyring (~200 MB) for previews in Thunar.
apk add --no-progress xorg-server xf86-video-fbdev xf86-input-libinput eudev \
    xinit exo garcon libxfce4ui libxfce4util libxfce4windowing thunar thunar-volman \
    xfce4-appfinder xfce4-panel xfce4-power-manager xfce4-session xfce4-settings \
    xfconf xfdesktop xfwm4 font-dejavu xfce4-terminal svkbd touchegg xrandr xinput

mkdir -p /etc/X11/xorg.conf.d /usr/local/bin /usr/share/applications \
         /usr/share/icons/hicolor/scalable/apps /etc/xdg/autostart

cat > /etc/X11/xorg.conf.d/99-fbdev.conf <<'END'
Section "Device"
    Identifier "Framebuffer Card"
    Driver     "fbdev"
    Option     "fbdev" "/dev/fb0"
EndSection

Section "Screen"
    Identifier "Framebuffer Screen"
    Device     "Framebuffer Card"
EndSection
END

# iPad 4 (A6X, ipad3,5): the framebuffer is landscape (2048x1536) and the touch driver reports in
# framebuffer orientation (DT touchscreen-swapped-x-y), so X rotates the screen CW and libinput gets
# the matching 3x3 matrix (nine values; six is rejected as "Invalid matrix"): upright x = abs y,
# upright y = 1 - abs x.  `desktop` also sets GDK_SCALE=2 there (264 ppi).
case "$(cat /proc/device-tree/compatible 2>/dev/null)" in
*ipad3,5*)
    sed -i 's|^    Option     "fbdev" "/dev/fb0"|&\n    Option     "Rotate" "CW"|' /etc/X11/xorg.conf.d/99-fbdev.conf
    cat > /etc/X11/xorg.conf.d/98-touch-a6x.conf <<'END'
Section "InputClass"
    Identifier "A6X touchscreen rotation"
    MatchIsTouchscreen "on"
    MatchDriver "libinput"
    Option "CalibrationMatrix" "0 1 0 -1 0 1 0 0 1"
EndSection
END
    ;;
esac

# A touchscreen class that forces evdev (an earlier recipe had one) takes the
# touchscreen away from libinput, and with it multitouch and touchegg.
for f in /etc/X11/xorg.conf.d/*.conf; do
    if grep -qs 'S5L8940X' "$f" && grep -qs '"evdev"' "$f"; then
        mv "$f" "$f.disabled"
        echo "note: $f forced evdev on the touchscreen; moved to $f.disabled"
    fi
done

cat > /usr/local/bin/kbd-toggle <<'END'
#!/bin/sh
# kbd-toggle -- the on-screen keyboard shown or hidden: wvkbd under the
# Wayland desktop (its signal for a turn), svkbd under X.
if pidof labwc >/dev/null && ! pidof Xorg >/dev/null; then
    pkill -RTMIN -x wvkbd-mobintl && exit 0
    exec wvkbd-mobintl -H 300 -L 220 >/tmp/wvkbd.log 2>&1
fi
# X: svkbd, docked at the bottom.  -H 20: one key row is 1/20 of the screen
# height (~51 px, ~8 mm on this 163 ppi panel) -- the default took over a
# third of the screen.  pkill -f, not -x: the kernel keeps 15 characters of
# a process name, and "svkbd-mobile-intl" is 17, so -x never matches it.
pkill -f '^svkbd-mobile-intl( |$)' && exit 0
exec svkbd-mobile-intl -d -H 20 -fn "DejaVu Sans:size=13"
END

cat > /usr/local/bin/desktop-xfce <<'END'
#!/bin/sh
# Start XFCE on the glass, in the background, from the glass shell or ssh
# (`desktop xfce`).
if pidof Xorg >/dev/null; then echo "X is already running"; exit 1; fi
if pidof labwc >/dev/null; then echo "the Wayland desktop (labwc) is running: log out of it first"; exit 1; fi
# fbkeyboard draws straight onto the framebuffer and would paint over X.
pkill -x fbkeyboard 2>/dev/null
# The session's PATH is whatever started it; ssh's lacks /usr/local/bin,
# where kbd-toggle lives.
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
# iPad 4 (264 ppi): scale the toolkit and the cursor 2x
case "$(cat /proc/device-tree/compatible 2>/dev/null)" in *ipad3,5*) export GDK_SCALE=2 XCURSOR_SIZE=48 ;; esac
export XDG_RUNTIME_DIR=/tmp/xdg-$(id -u)
mkdir -p -m 700 "$XDG_RUNTIME_DIR"
# The system bus: a socket can survive a stopped daemon in the same RAM boot.
# Probe the bus, not just the socket, before starting XFCE/UPower clients.
system_bus_ready() {
    timeout 3 dbus-send --system --type=method_call --print-reply \
        --reply-timeout=2000 --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.ListNames >/dev/null 2>&1
}
if ! system_bus_ready; then
    # Alpine's system.conf uses this pid file. Never replace a live or
    # ambiguous owner, and never kill a bus to make desktop startup succeed.
    if [ -e /run/dbus/dbus.pid ]; then
        bus_pid=$(cat /run/dbus/dbus.pid) || exit 1
        case "$bus_pid" in
            ''|0|*[!0-9]*) echo "Invalid system bus pid file" >&2; exit 1 ;;
        esac
        if [ -e "/proc/$bus_pid" ]; then
            echo "System bus is unavailable but its process still exists" >&2
            exit 1
        fi
        rm /run/dbus/dbus.pid || exit 1
    elif [ -e /run/dbus/system_bus_socket ]; then
        echo "System bus socket has no known owner; inspect it before retrying" >&2
        exit 1
    fi
    mkdir -p /run/dbus
    dbus-uuidgen --ensure || exit 1
    dbus-daemon --system || exit 1
    system_bus_ready || { echo "System bus did not become ready" >&2; exit 1; }
fi
# touchegg is two halves: this daemon reads the touchscreen, the client in
# the session (XFCE autostart) turns gestures into clicks.
pidof touchegg >/dev/null || nohup touchegg --daemon >/tmp/touchegg.log 2>&1 </dev/null &
# A solid background unless one was chosen already.  XFCE 4.20's default
# wallpaper is an SVG, and rasterising it on this one core kept the screen
# black for over a minute at every login; a colour takes a second.  Written
# as xfconf's own file before the session starts, so even the first login is
# spared.  The monitor is "default" on fbdev (no RandR outputs: X names the
# one it makes up "default") and "None-1" on modesetting (the GPU's X).
x="$HOME/.config/xfce4/xfconf/xfce-perchannel-xml/xfce4-desktop.xml"
if [ ! -e "$x" ]; then
    mkdir -p "$(dirname "$x")"
    {
        echo '<?xml version="1.0" encoding="UTF-8"?>'
        echo '<channel name="xfce4-desktop" version="1.0">'
        echo '  <property name="backdrop" type="empty">'
        echo '    <property name="screen0" type="empty">'
        for m in monitordefault monitorNone-1; do
            cat <<XML
      <property name="$m" type="empty">
        <property name="workspace0" type="empty">
          <property name="color-style" type="int" value="0"/>
          <property name="image-style" type="int" value="0"/>
          <property name="rgba1" type="array">
            <value type="double" value="0.114"/>
            <value type="double" value="0.196"/>
            <value type="double" value="0.247"/>
            <value type="double" value="1"/>
          </property>
        </property>
      </property>
XML
        done
        echo '    </property>'
        echo '  </property>'
        echo '</channel>'
    } > "$x"
fi
# The GPU (docs/research/p105-mesa.md, M36): when the driver's Mesa is the
# system's OpenGL (mesa/install.py), X runs modesetting with glamor from
# /etc/X11/sgx.conf.d instead of fbdev -- XFCE drawn by the GPU, GLX for its
# programs.  DESKTOP_FB=1 desktop-xfce: fbdev as before.
xargs=
if [ -f /etc/X11/sgx.conf.d/20-sgx.conf ] && [ "${DESKTOP_FB:-0}" != 1 ]; then
    xargs="-- -configdir /etc/X11/sgx.conf.d"
    echo "X on the GPU (modesetting, glamor); DESKTOP_FB=1 desktop-xfce for fbdev"
fi
# When the session ends the text console is back on the glass -- with no
# keyboard, since fbkeyboard was stopped above.  Start it again, the way
# stage 2 did (it leaves its arguments in /run/fbkeyboard.args).  setsid, so
# that the session outlives the ssh connection it was started from.
setsid sh -c '
    startxfce4 '"$xargs"' >/tmp/desktop.log 2>&1 </dev/null
    if [ -s /run/fbkeyboard.args ] && ! pidof fbkeyboard >/dev/null; then
        exec fbkeyboard $(cat /run/fbkeyboard.args) >/tmp/fbkeyboard.log 2>&1 </dev/null
    fi
' </dev/null >/dev/null 2>&1 &
echo "XFCE is starting -- about half a minute; the first start takes longer (log: /tmp/desktop.log)"
END

cat > /usr/local/bin/cascadia-xfce-firstrun <<'END'
#!/bin/sh
# XFCE autostart, for each user until it has done its work: the keyboard
# toggle on the top panel, next to the clock.  On a first login the panel
# writes its default layout into xfconf while this runs, so it waits for that.
# Done is the button in the panel's list, not its launcher on disk: autorotate
# edits the same list at the same first login, and a list it had read before
# this wrote it once dropped the keyboard's -- so a launcher the list lost is
# put back, under the number it has.
n=0
until ids=$(xfconf-query -c xfce4-panel -p /panels/panel-1/plugin-ids 2>/dev/null | tail -n +3) && [ -n "$ids" ]; do
    n=$((n + 1)); [ $n -gt 30 ] && exit 0
    sleep 1
done
new=$(ls "$HOME"/.config/xfce4/panel/launcher-*/kbd-toggle.desktop 2>/dev/null |
      sed -n '1s|.*/launcher-\([0-9]*\)/.*|\1|p')
if [ -n "$new" ]; then
    echo "$ids" | grep -qx "$new" && exit 0
else
    max=0
    for k in $(xfconf-query -c xfce4-panel -l | sed -n 's|^/plugins/plugin-\([0-9]*\)$|\1|p'); do
        [ "$k" -gt "$max" ] && max=$k
    done
    new=$((max + 1))
    mkdir -p "$HOME/.config/xfce4/panel/launcher-$new"
    cp /usr/share/applications/kbd-toggle.desktop "$HOME/.config/xfce4/panel/launcher-$new/"
fi
xfconf-query -c xfce4-panel -p /plugins/plugin-$new -n -t string -s launcher
xfconf-query -c xfce4-panel -p /plugins/plugin-$new/items -n -a -t string -s kbd-toggle.desktop
args=""
placed=""
for id in $ids; do
    if [ -z "$placed" ] && [ "$(xfconf-query -c xfce4-panel -p /plugins/plugin-$id)" = clock ]; then
        args="$args -t int -s $new"; placed=1
    fi
    args="$args -t int -s $id"
done
[ -n "$placed" ] || args="$args -t int -s $new"
# shellcheck disable=SC2086
xfconf-query -c xfce4-panel -p /panels/panel-1/plugin-ids $args
xfce4-panel -r
END
chmod 755 /usr/local/bin/kbd-toggle /usr/local/bin/desktop-xfce /usr/local/bin/cascadia-xfce-firstrun
# The first version of this script called it cascadia-panel-kbd.
rm -f /usr/local/bin/cascadia-panel-kbd /etc/xdg/autostart/cascadia-panel-kbd.desktop

cat > /usr/share/icons/hicolor/scalable/apps/cascadia-keyboard.svg <<'END'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24">
  <rect x="1.5" y="5" width="21" height="14" rx="2" fill="none" stroke="#e8e8e8" stroke-width="1.6"/>
  <g fill="#e8e8e8">
    <rect x="4" y="8" width="2.4" height="2.2"/><rect x="7.6" y="8" width="2.4" height="2.2"/>
    <rect x="11.2" y="8" width="2.4" height="2.2"/><rect x="14.8" y="8" width="2.4" height="2.2"/>
    <rect x="18.4" y="8" width="1.8" height="2.2"/>
    <rect x="4" y="11.6" width="2.4" height="2.2"/><rect x="7.6" y="11.6" width="2.4" height="2.2"/>
    <rect x="11.2" y="11.6" width="2.4" height="2.2"/><rect x="14.8" y="11.6" width="2.4" height="2.2"/>
    <rect x="18.4" y="11.6" width="1.8" height="2.2"/>
    <rect x="7" y="15.2" width="10" height="2"/>
  </g>
</svg>
END
gtk-update-icon-cache -f -q /usr/share/icons/hicolor 2>/dev/null || true

# Exec by absolute path: see PATH in desktop above.
cat > /usr/share/applications/kbd-toggle.desktop <<'END'
[Desktop Entry]
Type=Application
Name=Keyboard
Comment=Show or hide the on-screen keyboard
Exec=/usr/local/bin/kbd-toggle
Icon=cascadia-keyboard
Terminal=false
Categories=Utility;Accessibility;
END

cat > /etc/xdg/autostart/cascadia-xfce-firstrun.desktop <<'END'
[Desktop Entry]
Type=Application
Name=Cascadia: keyboard button on the panel
Exec=/usr/local/bin/cascadia-xfce-firstrun
OnlyShowIn=XFCE;
NoDisplay=true
END

# udev has to be running before X starts.  Stage 2 starts it at boot once
# eudev is installed; on the boot that installed it, nobody has yet.  Not
# while make-root.sh builds a root on the host (CASCADIA_ROOT_BUILD): there
# is no iPad there to start it for.
if [ -z "${CASCADIA_ROOT_BUILD:-}" ] && ! pidof udevd >/dev/null; then
    udevd --daemon
    udevadm trigger --action=add
    udevadm settle -t 10 || true
fi

echo
echo "==> done.  Start it with:  desktop"
echo "    tap = click, two-finger tap = right click, swipe = scroll;"
echo "    the keyboard button sits next to the clock"
