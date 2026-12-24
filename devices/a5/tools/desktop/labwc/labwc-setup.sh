# Runs ON THE iPad (or, unchanged, inside the root ./cascadia a5 desktop-root
# builds), before tools/desktop/labwc/build.sh install (which puts our labwc
# over Alpine's, offline: this brings its dependencies):
#   ssh root@10.55.0.2 sh -s < tools/desktop/labwc/labwc-setup.sh
# then tools/desktop/install.sh (desktop, rotate, autorotate), and on the
# glass or over ssh:
#   desktop                  (desktop-labwc; stage 2 starts it at boot too,
#                             unless `desktop auto off`)
#
# The Wayland desktop: labwc, a stacking compositor on wlroots, drawing
# with the GPU (GLES2 through our Mesa) straight onto KMS -- no X server
# between the programs and the screen, one process composing.  X programs
# still run, through Xwayland, which labwc starts only when the first one
# connects.
#
# What each piece is for:
#   labwc            the compositor and window manager (0.20.3 from
#                    tools/desktop/labwc/build.sh: Alpine's 0.20.0 leaves the
#                    screen black with no hardware cursor)
#   seatd            gives labwc the GPU and the input devices
#   waybar           the panel, grey and see-through: the apps, the open
#                    windows, the keyboard and rotation buttons, Wi-Fi and
#                    Bluetooth (their menus: wifi-menu, bt-menu), battery,
#                    clock
#   wvkbd            the on-screen keyboard (a layer of the compositor's, so
#                    it never covers the window being typed into)
#   fuzzel           the apps' list, from the panel's button, with their
#                    icons; the Wi-Fi and Bluetooth menus are fuzzel's too
#   foot             the terminal
#   pcmanfm          the files
#   swaybg           the background: a field of stars, drawn here once
#                    (py3-cairo) square at the screen's longer side, so
#                    either turn of the screen is covered
#   wlr-randr        the screen's turn (rotate, autorotate: tools/desktop/
#                    install.sh, run after this)
#   grim             screenshots
set -e

# The image's own packages, baked in without apk (scripts/add-base-packages.sh):
# named in apk's world, so that no `apk del` takes them for unneeded -- one
# took dropbear, Wi-Fi and Bluetooth with what it removed (2026-11-18)
apk add --no-progress dropbear dropbear-scp nfs-utils libtirpc-conf busybox-static iw wpa_supplicant fbkeyboard font-dejavu bluez dbus i2c-tools alsa-utils e2fsprogs eudev

apk add --no-progress labwc seatd xwayland waybar wvkbd fuzzel foot swaybg \
    wlr-randr grim font-dejavu font-awesome dbus adwaita-icon-theme py3-cairo \
    pcmanfm hicolor-icon-theme gtk+3.0 gtk-layer-shell py3-gobject3

mkdir -p /etc/xdg/labwc /etc/xdg/waybar-cascadia /etc/xdg/fuzzel /usr/local/bin \
         /usr/local/share/applications /usr/share/backgrounds/cascadia

# --- labwc ---------------------------------------------------------------
# No shadows, no rounded corners: each costs the compositor a pass over
# every window it draws.  The touch screen sends touches (not a pretend
# mouse) to the programs, which scroll and press as their toolkits do;
# where there is no program -- the title bars, the background -- labwc
# takes them as clicks.
cat > /etc/xdg/labwc/rc.xml <<'END'
<?xml version="1.0"?>
<labwc_config>
  <core>
    <decoration>server</decoration>
    <gap>0</gap>
  </core>
  <placement>
    <policy>center</policy>
  </placement>
  <theme>
    <name>Cascadia</name>
    <cornerRadius>0</cornerRadius>
    <dropShadows>no</dropShadows>
    <font place="ActiveWindow"><name>DejaVu Sans</name><size>12</size><weight>bold</weight></font>
    <font place="InactiveWindow"><name>DejaVu Sans</name><size>12</size></font>
    <font place="MenuItem"><name>DejaVu Sans</name><size>14</size></font>
    <font place="OnScreenDisplay"><name>DejaVu Sans</name><size>13</size></font>
  </theme>
  <keyboard>
    <default/>
    <keybind key="XF86HomePage">
      <action name="ForEach">
        <then>
          <action name="Iconify"/>
        </then>
      </action>
    </keybind>
  </keyboard>
  <mouse>
    <default/>
    <context name="Root">
      <mousebind button="Left" action="Press">
        <action name="None"/>
      </mousebind>
      <mousebind button="Right" action="Press">
        <action name="None"/>
      </mousebind>
      <mousebind button="Left" action="Click">
        <action name="ShowMenu" menu="root-menu"/>
      </mousebind>
      <mousebind button="Right" action="Click">
        <action name="ShowMenu" menu="root-menu"/>
      </mousebind>
    </context>
  </mouse>
  <touch deviceName="S5L8940X Capacitive TouchScreen" mapToOutput="Unknown-1" mouseEmulation="no"/>
</labwc_config>
END

# Title bars a finger can hit: labwc's own theme, its buttons and padding
# larger.
mkdir -p /usr/share/themes/Cascadia/openbox-3
cat > /usr/share/themes/Cascadia/openbox-3/themerc <<'END'
padding.height: 8
window.button.width: 34
window.button.spacing: 4
window.active.title.bg.color: #1d323f
window.inactive.title.bg.color: #3a4a55
window.active.label.text.color: #ffffff
window.inactive.label.text.color: #c8d0d6
window.active.button.unpressed.image.color: #ffffff
window.inactive.button.unpressed.image.color: #c8d0d6
window.active.border.color: #1d323f
window.inactive.border.color: #3a4a55
border.width: 1
menu.items.padding.y: 10
END

# A tap on the background opens this menu (labwc's root menu)
cat > /etc/xdg/labwc/menu.xml <<'END'
<?xml version="1.0" encoding="UTF-8"?>
<openbox_menu>
  <menu id="root-menu" label="">
    <item label="Apps"><action name="Execute" command="fuzzel"/></item>
    <item label="Wi-Fi"><action name="Execute" command="wifi-menu"/></item>
    <item label="Bluetooth"><action name="Execute" command="bt-menu"/></item>
    <item label="Terminal"><action name="Execute" command="foot"/></item>
    <item label="Files"><action name="Execute" command="pcmanfm"/></item>
    <item label="Keyboard"><action name="Execute" command="kbd-toggle"/></item>
    <separator/>
    <item label="Reconfigure"><action name="Reconfigure"/></item>
    <item label="Log out"><action name="Exit"/></item>
    <item label="Shut Down…"><action name="Execute" command="shutdown-menu"/></item>
  </menu>
</openbox_menu>
END

cat > /etc/xdg/labwc/environment <<'END'
XCURSOR_SIZE=24
XKB_DEFAULT_LAYOUT=us
XDG_CURRENT_DESKTOP=labwc:wlroots
END

cat > /etc/xdg/labwc/autostart <<'END'
if [ -f /usr/share/backgrounds/cascadia/stars.png ]; then
    swaybg -i /usr/share/backgrounds/cascadia/stars.png -m fill >/dev/null 2>&1 &
else
    swaybg -c '#0b0e13' >/dev/null 2>&1 &
fi
NO_AT_BRIDGE=1 waybar -c /etc/xdg/waybar-cascadia/config.jsonc -s /etc/xdg/waybar-cascadia/style.css >/tmp/waybar.log 2>&1 &
kbd-toggle --hidden &
[ -x /usr/local/bin/autorotate ] && autorotate >/tmp/autorotate.log 2>&1 &
[ -x /usr/local/bin/osk-auto ] && osk-auto >/tmp/osk-auto.log 2>&1 &
[ -x /usr/local/bin/cascadia-widgets ] && /usr/local/bin/cascadia-widgets >/tmp/cascadia-widgets.log 2>&1 &
iw dev wlan0 set power_save on >/dev/null 2>&1 &
END

