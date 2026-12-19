#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""
ioreg2syscfg.py - the iPad 9's own calibration and addresses, from iOS's IORegistry
instead of the NAND (reading the iPad's NVMe makes the SEP panic and power it off).

  ioreg2syscfg.py OUT              the iPad connected, running iOS, trusting this computer
                                   (idevicediagnostics ioregentry multi-touch, bluetooth, wlan)
  ioreg2syscfg.py OUT DIR          the three plists saved in DIR as multi-touch.xml,
                                   bluetooth.xml and wlan.xml

OUT is a syscfg (see syscfg.py) with the keys the build reads:
  MtCl FfCl FPCL  touch calibration       (multi-touch: multi-touch-calibration, firefly-calibration,
                                           firefly-p100-calibration) -> the touch firmware
  WMac WCAL       Wi-Fi MAC, calibration  (wlan: local-mac-address, wifi-calibration-msf)
  BMac            Bluetooth MAC           (bluetooth: local-mac-address)
It holds the iPad's addresses: keep it in boot/inputs/j181/ (never published).
"""
import os
import plistlib
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import syscfg

SOURCES = [
    ("multi-touch", [("MtCl", "multi-touch-calibration"), ("FfCl", "firefly-calibration"),
                     ("FPCL", "firefly-p100-calibration")]),
    ("wlan", [("WMac", "local-mac-address"), ("WCAL", "wifi-calibration-msf")]),
    ("bluetooth", [("BMac", "local-mac-address")]),
]


def entry(name, src):
    if src:
        data = open(os.path.join(src, name + ".xml"), "rb").read()
    else:
        r = subprocess.run(["idevicediagnostics", "ioregentry", name], capture_output=True)
        data = r.stdout
        if r.returncode or not data.strip():
            raise SystemExit("idevicediagnostics ioregentry %s failed: is the iPad connected, "
                             "running iOS, unlocked and trusting this computer?" % name)
    plist = plistlib.loads(data)
    return plist.get("IORegistry", plist)


def main():
    if len(sys.argv) not in (2, 3):
        raise SystemExit(__doc__)
    src = sys.argv[2] if len(sys.argv) == 3 else None
    items = []
    for name, keys in SOURCES:
        e = entry(name, src)
        for key, prop in keys:
            if not isinstance(e.get(prop), bytes) or not e[prop]:
                raise SystemExit("%s has no %s" % (name, prop))
            items.append((key, e[prop]))
    open(sys.argv[1], "wb").write(syscfg.pack(items))
    os.chmod(sys.argv[1], 0o600)


if __name__ == "__main__":
    main()
