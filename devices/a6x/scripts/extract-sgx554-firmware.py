#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Danro / danrogit
# Carried from the ipad4-p103 branch for the A6X tree.
"""extract-sgx554-firmware.py -- the SGX554MP4 microkernel (iPad 4 / A6X), out of
the user's own kernelcache.

    python3 scripts/extract-sgx554-firmware.py <kernelcache> <out.fw>

<kernelcache> is iPad3,6 8.4.1 (12H321) kernelcache.release.p103 in any of the
forms it comes in: the IMG3 file with the DATA payload already decrypted, the
"complzss" blob, or the decompressed Mach-O (kernel.bin).  An encrypted IMG3
needs the key: SGX_KC_IV / SGX_KC_KEY (hex) in the environment.

Same as scripts/extract-sgx-firmware.py does for the iPad mini, from the kext
com.apple.driver.IMGSGX554 (class SGXDriver554):

    __DATA,__data   0x154c8 bytes   the microkernel, its boot program
    __TEXT,__const  0x300 bytes     the PDS program templates

Output: a 64-byte header ("SGX554FW", the layout of extract-sgx-firmware.py's),
then the two sections.  Both are checked against the 12H321 hashes.
"""

import hashlib
import importlib.util
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "sgx543x", os.path.join(HERE, "..", "..", "a5", "scripts", "extract-sgx-firmware.py"))
x = importlib.util.module_from_spec(spec)

BUILD = "12H321"
DATA_SIZE = 0x154c8
DATA_SHA256 = "ef97ed5e798148508f6db1c4cface13002e9242d0794182ea7d24d2d45fb337d"
CONST_SIZE = 0x300
CONST_SHA256 = "c250a9d492be0d30c683ce06cd8951c86ceeadb9b738cfc7475c1c45b7f51b91"


def lzss(comp, outlen):
    """Apple's complzss; the window starts as spaces (the 543 script's does not
    matter for its kernelcache, this one's does)."""
    N, F, THR = 4096, 18, 2
    text = bytearray(b" " * N)
    r = N - F
    out = bytearray()
    si, n = 0, len(comp)
    flags = 0
    while len(out) < outlen and si < n:
        flags >>= 1
        if not flags & 0x100:
            flags = comp[si] | 0xFF00
            si += 1
        if flags & 1:
            c = comp[si]
            si += 1
            out.append(c)
            text[r] = c
            r = (r + 1) & (N - 1)
        else:
            if si + 1 >= n:
                break
            i = comp[si] | ((comp[si + 1] & 0xF0) << 4)
            j = (comp[si + 1] & 0x0F) + THR
            si += 2
            for k in range(j + 1):
                c = text[(i + k) & (N - 1)]
                out.append(c)
                text[r] = c
                r = (r + 1) & (N - 1)
    return bytes(out[:outlen])


def kernel(path):
    raw = open(path, "rb").read()
    if raw[:4] == b"\xce\xfa\xed\xfe":
        return raw
    if raw[:4] == b"3gmI":
        plain, plain_len = x.img3decrypt().parse_img3(raw)
        key, iv = os.environ.get("SGX_KC_KEY"), os.environ.get("SGX_KC_IV")
        if plain[:8] != b"complzss":
            if not (key and iv):
                x.fail("kernelcache is encrypted: set SGX_KC_KEY and SGX_KC_IV")
            plain = x.AES.new(bytes.fromhex(key), x.AES.MODE_CBC,
                              bytes.fromhex(iv)).decrypt(plain)[:plain_len]
        raw = plain
    if raw[:8] != b"complzss":
        x.fail("not a kernelcache (no Mach-O, IMG3 or complzss)")
    return lzss(raw[0x180:], struct.unpack_from(">I", raw, 0x0C)[0])


def main():
    if len(sys.argv) != 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    spec.loader.exec_module(x)
    kc = kernel(sys.argv[1])
    top = x.segments(kc, 0) or x.fail("kernelcache is not a 32-bit Mach-O")
    pt_va, pt_off = top["__PRELINK_TEXT"][:2]

    def va2off(va):
        return va - pt_va + pt_off

    found = None
    for base in range(pt_off, len(kc) - 28, 0x1000):
        if struct.unpack_from("<I", kc, base)[0] != x.MH_MAGIC:
            continue
        segs = x.segments(kc, base)
        try:
            caddr, csize, _ = segs["__TEXT"][2]["__cstring"]
        except (KeyError, TypeError):
            continue
        if b"SGXDriver554\0" in kc[va2off(caddr):va2off(caddr) + csize]:
            found = segs
            break
    if not found:
        x.fail("no IMGSGX554 kext in this kernelcache")
    daddr, dsize, _ = found["__DATA"][2]["__data"]
    caddr, csize, _ = found["__TEXT"][2]["__const"]
    # The last 0xac bytes of __data are the kext's own object pointers, which
    # differ from one kernelcache to the next; the microkernel and its boot
    # program end at 0x154c8.
    data = kc[va2off(daddr):va2off(daddr) + DATA_SIZE]
    const = kc[va2off(caddr):va2off(caddr) + csize]
    for name, blob, size, sha in (("__data", data, DATA_SIZE, DATA_SHA256),
                                  ("__const", const, CONST_SIZE, CONST_SHA256)):
        if len(blob) != size or hashlib.sha256(blob).hexdigest() != sha:
            x.fail(f"{name} is not the {BUILD} one (size 0x{len(blob):x})")
    hdr = struct.pack("<8s7I16s", b"SGX554FW", 1, 0x40, len(data),
                      0x40 + len(data), len(const), daddr, caddr, BUILD.encode())
    hdr += b"\0" * (0x40 - len(hdr))
    with open(sys.argv[2], "wb") as fh:
        fh.write(hdr + data + const)
    print(f"  {sys.argv[2]}: microkernel 0x{len(data):x} + templates "
          f"0x{len(const):x} bytes from IMGSGX554 ({BUILD})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