# --- the panel -------------------------------------------------------------
cat > /etc/xdg/waybar-cascadia/config.jsonc <<'END'
{
    "layer": "top",
    "position": "top",
    "height": 40,
    "spacing": 0,
    "modules-left": ["custom/apps", "wlr/taskbar"],
    "modules-right": ["custom/widgets", "backlight", "custom/kbd", "custom/rotate", "network", "bluetooth", "battery", "clock"],
    "custom/apps": {
        "format": "",
        "tooltip": false,
        "on-click": "pkill -x fuzzel || fuzzel"
    },
    "custom/widgets": {
        "format": "\uf009",
        "tooltip": false,
        "on-click": "/usr/local/bin/widgets-menu"
    },
    "backlight": {
        "format": "\uf185 {percent}%",
        "tooltip": false,
        "on-click": "/usr/local/bin/brightness-slider"
    },
    "wlr/taskbar": {
        "format": "{title}",
        "max-length": 18,
        "tooltip": false,
        "on-click": "activate",
        "on-click-middle": "close"
    },
    "custom/kbd": {
        "format": "",
        "tooltip": false,
        "on-click": "kbd-toggle"
    },
    "custom/rotate": {
        "exec": "if [ -e /run/rotation-lock ]; then echo \uf023; else echo \uf2f1; fi",
        "signal": 8,
        "tooltip": false,
        "on-click": "rotation-lock toggle",
        "exec-on-event": true
    },
    "network": {
        "interface": "wlan0",
        "format-wifi": "\uf1eb",
        "format-ethernet": "\uf1eb",
        "format-linked": "\uf1eb",
        "format-disconnected": "\uf1eb",
        "format-disabled": "\uf1eb",
        "tooltip": false,
        "on-click": "wifi-menu"
    },
    "bluetooth": {
        "format": "\uf293",
        "format-off": "\uf293",
        "format-disabled": "\uf293",
        "format-no-controller": "\uf293",
        "format-connected": "\uf293 {num_connections}",
        "tooltip": false,
        "on-click": "bt-menu"
    },
    "battery": {
        "bat": "battery",
        "interval": 30,
        "format": "{icon} {capacity}%",
        "format-charging": " {capacity}%",
        "format-icons": ["", "", "", "", ""],
        "tooltip": false,
        "on-click": "/usr/local/bin/battery-widget"
    },
    "clock": {
        "format": "{:%H:%M}",
        "tooltip": false
    }
}
END

cat > /etc/xdg/waybar-cascadia/style.css <<'END'
* {
    font-family: "DejaVu Sans", "Font Awesome 7 Free", "Font Awesome 7 Brands", "Font Awesome 6 Free";
    font-size: 15px;
    min-height: 0;
    border: none;
    border-radius: 0;
}
window#waybar { background: rgba(46, 50, 56, 0.72); color: #ffffff;
                border-bottom: 1px solid rgba(255, 255, 255, 0.08); }
