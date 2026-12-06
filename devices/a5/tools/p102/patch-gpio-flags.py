#!/usr/bin/env python3
"""patch-gpio-flags.py in.bin out.bin PIN=FLAG [PIN=FLAG ...]
Flip the flags cell of "<&gpio PIN FLAG>" references inside the DTB embedded in a staging bundle (same size,
no rebuild): e.g. 231=1 makes reset-gpios active-low."""
import struct, sys
d = bytearray(open(sys.argv[1], 'rb').read())
for a in sys.argv[3:]:
    pin, flag = (int(x) for x in a.split('='))
    pat = struct.pack('>I', pin)
    n = 0
    p = 0
    while True:
        p = d.find(pat, p)
        if p < 0: break
        # <phandle pin flags> : phandle is small and non-zero, flags 0 or 1
        if p >= 4 and p + 8 <= len(d) and 0 < struct.unpack('>I', d[p-4:p])[0] < 0x100 and struct.unpack('>I', d[p+4:p+8])[0] in (0, 1):
            d[p+4:p+8] = struct.pack('>I', flag); n += 1
        p += 4
    print(f"pin {pin}: patched {n} reference(s) to flag {flag}")
open(sys.argv[2], 'wb').write(d)
