#!/usr/bin/env python3
"""Test the generated labwc menu without a display, Bluetooth or system bus."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1] / "tools/desktop/labwc/labwc-setup.sh"
MENU = SOURCE.read_text().split("cat > /usr/local/bin/bt-menu <<'END'\n", 1)[1].split("\nEND", 1)[0]
A = "02:00:00:00:00:01"
B = "02:00:00:00:00:02"
C = "02:00:00:00:00:03"
MOCK = r'''#!/bin/sh
case "${0##*/}" in
    pkill) exit 1 ;;
    pidof) [ ! -f off ] ;;
    fuzzel)
        case "$*" in
            *--prompt-only*) exit 0 ;;
            *--index*)
                printf '%s\n' "$*" >>menus
                cat >>menus
                tap=$(sed -n 1p taps)
                sed -i 1d taps
                [ -n "$tap" ] || exit 1
                printf '%s\n' "$tap" ;;
            *) printf '%s\n' "$*" >>menus ;;
        esac ;;
    timeout)
        [ "$1 $2" = "6 bluetoothctl" ] || exit 2
        case "$3" in
            devices)
                [ "$4" = Paired ] || exit 2
                [ ! -f lost ] || exit 1
                cat paired
                if [ -f changed ]; then mv changed paired; fi
                exit 0 ;;
            show)
                [ "$FAIL" != "controller" ] || exit 1
                echo 'Controller 02:00:00:00:00:FF Test' ;;
            info)
                echo "Device $4"
                if [ "$4" = "$A" ]; then echo ' Connected: yes'; else echo ' Connected: no'; fi ;;
        esac ;;
    bt-pair) echo "pair $1" >>calls; exit "$PAIR" ;;
    bluetooth)
        echo "$*" >>calls
        case "$1" in
            auto)
                [ -z "$FAIL" ] || exit 0
                if [ "$2" = on ]; then : >auto; else rm -f auto; fi ;;
            forget)
                case "$FAIL" in
                    unchanged) exit 0 ;;
                    lost) : >lost; exit 0 ;;
                    error) exit 1 ;;
                esac
                sed -i "/^Device $2 /d" paired ;;
            scan) echo "$C  New Keyboard" ;;
            on) rm -f off ;;
            *) [ -z "$FAIL" ] ;;
        esac ;;
esac
'''


class Menu(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.paired = self.root / "paired"
        self.paired.write_text(f"Device {A} Test Keyboard\nDevice {B} Test Keyboard\n")
        for tool in ("awk", "cat", "cut", "grep", "mv", "rm", "sed", "wc"):
            (self.root / tool).symlink_to(shutil.which(tool))
        commands = ("pidof", "pkill", "timeout", "fuzzel", "bluetooth", "bt-pair")
        for name in commands:
            path = self.root / name
            path.write_text(MOCK)
            path.chmod(0o700)
        # Override BusyBox applets too. No host process signals or radio access.
        mocks = "".join(f'{name}() {{ ./{name} "$@"; }}\n' for name in commands if "-" not in name)
        source = MENU.replace("export PATH=", "# export PATH=").replace("AUTO=/etc/bluetooth/auto", "AUTO=auto")
        self.script = self.root / "menu"
        self.script.write_text(source.replace("pkill -x", mocks + "kill() { :; }\npkill -x", 1))
        self.script.chmod(0o700)

    def tap(self, *taps, fail="", pair=0):
        for name in ("menus", "calls"):
            (self.root / name).write_text("")
        (self.root / "taps").write_text("".join(f"{tap}\n" for tap in taps))
        r = subprocess.run(["./menu"], cwd=self.root, capture_output=True, text=True, timeout=5,
                           env=dict(PATH=str(self.root), A=A, C=C, FAIL=fail, PAIR=str(pair)))
        self.assertEqual((r.returncode, r.stdout, r.stderr), (0, "", ""))
        self.menu = (self.root / "menus").read_text()
        return (self.root / "calls").read_text().splitlines()

    def test_saved_devices(self):
        self.assertEqual(self.tap(0, 0), [f"disconnect {A}"])
        self.assertIn("Disconnect", self.menu)
        self.assertEqual(self.tap(1, 0), [f"connect {B}"])
        self.assertIn("Connect", self.menu)
        self.assertIn(f"{A}  Test Keyboard", self.menu)
        self.assertIn(f"{B}  Test Keyboard", self.menu)
        self.tap(1, 0, fail="error")
        self.assertIn("Could not connect", self.menu)

    def test_cancel_and_invalid_choices(self):
        for taps in ((), (0,), (1, 1), (0, 1, 0), (0, 1, -1), (1, "x"), (99,)):
            with self.subTest(taps=taps):
                self.assertEqual(self.tap(*taps), [])
        self.assertEqual(self.tap(2, -1), ["scan 8"])

    def test_forget_uses_address_even_when_list_reorders(self):
        (self.root / "changed").write_text(f"Device {B} Same\nDevice {A} Same\n")
        self.assertEqual(self.tap(1, 1, 1), [f"forget {B}"])
        self.assertIn(f"Forget {B}?", self.menu)
        self.assertIn("Cancel\nForget Device", self.menu)
        self.assertNotIn("Could not", self.menu)
        self.assertEqual(self.paired.read_text(), f"Device {A} Same\n")

    def test_vanished_device_and_bad_address(self):
        (self.root / "changed").write_text(f"Device {B} Same\n")
        self.assertEqual(self.tap(0, 1, 1), [])
        self.assertIn("no longer listed", self.menu)
        self.paired.write_text("Device Keyboard misleading alias\n")
        self.assertEqual(self.tap(0, 1, 1), [])
        self.assertIn("Could not read", self.menu)

    def test_verify_removal(self):
        for failure in ("error", "unchanged", "lost"):
            with self.subTest(failure=failure):
                self.assertEqual(self.tap(0, 1, 1, fail=failure), [f"forget {A}"])
                self.assertIn("Could not forget", self.menu)

    def test_verify_last_device(self):
        for failure in ("", "controller"):
            with self.subTest(failure=failure):
                self.paired.write_text(f"Device {B} Keyboard\n")
                self.assertEqual(self.tap(0, 1, 1, fail=failure), [f"forget {B}"])
                self.assertEqual("Could not forget" in self.menu, bool(failure))

    def test_startup_does_not_toggle_the_radio(self):
        self.assertEqual(self.tap(4), ["auto on"])
        self.assertIn("Enable at startup", self.menu)
        self.assertEqual(self.tap(4), ["auto off"])
        self.assertIn("Disable at startup", self.menu)
        (self.root / "off").touch()
        self.assertEqual(self.tap(1), ["auto on"])
        self.assertEqual(self.tap(1, fail="unchanged"), ["auto off"])
        self.assertIn("Could not change startup", self.menu)
        self.assertTrue((self.root / "off").exists())

    def test_pairing_errors_are_not_silent_cancellations(self):
        for status, message in ((1, "Pairing failed"), (3, "Pairing timed out"),
                                (4, "Paired, but could not confirm trust")):
            with self.subTest(status=status):
                self.assertEqual(self.tap(2, 0, pair=status), ["scan 8", f"pair {C}"])
                self.assertIn(message, self.menu)

    def test_scan_still_uses_the_pairing_agent(self):
        self.assertEqual(self.tap(2, 0, pair=2), ["scan 8", f"pair {C}"])
        self.assertNotIn("Pairing failed", self.menu)
        self.assertEqual(self.tap(2, 0), ["scan 8", f"pair {C}", f"connect {C}"])


if __name__ == "__main__":
    unittest.main()
