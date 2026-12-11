#!/usr/bin/env python3
"""nand-ftl-scan.py -- rebuild the iPad's disk0 from a raw NAND dump, offline.

Input: a directory of `nandctl dump` files, or the JSON manifest of a split
`ppn_dump` acquisition. Every data file has a corresponding .st status file.

A PPN page comes off the bus as four 4 KB logical pages, each laid out as
1024 data bytes, 16 bytes of FTL metadata, 3072 data bytes.  The metadata
(AppleSwissPPNFTL / iBEC's SFTL) is plain:

    0      u8   1 = user data
    1      u8   flags
    2..7   u48  write sequence (+1 per 4 KB written, interleaved over the dies)
    8..11  u32  LBA, in 4 KB units (media size determines the count)
    12..15 u32  sequence >> 16

No FTL context is needed to read the disk: for every LBA the copy with the
highest sequence is the live one.  (TRIMmed LBAs come back with stale data;
the filesystem above says they are free, so that does no harm.)

    nand-ftl-scan.py scan SOURCE MAP [MEDIA_BYTES] -> MAP (LBA -> page), stats
    nand-ftl-scan.py read SOURCE MAP LBA [N]       -> N x 4 KB to stdout
    nand-ftl-scan.py image SOURCE MAP OUT START N  -> disk0 [START*4K, +N*4K)
    nand-ftl-scan.py part SOURCE MAP OUT NAME      -> one LwVM partition

disk0 starts with an LwVM header (LBA 0): partition records at 0x200 (0x80
bytes: type, GUID, begin, end, attributes, UTF-16 name) and at 0x800 a map
of 1024 16/32 MB chunks, one u16 per physical chunk: 0xF000 the header, 0xF3FF
free, else partition << 12 | chunk within that partition.

The new MAP header records the media size and file count, followed by two
arrays: one signed 64-bit sequence (-1 = never written) and one unsigned
64-bit location (file << 32 | page << 2 | chunk) per LBA. Old 16 GB maps
remain readable.
"""
from array import array
import glob
import json
import mmap
import os
import re
import struct
import sys

PAGE = 16448
CHUNK = 4112
DEFAULT_MEDIA = 16000000000
MAGIC = b'FTLMAP2\0'
HEADER = struct.Struct('<8sQQII')


def dump_files(d):
    """[(data, bus, cau, first block, status)], in a fixed order."""
    out = []
    if os.path.isfile(d):
        with open(d) as f:
            manifest = json.load(f)
        paths = [(row['data'], row['status']) for row in manifest['segments']]
    else:
        paths = [(path, path + '.st') for path in
                 glob.glob(os.path.join(d, 'bus[01]-cau[0-9]*.bin'))]
    for path, status in paths:
        m = re.match(r'bus(\d)-cau(\d)(?:\.b(\d+))?\.bin$', os.path.basename(path))
        if not m:
            raise ValueError('invalid segment name ' + path)
        out.append((path, int(m.group(1)), int(m.group(2)), int(m.group(3) or 0), status))
    return sorted(out, key=lambda item: item[1:])


