#!/usr/bin/env python3
"""extract-vxd-firmware.py -- the video decoder's MTX firmware, out of the kernelcache.

    python3 scripts/extract-vxd-firmware.py <kernelcache.macho> <out.fw>

The input is the decrypted kernelcache build-firmware.sh leaves beside its
other output (kernelcache.12H321.macho).

The A5's video decoder is an Imagination PowerVR VXD390.  Its embedded MTX
processor runs firmware that iOS ships inside com.apple.driver.AppleVXD390,
in the kernelcache; it is Apple's and Imagination's, so this repository does
not carry it.  The kext describes it with a header in its __DATA,__const
(docs/research/p105-vxd.md):

    +0x00  char *   release tag     "REL_1472.1_10__FSA"
    +0x04  char *   build date      "24_09_2012-19:00:06"
    +0x08  u32      text size       (bytes)
    +0x0c  u32      data size
    +0x10  u32      data location   (offset in the MTX's data RAM)
    +0x14  void *   text
    +0x18  void *   data
    +0x1c  u32      0x98000000      (not used by the loader)
    +0x20  u32      0x4ab313b2      (also at data+0x18: a build signature)
    +0x24  void *   variable table  (id, data-RAM address) pairs
    +0x28  u32      its length

The kext starts the MTX at PC 0x80900000 (a literal in its code, not in the
header) with the text at code-RAM 0 and the data at data-RAM data-location.

Output: a 128-byte header, then the text, the data and the variable table.

    0x00  char[8]  "VXD390FW"
    0x08  u32      format version (1)
    0x0c  u32      text offset in this file    0x10  u32  text size
    0x14  u32      data offset in this file    0x18  u32  data size
    0x1c  u32      data location               0x20  u32  start PC
    0x24  u32      header +0x1c                0x28  u32  header +0x20
    0x2c  u32      variables offset            0x30  u32  variable count
    0x34  u32      tables offset (v2)
    0x38  char[24] release tag                 0x50  char[20] build date
    0x64  char[16] iOS build ("12H321")
    0x74  u32      VLC table size (v2)         0x78  u32  constant register count (v2)

Format 2 adds two tables the host sends with every H.264 slice, which the
kext keeps beside each other in one of its sections: the 0x410-byte VLC table
the firmware loads with its 0xe0 command, and the values of 22 consecutive
registers 0x08ec..0x0940 (stored as (0x04800000|reg, value) pairs).  The
tables offset points at the VLC table, then the register values (u32 each).
"""

import hashlib
import struct
import sys

BUILD = "12H321"
TEXT_SHA256 = "e0ca10412fdda69e953278972c96d6d9914100df6d4e3352ba0b66826964bf46"
DATA_SHA256 = "b2e0956d4c55e770e0ec5d6d9c362fc135e7481b4b3acecea61445264b808a33"
VLC_SHA256 = "251e799f9256dac2055c05ed3e4025c4389feea4ccac1cda4224edfbc202a1b9"
VLC_SIZE = 0x410
NCONST = 22
CONST_FIRST = 0x08ec
START_PC = 0x80900000
MH_MAGIC = 0xFEEDFACE
LC_SEGMENT = 1


def fail(msg):
    sys.exit("extract-vxd-firmware: " + msg)


def segments(buf, base):
    """{segname: (vmaddr, fileoff, {sectname: (addr, size, offset)})}"""
    magic, _, _, _, ncmds = struct.unpack_from("<5I", buf, base)
    if magic != MH_MAGIC:
        return None
    segs, off = {}, base + 28
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", buf, off)
        if cmd == LC_SEGMENT:
            name = buf[off + 8:off + 24].split(b"\0")[0].decode()
            vmaddr, _, fileoff, _ = struct.unpack_from("<4I", buf, off + 24)
            nsect = struct.unpack_from("<I", buf, off + 48)[0]
            sects = {}
            for k in range(nsect):
                s = off + 56 + k * 68
                sname = buf[s:s + 16].split(b"\0")[0].decode()
                addr, ssize, soff = struct.unpack_from("<3I", buf, s + 32)
                sects[sname] = (addr, ssize, soff)
            segs[name] = (vmaddr, fileoff, sects)
        off += size
    return segs


