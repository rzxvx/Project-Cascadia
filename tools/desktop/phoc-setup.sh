# Runs ON THE iPad 4 (A6X, ipad3,5), RAM root or NFS root:
#   ssh root@10.55.0.2 sh -s < tools/desktop/phoc-setup.sh
# then, on the glass or over ssh:
#   wl            (phoc + squeekboard + foot, GPU-composited through our Mesa)
#
# Walked on the iPad on 2026-11-19.  About 60 MB over the base image's 43 MB.
#  - phoc has to run through sgx-gl: Alpine's own Mesa comes in as a dependency
#    and has no SGX driver.
#  - seatd for the DRM device, eudev for libinput (without it: "no input
#    devices", phoc exits), dbus for squeekboard's show/hide (oskvis).
#  - SGX_LINEAR_TEX=1: sample clients' buffers as they are.  Without it Mesa
#    re-twiddles a whole client buffer on the CPU (copy_texture, a divide a
#    pixel) at every commit: phoc used 50% of the CPU scrolling a terminal,
#    8% with it.  Point sampling only, fine at 1:1.
#  - rotate = 90: the framebuffer is landscape, the panel is held upright.
#    The touch driver reports in framebuffer orientation, so libinput gets the
#    matrix xfce-setup.sh gives X (6 values are fine for a udev property).
#  - fbkeyboard and touchd draw into the framebuffer / run the old keyboard:
#    stopped while phoc runs.
set -e
apk add --no-progress phoc squeekboard seatd eudev foot grim dbus

mkdir -p /etc/udev/rules.d /etc/phoc /usr/local/bin
cat > /etc/udev/rules.d/99-touch-rot.rules <<'END'
ACTION=="add|change", KERNEL=="event0", SUBSYSTEM=="input", ENV{LIBINPUT_CALIBRATION_MATRIX}="0 1 0 -1 0 1"
END
cat > /etc/phoc/phoc.ini <<'END'
[core]
xwayland=false

[output:Unknown-1]
scale = 2
rotate = 90
END

cat > /usr/local/bin/oskvis <<'END'
#!/bin/sh
# oskvis [on|off|toggle]: show or hide squeekboard
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus
case "$1" in off) v=false;; toggle) if [ -e /run/osk-on ]; then v=false; else v=true; fi;; *) v=true;; esac
dbus-send --session --type=method_call --dest=sm.puri.OSK0 /sm/puri/OSK0 sm.puri.OSK0.SetVisible boolean:$v || exit 1
if [ $v = true ]; then touch /run/osk-on; else rm -f /run/osk-on; fi
END
cat > /usr/local/bin/wl-session <<'END'
#!/bin/sh
export XDG_RUNTIME_DIR=/run/user/0
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus
[ -S /run/user/0/bus ] || dbus-daemon --session --address=$DBUS_SESSION_BUS_ADDRESS --fork
squeekboard >/tmp/sq.log 2>&1 &
for i in 1 2 3 4 5 6 7 8 9 10; do sleep 1; oskvis on && break; done
while :; do foot -f monospace:size=20 -o tweak.font-monospace-warn=no; sleep 0.5; done
END
cat > /usr/local/bin/wl <<'END'
#!/bin/sh
killall -q fbkeyboard touchd phoc 2>/dev/null
mkdir -p /run/user/0; chmod 700 /run/user/0
pidof seatd >/dev/null || seatd -g root >/tmp/seatd.log 2>&1 &
pidof udevd >/dev/null || { udevd --daemon; udevadm trigger; udevadm settle -t 10; }
export XDG_RUNTIME_DIR=/run/user/0 LIBSEAT_BACKEND=seatd WLR_RENDERER=gles2 SGX_LINEAR_TEX=1
exec sgx-gl phoc -C /etc/phoc/phoc.ini --no-xwayland -E /usr/local/bin/wl-session >/tmp/phoc.log 2>&1
END
chmod +x /usr/local/bin/oskvis /usr/local/bin/wl /usr/local/bin/wl-session
echo "run: wl"
