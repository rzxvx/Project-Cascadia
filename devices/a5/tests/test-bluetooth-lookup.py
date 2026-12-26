#!/usr/bin/env python3
"""Test the Bluetooth command with a private PATH and fake controller."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "initramfs/usr/bin/bluetooth"
A = "02:00:00:00:AA:01"
B = "02:00:00:00:BB:02"
ONE = f"Device {A} Kitchen Keys"
TWO = f"Device {B} Other Keys"
BOTH = ONE + "\n" + TWO
TIMEOUT = r"""#!/bin/sh
[ "$1" = -s ] && [ "$2" = KILL ] && [ "$4" = bluetoothctl ] || exit 1
printf '%s %s\n' "$5" "$3" >> limits
shift 3
exec "$@"
"""
CTL = r"""#!/bin/sh
if [ "$1" = --timeout ]; then
    [ "$3" = scan ] || exit 1
    printf 'scan %s\n' "$2" >> limits
    shift 2
elif [ "$1" = scan ]; then
    exit 1
fi
printf '%s\n' "$*" >> events
case "$1" in
    devices)
        if [ -e removed ]; then printf '%s\n' "$AFTER"; [ -z "$BAD_AFTER" ]
        elif [ -e scanned ]; then printf '%s\n' "${SCAN-$LIST}"; [ -z "$BAD_SCAN_LIST" ]
        else printf '%s\n' "$LIST"; [ -z "$BAD_LIST" ]; fi ;;
    show) echo "Controller 02:00:00:00:00:00"; [ -z "$NO_CONTROLLER" ] ;;
    scan) : > scanned ;;
    info)
        printf 'Device %s\n\tName: %s\n\tConnected: %s\n\tPaired: %s\n\tTrusted: %s\n' \
            "$2" "${NAME:-Keyboard}" "${STATE:-yes}" "${PAIRED:-yes}" "${TRUSTED:-yes}"
        [ -z "$BAD_INFO" ] ;;
    connect|disconnect) [ -z "$IN_PROGRESS" ] ;;
    remove) : > removed; [ -z "$BAD_REMOVE" ] ;;
    *) exit 1 ;;
