#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""extract-vxe380-firmware.py -- the video encoder's firmware (iPad 4 / A6X), out
of the user's own kernelcache.

    python3 scripts/extract-vxe380-firmware.py <kernelcache> <out.bin>

<kernelcache> is iPad3,6 8.4.1 (12H321) kernelcache.release.p103 in any of the
forms extract-sgx554-firmware.py takes, with the same environment for the key.

The encoder's MTX CPU runs a firmware that iOS keeps in the constants of the
kext com.apple.driver.AppleVXE380, one a generation of the core.  The A6X's core
(revision 3.2.4) takes the middle one ("H5"):

    code   0x8684 bytes   for the MTX's address 0x80900000
    data   0x4994 bytes   for 0x82888688 in its RAM

Output, what drivers/media/platform/apple/apple-vxe380.c loads: four little-
endian words ("VXE3", the code's size, the data's, the data's address), then the
code and the data.  Both are checked against the 12H321 hashes.
"""

import hashlib
import importlib.util
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "sgx554x", os.path.join(HERE, "extract-sgx554-firmware.py"))
s = importlib.util.module_from_spec(spec)

BUILD = "12H321"
DATA_ADDR = 0x82888688
# offset in the kext, size, SHA-256
CODE = (0x41b34, 0x8684, "53c9518fa0f95f108fffef6c714af71faf0e25872721bb2dfe658dcba3b027db")
DATA = (0x4a1b8, 0x4994, "c4cbdc1dd223e08370aea0d3971147d39679cab749be10d39f7ac72cf9d105af")


def main():
    if len(sys.argv) != 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    spec.loader.exec_module(s)
    s.spec.loader.exec_module(s.x)
    x = s.x
    kc = s.kernel(sys.argv[1])
    top = x.segments(kc, 0) or x.fail("kernelcache is not a 32-bit Mach-O")
    pt_va, pt_off = top["__PRELINK_TEXT"][:2]
    for base in range(pt_off, len(kc) - 28, 0x1000):
        if struct.unpack_from("<I", kc, base)[0] != x.MH_MAGIC:
            continue
        try:
            caddr, csize, _ = x.segments(kc, base)["__TEXT"][2]["__cstring"]
        except (KeyError, TypeError):
            continue
        off = caddr - pt_va + pt_off
        if b"AppleVXE380" in kc[off:off + csize]:
            break
    else:
        x.fail("no AppleVXE380 kext in this kernelcache")
    parts = []
    for name, (off, size, sha) in (("code", CODE), ("data", DATA)):
        blob = kc[base + off:base + off + size]
        if hashlib.sha256(blob).hexdigest() != sha:
            x.fail(f"the encoder firmware's {name} is not the {BUILD} one")
        parts.append(blob)
    with open(sys.argv[2], "wb") as fh:
        fh.write(struct.pack("<4s3I", b"VXE3", len(parts[0]), len(parts[1]), DATA_ADDR))
        fh.write(b"".join(parts))
    print(f"  {sys.argv[2]}: code 0x{len(parts[0]):x} + data 0x{len(parts[1]):x} bytes "
          f"from AppleVXE380 ({BUILD})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