button { padding: 0 12px; color: #ffffff; background: transparent; }
#custom-apps, #custom-widgets, #custom-kbd, #custom-rotate { padding: 0 14px; font-size: 18px; }
#taskbar button { padding: 0 10px; color: #c8ced4; }
#taskbar button.active { background: rgba(255, 255, 255, 0.16); color: #ffffff; }
#network, #bluetooth { padding: 0 12px; font-size: 17px; }
#network.disconnected, #network.disabled, #network.linked,
#bluetooth.off, #bluetooth.disabled, #bluetooth.no-controller { color: #7c838b; }
#battery, #clock { padding: 0 10px; }
#backlight { padding: 0 12px; font-size: 16px; }
END

# The apps' list: large rows a finger can pick, the apps' icons, the
# panel's grey.  Sizes in pixels (dpi-aware off: at the panel's 164 dpi the
# font's points came out twice the size).  filter-desktop: other desktops'
# own entries (OnlyShowIn) stay out of it.
cat > /etc/xdg/fuzzel/fuzzel.ini <<'END'
[main]
dpi-aware=no
filter-desktop=yes
font=DejaVu Sans:size=19
prompt="  "
icon-theme=Adwaita
icons-enabled=yes
terminal=foot
lines=10
width=24
horizontal-pad=28
vertical-pad=24
inner-pad=14
line-height=60px
image-size-ratio=0.8
layer=overlay
anchor=center
[colors]
background=2e3238f0
text=e8ecefff
prompt=9aa2aaff
input=ffffffff
match=8ab4f8ff
selection=ffffff26
selection-text=ffffffff
selection-match=8ab4f8ff
border=ffffff1a
[border]
width=1
radius=18
selection-radius=10
END

# Entries that are another one's helper or the panel's own buttons, kept
# out of the list under labwc (NotShowIn)
for d in foot-server footclient pcmanfm-desktop-pref kbd-toggle rotation-lock; do
    f=/usr/share/applications/$d.desktop
    [ -f "$f" ] || continue
    sed '/^NotShowIn=/d; /^\[Desktop Entry\]/a NotShowIn=labwc;' "$f" > /usr/local/share/applications/$d.desktop
done
# pcmanfm as "Files", with Adwaita's folder for its icon, by its path:
# Adwaita 50 has no system-file-manager, the icon its entry names, and
# fuzzel did not find "folder" by name
[ -f /usr/share/applications/pcmanfm.desktop ] &&
    sed 's|^Name=.*|Name=Files|; s|^Icon=.*|Icon=/usr/share/icons/Adwaita/scalable/places/folder.svg|; /^Name\[/d' \
        /usr/share/applications/pcmanfm.desktop \
        > /usr/local/share/applications/pcmanfm.desktop

# --- the background: stars ---------------------------------------------------
# Drawn once, here, from a fixed seed (the same picture every time): many
# small faint stars, a few bright ones with a glow, some tinted blue or gold.
# Square at the screen's longer side: swaybg's fill covers the screen
# however it is turned.
if [ ! -f /usr/share/backgrounds/cascadia/stars.png ]; then
    python3 - <<'STARS'
import cairo, math, random
S = 1024
r = random.Random(0x5ca5)
im = cairo.ImageSurface(cairo.FORMAT_RGB24, S, S)
c = cairo.Context(im)
c.set_source_rgb(0.016, 0.020, 0.031)
c.paint()
for i in range(1500):
    x, y = r.random() * S, r.random() * S
    m = r.random() ** 4.5
    rad = 0.3 + m * 1.5
    a = 0.18 + 0.82 * min(1, m * 1.4 + r.random() * 0.45)
    t = r.random()
    col = (0.80, 0.88, 1.0) if t < 0.18 else (1.0, 0.93, 0.80) if t < 0.28 else (1.0, 1.0, 1.0)
    if m > 0.75:
        g = cairo.RadialGradient(x, y, 0, x, y, rad * 4.5)
        g.add_color_stop_rgba(0, col[0], col[1], col[2], 0.16 * a)
        g.add_color_stop_rgba(1, col[0], col[1], col[2], 0)
        c.set_source(g)
        c.arc(x, y, rad * 4.5, 0, 2 * math.pi)
        c.fill()
    c.set_source_rgba(col[0], col[1], col[2], a)
    c.arc(x, y, rad, 0, 2 * math.pi)
    c.fill()
im.write_to_png("/usr/share/backgrounds/cascadia/stars.png")
STARS
fi

# --- commands --------------------------------------------------------------
# The on-screen keyboard shown or hidden: wvkbd's own signal for it
cat > /usr/local/bin/kbd-toggle <<'END'
#!/bin/sh
socket=${WAYLAND_DISPLAY:-wayland-0}
case "$socket" in /*) ;; *) socket="${XDG_RUNTIME_DIR:?}/$socket" ;; esac
uid=$(id -u)
keyboard_pid() {
    for pid in $(pgrep -u "$uid" -x wvkbd-mobintl); do
        # The desktop may already have started its hidden keyboard.
        if tr '\0' '\n' <"/proc/$pid/environ" | awk -v target="$socket" '
            /^XDG_RUNTIME_DIR=/ { sub(/^XDG_RUNTIME_DIR=/, ""); dir = $0 }
            /^WAYLAND_DISPLAY=/ { sub(/^WAYLAND_DISPLAY=/, ""); name = $0 }
            END {
                if (name == "") name = "wayland-0"
                if (name !~ /^\//) name = dir "/" name
                exit (name != target)
            }
        '; then
            echo "$pid"
            return 0
        fi
    done
    return 1
}
# Keep the launch lock through exec, so simultaneous requests share one keyboard.
exec 9>"$socket.kbd-toggle.lock"
if flock -n 9 && ! keyboard_pid >/dev/null; then
    exec wvkbd-mobintl "$@" -H 300 -L 220 >/tmp/wvkbd.log 2>&1
fi
# Desktop autostart only ensures a keyboard exists. A panel tap toggles it.
[ "${1-}" = --hidden ] && exit 0
# An early SIGRTMIN terminates wvkbd before it opens its signal descriptor.
for attempt in $(seq 1 100); do
    if pid=$(keyboard_pid) && grep -qs '^sigmask:' /proc/"$pid"/fdinfo/*; then
        kill -RTMIN "$pid"
        exit $?
    fi
    sleep 0.05
done
echo "kbd-toggle: keyboard did not become ready" >&2
exit 1
END
chmod 755 /usr/local/bin/kbd-toggle

# Keep Cancel first so accepting the default leaves the session running.
cat > /usr/local/bin/shutdown-menu <<'END'
#!/bin/sh
choice=$(printf '%s\n' 'Cancel' 'Shut Down' |
    fuzzel --dmenu --index --lines 2 --prompt 'Turn off iPad?  ') || exit 0
[ "$choice" = 1 ] || exit 0
poweroff || {
    printf 'OK\n' | fuzzel --dmenu --lines 1 --prompt 'Could not shut down  ' >/dev/null
    exit 1
}
END
chmod 755 /usr/local/bin/shutdown-menu

# Wi-Fi from the panel: the networks in range in a menu (fuzzel), the
# password asked for when the network wants one; `wifi` does the joining
cat > /usr/local/bin/wifi-menu <<'END'
#!/bin/sh
# wifi-menu -- Wi-Fi from the panel (waybar's Wi-Fi icon, or the desktop's
# menu): the networks in range, strongest first, the one joined ticked.  A
# network asks for its password only the first time: `wifi` remembers it.
pkill -x fuzzel && exit 0
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin
NETS=/etc/wifi/networks
TAB=$(printf '\t')
hexof() { printf '%s' "$1" | od -An -tx1 | tr -d ' \n'; }
# a line while something takes its time, gone when it is done
busy() { fuzzel --dmenu --prompt-only "$1" </dev/null >/dev/null 2>&1 & BUSY=$!; }
unbusy() { kill "$BUSY" 2>/dev/null; wait "$BUSY" 2>/dev/null; }
say() { printf 'OK\n' | fuzzel --dmenu --lines 1 --prompt "$1  " >/dev/null 2>&1; }
cur=$(iw dev wlan0 link 2>/dev/null | sed -n 's/^[[:space:]]*SSID: //p')
busy "Looking for networks…"
# wifi scan: "-48 dBm  2437 MHz  WPA2  name", strongest first; one line a name
list=$(wifi scan 2>/dev/null | awk -v OFS='\t' '
    { sig = $1; sec = $5; ssid = $0
      sub(/^ *-?[0-9]+ dBm +[0-9]+ MHz +[^ ]+ +/, "", ssid)
      if (ssid == "(hidden)" || ssid == "" || seen[ssid]++) next
      print sig, sec, ssid }')
unbusy
[ -n "$list" ] || { say "No networks in range"; exit 0; }
menu=$(printf '%s\n' "$list" | while IFS="$TAB" read -r sig sec ssid; do
    # the bars all four wide (a low one where the signal is not)
    if   [ "$sig" -ge -55 ]; then b="▂▄▆█"
    elif [ "$sig" -ge -67 ]; then b="▂▄▆▁"
    elif [ "$sig" -ge -78 ]; then b="▂▄▁▁"
    else b="▂▁▁▁"; fi
    lock=""; [ "$sec" != open ] && lock="  · $sec"
    [ "$ssid" = "$cur" ] && lock="$lock  · connected"
    printf '%s   %s%s\n' "$b" "$ssid" "$lock"
done)
[ -n "$cur" ] && menu=$(printf '%s\nDisconnect from %s' "$menu" "$cur")
i=$(printf '%s\n' "$menu" | fuzzel --dmenu --index --minimal-lines --lines 10 --width 30 --prompt "Wi-Fi  ") || exit 0
[ "$i" -ge 0 ] 2>/dev/null || exit 0
n=$(printf '%s\n' "$list" | wc -l)
if [ "$i" -ge "$n" ]; then
    busy "Disconnecting…"; wifi down >/tmp/wifi-menu.log 2>&1; unbusy; exit 0
fi
line=$(printf '%s\n' "$list" | sed -n "$((i + 1))p")
sec=$(printf '%s' "$line" | cut -f2)
ssid=$(printf '%s' "$line" | cut -f3-)
[ "$ssid" = "$cur" ] && exit 0
pass=
if [ "$sec" != open ] && [ ! -f "$NETS/$(hexof "$ssid").conf" ]; then
    pkill -USR2 -x wvkbd-mobintl            # the keyboard up for it
    pass=$(fuzzel --dmenu --password --prompt-only "Password for $ssid:  " </dev/null)
    pkill -USR1 -x wvkbd-mobintl
    [ -n "$pass" ] || exit 0
fi
busy "Joining $ssid…"
if [ -n "$pass" ]; then wifi connect "$ssid" "$pass"; else wifi connect "$ssid"; fi >/tmp/wifi-menu.log 2>&1
r=$?
unbusy
[ $r = 0 ] || say "Could not join $ssid"
END
chmod 755 /usr/local/bin/wifi-menu

# Bluetooth from the panel: on and off, the paired devices connected or
# not, new ones found and paired; `bluetooth` does the work
cat > /usr/local/bin/bt-menu <<'END'
#!/bin/sh
# bt-menu -- Bluetooth from the panel (waybar's Bluetooth icon, or the
# desktop's menu): on and off, the paired devices (a tap connects or
# disconnects), new ones looked for and paired.
pkill -x fuzzel && exit 0
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin
TAB=$(printf '\t')
busy() { fuzzel --dmenu --prompt-only "$1" </dev/null >/dev/null 2>&1 & BUSY=$!; }
unbusy() { kill "$BUSY" 2>/dev/null; wait "$BUSY" 2>/dev/null; }
say() { printf 'OK\n' | fuzzel --dmenu --lines 1 --prompt "$1  " >/dev/null 2>&1; }
pick() { fuzzel --dmenu --index --minimal-lines --lines 10 --width 30 --prompt "Bluetooth  "; }
ctl() { timeout 6 bluetoothctl "$@" 2>/dev/null; }
connected() { ctl info "$1" | grep -q "Connected: yes"; }
if ! pidof bluetoothd >/dev/null; then
    printf 'Turn Bluetooth on\n' | pick >/dev/null || exit 0
    busy "Starting Bluetooth…"; bluetooth on >/tmp/bt-menu.log 2>&1; unbusy
    exec "$0"
fi
paired=$(ctl devices Paired | awk -v OFS='\t' '$1 == "Device" { a = $2; $1 = $2 = ""; sub(/^ +/, ""); print a, $0 }')
menu=$(printf '%s\n' "$paired" | while IFS="$TAB" read -r a name; do
    [ -n "$a" ] || continue
    if connected "$a"; then printf '● %s  · connected\n' "$name"; else printf '○ %s\n' "$name"; fi
done)
np=0; [ -n "$menu" ] && np=$(printf '%s\n' "$menu" | wc -l)
i=$({ [ -n "$menu" ] && printf '%s\n' "$menu"; printf 'Look for new devices\nTurn Bluetooth off\n'; } | pick) || exit 0
[ "$i" -ge 0 ] 2>/dev/null || exit 0
if [ "$i" -lt "$np" ]; then
    a=$(printf '%s\n' "$paired" | sed -n "$((i + 1))p" | cut -f1)
    if connected "$a"; then
        busy "Disconnecting…"; bluetooth disconnect "$a" >/tmp/bt-menu.log 2>&1; unbusy
    else
        busy "Connecting…"; bluetooth connect "$a" >/tmp/bt-menu.log 2>&1; r=$?; unbusy
        [ $r = 0 ] || say "Could not connect"
    fi
elif [ "$i" -eq "$np" ]; then
    busy "Looking for devices (yours in its pairing mode)…"
    found=$(bluetooth scan 8 2>/dev/null | awk '$1 ~ /^([0-9A-F][0-9A-F]:){5}[0-9A-F][0-9A-F]$/')
    unbusy
    [ -n "$found" ] || { say "Nothing found"; exit 0; }
    j=$(printf '%s\n' "$found" | awk '{ a = $1; $1 = ""; sub(/^ +/, ""); print $0 "  · " a }' | pick) || exit 0
    a=$(printf '%s\n' "$found" | sed -n "$((j + 1))p" | cut -d' ' -f1)
    busy "Pairing…"; bluetooth pair "$a" >/tmp/bt-menu.log 2>&1; r=$?; unbusy
    [ $r = 0 ] || say "Pairing failed"
else
    busy "Turning Bluetooth off…"; bluetooth off >/tmp/bt-menu.log 2>&1; unbusy
fi
END
chmod 755 /usr/local/bin/bt-menu

cat > /usr/local/bin/desktop-labwc <<'END'
#!/bin/sh
# Start the Wayland desktop (labwc) on the glass, in the background, from
# the glass shell or ssh.  Log: /tmp/labwc.log.
if pidof labwc >/dev/null; then echo "labwc is already running"; exit 1; fi
# the console's on-screen keyboard: its arguments, as stage 2 started it,
# for when the session ends (a root's first boot into the desktop may come
# before stage 2 wrote them)
[ -s /run/fbkeyboard.args ] || {
    for n in /sys/class/input/event*; do
        [ "$(cat "$n/device/name" 2>/dev/null)" = "S5L8940X Capacitive TouchScreen" ] &&
            echo "-d /dev/input/${n##*/} -f /usr/share/fonts/dejavu/DejaVuSans.ttf" > /run/fbkeyboard.args && break
    done
}
# fbkeyboard draws straight onto the framebuffer and would paint over it
pkill -x fbkeyboard 2>/dev/null
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export XDG_RUNTIME_DIR=/tmp/xdg-$(id -u)
mkdir -p -m 700 "$XDG_RUNTIME_DIR"
# the system bus, for the programs that want it (as desktop does for XFCE)
# Older boot images lack the shared starter.
if command -v cascadia-system-bus >/dev/null; then
    cascadia-system-bus || echo "note: starting without the system bus" >&2
elif ! timeout 3 dbus-send --system --type=method_call --print-reply --reply-timeout=2000 \
        --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.ListNames >/dev/null 2>&1; then
    if [ ! -e /run/dbus/dbus.pid ] && [ ! -e /run/dbus/system_bus_socket ]; then
        mkdir -p /run/dbus && dbus-uuidgen --ensure && dbus-daemon --system
    else
        echo "note: the system bus is not answering; starting without it" >&2
    fi
