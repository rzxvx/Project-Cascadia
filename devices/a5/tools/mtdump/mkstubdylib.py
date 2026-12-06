#!/usr/bin/env python3
"""mkstubdylib.py FOO.tbd OUT.dylib -- a stub armv7 Mach-O dylib from a text stub's symbol list.

For linking with the ld64 on the iPad itself (odcctools, Cydia): iOS 8 keeps its
libraries in the dyld shared cache, so there are no real dylibs to link against and
that ld cannot read .tbd.  The stub has the install name and exported symbols only;
dyld binds against the real library at run time."""
import re, struct, sys

tbd, out = sys.argv[1:3]
t = open(tbd).read()
name = re.search(r"install-name:\s*'?([^'\n]+)'?", t).group(1)
syms = sorted(set(re.findall(r"_[A-Za-z0-9_]+", t.split("symbols:", 1)[1])))
MH_MAGIC, ARM, ARMV7, MH_DYLIB = 0xfeedface, 12, 9, 6
LC_SEGMENT, LC_SYMTAB, LC_DYSYMTAB, LC_ID_DYLIB, LC_VERSION_MIN_IPHONEOS = 1, 2, 0xb, 0xd, 0x25

strtab = b"\0" + b"".join(s.encode() + b"\0" for s in syms)
offs, o = [], 1
for s in syms:
    offs.append(o); o += len(s) + 1
nsyms = len(syms)

idname = name.encode() + b"\0"
idsz = (24 + len(idname) + 3) & ~3
seg_text_sz = 56 + 68                      # one section
seg_link_sz = 56
sizeofcmds = seg_text_sz + seg_link_sz + idsz + 24 + 80 + 16
hdr = 28
text_end = hdr + sizeofcmds
text_vm = 0x1000
link_off = 0x1000
symoff = link_off
stroff = symoff + nsyms * 12
strsize = (len(strtab) + 3) & ~3
link_size = nsyms * 12 + strsize

data = struct.pack("<7I", MH_MAGIC, ARM, ARMV7, MH_DYLIB, 5, sizeofcmds, 0x00000085)
# __TEXT, section __text at file offset text_end (inside the page), 4 bytes
sect_addr = text_end
data += struct.pack("<II16s8I", LC_SEGMENT, seg_text_sz, b"__TEXT", 0, text_vm, 0, text_vm, 5, 5, 1, 0)
data += struct.pack("<16s16s9I", b"__text", b"__TEXT", sect_addr, 4, sect_addr, 2, 0, 0, 0x80000400, 0, 0)
data += struct.pack("<II16s8I", LC_SEGMENT, seg_link_sz, b"__LINKEDIT", text_vm, 0x1000 * ((link_size + 0xfff) // 0x1000), link_off, link_size, 1, 1, 0, 0)
data += struct.pack("<6I", LC_ID_DYLIB, idsz, 24, 2, 0x10000, 0x10000)[:24] + idname + b"\0" * (idsz - 24 - len(idname))
data += struct.pack("<8I", LC_SYMTAB, 24, symoff, nsyms, stroff, strsize, 0, 0)[:24]
data += struct.pack("<20I", LC_DYSYMTAB, 80, 0, 0, 0, nsyms, nsyms, 0, *([0] * 12))
data += struct.pack("<4I", LC_VERSION_MIN_IPHONEOS, 16, 8 << 16, 8 << 16)
assert len(data) == text_end, (len(data), text_end)
data += b"\0" * (link_off - len(data))
for s, so in zip(syms, offs):
    data += struct.pack("<IBBHI", so, 0x0f, 1, 0, sect_addr)    # N_SECT | N_EXT, section 1
data += strtab + b"\0" * (strsize - len(strtab))
open(out, "wb").write(data)
print(f"{out}: {name}, {nsyms} symbols")
