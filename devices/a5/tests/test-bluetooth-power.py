#!/usr/bin/env python3
"""Exercise Bluetooth power reporting without a controller or services."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "initramfs/usr/bin/bluetooth"
ADDR = "02:00:00:00:AA:01"
OFF = f"Controller {ADDR} (public)\n\tPowered: no"
ON = f"Controller {ADDR} (public)\n\tPowered: yes"
FAKES = r"""
DIR=.
running() { [ ! -e stopped ]; }
killall() { [ -n "$STUCK" ] || : > stopped; }
sleep() { :; }
ctl() {
    echo "$*" >> events
    case "$*" in
        show)
            if [ -e requested ]; then printf '%s\n' "$AFTER"
            else printf '%s\n' "$BEFORE"; fi
            [ -z "$FAIL_SHOW" ] ;;
        "power on") : > requested; [ -z "$FAIL_POWER" ] ;;
        "power off"|"devices Paired") return 0 ;;
        *) exit 2 ;;
    esac
}
start() {
"""


class Power(unittest.TestCase):
    def run_bt(self, action, before=OFF, after=OFF, ok=True, **env):
        code = SCRIPT.read_text()
        # Preserve the controller wait and command dispatch, skip service setup.
        start = code.index("start() {")
        code = code[:start] + FAKES + code[code.index("    i=0", start):]
        code = code.replace("/sys/class/bluetooth/hci0", ".")
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name in ("awk", "grep"):
                (root / name).symlink_to(shutil.which(name))
            (root / "bluetoothctl").touch(mode=0o700)
            result = subprocess.run(["/bin/sh", "-c", code, "bluetooth", action], cwd=root,
                                    env=dict(PATH=folder, BEFORE=before, AFTER=after, **env),
                                    text=True, capture_output=True, timeout=5)
            self.events = (root / "events").read_text().splitlines()
        self.assertEqual(result.returncode, 0 if ok else 1, result)
        return result.stdout + result.stderr

    def test_status_uses_one_controller_reply(self):
        out = self.run_bt("status", OFF + "\n\tAlias: Powered: yes")
        self.assertIn(f"radio off ({ADDR})", out)
        self.assertEqual(self.events.count("show"), 1)

    def test_unusable_status_is_not_off(self):
        for report in (ON + "\n\tPowered: no", "Controller " + ADDR, ON + "\n" + OFF):
            with self.subTest(report=report):
                self.assertIn("status unavailable", self.run_bt("status", report))
        self.assertIn("status unavailable", self.run_bt("status", ON, FAIL_SHOW="1"))

    def test_on_requires_the_same_controller_to_be_powered(self):
        for report in (OFF, ON.replace("AA:01", "BB:02")):
            with self.subTest(report=report):
                out = self.run_bt("on", after=report, ok=False)
                self.assertIn("could not confirm", out)
                self.assertEqual(self.events.count("power on"), 1)
        # AutoEnable may win the race with a failed power request.
        self.assertIn(ADDR, self.run_bt("on", after=ON, FAIL_POWER="1"))

    def test_off_waits_for_daemon_exit(self):
        self.assertIn("did not stop", self.run_bt("off", STUCK="1", ok=False))
        self.assertIn("Bluetooth is off", self.run_bt("off"))


if __name__ == "__main__":
    unittest.main()