fi
# seatd hands labwc the GPU and the input devices (and the console's VT)
if ! pidof seatd >/dev/null; then
    rm -f /run/seatd.sock
    seatd -g seat >/tmp/seatd.log 2>&1 &
    n=0; while [ ! -S /run/seatd.sock ] && [ $n -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
fi
export LIBSEAT_BACKEND=seatd
# the way out from the glass (stage 2 starts it; an image from before it
# did not)
if [ -x /usr/local/bin/task-killer ] && ! pidof task-killer >/dev/null; then
    setsid /usr/local/bin/task-killer >/tmp/task-killer.log 2>&1 </dev/null &
fi
# When the session ends the text console is back, with fbkeyboard as stage
# 2 started it.  setsid: the session outlives the ssh it was started from.
setsid sh -c '
    dbus-run-session labwc >/tmp/labwc.log 2>&1 </dev/null
    if [ -s /run/fbkeyboard.args ] && ! pidof fbkeyboard >/dev/null; then
        exec fbkeyboard $(cat /run/fbkeyboard.args) >/tmp/fbkeyboard.log 2>&1 </dev/null
    fi
' </dev/null >/dev/null 2>&1 &
echo "labwc is starting -- a few seconds (log: /tmp/labwc.log)"
END
chmod 755 /usr/local/bin/desktop-labwc

# --- tablet widgets daemon (brightness, battery/power, home widgets) ---------
cat > /usr/local/bin/cascadia-widgets <<'CASCADIA_WIDGETS_EOF'
#!/usr/bin/env python3
"""
Cascadia Tablet Widgets Daemon
Single lightweight GTK3 + GtkLayerShell process providing:
  1. Home Screen Clock Widget (Layer.BOTTOM, toggleable)
  2. Home Screen Resource Monitor Widget (Layer.BOTTOM, toggleable)
  3. Instant Widgets Toggle Menu Dropdown (FIFO command: "widgets")
  4. Instant Battery & Power Dropdown (FIFO command: "battery")
  5. Instant Brightness Slider Dropdown (FIFO command: "brightness")
"""
import os
import re
import sys
import json
import time
import fcntl
import socket
import struct
import signal
import threading
import subprocess

import gi
gi.require_version("Gtk", "3.0")
gi.require_version("GtkLayerShell", "0.1")
from gi.repository import Gtk, Gdk, GLib, Gio, GtkLayerShell

PIDFILE = "/tmp/cascadia-widgets.pid"
CTLFILE = "/tmp/cascadia-widgets.ctl"
CFGFILE = "/root/.config/cascadia-widgets.json"
BAT = "/sys/class/power_supply/battery"
import glob
def _find_bl():
    p = "/sys/class/backlight/apple-pmu-wled"
    if os.path.isdir(p): return p
    d = sorted(glob.glob("/sys/class/backlight/*"))
    return d[0] if d else p
BL = _find_bl()
ECO_STATE = "/tmp/cascadia-eco-prev-br"

with open(PIDFILE, "w") as f:
    f.write(str(os.getpid()))


def cleanup(*_):
    for p in (PIDFILE, CTLFILE):
        try:
            if os.path.exists(p):
                os.remove(p)
        except Exception:
            pass
    Gtk.main_quit()


def load_cfg():
    defaults = {
        "clock": True,
        "monitor": True,
        "clock_pos": [16, 16],
        "monitor_pos": [542, 16],
    }
    try:
        with open(CFGFILE) as f:
            data = json.load(f)
            for k in ("clock", "monitor"):
                if k in data:
                    defaults[k] = bool(data[k])
            for k in ("clock_pos", "monitor_pos"):
                if k in data and isinstance(data[k], list) and len(data[k]) == 2:
                    defaults[k] = [int(data[k][0]), int(data[k][1])]
    except Exception:
        pass
    return defaults


def save_cfg(cfg):
    try:
        os.makedirs(os.path.dirname(CFGFILE), exist_ok=True)
        with open(CFGFILE, "w") as f:
            json.dump(cfg, f)
    except Exception:
        pass


def rd(path, default=""):
    try:
        with open(path) as f:
            return f.read().strip()
    except Exception:
        return default


def get_iface_ip(ifname="wlan0"):
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        res = fcntl.ioctl(
            s.fileno(),
            0x8915,
            struct.pack("256s", ifname[:15].encode("utf-8")),
        )
        s.close()
        return socket.inet_ntoa(res[20:24])
    except Exception:
        return "offline"


def get_uptime_str():
    try:
        secs = int(float(rd("/proc/uptime", "0").split()[0]))
        h, rem = divmod(secs, 3600)
        m, _ = divmod(rem, 60)
        return f"up {h}h {m}m" if h > 0 else f"up {m}m"
    except Exception:
        return ""


def get_mem_info():
    total = avail = 0
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    total = int(line.split()[1]) // 1024
                elif line.startswith("MemAvailable:"):
                    avail = int(line.split()[1]) // 1024
                if total and avail:
                    break
    except Exception:
        pass
    used = max(0, total - avail)
    frac = (used / total) if total else 0.0
    return used, total, frac


def get_disk_info():
    try:
        st = os.statvfs("/")
        total = st.f_blocks * st.f_frsize
        free = st.f_bavail * st.f_frsize
        used = max(0, total - free)
        frac = (used / total) if total else 0.0
        return used / (1024 ** 3), total / (1024 ** 3), frac
    except Exception:
        return 0.0, 0.0, 0.0


def get_temp_c():
    raw = rd("/sys/class/thermal/thermal_zone0/temp", "")
    if raw:
        try:
            return int(raw) / 1000.0
        except Exception:
            pass
    raw = rd(f"{BAT}/temp", "")
    if raw:
        try:
            return int(raw) / 10.0
        except Exception:
            pass
    return 0.0


def read_bat_fast():
    kv = {}
    for line in rd(f"{BAT}/uevent", "").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            kv[k] = v

    def get_int(key, file_fallback, default=0):
        val = kv.get(key)
        if val is None:
            val = rd(f"{BAT}/{file_fallback}", str(default))
        try:
            return int(val)
        except Exception:
            return default

    cap = get_int("POWER_SUPPLY_CAPACITY", "capacity", 0)
    status = kv.get("POWER_SUPPLY_STATUS") or rd(f"{BAT}/status", "Unknown")
    curr_ua = get_int("POWER_SUPPLY_CURRENT_NOW", "current_now", 0)
    volt_uv = get_int("POWER_SUPPLY_VOLTAGE_NOW", "voltage_now", 0)
    temp_c = get_int("POWER_SUPPLY_TEMP", "temp", 0) / 10.0
    full = get_int("POWER_SUPPLY_CHARGE_FULL", "charge_full", 1)
    design = get_int("POWER_SUPPLY_CHARGE_FULL_DESIGN", "charge_full_design", 1)
    cycles = get_int("POWER_SUPPLY_CYCLE_COUNT", "cycle_count", 0)
    watts = (curr_ua / 1e6) * (volt_uv / 1e6)
    health = round(full * 100 / max(1, design))
    return cap, status, curr_ua / 1000.0, volt_uv / 1e6, watts, temp_c, health, cycles


CPU1_ONLINE = "/sys/devices/system/cpu/cpu1/online"


def set_cpu1_online(on):
    try:
        if os.path.exists(CPU1_ONLINE):
            with open(CPU1_ONLINE, "w") as f:
                f.write("1" if on else "0")
    except Exception:
        pass


def get_online_cores():
    try:
        s = rd("/sys/devices/system/cpu/online", "0-1")
        return 2 if "1" in s else 1
    except Exception:
        return 2


def wifi_ps_on():
    try:
        out = subprocess.check_output(
            ["iw", "dev", "wlan0", "get", "power_save"],
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=1,
        )
        return "on" in out.lower()
    except Exception:
        return False


MAX_BR = int(rd(f"{BL}/max_brightness", "2047") or "2047")


def get_br_pct():
    cur = int(rd(f"{BL}/brightness", str(MAX_BR // 2)) or "1")
    return max(5, min(100, round(cur * 100 / MAX_BR)))


def set_br_pct(pct):
    pct = max(5, min(100, int(round(pct))))
    val = max(1, min(MAX_BR, int(round(pct * MAX_BR / 100))))
    try:
        with open(f"{BL}/brightness", "w") as f:
            f.write(str(val))
    except Exception:
        pass


def detect_mixer_controls():
    try:
        out = subprocess.check_output(["amixer", "scontrols"], text=True, stderr=subprocess.DEVNULL, timeout=1)
        ctrls = re.findall(r"Simple mixer control '([^']+)'", out)
        speakers = [c for c in ctrls if "Speaker" in c]
        if speakers:
            return speakers
        for preferred in ("Master", "PCM", "Headphone"):
            if preferred in ctrls:
                return [preferred]
        return ctrls[:2]
    except Exception:
        return ["Left Speaker", "Right Speaker"]


MIXER_CONTROLS = detect_mixer_controls()


def read_vol_pct():
    if not MIXER_CONTROLS:
        return 50
    try:
        out = subprocess.check_output(
            ["amixer", "sget", MIXER_CONTROLS[0]],
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=1,
        )
        m = re.search(r"\[(\d+)%\]", out)
        if m:
            return max(0, min(100, int(m.group(1))))
    except Exception:
        pass
    return 50


def write_vol_pct(pct):
    pct = max(0, min(100, int(round(pct))))
    for ctrl in MIXER_CONTROLS:
        try:
            subprocess.run(
                ["amixer", "-q", "sset", ctrl, f"{pct}%"],
                stderr=subprocess.DEVNULL,
                timeout=1,
            )
        except Exception:
            pass


CSS = b"""
window.popup {
    background-color: rgba(31, 35, 41, 0.96);
    color: #ffffff;
    border: 1px solid #454d59;
    border-radius: 14px;
}
window.desktop-card {
    background-color: rgba(18, 22, 28, 0.72);
    color: #ffffff;
    border: 1px solid rgba(255, 255, 255, 0.14);
    border-radius: 16px;
}
window.desktop-card.dragging {
    background-color: rgba(24, 30, 40, 0.88);
    border: 2px solid #7cc4ff;
}
window.arrange-overlay {
    background-color: rgba(0, 0, 0, 0.01);
}
window.vol-osd {
    background-color: rgba(31, 35, 41, 0.96);
    color: #ffffff;
    border: 1px solid #454d59;
    border-radius: 18px;
}
scale.vol-scale trough {
    min-width: 14px;
    border-radius: 7px;
    background-color: #363c46;
}
scale.vol-scale highlight {
    min-width: 14px;
    border-radius: 7px;
    background-color: #7cc4ff;
}
scale.vol-scale slider {
    min-width: 24px;
    min-height: 24px;
    border-radius: 12px;
    background-color: #ffffff;
}
button.vol-icon {
    background: #2e343d;
    border: none;
    border-radius: 10px;
    padding: 5px;
    font-size: 15px;
}
button.vol-icon:active {
    background: #7cc4ff;
    color: #111111;
}
.arrange-banner {
    background-color: rgba(24, 30, 40, 0.94);
    border: 1px solid #7cc4ff;
    border-radius: 20px;
    padding: 8px 16px;
}
label { color: #ffffff; font-size: 14px; }
.title { font-size: 14px; font-weight: bold; }
.card-title { font-size: 13px; font-weight: bold; }
.clock-time { font-size: 40px; font-weight: bold; color: #ffffff; }
.clock-date { font-size: 13px; color: #c8d2df; }
.sub { color: #b8c0cc; font-size: 11px; }
.stat-name { color: #c8d2df; font-size: 11px; font-weight: bold; }
.stat-val { color: #ffffff; font-size: 11px; }
progressbar trough {
    min-height: 5px;
    border-radius: 3px;
    background-color: rgba(255, 255, 255, 0.14);
}
progressbar progress {
    min-height: 5px;
    border-radius: 3px;
    background-color: #7cc4ff;
}
progressbar.ram progress { background-color: #7ee787; }
progressbar.disk progress { background-color: #d2a8ff; }
scale trough { min-height: 16px; border-radius: 8px; background: #363c46; }
scale highlight { min-height: 16px; border-radius: 8px; background: #7cc4ff; }
scale slider { min-width: 30px; min-height: 30px; border-radius: 15px; background: #ffffff; }
button { background: #2e343d; color: #ffffff; border-radius: 8px; padding: 7px 12px; font-size: 14px; }
button:active { background: #7cc4ff; color: #111111; }
.danger { background: #4a262a; }
switch { background: #363c46; border-radius: 14px; }
switch:checked { background: #7cc4ff; }
"""


def get_screen_bounds():
    try:
        disp = Gdk.Display.get_default()
        mon = disp.get_primary_monitor() or disp.get_monitor(0)
        geo = mon.get_geometry()
        return geo.width, geo.height
    except Exception:
        return 768, 1024


class DraggableDesktopCard:
    """GtkLayerShell.Layer.BOTTOM widget positioned in exact global screen coords."""

    def setup_card(self, title, width, height, border, cfg, pos_key, default_pos, on_long_press=None):
        self.cfg = cfg
        self.pos_key = pos_key
        self.default_pos = default_pos
        self._card_w = width
        self._card_h = height

        self.win = Gtk.Window(title=title)
        self.win.get_style_context().add_class("desktop-card")
        GtkLayerShell.init_for_window(self.win)
        GtkLayerShell.set_layer(self.win, GtkLayerShell.Layer.BOTTOM)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.TOP, True)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.LEFT, True)
        GtkLayerShell.set_keyboard_mode(self.win, GtkLayerShell.KeyboardMode.NONE)

        self.win.set_decorated(False)
        self.win.set_resizable(False)
        self.win.set_default_size(width, height)
        self.win.set_border_width(border)
        self.win.add_events(
            Gdk.EventMask.BUTTON_PRESS_MASK
            | Gdk.EventMask.BUTTON_RELEASE_MASK
            | Gdk.EventMask.TOUCH_MASK
        )

        pos = cfg.get(pos_key, default_pos)
        self.x, self.y = int(pos[0]), int(pos[1])
        self._apply_pos(clamp=True)

        if on_long_press:
            self._lp = Gtk.GestureLongPress.new(self.win)
            self._lp.connect("pressed", lambda *_: on_long_press())

    def get_rect(self):
        alloc = self.win.get_allocation()
        w = alloc.width if alloc.width > 10 else self._card_w
        h = alloc.height if alloc.height > 10 else self._card_h
        return self.x, self.y, w, h

    def set_highlight(self, on):
        ctx = self.win.get_style_context()
        if on:
            ctx.add_class("dragging")
        else:
            ctx.remove_class("dragging")

    def move_to(self, x, y):
        self.x, self.y = int(x), int(y)
        self._apply_pos(clamp=True)

    def save_pos(self):
        self.cfg[self.pos_key] = [int(self.x), int(self.y)]
        save_cfg(self.cfg)

    def _apply_pos(self, clamp=True):
        if clamp:
            sw, sh = get_screen_bounds()
            _, _, w, h = self.get_rect()
            self.x = max(6, min(sw - w - 6, self.x))
            self.y = max(6, min(sh - h - 52, self.y))
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.LEFT, int(self.x))
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.TOP, int(self.y))

    def reset_pos(self, x, y):
        self.move_to(x, y)
        self.save_pos()


