#!/usr/bin/env python3
"""Optional headless test of the A5 release's on-screen keyboard.

On Linux, extract a verified desktop-root.tar.xz into a new directory as your
ordinary user. Set CASCADIA_DESKTOP_ROOT to that directory and run this file
with Python 3, for example from the repository root:

    CASCADIA_DESKTOP_ROOT=/path/to/extracted-desktop python3 devices/a5/tests/test-desktop-keyboard.py

The host needs bubblewrap with user namespaces, a static
qemu-arm-static (or static qemu-arm), wev, stdbuf and Pillow. No iPad, GPU,
host desktop session, or network is used.

Runs the released ARM labwc and wvkbd at the iPad's landscape resolution.
Checks that the keyboard appears and that clicking Q delivers a press and
release to a Wayland client. This exercises emulated input, not physical touch.
"""
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import time
import unittest


def wait_for(check, description, process, log, seconds=15):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline and process.poll() is None:
        if check():
            return
        time.sleep(0.1)
    raise AssertionError(f"{description}: {log.read_text(errors='replace')[-2000:]}")


def click_q(display):
    """Send an absolute click to the private compositor using one virtual pointer."""
    def words(*values):
        return struct.pack(f"={len(values)}I", *values)

    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(5)
        client.connect(str(display))

        def request(obj, opcode, body=b""):
            client.sendall(words(obj, ((8 + len(body)) << 16) | opcode) + body)

        def read_exact(count):
            result = bytearray()
            while len(result) < count:
                chunk = client.recv(count - len(result))
                if not chunk:
                    raise EOFError("Headless Wayland display closed")
                result.extend(chunk)
            return result

        request(1, 1, words(2))  # wl_display.get_registry
        request(1, 0, words(3))  # wl_display.sync: wait for registry globals
        interface = b"zwlr_virtual_pointer_manager_v1\0"
        manager = None
        while True:
            obj, header = struct.unpack("=II", read_exact(8))
            body = read_exact((header >> 16) - 8)
            if obj == 3:
                break
            if obj == 2 and (header & 0xffff) == 0:  # wl_registry.global
                number, length = struct.unpack_from("=II", body)
                if body[8:8 + length] == interface:
                    manager = number
        if manager is None:
            raise AssertionError("Compositor did not advertise a virtual pointer manager")

        padded = interface.ljust((len(interface) + 3) & ~3, b"\0")
        request(2, 0, words(manager, len(interface)) + padded + words(1, 4))
        request(4, 0, words(0, 5))  # create_virtual_pointer on the default seat

        def frame(opcode, *args):
            timestamp = int(time.monotonic() * 1000) & 0xffffffff
            request(5, opcode, words(timestamp, *args))
            request(5, 4)  # zwlr_virtual_pointer_v1.frame

        # Coordinates are on Q in the mobile international landscape layout.
        # Give labwc time to attach the new device before crossing onto the key.
        time.sleep(0.4)
        frame(1, 142, 565, 1024, 768)
        time.sleep(0.2)
        frame(1, 157, 575, 1024, 768)
        time.sleep(0.35)
        frame(2, 272, 1)  # BTN_LEFT pressed
        time.sleep(0.12)
        frame(2, 272, 0)