esac
"""


class Bluetooth(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        for name in ("grep", "tr", "awk", "sed", "head", "sort"):
            (self.root / name).symlink_to(shutil.which(name))
        for name, script in (("bluetoothctl", CTL), ("timeout", TIMEOUT)):
            tool = self.root / name
            tool.write_text(script)
            tool.chmod(0o700)
        # Keep lookup, address validation, info polling and the actual dispatch.
        # Do not invoke any service startup, device operation or pairing agent.
        code = SCRIPT.read_text()
        start = code.index("start() {")
        stop = code.index("\nstop() {", start)
        code = code[:start] + 'start() { echo start >> events; }\nsleep() { :; }\n' + code[stop:]
        pair = code.index("pair() {")
        status = code.index("\nstatus() {", pair)
        code = code[:pair] + 'pair() { echo "pair $*" >> events; [ -z "$BAD_PAIR" ]; }\n' + code[status:]
        (self.root / "bluetooth").write_text(code)

    def run_bt(self, *args, ok=True, **env):
        env.setdefault("LIST", BOTH)
        path = self.root / "events"
        path.write_text("")
        (self.root / "limits").write_text("")
        for flag in ("scanned", "removed"):
            (self.root / flag).unlink(missing_ok=True)
        result = subprocess.run(["/bin/sh", "bluetooth", *args], cwd=self.root,
                                env=dict(PATH=str(self.root), **env), text=True,
                                capture_output=True, timeout=6)
        self.events = path.read_text().splitlines()
        self.assertEqual(result.returncode, 0 if ok else 1,
                         (result.stdout, result.stderr, self.events))
        return result.stdout + result.stderr

    def test_only_scans_hold_bluetoothctl_open(self):
        limits = self.root / "limits"
        self.run_bt("scan", "7", LIST="")
        self.assertEqual(limits.read_text().splitlines(), ["scan 7", "devices 5", "show 5"])
        self.run_bt("connect", A)
        self.assertEqual(limits.read_text().splitlines(), ["info 5", "connect 15", "info 5"])
        self.run_bt("forget", A, AFTER=TWO)
        self.assertEqual(limits.read_text().splitlines(), ["info 5", "remove 10", "devices 5"])

    def test_case_insensitive_literal_and_deduplication(self):
        row = rf"Device {A.lower()} AA \n .*[x] $()"
        out = self.run_bt("connect", r"aa \n .*[x]", LIST=row + "\n" + row)
        self.assertIn("Connected:", out)
        self.assertIn("connect " + A, self.events)
        self.assertNotIn("scan on", self.events)

    def test_only_name_matches(self):
        # A repeated first word must not cause the MAC or Device prefix to match.
        for query in ("AA:01", "Device"):
            with self.subTest(query=query):
                self.run_bt("connect", query, ok=False, LIST=f"Device {A} AA Keys\nDevice {B}")
                self.assertEqual(self.events, ["start", "devices", "scan on", "devices"])

    def test_ambiguity_aborts_all_actions(self):
        for command in ("pair", "connect", "disconnect", "forget"):
            with self.subTest(command=command):
                out = self.run_bt(command, "Keys", ok=False)
                self.assertIn("address", out)
                self.assertEqual(self.events, ["start", "devices"])

    def test_bad_arguments_do_not_start_bluetooth(self):
        for args in [(), ("",), ("  ",), ("\t",), (A + "\n" + B,), ("\x1b[2J",),
                     ("Kitchen", "Keys"), (A, "code", "more")]:
            with self.subTest(args=args):
                self.run_bt("pair", *args, ok=False)
                self.assertEqual(self.events, [])

    def test_direct_address_and_pairing_code_mode(self):
        self.run_bt("pair", A.lower(), "code", BAD_LIST="1")
        self.assertIn("pair " + A + " code", self.events)
        self.assertNotIn("devices", self.events)
        self.assertNotIn("scan on", self.events)

    def test_scan_rows_and_no_ansi_sequences(self):
        devices = f"\x1b[0;92mDevice\x1b[0m {A} Device Hub\nDevice {B}"
        out = self.run_bt("scan", "3", LIST=devices)
        self.assertIn(A + "  Device Hub", out)
        self.assertIn(B + "  (no name)", out)
        self.assertNotIn("\x1b", out)
        self.run_bt("scan", "3", LIST=devices, BAD_SCAN_LIST="1", ok=False)

    def test_single_rescan(self):
        self.run_bt("disconnect", "Other", LIST=ONE, SCAN=BOTH, STATE="no")
        self.assertIn("disconnect " + B, self.events)
        self.assertEqual(self.events.count("scan on"), 1)
        self.run_bt("connect", "Keys", LIST="", SCAN=BOTH, ok=False)
        self.assertEqual(self.events, ["start", "devices", "show", "scan on", "devices"])

    def test_partial_or_malformed_list_is_not_a_match(self):
        for error in (dict(BAD_LIST="1"), dict(LIST=ONE + "\nNo controller"),
                      dict(LIST="Device invalid Kitchen"), dict(LIST="", NO_CONTROLLER="1"),
                      dict(LIST=TWO, SCAN=ONE, BAD_SCAN_LIST="1")):
            with self.subTest(error=error):
                self.run_bt("forget", "Kitchen", ok=False, **error)
                self.assertFalse(any(e.startswith("remove ") for e in self.events))

    def test_connection_depends_on_observed_state(self):
        self.run_bt("connect", A, IN_PROGRESS="1")
        self.run_bt("connect", A, STATE="no", ok=False)
        self.run_bt("disconnect", B, STATE="yes", ok=False)
        # A disconnected property printed by a failed info query is unusable.
        self.run_bt("disconnect", A, BAD_INFO="1", STATE="no", ok=False)

    def test_pairing_must_be_confirmed(self):
        for failure in (dict(BAD_PAIR="1"), dict(BAD_INFO="1"), dict(PAIRED="no"),
                        dict(TRUSTED="no"), dict(STATE="unknown")):
            out = self.run_bt("pair", "Kitchen", ok=False, **failure)
            self.assertNotIn("Paired and connected", out)

    def test_forget_requires_remove_and_fresh_list(self):
        for error in (dict(BAD_REMOVE="1"), dict(BAD_AFTER="1"), dict(NO_CONTROLLER="1"),
                      dict(AFTER="Failed to list"), dict(AFTER=ONE.lower().replace("device", "Device"))):
            with self.subTest(error=error):
                out = self.run_bt("forget", A, ok=False, **error)
                self.assertNotIn("Forgot ", out)
        out = self.run_bt("forget", "Kitchen", AFTER=TWO + " " + A)
        self.assertIn("Forgot ", out)
        self.assertIn("remove " + A, self.events)
        self.assertEqual(self.events.count("devices"), 2)
        self.run_bt("forget", B)
        self.assertEqual(self.events[-2:], ["devices", "show"])


if __name__ == "__main__":
    unittest.main()