class ArrangeOverlay:
    """
    Stationary full-screen transparent overlay for 1:1 exact touch dragging.
    Because this surface never moves, touch coordinates are exact global screen coords.
    """

    def __init__(self, widgets):
        self.widgets = widgets
        self.active = False
        self._target = None
        self._grab_dx = 0
        self._grab_dy = 0

        self.win = Gtk.Window(title="Arrange Widgets")
        self.win.get_style_context().add_class("arrange-overlay")
        screen = self.win.get_screen()
        visual = screen.get_rgba_visual()
        if visual:
            self.win.set_visual(visual)
        self.win.set_app_paintable(True)

        GtkLayerShell.init_for_window(self.win)
        GtkLayerShell.set_layer(self.win, GtkLayerShell.Layer.OVERLAY)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.TOP, True)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.BOTTOM, True)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.LEFT, True)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.RIGHT, True)
        GtkLayerShell.set_keyboard_mode(self.win, GtkLayerShell.KeyboardMode.ON_DEMAND)

        self.win.set_decorated(False)
        self.win.add_events(
            Gdk.EventMask.BUTTON_PRESS_MASK
            | Gdk.EventMask.BUTTON_RELEASE_MASK
            | Gdk.EventMask.POINTER_MOTION_MASK
            | Gdk.EventMask.TOUCH_MASK
        )

        # Top-center "Done" pill
        overlay_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        self.win.add(overlay_box)

        banner = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=12)
        banner.get_style_context().add_class("arrange-banner")
        banner.set_halign(Gtk.Align.CENTER)
        banner.set_margin_top(14)
        lbl = Gtk.Label(label="Drag widgets to move")
        lbl.get_style_context().add_class("title")
        done_btn = Gtk.Button(label="Done")
        done_btn.connect("clicked", lambda *_: self.stop())
        banner.pack_start(lbl, False, False, 0)
        banner.pack_start(done_btn, False, False, 0)
        overlay_box.pack_start(banner, False, False, 0)

        self._drag = Gtk.GestureDrag.new(self.win)
        self._drag.set_touch_only(False)
        self._drag.connect("drag-begin", self._on_begin)
        self._drag.connect("drag-update", self._on_update)
        self._drag.connect("drag-end", self._on_end)

    def _hit_widget(self, x, y):
        for w in self.widgets:
            if not getattr(w, "enabled", False):
                continue
            wx, wy, ww, wh = w.get_rect()
            if (wx - 12) <= x <= (wx + ww + 12) and (wy - 12) <= y <= (wy + wh + 12):
                return w
        return None

    def _on_begin(self, _g, sx, sy):
        w = self._hit_widget(sx, sy)
        self._target = w
        if w is not None:
            self._start_x = sx
            self._start_y = sy
            self._orig_wx = w.x
            self._orig_wy = w.y

    def _on_update(self, _g, ox, oy):
        if self._target is None:
            return
        self._target.move_to(self._orig_wx + ox, self._orig_wy + oy)

    def _on_end(self, _g, _ox, _oy):
        if self._target is not None:
            self._target.save_pos()
            self._target = None

    def start(self):
        if self.active:
            return
        self.active = True
        for w in self.widgets:
            if getattr(w, "enabled", False):
                w.set_highlight(True)
        self.win.show_all()
        self.win.present()

    def stop(self):
        if not self.active:
            return
        self.active = False
        self._target = None
        for w in self.widgets:
            w.set_highlight(False)
        self.win.hide()


