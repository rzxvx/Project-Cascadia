#!/usr/bin/env python3
"""Run wifi status against a temporary interface and simulated iw and ip."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

WIFI = Path(__file__).resolve().parents[1] / "initramfs/usr/bin/wifi"
LINK = "Connected to 02:00:00:00:00:01 (on wlan0)\n\tSSID: Test Hall\n\tsignal: -52 dBm"
RADIO = "default via 192.0.2.1 dev wlan0 metric 20"
USB = "default via 198.51.100.1 dev usb0 metric 100"
STUBS = r"""
iw() {
    echo "$*" >> calls
    printf '%s\n' "$LINK"
    return "${LINK_RC:-0}"
}
ip() {
    case "$*" in
        "-4 addr show wlan0") echo '  inet 192.0.2.7/24'; return "${ADDR_RC:-0}" ;;
        "-4 route show default"|"route show default") printf '%s\n' "$ROUTES"; return "${ROUTE_RC:-0}" ;;
        *) return 1 ;;
    esac
}
"""


class WifiStatus(unittest.TestCase):
    def status(self, **changes):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "wlan0").mkdir()
            for name in ("awk", "sed", "grep", "head"):
                (root / name).symlink_to(shutil.which(name))
            code = WIFI.read_text().replace("/sys/class/net/", "./").replace("DIR=/etc/wifi", "DIR=.")
            env = dict(PATH=tmp, LINK=LINK, ROUTES=RADIO, LC_ALL="C")
            env.update(changes)
            result = subprocess.run(["/bin/sh", "-s", "status"], input=STUBS + code, cwd=tmp,
                                    env=env, capture_output=True, text=True, timeout=5, check=True)
            self.assertEqual(result.stderr, "")
            self.assertEqual((root / "calls").read_text().splitlines(), ["dev wlan0 link"])
            return result.stdout.split("Joins at boot:")[0].splitlines()

    def test_one_link_snapshot_without_default(self):
        self.assertEqual(self.status(ROUTES=""), [
            "Connected to Test Hall (02:00:00:00:00:01), signal -52 dBm",
            "Address: 192.0.2.7/24", "No IPv4 default route."])

    def test_all_defaults(self):
        routes = USB + "\n" + RADIO + "\n192.0.2.0/24 dev wlan0"
        self.assertEqual(self.status(ROUTES=routes)[2:], ["IPv4 " + USB, "IPv4 " + RADIO])

    def test_multipath(self):
        hops = ["    nexthop dev wlan0 weight 1", "    nexthop dev usb0 weight 1"]
        routes = "\n".join(["default metric 10", *hops])
        self.assertEqual(self.status(ROUTES=routes)[2:], ["IPv4 default metric 10", *hops])

    def test_failed_queries_discard_partial_output(self):
        self.assertEqual(self.status(LINK_RC="1"), ["Could not read the Wi-Fi link."])
        self.assertEqual(self.status(ADDR_RC="1", ROUTE_RC="1")[1:],
                         ["Address: unavailable", "Could not read IPv4 routes."])

    def test_disconnected(self):
        self.assertEqual(self.status(LINK="Not connected."), ["Wi-Fi is up, not connected."])


if __name__ == "__main__":
    unittest.main()
