#!/usr/bin/env python3
"""Patch the runtime variant block (phys 0x80001000 = bundle offset 0x1000) of a staging bundle.
usage: mkvariant.py in.bin out.bin SCTLR_CLEAR SCTLR_SET TTBR_XOR ACTLR_SET PMD_CLEAR PMD_SET MMU_PROBE LOG_SKIP   (hex, missing = 0)"""
import struct, sys
src, dst = sys.argv[1], sys.argv[2]
vals = ([int(x, 16) for x in sys.argv[3:11]] + [0] * 8)[:8]
d = bytearray(open(src, 'rb').read())
assert not any(d[0x1000:0x1020]), "variant block not empty"
d[0x1000:0x1020] = struct.pack('<8I', *vals)
open(dst, 'wb').write(d)
