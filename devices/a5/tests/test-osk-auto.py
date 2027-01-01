#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host check of osk-auto and kbd-toggle with a fake Wayland socket and two displays."""

from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time


LABWC = Path(__file__).resolve().parents[1] / "tools/desktop/labwc"


def message(obj, opcode, payload=b""):
    return struct.pack("=II", obj, (8 + len(payload)) << 16 | opcode) + payload


def announce(name, interface):
    text = interface + b"\0"
    payload = struct.pack("=II", name, len(text)) + text + bytes(-len(text) % 4)
    return message(2, 0, payload + struct.pack("=I", 1))


def prepare(tmp):
    # Reject direct kill() calls at link time. The launcher gets private
    # process fixtures and logs signals instead of sending them.
    subprocess.run(["cc", "-Wall", "-Wextra", "-Dkill=forbidden_in_test",
                    '-DKBD_TOGGLE="./kbd-toggle"', str(LABWC / "osk-auto.c"),
                    "-o", "osk-auto"], cwd=tmp, check=True)
    setup = (LABWC / "labwc-setup.sh").read_text()
    script = setup.split("cat > /usr/local/bin/kbd-toggle <<'END'\n", 1)[1].split("\nEND\n", 1)[0]
    stubs = """
pgrep() {
    [ "$*" = "-u $(id -u) -x wvkbd-mobintl" ] || return 1
    echo '700000001 700000002'
}
flock() {
    # Model a competing --hide that gets the lock first, finds no
    # keyboard and exits. The next attempt can take the real lock.
    if [ -e busy ]; then rm busy; return 1; fi
    command flock "$@"
}
kill() { echo "$*" >> events; }
"""
    launcher = tmp / "kbd-toggle"
    launcher.write_text("#!/bin/sh\n" + stubs + script.replace("/proc/", "./proc/")
                        .replace("/tmp/wvkbd.log", "./wvkbd.log") + "\n")
    launcher.chmod(0o700)
    keyboard = tmp / "wvkbd-mobintl"
    keyboard.write_text('#!/bin/sh\necho "launch $*" >> events\n')
    keyboard.chmod(0o700)
    for pid, display in ((700000001, "other"), (700000002, "active")):
        proc = tmp / "proc" / str(pid)
        (proc / "fdinfo").mkdir(parents=True)
        (proc / "fdinfo/3").write_text("sigmask: 0000000000000a00\n")
        (proc / "environ").write_bytes(f"WAYLAND_DISPLAY={tmp}/{display}\0".encode())


def test(tmp):
    prepare(tmp)
    env = dict(PATH=f"{tmp}:/usr/bin:/bin", XDG_RUNTIME_DIR=str(tmp), WAYLAND_DISPLAY="active")
    log = tmp / "events"
    log.touch()

    def expect(events):
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if log.read_text().splitlines() == events:
                return
            time.sleep(0.01)
        raise AssertionError(f"expected {events}, got {log.read_text()!r}")

    with socket.socket(socket.AF_UNIX) as server:
        server.bind(str(tmp / "active"))
        server.listen()
        server.settimeout(3)
        child = subprocess.Popen(["./osk-auto"], env=env, cwd=tmp)
        try:
            conn, _ = server.accept()
            with conn:
                conn.sendall(announce(11, b"wl_seat") + announce(12, b"zwp_input_method_manager_v2")
                             + message(3, 0, struct.pack("=I", 1)))
                on = message(6, 0) + message(6, 5)
                off = message(6, 1) + message(6, 5)
                show = "-USR2 700000002"
                conn.sendall(on)
                expect([show])
                # Switching fields in one batch must cancel the pending hide.
                conn.sendall(off + on)
                expect([show, show])
                time.sleep(0.35)
                assert log.read_text().splitlines() == [show, show]
                conn.sendall(off)
                expect([show, show, "-USR1 700000002"])
        finally:
            child.kill()
            child.wait()

    # A cold show must still start one keyboard after losing the lock.
    log.write_text("")
    env["WAYLAND_DISPLAY"] = "cold"
    (tmp / "busy").touch()
    subprocess.run(["./kbd-toggle", "--show"], cwd=tmp, env=env, check=True, timeout=3)
    assert not (tmp / "busy").exists()
    expect(["launch -H 300 -L 220"])


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        test(Path(directory))
    print("PASS: keyboard display selection and focus changes")