class VolumeOSD:
    """iPad-style vertical right-edge Volume HUD with touch-slider control."""

    def __init__(self):
        self.vol = read_vol_pct()
        self.prev_vol = self.vol if self.vol > 0 else 50
        self._hide_id = None
        self._updating = False
        self._last_hw = 0.0

        self.win = Gtk.Window(title="Volume")
        self.win.get_style_context().add_class("vol-osd")
        GtkLayerShell.init_for_window(self.win)
        GtkLayerShell.set_layer(self.win, GtkLayerShell.Layer.OVERLAY)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.RIGHT, True)
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.RIGHT, 14)
        GtkLayerShell.set_keyboard_mode(self.win, GtkLayerShell.KeyboardMode.NONE)

        self.win.set_decorated(False)
        self.win.set_resizable(False)
        self.win.set_default_size(62, 220)
        self.win.set_border_width(10)

        vbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        self.win.add(vbox)

        self.pct_lbl = Gtk.Label(label=f"{self.vol}%")
        self.pct_lbl.get_style_context().add_class("sub")
        vbox.pack_start(self.pct_lbl, False, False, 0)

        self.scale = Gtk.Scale.new_with_range(Gtk.Orientation.VERTICAL, 0, 100, 1)
        self.scale.set_inverted(True)
        self.scale.set_draw_value(False)
        self.scale.set_vexpand(True)
        self.scale.get_style_context().add_class("vol-scale")
        self.scale.set_value(self.vol)
        self.scale.connect("value-changed", self._on_slider_change)
        vbox.pack_start(self.scale, True, True, 0)

        self.icon_btn = Gtk.Button(label="\uf028")
        self.icon_btn.get_style_context().add_class("vol-icon")
        self.icon_btn.connect("clicked", lambda *_: self.toggle_mute())
        vbox.pack_end(self.icon_btn, False, False, 0)

    def _update_labels(self):
        if self.vol == 0:
            self.icon_btn.set_label("\uf6a9")
            self.pct_lbl.set_text("0%")
        elif self.vol < 40:
            self.icon_btn.set_label("\uf027")
            self.pct_lbl.set_text(f"{self.vol}%")
        else:
            self.icon_btn.set_label("\uf028")
            self.pct_lbl.set_text(f"{self.vol}%")

    def _schedule_hide(self, ms=2200):
        if self._hide_id is not None:
            GLib.source_remove(self._hide_id)
        self._hide_id = GLib.timeout_add(ms, self._auto_hide)

    def _on_slider_change(self, s):
        if self._updating:
            return
        v = max(0, min(100, int(round(s.get_value()))))
        self.vol = v
        if v > 0:
            self.prev_vol = v
        self._update_labels()
        self._schedule_hide(2400)
        now = time.monotonic()
        if now - self._last_hw >= 0.06:
            self._last_hw = now
            threading.Thread(target=write_vol_pct, args=(v,), daemon=True).start()

    def show_level(self, pct):
        """Display HUD for an externally set volume level (e.g. from p105-keys)."""
        self.vol = max(0, min(100, int(round(pct))))
        if self.vol > 0:
            self.prev_vol = self.vol
        self._updating = True
        self.scale.set_value(self.vol)
        self._updating = False
        self._update_labels()
        self.win.show_all()
        self._schedule_hide(2200)

    def _apply_ui_and_hw(self, new_vol):
        self.show_level(new_vol)
        target = self.vol
        threading.Thread(target=write_vol_pct, args=(target,), daemon=True).start()

    def _auto_hide(self):
        self.win.hide()
        self._hide_id = None
        return False

    def step(self, delta):
        nxt = max(0, min(100, ((self.vol + delta + 2) // 5) * 5))
        if nxt == self.vol:
            nxt = max(0, min(100, self.vol + delta))
        if nxt > 0:
            self.prev_vol = nxt
        self._apply_ui_and_hw(nxt)

    def toggle_mute(self):
        if self.vol > 0:
            self.prev_vol = self.vol
            self._apply_ui_and_hw(0)
        else:
            self._apply_ui_and_hw(self.prev_vol or 50)


class ClockWidget(DraggableDesktopCard):
    def __init__(self, cfg, on_long_press=None):
        self.enabled = False
        self._timer_id = None

        self.setup_card("Cascadia Clock", 195, 96, 12, cfg, "clock_pos", [16, 16], on_long_press)

        vbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=2)
        self.win.add(vbox)

        self.time_lbl = Gtk.Label(label="--:--")
        self.time_lbl.get_style_context().add_class("clock-time")
        self.time_lbl.set_xalign(0)
        self.date_lbl = Gtk.Label(label="")
        self.date_lbl.get_style_context().add_class("clock-date")
        self.date_lbl.set_xalign(0)

        vbox.pack_start(self.time_lbl, False, False, 0)
        vbox.pack_start(self.date_lbl, False, False, 0)

        self.set_enabled(cfg.get("clock", True))

    def refresh(self):
        self.time_lbl.set_text(time.strftime("%H:%M"))
        self.date_lbl.set_text(time.strftime("%a, %b %d"))
        return True

    def set_enabled(self, on):
        on = bool(on)
        if on == self.enabled:
            return
        self.enabled = on
        if on:
            self.refresh()
            self._apply_pos(clamp=True)
            self.win.show_all()
            if self._timer_id is None:
                self._timer_id = GLib.timeout_add_seconds(5, self.refresh)
        else:
            self.win.hide()
            if self._timer_id is not None:
                GLib.source_remove(self._timer_id)
                self._timer_id = None


class ResourceMonitorWidget(DraggableDesktopCard):
    def __init__(self, cfg, on_long_press=None):
        self.enabled = False
        self._timer_id = None
        self.prev_total = 0
        self.prev_idle = 0
        self.tick = 0

        sw, _ = get_screen_bounds()
        self.setup_card("Cascadia Monitor", 210, 125, 10, cfg, "monitor_pos", [sw - 226, 16], on_long_press)

        vbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=5)
        self.win.add(vbox)

        hdr = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        t = Gtk.Label(label="Cascadia Linux")
        t.get_style_context().add_class("card-title")
        t.set_xalign(0)
        self.up_lbl = Gtk.Label(label="")
        self.up_lbl.get_style_context().add_class("sub")
        hdr.pack_start(t, True, True, 0)
        hdr.pack_end(self.up_lbl, False, False, 0)
        vbox.pack_start(hdr, False, False, 0)

        self.cpu_val, self.cpu_bar = self._add_row(vbox, "CPU", "cpu")
        self.ram_val, self.ram_bar = self._add_row(vbox, "RAM", "ram")
        self.disk_val, self.disk_bar = self._add_row(vbox, "NAND", "disk")

        self.foot_lbl = Gtk.Label(label="")
        self.foot_lbl.get_style_context().add_class("sub")
        self.foot_lbl.set_xalign(0)
        vbox.pack_start(self.foot_lbl, False, False, 2)

        self._read_cpu_pct()
        self.set_enabled(cfg.get("monitor", True))

    def _add_row(self, parent, name, cls):
        row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        n = Gtk.Label(label=name)
        n.get_style_context().add_class("stat-name")
        n.set_xalign(0)
        v = Gtk.Label(label="--")
        v.get_style_context().add_class("stat-val")
        row.pack_start(n, True, True, 0)
        row.pack_end(v, False, False, 0)
        parent.pack_start(row, False, False, 0)

        bar = Gtk.ProgressBar()
        bar.get_style_context().add_class(cls)
        parent.pack_start(bar, False, False, 0)
        return v, bar

    def _read_cpu_pct(self):
        try:
            line = open("/proc/stat").readline()
            parts = [int(x) for x in line.split()[1:9]]
            idle = parts[3] + parts[4]
            total = sum(parts)
            dt = total - self.prev_total
            di = idle - self.prev_idle
            self.prev_total = total
            self.prev_idle = idle
            if dt <= 0:
                return 0.0
            return max(0.0, min(100.0, (dt - di) * 100.0 / dt))
        except Exception:
            return 0.0

    def refresh(self):
        cpu = self._read_cpu_pct()
        self.cpu_val.set_text(f"{cpu:.0f}%")
        self.cpu_bar.set_fraction(cpu / 100.0)

        used_m, tot_m, ram_f = get_mem_info()
        self.ram_val.set_text(f"{used_m} / {tot_m} MB")
        self.ram_bar.set_fraction(ram_f)

        if self.tick % 3 == 0:
            used_g, tot_g, disk_f = get_disk_info()
            self.disk_val.set_text(f"{used_g:.2f} / {tot_g:.1f} GB")
            self.disk_bar.set_fraction(disk_f)

            temp = get_temp_c()
            ip = get_iface_ip("wlan0")
            self.up_lbl.set_text(get_uptime_str())
            self.foot_lbl.set_text(f"{temp:.1f}°C · {ip}")

        self.tick += 1
        return True

    def set_enabled(self, on):
        on = bool(on)
        if on == self.enabled:
            return
        self.enabled = on
        if on:
            self.tick = 0
            self.refresh()
            self.win.show_all()
            if self._timer_id is None:
                self._timer_id = GLib.timeout_add_seconds(2, self.refresh)
        else:
            self.win.hide()
            if self._timer_id is not None:
                GLib.source_remove(self._timer_id)
                self._timer_id = None


class WidgetsMenuPopup:
    def __init__(self, cfg, clock_w, mon_w, arrange_cb, on_show_cb):
        self.cfg = cfg
        self.clock_w = clock_w
        self.mon_w = mon_w
        self.arrange_cb = arrange_cb
        self.on_show_cb = on_show_cb
        self.visible = False
        self._shown_at = 0.0

        self.win = Gtk.Window(title="Widgets")
        self.win.get_style_context().add_class("popup")
        GtkLayerShell.init_for_window(self.win)
        GtkLayerShell.set_layer(self.win, GtkLayerShell.Layer.OVERLAY)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.TOP, True)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.RIGHT, True)
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.TOP, 6)
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.RIGHT, 225)
        GtkLayerShell.set_keyboard_mode(self.win, GtkLayerShell.KeyboardMode.ON_DEMAND)

        self.win.set_decorated(False)
        self.win.set_resizable(False)
        self.win.set_default_size(255, 130)
        self.win.set_border_width(14)
        self.win.connect("delete-event", lambda *_: self.hide() or True)
        self.win.connect("focus-out-event", self._on_focus_out)

        vbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        self.win.add(vbox)

        top = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        lbl = Gtk.Label(label="Home Widgets")
        lbl.get_style_context().add_class("title")
        lbl.set_xalign(0)
        close_btn = Gtk.Button(label="✕")
        close_btn.connect("clicked", lambda *_: self.hide())
        top.pack_start(lbl, True, True, 0)
        top.pack_end(close_btn, False, False, 0)
        vbox.pack_start(top, False, False, 0)

        self._add_toggle(vbox, "Clock", "clock", self.clock_w)
        self._add_toggle(vbox, "Resource Monitor", "monitor", self.mon_w)

        btn_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        move_btn = Gtk.Button(label="Move Widgets")
        move_btn.connect("clicked", self._on_move)
        reset_btn = Gtk.Button(label="Reset")
        reset_btn.connect("clicked", self._on_reset)
        btn_row.pack_start(move_btn, True, True, 0)
        btn_row.pack_start(reset_btn, False, False, 0)
        vbox.pack_start(btn_row, False, False, 2)

    def _on_move(self, _btn):
        self.hide()
        self.arrange_cb()

    def _on_reset(self, _btn):
        sw, _ = get_screen_bounds()
        self.clock_w.reset_pos(16, 16)
        self.mon_w.reset_pos(sw - 226, 16)

    def _add_toggle(self, parent, title, key, widget_obj):
        row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=12)
        lbl = Gtk.Label(label=title)
        lbl.set_xalign(0)
        sw = Gtk.Switch()
        sw.set_active(bool(self.cfg.get(key, True)))
        sw.connect("notify::active", self._on_switch, key, widget_obj)
        row.pack_start(lbl, True, True, 0)
        row.pack_end(sw, False, False, 0)
        parent.pack_start(row, False, False, 0)

    def _on_switch(self, sw, _pspec, key, widget_obj):
        state = sw.get_active()
        self.cfg[key] = state
        widget_obj.set_enabled(state)
        save_cfg(self.cfg)

    def _on_focus_out(self, *_):
        if time.monotonic() - self._shown_at > 0.3:
            self.hide()

    def show(self):
        self.on_show_cb()
        self._shown_at = time.monotonic()
        self.win.show_all()
        self.win.present()
        self.visible = True

    def hide(self):
        if self.visible:
            self.win.hide()
            self.visible = False

    def toggle(self):
        if self.visible:
            self.hide()
        else:
            self.show()


