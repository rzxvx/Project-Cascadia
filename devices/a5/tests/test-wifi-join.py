#!/usr/bin/env python3
"""Exercise the real wifi command with a private filesystem and fake clients."""
import os
from pathlib import Path
import pty
import select
import shutil
import subprocess
import tempfile
import termios
import time
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "initramfs/usr/bin/wifi"
# No host network or process management commands in PATH. The fake client
# records its lifetime in the pidfile. A lease requires both it and a link.
MOCK = r"""#!/bin/sh
pause_once() {
    if [ -f "$1" ] && mv "$1" waiting 2>/dev/null; then
        i=0
        while [ ! -f resume ] && [ "$i" -lt 400 ]; do
            real_sleep 0.01; i=$((i+1))
        done
    fi
}
case "${0##*/}" in
    cascadia-board) echo p105 ;;
    pkill) : ;;
    kill) echo "stop $1" >>events ;;
    sleep) [ "$1" != 0.05 ] || real_sleep 0.005 ;;
    wpa_supplicant)
        [ ! -f fail-wpa ] || exit 1
        echo "$$" >run/wifi/wpa.pid ;;
    wpa_cli)
        case "$*" in
            *reconfigure) echo reload >>events
                if [ -f fail-reload ]; then echo FAIL; else echo OK; fi ;;
            *) echo wpa_state=SCANNING ;;
        esac ;;
    wpa_passphrase)
        [ "$#" = 1 ] && [ -z "${pass+x}" ] || exit 1
        IFS= read -r line && [ "$line" = "${EXPECTED:-mock-only}" ] || exit 1
        printf '#psk="%s"\n' "$line"
        printf '%s\n' "$line" >&2
        [ ! -f bad-key ] || { echo 'psk=invalid'; exit 0; }
        printf 'psk=%064d\n' 0
        [ ! -f fail-key ] ;;
    iw)
        [ "$3" = link ] || exit 0
        pause_once pause
        if [ -f joined ]; then
            echo 'Connected to mock'
            echo 'SSID: example'
        fi ;;
    ip)
        [ "$*" = '-4 addr show wlan0' ] || exit 0
        pause_once pause-lease
        [ -f joined ] &&
            [ -s run/wifi/udhcpc.pid ] && [ ! -f no-lease ] &&
            echo 'inet 192.0.2.10/24'
        exit 0 ;;  # A link without an address still has a successful lookup.
    setsid)
        [ ! -f fail-dhcp ] || exit 1
        echo "start $$ $*" >>events
        echo "$$" >run/wifi/udhcpc.pid ;;
esac
"""


