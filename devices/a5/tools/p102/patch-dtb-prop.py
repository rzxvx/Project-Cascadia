#!/usr/bin/env python3
"""patch-dtb-prop.py in.bin out.bin NAME=VALUE [NAME=VALUE ...]
Rewrite the value of single-cell (u32) properties, by property name, in the DTB embedded in a staging bundle.
Same size, no rebuild.  VALUE may be hex.  Every node carrying the property is changed."""
import struct, sys
d = bytearray(open(sys.argv[1], 'rb').read())
want = {a.split('=')[0]: int(a.split('=')[1], 0) for a in sys.argv[3:]}
m = struct.pack('>I', 0xd00dfeed)
base = d.rfind(m, 0, d.find(struct.pack('>I', 0x4018)) if d.find(struct.pack('>I', 0x4018)) > 0 else len(d))
if base < 0: base = d.find(m)
off_struct, off_strings = struct.unpack_from('>II', d, base + 8)[0:2] if False else (struct.unpack_from('>I', d, base + 8)[0], struct.unpack_from('>I', d, base + 12)[0])
p = base + off_struct
n = 0
while True:
    tag = struct.unpack_from('>I', d, p)[0]; p += 4
    if tag == 1:
        while d[p]: p += 1
        p = (p + 4) & ~3
    elif tag == 3:
        ln, no = struct.unpack_from('>II', d, p); p += 8
        nm = bytes(d[base + off_strings + no:]).split(b'\0')[0].decode()
        if nm in want and ln == 4:
            d[p:p+4] = struct.pack('>I', want[nm]); n += 1
        p = (p + ln + 3) & ~3
    elif tag in (2, 4): pass
    elif tag == 9: break
    else: raise SystemExit(f"bad tag {tag:#x} at {p:#x}")
print(f"patched {n} property value(s)")
open(sys.argv[2], 'wb').write(d)
