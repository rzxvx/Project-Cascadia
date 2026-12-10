#!/usr/bin/env python3
"""Exercise the stock desktop menu with a simulated picker and power command."""
from pathlib import Path
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET


SETUP = Path(__file__).resolve().parents[1] / "tools/desktop/labwc/labwc-setup.sh"


def installed_file(path):
    return SETUP.read_text().split(f"cat > {path} <<'END'\n", 1)[1].split("\nEND\n", 1)[0]


class ShutdownMenu(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        menu = ET.fromstring(installed_file("/etc/xdg/labwc/menu.xml"))
        action = menu.find("./menu[@id='root-menu']/item[@label='Shut Down…']/action")
        self.assertIsNotNone(action)
        self.assertEqual(action.get("name"), "Execute")
        self.script = installed_file("/usr/local/bin/" + action.attrib["command"])
        for name, script in {
            "fuzzel": 'printf "%s\\n" "$*" >> prompts\n/bin/cat >> rows\n'
                      'printf "%s\\n" "$CHOICE"\nexit "$PICKER_STATUS"',
            "poweroff": 'echo invoked >> power-calls\nexit "$POWER_STATUS"',
        }.items():
            path = self.root / name
            path.write_text("#!/bin/sh\n" + script + "\n")
            path.chmod(0o755)

    def choose(self, choice, picker_status=0, power_status=0):
        return subprocess.run(
            ["/bin/sh", "-s"], input=self.script, text=True, cwd=self.root,
            env={"PATH": str(self.root), "CHOICE": choice, "PICKER_STATUS": str(picker_status),
                 "POWER_STATUS": str(power_status)}, capture_output=True, timeout=3,
        )

    def test_confirm_powers_off_once(self):
        self.assertEqual(self.choose("1").returncode, 0)
        self.assertEqual((self.root / "rows").read_text().splitlines(), ["Cancel", "Shut Down"])
        self.assertIn("--index", (self.root / "prompts").read_text().split())
        self.assertEqual((self.root / "power-calls").read_text().splitlines(), ["invoked"])

    def test_cancel_dismiss_or_bad_response_keeps_power_on(self):
        for choice, status in (("0", 0), ("", 0), ("2", 0), ("Shut Down", 0), ("1", 1)):
            with self.subTest(choice=choice, status=status):
                self.assertEqual(self.choose(choice, status).returncode, 0)
                self.assertFalse((self.root / "power-calls").exists())

    def test_failed_poweroff_reports_error_without_retrying(self):
        self.assertNotEqual(self.choose("1", power_status=1).returncode, 0)
        self.assertIn("Could not shut down", (self.root / "prompts").read_text())
        self.assertEqual((self.root / "power-calls").read_text().splitlines(), ["invoked"])


if __name__ == "__main__":
    unittest.main()