@unittest.skipUnless(os.getenv("CASCADIA_DESKTOP_ROOT"), "set CASCADIA_DESKTOP_ROOT to run")
class DesktopKeyboardTest(unittest.TestCase):
    def start(self, command, log, env=None):
        with log.open("wb") as stream:
            process = subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL,
                                       stdout=stream, stderr=subprocess.STDOUT,
                                       start_new_session=True)

        def stop():
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()

        self.addCleanup(stop)
        return process

    def test_key_reaches_client(self):
        from PIL import Image, ImageChops

        root = Path(os.environ["CASCADIA_DESKTOP_ROOT"]).resolve()
        self.assertNotEqual(os.getuid(), 0, "run as an ordinary user")
        self.assertNotEqual(root, Path("/"), "supply an extracted A5 release root")
        for exe in ("labwc", "wlr-randr", "wvkbd-mobintl", "grim"):
            self.assertTrue((root / "usr/bin" / exe).is_file(), f"missing {exe} in {root}")
        qemu = shutil.which("qemu-arm-static") or shutil.which("qemu-arm")
        self.assertIsNotNone(qemu, "a static ARM QEMU emulator must be on PATH")
        temp = tempfile.TemporaryDirectory(prefix="a5-kbd-")
        self.addCleanup(temp.cleanup)
        runtime = Path(temp.name)
        config = runtime / "config"
        config.mkdir()
        # Omit the release's hardware-specific startup commands.
        for filename in ("environment", "autostart"):
            (config / filename).touch()
        sandbox = [
            "bwrap", "--unshare-all", "--die-with-parent", "--cap-drop", "ALL",
            "--ro-bind", str(root), "/", "--dev", "/dev", "--proc", "/proc",
            "--tmpfs", "/tmp", "--bind", str(runtime), "/run",
            "--ro-bind", qemu, "/run/qemu-arm", "--clearenv",
            "--setenv", "HOME", "/tmp", "--setenv", "PATH", "/usr/bin:/bin",
            "--setenv", "XDG_RUNTIME_DIR", "/run", "--setenv", "WLR_BACKENDS", "headless",
            "--setenv", "WLR_HEADLESS_OUTPUTS", "1", "--setenv", "WLR_RENDERER", "pixman",
        ]

        def guest(binary, *args):
            return [*sandbox, "/run/qemu-arm", f"/usr/bin/{binary}", *args]

        def run(binary, *args):
            return subprocess.run(guest(binary, *args), check=True, capture_output=True,
                                  timeout=15).stdout

        lablog = runtime / "labwc.log"
        lab = self.start(guest("labwc", "-C", "/run/config"), lablog)

        def sockets():
            return [p for p in runtime.glob("wayland-*") if p.is_socket()]

        wait_for(sockets, "waiting for labwc", lab, lablog)
        display, = sockets()
        sandbox.extend(["--setenv", "WAYLAND_DISPLAY", display.name])
        wait_for(lambda: b"HEADLESS-1" in run("wlr-randr"),
                 "waiting for headless output", lab, lablog)
        run("wlr-randr", "--output", "HEADLESS-1", "--custom-mode", "1024x768")

        def screenshot():
            run("grim", "/run/screen.png")
            with Image.open(runtime / "screen.png") as image:
                self.assertEqual(image.size, (1024, 768))
                return image.convert("RGB")

        before = screenshot()
        kblog = runtime / "keyboard.log"
        kb = self.start(guest("wvkbd-mobintl", "-H", "300", "-L", "220"), kblog)

        def keyboard_visible():
            diff = ImageChops.difference(before, screenshot())
            bounds = diff.getbbox()
            return bounds and bounds[1] >= 384 and bounds[2] - bounds[0] > 600

        wait_for(keyboard_visible, "waiting for the keyboard to render", kb, kblog)
        events = runtime / "wev.log"
        viewer = self.start(["stdbuf", "-oL", "wev"], events,
                            {"PATH": os.environ["PATH"], "LC_ALL": "C",
                             "HOME": str(runtime), "XDG_RUNTIME_DIR": str(runtime),
                             "WAYLAND_DISPLAY": display.name})
        wait_for(lambda: "configure" in events.read_text(), "waiting for wev", viewer, events)
        click_q(display)
        # wev can bind more than one keyboard when the virtual pointer adds
        # seat capabilities. Look for both transitions on the same object.
        key_event = re.compile(
            r"\[\s*(\d+):\s+wl_keyboard\] key: [^\n]*?\b(pressed|released)\b[^\n]*"
            r"\n[^\n]*?\bsym: q\b"
        )

        def q_received():
            pressed = set()
            for keyboard, state in key_event.findall(events.read_text()):
                if state == "pressed":
                    pressed.add(keyboard)
                elif keyboard in pressed:
                    return True
            return False

        wait_for(q_received, "waiting for a Q press and release", viewer, events)


if __name__ == "__main__":
    unittest.main()