def scan(d, mapfile, media_bytes):
    if media_bytes <= 0 or media_bytes % 4096:
        raise ValueError('MEDIA_BYTES must be a positive multiple of 4096')
    nlba = media_bytes // 4096
    files = dump_files(d)
    if not files:
        raise ValueError('no NAND segments found')
    seqs = array('q', [-1]) * nlba
    where = array('Q', [0]) * nlba
    kinds = {}
    for fi, (path, bus, cau, first, status) in enumerate(files):
        name = os.path.basename(path)
        with open(status, 'rb') as f:
            st = f.read()
        if os.stat(path).st_size != len(st) * PAGE:
            raise ValueError('data/status size mismatch for ' + name)
        with open(path, 'rb') as f:
            pg = 0
            while True:
                buf = f.read(PAGE * 256)
                if not buf:
                    break
                for i in range(len(buf) // PAGE):
                    p = pg + i
                    if p >= len(st) or st[p] != 0x40:
                        continue
                    base = i * PAGE
                    for k in range(4):
                        m = buf[base + k * CHUNK + 1024:base + k * CHUNK + 1040]
                        kinds[m[0]] = kinds.get(m[0], 0) + 1
                        if m[0] != 1:
                            continue
                        seq = int.from_bytes(m[2:8], 'little')
                        lba = struct.unpack_from('<I', m, 8)[0]
                        if lba < nlba and seq > seqs[lba]:
                            seqs[lba] = seq
                            where[lba] = fi << 32 | p << 2 | k
                pg += len(buf) // PAGE
        print('%s: %d pages' % (name, pg), file=sys.stderr)
    with open(mapfile + '.part', 'wb') as out:
        out.write(HEADER.pack(MAGIC, media_bytes, nlba, len(files), PAGE))
        out.write(seqs.tobytes())
        out.write(where.tobytes())
    os.replace(mapfile + '.part', mapfile)
    mapped = sum(1 for s in seqs if s >= 0)
    print('metadata types seen: %s' % {hex(k): v for k, v in sorted(kinds.items())}, file=sys.stderr)
    print('LBAs mapped: %d of %d (%.1f%%)' % (mapped, nlba, 100.0 * mapped / nlba), file=sys.stderr)


class Disk:
    def __init__(self, d, mapfile):
        self.l2p = open(mapfile, 'rb')
        self.mm = mmap.mmap(self.l2p.fileno(), 0, access=mmap.ACCESS_READ)
        self.f = [open(f[0], 'rb') for f in dump_files(d)]
        if self.mm[:8] == MAGIC:
            _, self.media_bytes, self.nlba, file_count, page_size = HEADER.unpack_from(self.mm)
            if file_count != len(self.f) or page_size != PAGE or len(self.mm) != HEADER.size + 16 * self.nlba:
                raise ValueError('map geometry or file count differs from source')
            self.old = False
        else:
            self.media_bytes = DEFAULT_MEDIA
            self.nlba = DEFAULT_MEDIA // 4096
            if len(self.mm) != 12 * self.nlba:
                raise ValueError('unknown map format')
            self.old = True

    def read4k(self, lba):
        if not 0 <= lba < self.nlba:
            raise ValueError('LBA outside disk')
        if self.old:
            seq, w = struct.unpack_from('<qI', self.mm, lba * 12)
            fi, page, chunk = w >> 28, (w >> 2) & 0x3ffffff, w & 3
        else:
            seq = struct.unpack_from('<q', self.mm, HEADER.size + lba * 8)[0]
            w = struct.unpack_from('<Q', self.mm, HEADER.size + 8 * self.nlba + lba * 8)[0]
            fi, page, chunk = w >> 32, (w >> 2) & 0x3fffffff, w & 3
        if seq < 0:
            return None
        f = self.f[fi]
        off = page * PAGE + chunk * CHUNK
        f.seek(off)
        c = f.read(CHUNK)
        return c[:1024] + c[1040:]


def lwvm_part(disk, name):
    hdr = disk.read4k(0)
    if hdr is None:
        raise ValueError('LwVM header is unmapped')
    for i in range(struct.unpack_from('<I', hdr, 0x28)[0]):
        o = 0x200 + i * 0x80
        if hdr[o + 56:o + 0x80].decode('utf-16le').rstrip('\0') == name:
            chunks = struct.unpack_from('<1024H', hdr, 0x800)
            phys = {c & 0xfff: p for p, c in enumerate(chunks) if c >> 12 == i}
            return [phys[c] for c in range(len(phys))]
    raise SystemExit('no LwVM partition %r' % name)


def main():
    cmd, d, mapfile = sys.argv[1], sys.argv[2], sys.argv[3]
    if cmd == 'scan':
        scan(d, mapfile, int(sys.argv[4]) if len(sys.argv) > 4 else DEFAULT_MEDIA)
    elif cmd == 'read':
        disk = Disk(d, mapfile)
        lba, n = int(sys.argv[4], 0), int(sys.argv[5], 0) if len(sys.argv) > 5 else 1
        for i in range(n):
            sys.stdout.buffer.write(disk.read4k(lba + i) or b'\0' * 4096)
    elif cmd == 'image':
        disk = Disk(d, mapfile)
        start, n = int(sys.argv[5], 0), int(sys.argv[6], 0)
        missing = 0
        with open(sys.argv[4], 'wb') as out:
            for i in range(n):
                b = disk.read4k(start + i)
                if b is None:
                    missing += 1
                    b = b'\0' * 4096
                out.write(b)
        print('%d LBAs written, %d unmapped (zeros)' % (n, missing), file=sys.stderr)
    elif cmd == 'part':
        disk = Disk(d, mapfile)
        chunk = 4096
        while chunk * 1024 < disk.media_bytes:
            chunk <<= 1
        per = chunk // 4096
        missing = 0
        with open(sys.argv[4], 'wb') as out:
            for p in lwvm_part(disk, sys.argv[5]):
                for i in range(per):
                    b = disk.read4k(p * per + i)
                    if b is None:
                        missing += 1
                        b = b'\0' * 4096
                    out.write(b)
        print('%s: %d unmapped 4 KB blocks (zeros)' % (sys.argv[5], missing), file=sys.stderr)


if __name__ == '__main__':
    main()
