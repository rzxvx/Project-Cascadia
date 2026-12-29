#!/usr/bin/env python3
"""Exercise Bluetooth and both desktop launchers with private real D-Bus daemons.

Only fixture Unix sockets, pid files and machine IDs are used. No host system
bus, packages, services or device nodes are changed. DESKTOP_SETUP_SOURCE can
select the unchanged setup script for a regression control.
"""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = Path(os.environ.get("DESKTOP_SETUP_SOURCE", ROOT / "tools/desktop/xfce-setup.sh"))


class SystemBusTest(unittest.TestCase):
    def setUp(self):
        for tool in ("dbus-daemon", "dbus-send", "dbus-uuidgen", "timeout", "sh", "flock"):
            if not shutil.which(tool):
                self.skipTest(tool + " unavailable")
        self.tmp = tempfile.TemporaryDirectory(prefix="desktop-bus-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.pidfile = self.root / "dbus.pid"
        self.socket = self.root / "system_bus_socket"
        self.config = self.root / "system.conf"
        self.config.write_text(f'''<busconfig>
<type>system</type><fork/><listen>unix:path={self.socket}</listen>
<pidfile>{self.pidfile}</pidfile>
<policy context="default"><allow user="*"/><allow own="*"/>
<allow send_destination="*"/><allow receive_sender="*"/></policy>
</busconfig>''')
        self.env = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS="unix:path=" + str(self.socket))
        self.children = []
        self.addCleanup(self.cleanup_daemons)
        self.helper = self.root / "cascadia-system-bus"
        helper = (ROOT / "initramfs/usr/bin/cascadia-system-bus").read_text()
        self.helper.write_text(self.isolate(helper))
        self.helper.chmod(0o700)
        xfce = SOURCE.read_text().split("# The system bus:", 1)[1].split("# touchegg", 1)[0]
        self.script = self.isolate("# The system bus:" + xfce)
        setup = (ROOT / "tools/desktop/labwc/labwc-setup.sh").read_text()
        labwc = setup.split("# the system bus, for the programs", 1)[1].split("# seatd hands", 1)[0]
        self.labwc = self.isolate("# the system bus, for the programs" + labwc)

    def isolate(self, block):
        # Run the actual system bus code only on fixture paths. An absolute
        # helper name keeps command -v from ever discovering a host starter.
        block = block.replace("cascadia-system-bus", str(self.helper))
        block = block.replace("/run/dbus", str(self.root))
        block = block.replace("dbus-uuidgen --ensure", "dbus-uuidgen --ensure=" + str(self.root / "machine-id"))
        return block.replace("dbus-daemon --system", "dbus-daemon --config-file=" + str(self.config))

    def bluetooth(self):
        # Only the radio and chip are simulated. The generated desktop
        # launchers and Bluetooth must all reach the same private bus.
        text = (ROOT / "initramfs/usr/bin/bluetooth").read_text()
        for path in ("/run/bluetooth", "/var/lib/bluetooth", "/var/lib/dbus",
                     "/sys/class/bluetooth/hci0"):
            text = text.replace(path, str(self.root))
        text = text.replace("/usr/lib/bluetooth/bluetoothd", self.helper.name)
        # timeout executes a program, so a shell function cannot stand in
        # for bluetoothctl. Use an absolute path to avoid the host radio.
        ctl = self.root / "bluetoothctl"
        ctl.write_text("#!/bin/sh\necho 'Controller 02:00:00:00:00:01'\necho 'Powered: yes'\n")
        ctl.chmod(0o700)
        text = text.replace("bluetoothctl", str(ctl))
        return """
set -- on
apk() { exit 1; }
pidof() { [ "$1" = bluetoothd ]; }
setsid() { exit 1; }
""" + self.isolate(text)

    def cleanup_daemons(self):
        # Only this test's configured daemon may be stopped, even if a test
        # deliberately put an invalid or reused PID in the fixture file.
        if self.pidfile.exists():
            value = self.pidfile.read_text().strip()
            if value.isdigit():
                pid = int(value)
                try:
                    cmd = Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")
                    if ("--config-file=" + str(self.config)).encode() in cmd:
                        os.kill(pid, signal.SIGCONT)
                        os.kill(pid, signal.SIGTERM)
                except (ProcessLookupError, FileNotFoundError):
                    pass
        for process in self.children:
            if process.poll() is None:
                process.send_signal(signal.SIGCONT)
                process.terminate()
            process.wait(timeout=3)

    def ready(self):
        return subprocess.run([
            "timeout", "1", "dbus-send", "--system", "--type=method_call",
            "--print-reply", "--reply-timeout=500", "--dest=org.freedesktop.DBus",
            "/org/freedesktop/DBus", "org.freedesktop.DBus.ListNames",
        ], env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0

    def start(self):
        p = subprocess.Popen(["dbus-daemon", "--config-file=" + str(self.config), "--nofork"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.children.append(p)
        for _ in range(50):
            if self.ready():
                return p
            time.sleep(0.02)
        self.fail("Private fixture bus did not start")

    def run_block(self, block=None):
        return subprocess.run(["sh", "-s"], input=block or self.script, text=True,
                              env=self.env, capture_output=True, timeout=15)

    def test_parallel_boot(self):
        # Widen the race window and count starts even if a loser could
        # otherwise get away with observing a successful second probe.
        attempts = self.root / "attempts"
        self.helper.write_text(self.helper.read_text().replace(
            "timeout 5 dbus-daemon", f"echo start >> {attempts}\nsleep 0.2\ntimeout 5 dbus-daemon"))
        with ThreadPoolExecutor(3) as pool:
            for result in pool.map(self.run_block, (self.bluetooth(), self.script, self.labwc)):
                self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertTrue(self.ready())
        self.assertEqual(attempts.read_text().splitlines(), ["start"])
        # A persistent daemon must not keep the startup lock.
        subprocess.run(["flock", "-n", str(self.root / "cascadia-start.lock"), "true"], check=True)

    def test_labwc_can_continue_when_bluetooth_must_stop(self):
        self.pidfile.write_text(str(os.getpid()))
        for block in (self.bluetooth(), self.script):
            result = self.run_block(block)
            self.assertNotEqual(result.returncode, 0, result.stdout)
        result = self.run_block(self.labwc)
        self.assertEqual(result.returncode, 0)
        self.assertIn("starting without", result.stderr)
        self.assertEqual(self.pidfile.read_text(), str(os.getpid()))
        self.assertFalse(self.socket.exists())

    def test_socket_with_a_different_owner_is_retained(self):
        with socket.socket(socket.AF_UNIX) as sock:
            sock.bind(str(self.socket))
            self.pidfile.write_text("4000000")
            self.assertNotEqual(self.run_block(self.bluetooth()).returncode, 0)
            self.assertTrue(self.socket.is_socket())
            self.assertEqual(self.pidfile.read_text(), "4000000")

    def test_daemon_success_without_a_bus_is_rejected(self):
        text = self.helper.read_text()
        self.helper.write_text(text.replace("timeout 5 dbus-daemon", "timeout 5 true"))
        result = self.run_block(self.bluetooth())
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("did not answer after startup", result.stderr)
        self.assertFalse(self.socket.exists())

    def test_older_image_without_helper(self):
        self.helper.unlink()
        result = self.run_block(self.labwc)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.ready())
        pid = self.pidfile.read_text()
        result = self.run_block()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.pidfile.read_text(), pid)

    def test_cold_start(self):
        result = self.run_block()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.ready())

    def test_live_bus_is_reused(self):
        p = self.start()
        result = self.run_block()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(int(self.pidfile.read_text()), p.pid)
        self.assertTrue(self.ready())

    def test_crashed_bus_socket_and_pid_are_recovered(self):
        p = self.start()
        p.kill()
        p.wait(timeout=3)
        self.assertTrue(self.socket.is_socket())
        self.assertEqual(int(self.pidfile.read_text()), p.pid)
        result = self.run_block()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(self.ready(), "A leftover socket is not a working bus")
        self.assertNotEqual(int(self.pidfile.read_text()), p.pid)

    def test_live_unresponsive_bus_is_not_replaced(self):
        p = self.start()
        p.send_signal(signal.SIGSTOP)
        result = self.run_block()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(int(self.pidfile.read_text()), p.pid)
        self.assertIsNone(p.poll())

    def test_invalid_pid_file_is_retained(self):
        self.pidfile.write_text("not-a-pid\n")
        result = self.run_block()
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.pidfile.read_text(), "not-a-pid\n")
        self.assertFalse(self.socket.exists())

    def test_unowned_socket_is_retained(self):
        with socket.socket(socket.AF_UNIX) as sock:
            sock.bind(str(self.socket))
        result = self.run_block()
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(self.socket.is_socket())
        self.assertFalse(self.pidfile.exists())


if __name__ == "__main__":
    unittest.main()
