#!/usr/bin/env python3
"""Test keyboard rotation, hide/show and exit on a virtual A5 desktop.

Run as an ordinary Linux user with bubblewrap, Pillow and an extracted,
trusted desktop-root.tar.xz. Non-ARM hosts need ARM binfmt with a static
interpreter. From the top of the checkout, run

    python3 devices/a5/tests/test-desktop-session.py --root /path/to/desktop

To run a different guest command on the same isolated portrait display,
append -- followed by that command, e.g. -- dbus-run-session -- wlr-randr.
Only use trusted tests. The root and optional --tests directory are read-only.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

START = r"""
set -eu
umask 077
mkdir -p /tmp/home /tmp/xdg /tmp/config
touch /tmp/config/environment /tmp/config/autostart
labwc -C /tmp/config > /tmp/lab.log 2>&1 &
wm=$!
kb=
trap 'kill "$wm" ${kb:+"$kb"} 2>/dev/null || :; tail -8 /tmp/lab.log' EXIT
for x in $(seq 1 150); do
    if [ -S "$XDG_RUNTIME_DIR/wayland-0" ]; then break; fi
    sleep .1
done
test -S "$XDG_RUNTIME_DIR/wayland-0"
export WAYLAND_DISPLAY=wayland-0
wlr-randr | grep -q HEADLESS-1
wlr-randr --output HEADLESS-1 --custom-mode 768x1024
if [ "$#" -gt 0 ]; then
    "$@"
    exit $?
fi
shot() {
    sleep .5
    grim "/tmp/$1.png"
    cp "/tmp/$1.png" "/run/results/$1.png"
}
shot portrait-base
wlr-randr --output HEADLESS-1 --custom-mode 1024x768
shot landscape-base
wvkbd-mobintl -H 300 -L 220 &
kb=$!
sleep 1
shot landscape
kill -0 "$kb"
wlr-randr --output HEADLESS-1 --custom-mode 768x1024
shot portrait
kill -USR1 "$kb"
shot hidden
kill -USR2 "$kb"
shot shown
kill -0 "$kb"
kill -TERM "$kb"
wait "$kb" || :
kb=
shot closed
kill -0 "$wm"
"""


def test_pixels(directory):
    from PIL import Image, ImageChops

    def image(name, size):
        file = directory / (name + ".png")
        if file.is_symlink() or not file.is_file() or file.stat().st_size > 5_000_000:
            raise ValueError("Unexpected capture")
        with Image.open(file, formats=["PNG"]) as pic:
            if pic.size != size:
                raise ValueError(f"{name}: expected {size}, got {pic.size}")
            return pic.convert("RGB")

    def keyboard(mode, size, height):
        background = image(mode + "-base", size)
        frame = image(mode, size)
        diff = ImageChops.difference(frame, background)
        bounds = diff.getbbox()
        if (not bounds or abs(bounds[1] - size[1] + height) > 8 or bounds[3] < size[1]-8 or
                bounds[2]-bounds[0] < size[0]*.9 or sum(diff.convert("L").histogram()[8:]) < 12000):
            raise AssertionError(f"{mode} keyboard area was {bounds}")
        print(f"{mode} keyboard occupies the expected bottom {height} pixels")
        return background, frame

    keyboard("landscape", (1024, 768), 220)
    size = (768, 1024)
    background, frame = keyboard("portrait", size, 300)
    for name, expected in (("hidden", background), ("shown", frame), ("closed", background)):
        diff = ImageChops.difference(expected, image(name, size)).convert("L")
        if sum(diff.histogram()[8:]) > 256:
            raise AssertionError(f"Unexpected screen after {name}")
        print(f"{name} frame verified")


def run(root, command, extra):
    if os.geteuid() == 0 or root == Path("/") or not (root / "usr/bin/labwc").is_file():
        raise SystemExit("Run as an ordinary user with a trusted, extracted A5 desktop root.")
    if not shutil.which("bwrap"):
        raise SystemExit("Install bubblewrap and enable user namespaces.")
    runner = ["bwrap", "--unshare-all", "--die-with-parent", "--new-session", "--cap-drop", "ALL",
              "--ro-bind", str(root), "/", "--proc", "/proc", "--dev", "/dev",
              "--tmpfs", "/tmp", "--tmpfs", "/run", "--clearenv"]
    for name, value in {"HOME":"/tmp/home", "PATH":"/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin",
                        "XDG_RUNTIME_DIR":"/tmp/xdg", "WLR_BACKENDS":"headless",
                        "WLR_HEADLESS_OUTPUTS":"1", "WLR_RENDERER":"pixman", "NO_AT_BRIDGE":"1",
                        "GIO_USE_VFS":"local", "WLR_LIBINPUT_NO_DEVICES":"1", "LANG":"C.UTF-8"}.items():
        runner += ["--setenv", name, value]
    if extra:
        runner += ["--ro-bind", str(extra.resolve(strict=True)), "/run/test-src"]
    with tempfile.TemporaryDirectory(prefix="a5-session-") as tmp:
        if command:
            # D-Bus looks up its UID. The A5 root normally lacks a desktop
            # account. Use ephemeral test records, never the host's identity.
            uid, gid = os.getuid(), os.getgid()
            for name, number, record in [
                    ("passwd", uid, f"guest:x:{uid}:{gid}:Guest:/tmp/home:/sbin/nologin"),
                    ("group", gid, f"guest:x:{gid}:")]:
                original = root / "etc" / name
                if original.resolve(strict=True) != original or not original.is_file():
                    raise ValueError("Expected a regular guest account database")
                data = original.read_text()
                if not any(row.split(":")[2:3] == [str(number)] for row in data.splitlines()):
                    fixture = Path(tmp) / name
                    fixture.write_text(data.rstrip("\n") + "\n" + record + "\n")
                    runner += ["--ro-bind", str(fixture), "/etc/" + name]
        else:
            runner += ["--bind", tmp, "/run/results"]
        try:
            result = subprocess.run(runner + ["--", "/bin/sh", "-c", START, "a5-session", *command],
                                    stdin=subprocess.DEVNULL, timeout=180)
        except subprocess.TimeoutExpired:
            raise SystemExit("A5 desktop test exceeded three minutes") from None
        if result.returncode:
            raise SystemExit(f"A5 desktop test exited with status {result.returncode}")
        if not command:
            test_pixels(Path(tmp))


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--root", type=Path, default=os.environ.get("CASCADIA_DESKTOP_ROOT"))
    p.add_argument("--tests", type=Path, help="optional read-only directory at /run/test-src")
    p.add_argument("command", nargs=argparse.REMAINDER, help="optional guest command after --")
    args = p.parse_args()
    if not args.root:
        p.error("set CASCADIA_DESKTOP_ROOT or pass --root")
    run(args.root.resolve(strict=True), args.command[1:] if args.command[:1]==["--"] else args.command, args.tests)
