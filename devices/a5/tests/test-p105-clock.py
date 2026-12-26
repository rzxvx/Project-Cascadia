"""Run the boot and lease clock workers with local, simulated time and routes."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest


BOOT = Path(__file__).resolve().parents[1] / "initramfs"
HOOKS = ["etc/udhcpc/post-" + e + "/90-cascadia-wifi-clock" for e in ("bound", "renew")]


class ClockTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name)
        for name in ("flock", "grep", "setsid", "timeout"):
            path = shutil.which(name)
            if not path:
                self.skipTest(name + " unavailable")
            (self.dir / name).symlink_to(path)
        self.env = {"PATH": str(self.dir), "D": str(self.dir)}
        self.put("uptime", "10.00 0.00")
        self.put("route", "default via 192.0.2.1 dev wlan0")
        self.script("ip", 'read -r route < "$D/route"; echo "$route"')
        self.script("date", 'echo "mock time"')
        self.script("sleep", '''
            read -r t rest < "$D/uptime"
            echo "$((${t%%.*} + $1)).00 0.00" > "$D/uptime"
            echo delay >> "$D/delays"
        ''')
        self.script("ntpd", '''
            echo "$*" >> "$D/attempts"
            if [ -f "$D/pause" ]; then
                while [ -f "$D/pause" ]; do /bin/sleep 0.02; done
            fi
            if [ -f "$D/fail" ]; then exit 1; fi
        ''')
        # Restrict PATH to the fixture and selected system utilities.
        # The worker never runs a real network client or writes system paths.
        self.worker = self.script("p105-clock", self.local("sbin/p105-clock"))
        self.bound, self.renew = [self.script("hook-" + str(i), self.local(path))
                                  for i, path in enumerate(HOOKS)]
        stage = (BOOT / "sbin/p105-stage2").read_text()
        scope = stage.split(" clock --\n", 1)[1].split("# ----", 1)[0]
        self.stage = self.script("boot", scope.replace("/sbin/p105-clock", '"$D/p105-clock"'))

    def put(self, name, value):
        (self.dir / name).write_text(value + "\n")

    def script(self, name, code):
        path = self.dir / name
        path.write_text("#!/bin/sh\n" + code)
        path.chmod(0o755)
        return path

    def local(self, path):
        p = BOOT / path
        self.assertTrue(os.access(p, os.X_OK))
        return (p.read_text().replace("/proc/uptime", '"$D/uptime"')
                .replace("/run/cascadia-", '"$D"/cascadia-')
                .replace("/dev/kmsg", '"$D/kmsg"')
                .replace("/sbin/p105-clock", '"$D/p105-clock"'))

    def run_cmd(self, *args, interface="wlan0", ok=True):
        result = subprocess.run(args, cwd=self.dir, capture_output=True, text=True,
                                env=dict(self.env, interface=interface), timeout=8)
        self.assertEqual(result.returncode == 0, ok, result.stderr)

    def wait_for(self, name):
        for _ in range(200):
            if (self.dir / name).exists() and (self.dir / name).stat().st_size:
                return
            time.sleep(0.025)
        self.fail("timed out waiting for " + name)

    def attempts(self):
        path = self.dir / "attempts"
        lines = path.read_text().splitlines() if path.exists() else []
        for line in lines:
            self.assertEqual(line, "-n -q -p pool.ntp.org")
        return len(lines)

    def test_refresh_seeded_root(self):
        # Extract only the clock copy block. Redirect both ends to fixtures.
        source = (BOOT / "init").read_text()
        start = source.index("    p105_put /sbin/p105-clock ")
        block = source[start:source.index("    # The digitizer", start)]
        for name in ("cp", "mkdir"):
            (self.dir / name).symlink_to(shutil.which(name))
        self.env["SRC"] = str(BOOT)
        refresh = self.script("refresh", 'p105_put() { cp -p "$SRC$1" "$2"; }\n' +
                              block.replace("/newroot", "newroot"))
        target = self.dir / "newroot"
        (target / "sbin").mkdir(parents=True)
        self.run_cmd(refresh)
        for path in ["sbin/p105-clock", *HOOKS]:
            self.assertEqual((target / path).read_bytes(), (BOOT / path).read_bytes())
            self.assertTrue(os.access(target / path, os.X_OK))
        (target / HOOKS[0]).write_text("local hook")
        (target / HOOKS[1]).unlink()
        (target / HOOKS[1]).symlink_to("local-symlink")
        self.run_cmd(refresh)
        self.assertEqual((target / HOOKS[0]).read_text(), "local hook")
        self.assertFalse((target / HOOKS[1]).exists())
        self.assertTrue((target / HOOKS[1]).is_symlink())

    def test_late_address_after_offline_boot(self):
        self.put("route", "192.0.2.0/24 dev usb0")
        self.run_cmd(self.worker, "boot", ok=False)
        self.assertEqual(self.attempts(), 0)
        self.assertEqual(len((self.dir / "delays").read_text().splitlines()), 59)
        self.put("uptime", "900.00 0.00")
        self.put("route", "default via 192.0.2.1 dev wlan0")
        self.run_cmd(self.bound)
        self.wait_for("kmsg")
        self.assertEqual(self.attempts(), 1)

    def test_recent_sync_and_later_renewal(self):
        self.run_cmd(self.worker, "boot")
        self.put("uptime", "309.99 0.00")
        self.run_cmd(self.worker, "lease")
        self.assertEqual(self.attempts(), 1)
        (self.dir / "kmsg").unlink()
        self.put("uptime", "310.00 0.00")
        self.run_cmd(self.renew)
        self.wait_for("kmsg")
        self.assertEqual(self.attempts(), 2)

    def test_overlapping_lease_and_usb_boot(self):
        self.put("route", "default via 192.0.2.1 dev usb0 metric 1000")
        self.put("pause", "1")
        try:
            self.run_cmd(self.stage)
            self.wait_for("attempts")
            self.run_cmd(self.bound)
            self.run_cmd(self.renew)
            self.run_cmd(self.worker, "lease")
            self.assertFalse((self.dir / "kmsg").exists())
        finally:
            (self.dir / "pause").unlink()
        self.wait_for("kmsg")
        self.assertEqual(self.attempts(), 1)

    def test_lease_failure_can_recover(self):
        self.put("fail", "1")
        self.run_cmd(self.worker, "lease", ok=False)
        self.assertEqual(self.attempts(), 2)
        self.assertFalse((self.dir / "cascadia-clock.uptime").exists())
        (self.dir / "fail").unlink()
        self.run_cmd(self.worker, "lease")
        self.assertEqual(self.attempts(), 3)

    def test_missing_client_and_other_interfaces(self):
        for name in ("usb0", "", "wlan1"):
            self.run_cmd(self.bound, interface=name)
            self.run_cmd(self.renew, interface=name)
        (self.dir / "ntpd").unlink()
        self.run_cmd(self.worker, "boot")
        self.assertEqual(self.attempts(), 0)
        self.assertFalse((self.dir / "delays").exists())

    def test_query_timeout(self):
        # Model a timeout without making the test sleep 45 seconds.
        (self.dir / "timeout").unlink()
        self.script("timeout", '''
            echo "$*" >> "$D/timeouts"
            exit 124
        ''')
        self.run_cmd(self.worker, "lease", ok=False)
        self.assertEqual((self.dir / "timeouts").read_text().splitlines(),
                         ["-k 2 45 ntpd -n -q -p pool.ntp.org"] * 2)
        self.assertFalse((self.dir / "kmsg").exists())


if __name__ == "__main__":
    unittest.main()
