#!/usr/bin/env python3
"""Exercise the on-device charge reporter against temporary sysfs fixtures."""
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "tools" / "charge-report.sh"
BASE = {
    "charger/armed": "Y",
    "apple-pmu-usb/type": "USB",
    "apple-pmu-usb/online": "1",
    "apple-pmu-usb/input_current_limit": "1000000",
    "battery/type": "Battery",
    "battery/present": "1",
    "battery/status": "Charging",
    "battery/capacity": "45",
    "battery/current_now": "615000",
    "battery/voltage_now": "3918000",
    "battery/temp": "282",
}


class ChargeReport(unittest.TestCase):
    def snapshot(self, changes, code):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, value in {**BASE, **changes}.items():
                if value is None:
                    continue
                if name == "charger/armed":
                    path = root / "module/apple_pmu_charger/parameters/armed"
                else:
                    path = root / "class/power_supply" / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(value + "\n")
                path.chmod(0o444)

            def contents():
                return {p.relative_to(root): p.read_bytes() for p in root.rglob("*") if p.is_file()}

            before = contents()
            result = subprocess.run(["sh", str(SCRIPT), "--sysfs", str(root)],
                                    capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, code, result.stderr + result.stdout)
            self.assertEqual(contents(), before)
            header, stamp, *rows = result.stdout.splitlines()
            self.assertEqual(header, "attribute\tread_state\tvalue")
            self.assertRegex(stamp, r"^sample_start_utc\tread\t\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$")
            return {key: (state, value) for key, state, value in (line.split("\t") for line in rows)}

    def test_charging(self):
        self.assertEqual(self.snapshot({}, 0), {key: ("read", value) for key, value in BASE.items()})

    def test_discharge_while_connected(self):
        rows = self.snapshot({"battery/status": "Discharging", "battery/current_now": "-240000",
                              "battery/temp": "-15", "charger/armed": "N"}, 0)
        self.assertEqual(rows["apple-pmu-usb/online"], ("read", "1"))
        self.assertEqual(rows["battery/current_now"], ("read", "-240000"))
        self.assertEqual(rows["battery/temp"], ("read", "-15"))
        self.assertEqual(rows["charger/armed"], ("read", "N"))

    def test_missing_charger(self):
        rows = self.snapshot({"charger/armed": None, "apple-pmu-usb/type": None}, 2)
        self.assertEqual(rows["charger/armed"], ("unavailable", "-"))
        self.assertNotIn("apple-pmu-usb/input_current_limit", rows)
        self.assertEqual(rows["battery/capacity"], ("read", "45"))

    def test_unknown_or_absent_battery(self):
        for value, state in [(None, "unavailable"), ("0", "read"), ("garbled", "invalid")]:
            with self.subTest(value=value):
                rows = self.snapshot({"battery/present": value}, 2)
                self.assertEqual(rows["battery/present"][0], state)
                self.assertNotIn("battery/current_now", rows)

    def test_invalid_or_missing_readings(self):
        changes = {"battery/status": "Charging\nFull", "battery/voltage_now": "65535000",
                   "battery/current_now": "junk", "battery/temp": "62804", "battery/capacity": "101",
                   "apple-pmu-usb/online": None, "apple-pmu-usb/input_current_limit": "-1"}
        rows = self.snapshot(changes, 2)
        for key, value in changes.items():
            self.assertEqual(rows[key], ("unavailable" if value is None else "invalid", "-"))

    def test_zero_and_unknown(self):
        rows = self.snapshot({"battery/current_now": "0", "battery/status": "Unknown",
                              "battery/capacity": "0", "apple-pmu-usb/online": "0"}, 0)
        self.assertEqual(rows["battery/current_now"], ("read", "0"))
        self.assertEqual(rows["battery/status"], ("read", "Unknown"))
        self.assertEqual(rows["apple-pmu-usb/online"], ("read", "0"))

    def test_wrong_supply_kind(self):
        rows = self.snapshot({"battery/type": "Mains"}, 2)
        self.assertNotIn("battery/current_now", rows)


if __name__ == "__main__":
    unittest.main()