class Wifi(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        for folder in ("etc/wifi/networks", "sys/class/net/wlan0", "bin",
                       "sys/bus/platform/drivers/ehci-platform"):
            (self.root / folder).mkdir(parents=True)
        (self.root / "etc/wifi/networks/6578616d706c65.conf").write_text(
            "# ssid: example\nnetwork={\n\tssid=6578616d706c65\n\tkey_mgmt=NONE\n}\n")
        commands = ("iw", "ip", "setsid", "wpa_supplicant", "wpa_cli",
                    "wpa_passphrase", "sleep",
                    "kill", "pkill", "cascadia-board")
        # Cover shell builtins too (kill and, under BusyBox, several applets).
        mocks = "".join('%s() { ./bin/%s "$@"; }\n' % (cmd, cmd) for cmd in commands if "-" not in cmd)
        source = SCRIPT.read_text().replace("IF=wlan0", mocks + "IF=wlan0", 1)
        for prefix in ("/sys/", "/run/", "/etc/"):
            source = source.replace(prefix, "." + prefix)
        (self.root / "wifi").write_text(source)
        (self.root / "wifi").chmod(0o700)
        for cmd in ("mkdir", "flock", "cat", "grep", "rm", "sed", "awk", "head",
                    "od", "tr", "mv", "stty", "real_sleep"):
            (self.root / "bin" / cmd).symlink_to(shutil.which("sleep" if cmd == "real_sleep" else cmd))
        for cmd in commands:
            path = self.root / "bin" / cmd
            path.write_text(MOCK)
            path.chmod(0o700)
        self.options = dict(cwd=self.root, env={"PATH": str(self.root / "bin")},
                            text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def command(self, *args, code=0, data=None):
        out = subprocess.run(["./wifi", *args], input=data, timeout=5, **self.options)
        self.assertEqual(out.returncode, code, out.stdout)
        return out.stdout

    def events(self):
        path = self.root / "events"
        return path.read_text().splitlines() if path.exists() else []

    def test_password_on_stdin(self):
        (self.root / "joined").touch()
        value = " -demo * $value \\ ' \" %s $(false)  "
        self.options["env"].update({"EXPECTED": value, "pass": "inherited"})
        self.assertEqual(self.command("supports-connect-secure"), "")
        output = self.command("connect-secure", "demo", data=value + "\n")
        self.assertNotIn(value, output)
        for name in ("etc/wifi/networks/64656d6f.conf", "run/wifi/wpa_supplicant.conf"):
            profile = (self.root / name).read_text()
            self.assertIn("psk=" + "0" * 64, profile)
            self.assertNotIn("#psk", profile)
            self.assertNotIn(value, profile)

    def test_cancel_and_bad_key_do_not_replace_network(self):
        saved = self.root / "etc/wifi/networks/6578616d706c65.conf"
        before = saved.read_bytes()
        for data in ("", "\n", "mock-only", "short\n", "mock-only\r\n", "a" * 64 + "\n"):
            with self.subTest(data=data):
                self.options["env"]["EXPECTED"] = data.rstrip("\n")
                self.command("connect-secure", "example", data=data, code=1)
        del self.options["env"]["EXPECTED"]
        for flag in ("bad-key", "fail-key"):
            with self.subTest(flag=flag):
                (self.root / flag).touch()
                out = self.command("connect-secure", "example", data="mock-only\n", code=1)
                self.assertIn("cannot derive", out)
                self.assertNotIn("mock-only", out)
                (self.root / flag).unlink()
        self.assertEqual(before, saved.read_bytes())
        self.assertFalse((self.root / "run/wifi").exists())
        self.assertEqual(self.events(), [])

    def test_hidden_prompt_and_restore(self):
        (self.root / "joined").touch()
        for mode in ("eof", "interrupt", "success"):
            with self.subTest(mode=mode):
                master, slave = pty.openpty()
                self.addCleanup(os.close, master)
                self.addCleanup(os.close, slave)
                initial = termios.tcgetattr(slave)
                options = dict(self.options, stdin=slave, stdout=slave, stderr=slave)
                with subprocess.Popen(["./wifi", "connect-secure", "demo"], **options) as proc:
                    try:
                        self.assertTrue(select.select([master], [], [], 3)[0])
                        self.assertIn(b"Wi-Fi password:", os.read(master, 1024))
                        self.assertFalse(termios.tcgetattr(slave)[3] & termios.ECHO)
                        if mode == "interrupt":
                            proc.terminate()
                        else:
                            os.write(master, b"\x04" if mode == "eof" else b"mock-only\n")
                        self.assertEqual(proc.wait(timeout=5), int(mode != "success"))
                    finally:
                        if proc.poll() is None:
                            proc.kill()
                self.assertEqual(initial, termios.tcgetattr(slave))
                self.assertTrue(select.select([master], [], [], 3)[0])
                self.assertNotIn(b"mock-only", os.read(master, 4096))
                if mode != "success":
                    self.assertEqual(self.events(), [])

    def test_fast_and_late_lease(self):
        (self.root / "joined").touch()
        self.assertIn("192.0.2.10", self.command("up"))
        (self.root / "no-lease").touch()
        self.assertIn("no address", self.command("connect", "example", code=1))
        (self.root / "no-lease").unlink()
        self.assertIn("Address: 192.0.2.10", self.command("status"))

    def test_new_network_saved_once_even_when_late(self):
        self.assertIn("Still trying", self.command("connect", "demo", code=1))
        saved = self.root / "etc/wifi/networks/64656d6f.conf"
        self.assertIn("# ssid: demo", saved.read_text())
        self.assertEqual(saved.stat().st_mode & 0o077, 0)
        self.assertEqual(list((self.root / "run/wifi").glob("new.*.conf")), [])
        self.assertEqual(len(self.events()), 1)

    def test_late_association_without_second_join(self):
        self.assertIn("Still trying", self.command("up", code=1))
        self.assertEqual(len(self.events()), 1)
        event = self.events()[0]
        self.assertEqual(event.split()[2:], ["udhcpc", "-f", "-i", "wlan0", "-p",
                                            "./run/wifi/udhcpc.pid", "-S"])
        (self.root / "joined").touch()
        self.assertIn("Address: 192.0.2.10", self.command("status"))
        self.command("down")
        self.assertIn("stop " + event.split()[1], self.events())
        self.assertFalse((self.root / "run/wifi/udhcpc.pid").exists())

    def replace_waiting_join(self, initial, replacement, *, lease=False):
        # Hold the first link or address check until the second command returns.
        (self.root / "joined").unlink(missing_ok=True)
        (self.root / "resume").unlink(missing_ok=True)
        if lease:
            (self.root / "joined").touch()
        (self.root / ("pause-lease" if lease else "pause")).touch()
        starts = self.events()
        with subprocess.Popen(["./wifi", *initial], **self.options) as old:
            try:
                end = time.monotonic() + 2
                while not (self.root / "waiting").exists() and time.monotonic() < end:
                    time.sleep(0.01)
                self.assertTrue((self.root / "waiting").exists())
                (self.root / "waiting").unlink()
                (self.root / "joined").touch()
                self.command(*replacement)
            finally:
                (self.root / "resume").touch()
            output = old.communicate(timeout=3)[0]
            self.assertEqual(old.returncode, 1, output)
        new = self.events()[len(starts):]
        return sum(line.startswith("start ") for line in new)

    def test_overlapping_joins_and_down(self):
        for replacement in ("up", "down"):
            with self.subTest(replacement=replacement):
                starts = self.replace_waiting_join(["up"], [replacement])
                self.assertEqual(starts, int(replacement == "up"))

    def test_replace_during_lease_wait(self):
        # The old caller must fail even if a new client already has an address.
        for action in (["down"], ["forget", "demo"], ["up"]):
            with self.subTest(action=action):
                before = len(self.events())
                starts = self.replace_waiting_join(["connect", "demo"], action, lease=True)
                events = self.events()[before:]
                self.assertEqual(events[1], "stop " + events[0].split()[1])
                self.assertEqual(starts, 2 if action == ["up"] else 1)
                pid = self.root / "run/wifi/udhcpc.pid"
                self.assertEqual(pid.exists(), action == ["up"])
                self.command("down")

    def test_replaced_join_cannot_overwrite_new_settings(self):
        starts = self.replace_waiting_join(["connect", "demo"], ["connect", "demo", "mock-only"])
        self.assertEqual(starts, 1)
        saved = self.root / "etc/wifi/networks/64656d6f.conf"
        self.assertIn("key_mgmt=WPA-PSK", saved.read_text())
        self.assertEqual(list((self.root / "run/wifi").glob("new.*.conf")), [])

    def test_forget_pending_join(self):
        starts = self.replace_waiting_join(["connect", "demo", "mock-only"], ["forget", "demo"])
        self.assertEqual(starts, 0)
        self.assertFalse((self.root / "etc/wifi/networks/64656d6f.conf").exists())
        self.assertFalse((self.root / "run/wifi/wpa.pid").exists())
        self.assertEqual((self.root / "run/wifi/wpa_supplicant.conf").read_text(),
                         "ctrl_interface=./run/wifi/ctrl\n")

    def test_forget_after_timeout_without_supplicant_pid(self):
        self.assertIn("Still trying", self.command("up", code=1))
        run = self.root / "run/wifi"
        client = (run / "udhcpc.pid").read_text().strip()
        # The supplicant exited, but udhcpc keeps trying independently.
        (run / "wpa.pid").unlink()
        self.command("forget", "example")
        self.assertIn("stop " + client, self.events())
        self.assertFalse((run / "udhcpc.pid").exists())
        (self.root / "joined").touch()
        self.assertIn("Address: none yet", self.command("status"))

    def test_forget_after_down_leaves_resolver_alone(self):
        (self.root / "joined").touch()
        self.command("up")
        self.command("down")
        # The runtime config survives down. Forget must not call stop again.
        dns = self.root / "etc/resolv.conf"
        dns.write_text("nameserver 192.0.2.53\n")
        self.command("forget", "example")
        self.assertEqual(dns.read_text(), "nameserver 192.0.2.53\n")

    def test_forget_unrelated_preserves_join(self):
        self.command("connect", "demo", code=1)
        live = self.root / "run/wifi/wpa_supplicant.conf"
        before = live.read_bytes(), self.events()
        self.command("forget", "example")
        self.assertEqual((live.read_bytes(), self.events()), before)

    def test_forget_one_of_many(self):
        for failed in (False, True):
            with self.subTest(failed=failed):
                (self.root / "joined").touch()
                self.command("connect", "demo", "mock-only")
                self.command("up")
                live = self.root / "run/wifi/wpa_supplicant.conf"
                self.assertIn("psk=", live.read_text())
                if failed:
                    (self.root / "fail-reload").touch()
                previous = self.events()
                output = self.command("forget", "demo")
                updates = self.events()[len(previous):]
                self.assertEqual(updates[0], "reload")
                self.assertNotIn("psk=", output)
                self.assertNotIn("psk=", live.read_text())
                self.assertNotIn("demo", live.read_text())
                self.assertIn("ssid=6578616d706c65", live.read_text())
                self.assertEqual(live.stat().st_mode & 0o077, 0)
                for pid in ("wpa.pid", "udhcpc.pid"):
                    self.assertEqual((self.root / "run/wifi" / pid).exists(), not failed)

    def test_repeated_ssid(self):
        name = "abcd" * 8
        self.command("connect", name, code=1)
        self.assertTrue((self.root / "etc/wifi/networks" / (name.encode().hex() + ".conf")).exists())
        self.command("forget", name)
        self.assertFalse((self.root / "run/wifi/wpa.pid").exists())

    def test_reset_replaces_the_background_client(self):
        self.command("up", code=1)
        first = self.events()[0].split()[1]
        (self.root / "etc/wifi/auto").touch()
        (self.root / "joined").touch()
        self.assertIn("192.0.2.10", self.command("reset"))
        self.assertIn("stop " + first, self.events())
        self.assertEqual(sum(line.startswith("start ") for line in self.events()), 2)

    def test_start_failures_are_reported(self):
        (self.root / "fail-wpa").touch()
        out = self.command("connect", "demo", "mock-only", code=1)
        self.assertIn("wpa_supplicant did not start", out)
        self.assertEqual(list((self.root / "run/wifi").glob("new.*.conf")), [])
        self.assertFalse((self.root / "etc/wifi/networks/64656d6f.conf").exists())
        self.assertEqual(self.events(), [])
        (self.root / "fail-wpa").unlink()
        (self.root / "joined").touch()
        (self.root / "fail-dhcp").touch()
        self.assertIn("DHCP client did not start", self.command("up", code=1))


if __name__ == "__main__":
    unittest.main()