class BrightnessPopup:
    def __init__(self, on_show_cb):
        self.on_show_cb = on_show_cb
        self.visible = False
        self._updating = False
        self._shown_at = 0.0

        self.win = Gtk.Window(title="Brightness")
        self.win.get_style_context().add_class("popup")
        GtkLayerShell.init_for_window(self.win)
        GtkLayerShell.set_layer(self.win, GtkLayerShell.Layer.OVERLAY)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.TOP, True)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.RIGHT, True)
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.TOP, 6)
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.RIGHT, 170)
        GtkLayerShell.set_keyboard_mode(self.win, GtkLayerShell.KeyboardMode.ON_DEMAND)

        self.win.set_decorated(False)
        self.win.set_resizable(False)
        self.win.set_default_size(340, 115)
        self.win.set_border_width(14)
        self.win.connect("delete-event", lambda *_: self.hide() or True)
        self.win.connect("focus-out-event", self._on_focus_out)

        vbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
        self.win.add(vbox)

        top = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        self.lbl = Gtk.Label(label="Brightness: --%")
        self.lbl.get_style_context().add_class("title")
        self.lbl.set_xalign(0)
        close_btn = Gtk.Button(label="✕")
        close_btn.connect("clicked", lambda *_: self.hide())
        top.pack_start(self.lbl, True, True, 0)
        top.pack_end(close_btn, False, False, 0)
        vbox.pack_start(top, False, False, 0)

        self.scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 5, 100, 1)
        self.scale.set_draw_value(False)
        self.scale.connect("value-changed", self._on_change)
        vbox.pack_start(self.scale, False, False, 0)

        presets = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        for p in (20, 45, 70, 100):
            b = Gtk.Button(label=f"{p}%")
            b.connect("clicked", lambda _, v=p: self.scale.set_value(v))
            presets.pack_start(b, True, True, 0)
        vbox.pack_start(presets, False, False, 0)

    def _on_change(self, s):
        if self._updating:
            return
        p = int(round(s.get_value()))
        self.lbl.set_text(f"Brightness: {p}%")
        set_br_pct(p)

    def _on_focus_out(self, *_):
        if time.monotonic() - self._shown_at > 0.3:
            self.hide()

    def show(self):
        self.on_show_cb()
        pct = get_br_pct()
        self._updating = True
        self.scale.set_value(pct)
        self.lbl.set_text(f"Brightness: {pct}%")
        self._updating = False
        self._shown_at = time.monotonic()
        self.win.show_all()
        self.win.present()
        self.visible = True

    def hide(self):
        if self.visible:
            self.win.hide()
            self.visible = False

    def toggle(self):
        if self.visible:
            self.hide()
        else:
            self.show()


