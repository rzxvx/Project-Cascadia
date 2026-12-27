#!/usr/bin/env python3
"""Check desktop auto and --boot with a private preference and a fake labwc."""
from pathlib import Path
import subprocess
import tempfile
import unittest


DESKTOP = Path(__file__).resolve().parents[1] / "tools/desktop/desktop.sh"


class DesktopAuto(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.marker = self.root / "etc/cascadia/desktop-boot-off"
        self.script = DESKTOP.read_text().replace("OFF=/etc/", "OFF=./etc/")
        self.assertIn("OFF=./etc/cascadia/desktop-boot-off\n", self.script)
        self.script = self.script.replace("/usr/local/bin", "./bin")
        self.script = self.script.replace("exec desktop-", "exec ./bin/desktop-")
        (self.root / "bin").mkdir()
        desktop = self.root / "bin/desktop-labwc"
        desktop.write_text("#!/bin/sh\necho started\n")
        desktop.chmod(0o755)

    def desktop(self, *args, ok=True):
        p = subprocess.run(["/bin/sh", "-c", self.script, "desktop", *args],
                           cwd=self.root, capture_output=True, text=True, timeout=5)
        self.assertEqual(p.returncode == 0, ok, p.stderr)
        if not ok:
            self.assertEqual(p.stdout, "")
            self.assertTrue(p.stderr)
        return p.stdout.strip()

    def test_boot_follows_saved_choice(self):
        self.assertEqual(self.desktop("auto"), "on")
        for choice in ("off", "off", "on", "on"):
            self.desktop("auto", choice)
            self.assertEqual(self.desktop("auto"), choice)
            self.assertEqual(self.desktop("--boot"), "started" if choice == "on" else "")

    def test_cannot_remove_marker(self):
        self.marker.mkdir(parents=True)
        self.desktop("auto", "on", ok=False)
        self.assertEqual(self.desktop("auto"), "off")
        self.assertEqual(self.desktop("--boot"), "")

    def test_cannot_create_directory(self):
        self.marker.parent.parent.mkdir()
        self.marker.parent.write_text("not a directory")
        self.desktop("auto", "off", ok=False)
        self.assertEqual(self.desktop("auto"), "on")

    def test_cannot_write_marker(self):
        self.marker.mkdir(parents=True)
        self.desktop("auto", "off", ok=False)


if __name__ == "__main__":
    unittest.main()
