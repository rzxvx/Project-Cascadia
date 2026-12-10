# iPhone 4S (N94) NAND Boot, USB SSH, and Labwc + Keyboard Desktop Setup

This records the verified commands and changes used on an iPhone 4S (`iPhone4,1` / N94AP / S5L8940X) running commit `17e00ed` (`Fully working NAND boot`) with root on `/dev/ftl0p3`.

## 1. Boot into NAND Linux from kDFU

From the `Project-Cascadia` repository root, with the iPhone 4S in kDFU:

```sh
./cascadia n94 flash --skip-pwn --ibec build/n94/firmware/iBEC.patched.autogo.plain.dfu --no-link --no-uart
```

This uploads `iBEC.patched.autogo.plain.dfu` (282,844 B) -> `staging-bundle.bin` (29,467,136 B) -> `staging-loader.bin` (2,096 B). After ~8-10 seconds the device enumerates as `CDC Composite Gadget` (`/dev/cu.usbmodem*`) with `/dev/ftl0p3` mounted on `/` and `dropbear` listening on `10.55.0.2:22`.

## 2. Host USB Ethernet Link & macOS Route Fix

Bring up the host side of the USB Ethernet link (`10.55.0.1`):

```sh
sudo ./cascadia a5 link
```

On macOS, if `10.55.0.2` still routes out Wi-Fi (`en0`) instead of the USB Ethernet interface (e.g. `en13`), replace the route explicitly:

```sh
sudo route -n delete -net 10.55.0.0/24 2>/dev/null
sudo route -n add -net 10.55.0.0/24 -interface en13
```

Verify SSH:

```sh
./cascadia n94 ssh 'uname -a; df -h /'
```

## 3. Install Desktop Configs and Patched `labwc 0.20.3` (Offline)

Alpine's stock `labwc 0.20.0` leaves the display on `fbcon` with zero Wayland outputs (`wlr-randr` empty). Install the prebuilt patched `labwc-0.20.3-r100.apk` and the `labwc-setup.sh` configuration files (skipping the online `apk add` block when the device has no internet):

```sh
# Install /etc/xdg/labwc/, /etc/xdg/waybar-cascadia/, /usr/local/bin/desktop-labwc
tail -n +48 devices/a5/tools/desktop/labwc/labwc-setup.sh | ./cascadia n94 ssh 'sh -s'

# Push and install patched labwc 0.20.3 offline
./cascadia n94 ssh 'cat > /tmp/labwc.apk && apk add --no-network --allow-untrusted /tmp/labwc.apk' \
  < devices/a5/build/labwc/labwc-0.20.3-r100.apk
```

## 4. Install On-Screen Keyboard (`wvkbd-mobintl`)

`/usr/bin/wvkbd-mobintl` on `/dev/ftl0p3` was 0 bytes. Download the Alpine v3.24 `armhf` package on the host, extract `usr/bin/wvkbd-mobintl` (689,320 B), and push it to the device:

```sh
curl -fsSL https://dl-cdn.alpinelinux.org/alpine/v3.24/community/armhf/wvkbd-mobintl-0.19.4-r0.apk \
  -o /tmp/wvkbd-mobintl.apk

python3 -c "
import io, tarfile, zlib
data = open('/tmp/wvkbd-mobintl.apk', 'rb').read()
off = 0
while off < len(data):
    d = zlib.decompressobj(16 + zlib.MAX_WBITS)
    chunk = d.decompress(data[off:])
    off = len(data) - len(d.unused_data)
    with tarfile.open(fileobj=io.BytesIO(chunk)) as tf:
        for m in tf.getmembers():
            if 'wvkbd-mobintl' in m.name and m.isfile():
                open('/tmp/wvkbd-mobintl', 'wb').write(tf.extractfile(m).read())
"

./cascadia n94 ssh 'cat > /usr/bin/wvkbd-mobintl && chmod +x /usr/bin/wvkbd-mobintl' < /tmp/wvkbd-mobintl
```

## 5. Configure Pixman Renderer, Persistence & Boot Autostart