class BatteryPopup:
    def __init__(self, on_show_cb):
        self.on_show_cb = on_show_cb
        self.visible = False
        self._timer_id = None
        self._fetching = False
        self._cached_ps = None
        self._shown_at = 0.0

        self.win = Gtk.Window(title="Battery")
        self.win.get_style_context().add_class("popup")
        GtkLayerShell.init_for_window(self.win)
        GtkLayerShell.set_layer(self.win, GtkLayerShell.Layer.OVERLAY)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.TOP, True)
        GtkLayerShell.set_anchor(self.win, GtkLayerShell.Edge.RIGHT, True)
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.TOP, 6)
        GtkLayerShell.set_margin(self.win, GtkLayerShell.Edge.RIGHT, 12)
        GtkLayerShell.set_keyboard_mode(self.win, GtkLayerShell.KeyboardMode.ON_DEMAND)

        self.win.set_decorated(False)
        self.win.set_resizable(False)
        self.win.set_default_size(360, 200)
        self.win.set_border_width(14)
        self.win.connect("delete-event", lambda *_: self.hide() or True)
        self.win.connect("focus-out-event", self._on_focus_out)

        vbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
        self.win.add(vbox)

        top = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        self.title_lbl = Gtk.Label(label="Battery")
        self.title_lbl.get_style_context().add_class("title")
        self.title_lbl.set_xalign(0)
        close_btn = Gtk.Button(label="✕")
        close_btn.connect("clicked", lambda *_: self.hide())
        top.pack_start(self.title_lbl, True, True, 0)
        top.pack_end(close_btn, False, False, 0)
        vbox.pack_start(top, False, False, 0)

        self.info_lbl = Gtk.Label(label="Reading battery...")
        self.info_lbl.set_xalign(0)
        self.health_lbl = Gtk.Label(label="")
        self.health_lbl.get_style_context().add_class("sub")
        self.health_lbl.set_xalign(0)
        vbox.pack_start(self.info_lbl, False, False, 0)
        vbox.pack_start(self.health_lbl, False, False, 0)

        self.eco_btn = Gtk.Button()
        self._sync_eco_label()
        self.eco_btn.connect("clicked", self._toggle_eco)
        vbox.pack_start(self.eco_btn, False, False, 0)

        actions = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        ios_btn = Gtk.Button(label="Reboot to iOS")
        ios_btn.connect("clicked", lambda *_: subprocess.Popen(["sh", "-c", "sync; reboot"]))
        off_btn = Gtk.Button(label="Power Off")
        off_btn.get_style_context().add_class("danger")
        off_btn.connect("clicked", lambda *_: subprocess.Popen(["sh", "-c", "sync; poweroff"]))
        actions.pack_start(ios_btn, True, True, 0)
        actions.pack_start(off_btn, True, True, 0)
        vbox.pack_start(actions, False, False, 0)

        self._refresh_async()

    def _sync_eco_label(self):
        if os.path.exists(ECO_STATE):
            self.eco_btn.set_label("Power Saver: ON (tap to disable)")
        else:
            self.eco_btn.set_label("Power Saver: OFF (tap to enable)")

    def _toggle_eco(self, _btn):
        if not os.path.exists(ECO_STATE):
            cur = rd(f"{BL}/brightness", str(MAX_BR // 2))
            open(ECO_STATE, "w").write(cur)
            set_cpu1_online(False)
            subprocess.Popen(["iw", "dev", "wlan0", "set", "power_save", "on"], stderr=subprocess.DEVNULL)
            open(f"{BL}/brightness", "w").write(str(max(1, int(MAX_BR * 0.25))))
            self._cached_ps = True
        else:
            prev = rd(ECO_STATE, str(int(MAX_BR * 0.6)))
            try:
                os.remove(ECO_STATE)
            except Exception:
                pass
            set_cpu1_online(True)
            subprocess.Popen(["iw", "dev", "wlan0", "set", "power_save", "off"], stderr=subprocess.DEVNULL)
            open(f"{BL}/brightness", "w").write(prev)
            self._cached_ps = False
        self._sync_eco_label()
        self._refresh_async()

    def _apply_stats(self, data):
        cap, status, ma, v, w, temp, health, cycles, ps, cores = data
        sign = "+" if w >= 0 else ""
        self.title_lbl.set_text(f"Battery: {cap}% ({status})")
        self.info_lbl.set_text(f"Power: {sign}{w:.2f} W ({ma:+.0f} mA @ {v:.2f} V) · {temp:.1f}°C")
        self.health_lbl.set_text(f"Health: {health}% · {cores}/2 cores · Wi-Fi save: {'ON' if ps else 'OFF'}")
        self._fetching = False
        return False

    def _refresh_async(self):
        if self._fetching:
            return True
        self._fetching = True

        def worker():
            cap, status, ma, v, w, temp, health, cycles = read_bat_fast()
            ps = wifi_ps_on() if self._cached_ps is None else self._cached_ps
            self._cached_ps = ps
            cores = get_online_cores()
            GLib.idle_add(self._apply_stats, (cap, status, ma, v, w, temp, health, cycles, ps, cores))

        threading.Thread(target=worker, daemon=True).start()
        return True

    def _on_focus_out(self, *_):
        if time.monotonic() - self._shown_at > 0.3:
            self.hide()

    def show(self):
        self.on_show_cb()
        self._sync_eco_label()
        self._shown_at = time.monotonic()
        self.win.show_all()
        self.win.present()
        self.visible = True
        self._cached_ps = None
        self._refresh_async()
        if self._timer_id is None:
            self._timer_id = GLib.timeout_add_seconds(3, self._refresh_async)

    def hide(self):
        if self.visible:
            self.win.hide()
            self.visible = False
        if self._timer_id is not None:
            GLib.source_remove(self._timer_id)
            self._timer_id = None

    def toggle(self):
        if self.visible:
            self.hide()
        else:
            self.show()


def main():
    provider = Gtk.CssProvider()
    provider.load_from_data(CSS)
    Gtk.StyleContext.add_provider_for_screen(
        Gdk.Screen.get_default(), provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
    )

    cfg = load_cfg()
    arrange = None

    def start_arrange():
        if arrange:
            hide_others(None)
            arrange.start()

    clock_w = ClockWidget(cfg, on_long_press=start_arrange)
    mon_w = ResourceMonitorWidget(cfg, on_long_press=start_arrange)
    arrange = ArrangeOverlay([clock_w, mon_w])
    vol_osd = VolumeOSD()

    popups = {}

    def hide_others(except_key):
        for k, p in popups.items():
            if k != except_key:
                p.hide()

    popups["battery"] = BatteryPopup(on_show_cb=lambda: hide_others("battery"))
    popups["brightness"] = BrightnessPopup(on_show_cb=lambda: hide_others("brightness"))
    popups["widgets"] = WidgetsMenuPopup(cfg, clock_w, mon_w, start_arrange, on_show_cb=lambda: hide_others("widgets"))

    try:
        if os.path.exists(CTLFILE):
            os.remove(CTLFILE)
        os.mkfifo(CTLFILE, 0o600)
    except Exception:
        pass
    ctl_fd = os.open(CTLFILE, os.O_RDWR | os.O_NONBLOCK)

    def on_ctl(_fd, _cond):
        try:
            data = os.read(ctl_fd, 256).decode("utf-8", "ignore")
        except BlockingIOError:
            return True
        for cmd in data.splitlines():
            cmd = cmd.strip()
            if cmd in popups:
                popups[cmd].toggle()
            elif cmd == "vol_up":
                vol_osd.step(5)
            elif cmd == "vol_down":
                vol_osd.step(-5)
            elif cmd == "vol_mute":
                vol_osd.toggle_mute()
            elif cmd == "hide":
                hide_others(None)
            elif cmd == "quit":
                cleanup()
        return True

    GLib.io_add_watch(ctl_fd, GLib.IO_IN, on_ctl)

    # Watch /tmp/p105-keys.log via kernel inotify (Gio.FileMonitor) so hardware
    # volume button presses handled by /sbin/p105-keys immediately trigger the OSD.
    keys_log = "/tmp/p105-keys.log"
    keys_pos = [os.path.getsize(keys_log)] if os.path.exists(keys_log) else [0]

    def check_p105_log(*_):
        try:
            if not os.path.exists(keys_log):
                return
            sz = os.path.getsize(keys_log)
            if sz < keys_pos[0]:
                keys_pos[0] = 0
            if sz > keys_pos[0]:
                with open(keys_log, "r", errors="ignore") as f:
                    f.seek(keys_pos[0])
                    chunk = f.read()
                    keys_pos[0] = f.tell()
                matches = re.findall(r"volume\s+(?:up|down):\s+step\s+(\d+)\s+of\s+(\d+)", chunk)
                if matches:
                    step, total = int(matches[-1][0]), max(1, int(matches[-1][1]))
                    vol_osd.show_level(round(step * 100 / total))
        except Exception:
            pass

    keys_monitor = None
    try:
        gf = Gio.File.new_for_path(keys_log)
        keys_monitor = gf.monitor_file(Gio.FileMonitorFlags.NONE, None)
        keys_monitor.connect("changed", check_p105_log)
    except Exception:
        pass

    signal.signal(signal.SIGTERM, lambda *_: GLib.idle_add(cleanup))
    signal.signal(signal.SIGINT, lambda *_: GLib.idle_add(cleanup))

    Gtk.main()


if __name__ == "__main__":
    main()
CASCADIA_WIDGETS_EOF
chmod 755 /usr/local/bin/cascadia-widgets

for _pair in "battery-widget:battery" "brightness-slider:brightness" "widgets-menu:widgets"; do
    _name=${_pair%%:*}
    _cmd=${_pair#*:}
    cat > "/usr/local/bin/$_name" <<END
#!/bin/sh
if [ -p /tmp/cascadia-widgets.ctl ] && [ -f /tmp/cascadia-widgets.pid ] && kill -0 "\$(cat /tmp/cascadia-widgets.pid)" 2>/dev/null; then
    printf "%s\n" "$_cmd" > /tmp/cascadia-widgets.ctl
else
    /usr/local/bin/cascadia-widgets >/tmp/cascadia-widgets.log 2>&1 &
    sleep 1.5
    [ -p /tmp/cascadia-widgets.ctl ] && printf "%s\n" "$_cmd" > /tmp/cascadia-widgets.ctl
fi
END
    chmod 755 "/usr/local/bin/$_name"
done

echo "labwc desktop set up: desktop (tools/desktop/install.sh) or desktop-labwc starts it"