def main():
    if len(sys.argv) != 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    kc = open(sys.argv[1], "rb").read()
    top = segments(kc, 0) or fail("not a 32-bit Mach-O kernelcache")
    pt = top.get("__PRELINK_TEXT") or fail("no __PRELINK_TEXT")
    pt_va, pt_off = pt[0], pt[1]

    def va2off(va):
        return va - pt_va + pt_off

    def cstr(va):
        o = va2off(va)
        return kc[o:o + 64].split(b"\0")[0].decode("latin1")

    found = None
    for base in range(pt_off, len(kc) - 28, 0x1000):
        if struct.unpack_from("<I", kc, base)[0] != MH_MAGIC:
            continue
        segs = segments(kc, base)
        try:
            caddr, csize, _ = segs["__TEXT"][2]["__cstring"]
        except (KeyError, TypeError):
            continue
        if b"AppleVXD390UserClient\0" in kc[va2off(caddr):va2off(caddr) + csize]:
            found = (segs, caddr, csize)
            break
    if not found:
        fail("no AppleVXD390 kext in this kernelcache")
    segs, caddr, csize = found

    # The header is the word pair (tag, date) both pointing into __cstring.
    daddr, dsize, _ = segs["__DATA"][2]["__const"]
    hdr = None
    for a in range(daddr, daddr + dsize - 0x2c, 4):
        tag, date = struct.unpack_from("<II", kc, va2off(a))
        if caddr <= tag < caddr + csize and cstr(tag).startswith("REL_") \
                and caddr <= date < caddr + csize:
            hdr = a
            break
    if hdr is None:
        fail("no firmware header in AppleVXD390's __DATA,__const")
    (tag, date, tsize, dsz, dloc, tptr, dptr, f7, f8, vptr, nvars) = \
        struct.unpack_from("<11I", kc, va2off(hdr))
    text = kc[va2off(tptr):va2off(tptr) + tsize]
    data = kc[va2off(dptr):va2off(dptr) + dsz]
    varb = kc[va2off(vptr):va2off(vptr) + 8 * nvars]
    tag, date = cstr(tag), cstr(date)

    # The register pairs: (0x048008ec, v), (0x048008f0, v), ... ; the VLC
    # table ends where they start.
    pat = struct.pack("<I", 0x04800000 | CONST_FIRST)
    cands = []
    for sect in [x for seg in segs.values() for x in seg[2].values()]:
        o0 = va2off(sect[0])
        blob = kc[o0:o0 + sect[1]]
        i = blob.find(pat)
        while i >= 0:
            words = struct.unpack_from("<%dI" % (2 * NCONST), blob, i)
            if i % 4 == 0 and i >= VLC_SIZE and all(
                    words[2 * k] == 0x04800000 | (CONST_FIRST + 4 * k) for k in range(NCONST)):
                cands.append((blob[i - VLC_SIZE:i], words[1::2]))
            i = blob.find(pat, i + 4)
    if len(cands) != 1:
        fail(f"{len(cands)} candidates for the H.264 register table, want 1")
    vlc, consts = cands[0]
    vh = hashlib.sha256(vlc).hexdigest()
    if vh != VLC_SHA256:
        print(f"  note: VLC table differs from {BUILD}'s ({vh[:16]})", file=sys.stderr)

    th, dh = hashlib.sha256(text).hexdigest(), hashlib.sha256(data).hexdigest()
    if (TEXT_SHA256, DATA_SHA256) != (None, None) and \
            (th, dh) != (TEXT_SHA256, DATA_SHA256):
        print(f"  note: not the {BUILD} firmware the driver was written "
              f"against (text {th[:16]}, data {dh[:16]})", file=sys.stderr)

    t_off = 0x80
    d_off = t_off + len(text)
    v_off = d_off + len(data)
    x_off = v_off + len(varb)
    out = struct.pack("<8s12I24s20s16s2I", b"VXD390FW", 2, t_off, len(text),
                      d_off, len(data), dloc, START_PC, f7, f8, v_off, nvars,
                      x_off, tag.encode(), date.encode(), BUILD.encode(),
                      VLC_SIZE, NCONST)
    out = out[:0x80].ljust(0x80, b"\0")
    with open(sys.argv[2], "wb") as fh:
        fh.write(out + text + data + varb + vlc + struct.pack("<%dI" % NCONST, *consts))
    print(f"  {sys.argv[2]}: VXD390 MTX firmware {tag} ({date}): text 0x{tsize:x}, "
          f"data 0x{dsz:x} at 0x{dloc:x}, {nvars} variables")
    print(f"    sha256 text {th}\n    sha256 data {dh}\n    sha256 vlc  {vh}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