Because Mesa's DRI2/EGL driver is not loaded for `apple-sgx` in this Alpine rootfs, `labwc` requires `WLR_RENDERER=pixman` (with atomic KMS enabled; do **not** set `WLR_DRM_NO_ATOMIC=1`).

`Project-Cascadia`'s BusyBox `init` (no OpenRC) starts `/usr/local/bin/desktop` automatically on boot during stage 2. Apply these on-device customizations to `/dev/ftl0p3`:

```sh
./cascadia n94 ssh '
  # 1. Force pixman renderer and ensure seatd is running in desktop-labwc
  grep -q "WLR_RENDERER=pixman" /usr/local/bin/desktop-labwc || \
    sed -i "s|^export XDG_RUNTIME_DIR=|export WLR_RENDERER=pixman\nexport XDG_RUNTIME_DIR=|" /usr/local/bin/desktop-labwc
  grep -q "pidof seatd" /usr/local/bin/desktop-labwc || \
    sed -i "s|^export LIBSEAT_BACKEND=seatd|export LIBSEAT_BACKEND=seatd\npidof seatd >/dev/null || (nohup seatd -u root -g video >/tmp/seatd.log 2>&1 \& sleep 1)|" /usr/local/bin/desktop-labwc

  # 2. Symlink /usr/local/bin/desktop -> desktop-labwc so stage 2 boots straight into GUI
  ln -sf /usr/local/bin/desktop-labwc /usr/local/bin/desktop

  # 3. Autostart on-screen keyboard inside labwc
  grep -q "wvkbd-mobintl" /etc/xdg/labwc/autostart || \
    echo "wvkbd-mobintl -L 220 &" >> /etc/xdg/labwc/autostart

  # 4. Keep raw Wayland touch (required by wvkbd-mobintl)
  sed -i "s/mouseEmulation=\"yes\"/mouseEmulation=\"no\"/" /etc/xdg/labwc/rc.xml

  sync
'
```

## 6. Power Button Display Toggle

Map the Hold/Power button (`XF86PowerOff`, GPIO 1) to toggle the Wayland/DRM output:

```sh
./cascadia n94 ssh '
  cat > /usr/local/bin/display-toggle <<"EOF"
#!/bin/sh
export XDG_RUNTIME_DIR=/tmp/xdg-0
export WAYLAND_DISPLAY=wayland-0
if wlr-randr 2>/dev/null | grep -q "Enabled: yes"; then
    wlr-randr --output Unknown-1 --off
else
    wlr-randr --output Unknown-1 --on
fi
EOF
  chmod +x /usr/local/bin/display-toggle
  grep -q "display-toggle" /etc/xdg/labwc/rc.xml || \
    sed -i "s|</labwc_config>|  <keyboard>\n    <keybind key=\"XF86PowerOff\"><action name=\"Execute\" command=\"/usr/local/bin/display-toggle\"/></keybind>\n  </keyboard>\n</labwc_config>|" /etc/xdg/labwc/rc.xml
  kill -HUP $(pidof labwc)
  sync
'
```

## 7. Restarting GUI Without Breaking Touch

Never kill `z2-boot` mid-session (it cannot re-cycle the D1881 PMU rails once running). Restart `labwc` gracefully so `seatd` hands `/dev/input/event0` cleanly to the new instance:

```sh
./cascadia n94 ssh 'killall labwc waybar swaybg wvkbd-mobintl foot 2>/dev/null || true; sleep 0.5; /usr/local/bin/desktop'
```

## 8. PC-less iOS Launcher App (`cascadia.deb` & `iBEC.upgrade`)

Build the iOS 8.4.1 launcher `.deb` and N94 `iBEC.upgrade` on macOS:

```sh
# Build devices/a5/build/app/cascadia.deb (armv7, BearSSL 0.6, ldid fake-signed)
(cd devices/a5/app && sh build.sh)

# Patch 12H321 iBEC for PC-less NAND boot
(cd devices/a5 && python3 scripts/patch-ibec-upgrade.py \
  build/n94/bootchain/iBEC.sigpatched build/n94/bootchain/iBEC.upgrade)
```
