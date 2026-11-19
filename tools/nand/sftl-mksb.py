#!/usr/bin/env python3
"""sftl-mksb.py -- build the 8 per-die raw images (128 x 16448 bytes) of one sequential SFTL superblock.

    sftl-mksb.py OUTDIR SEQ LBA [--flag F]

Chunk i = 0..4091 of the superblock lives on slot (i/4)%8 (slot = cau*2 + bus), page row i/32, chunk i%4:
  01 F <seq = SEQ+i, 6 bytes> <lba = LBA+i> <(SEQ+i)>>16>    then the 4096 data bytes around it (1024 | meta | 3072)
the last page (row 127, slot 7) is the BTOC: meta 1c <(4<<1)|F> <SEQ 6 bytes> <4092> <4 u16> ffff, data = one run
entry {0, SEQ>>16, LBA, 4092}, zeros after.  Format decoded from the 8.4.1 kext and checked byte for byte against
8 real superblocks (tools/nand/sftl-synth-check.py).  Files: OUTDIR/bus{B}_cau{C}.img.
"""
import os, struct, sys

PG, CH = 16448, 4112
N = 4092


def data_for(lba, i):
    tag = b"CASCADIA-SFTL-TEST lba=%d vba=%d " % (lba, i)
    return (tag * (4096 // len(tag) + 1))[:4096]


def build(seq, lba, flag=1):
    pages = {(b, c): bytearray(b"\xff" * (128 * PG)) for b in (0, 1) for c in range(4)}
    for i in range(4096):
        page, slot, k = i // 32, (i // 4) % 8, i % 4
        bus, cau = slot % 2, slot // 2
        if i < N:
            meta = bytes([1, flag]) + (seq + i).to_bytes(6, "little") + struct.pack("<II", lba + i, ((seq + i) >> 16) & 0xffffffff)
            data = data_for(lba + i, i)
        else:
            meta = bytes([0x1c, (4 << 1) | flag]) + seq.to_bytes(6, "little") + struct.pack("<IHH", N, 4, 0xffff)
            data = struct.pack("<IIII", 0, (seq >> 16) & 0xffffffff, lba, N) + bytes(4096 - 16) if k == 0 else bytes(4096)
        o = page * PG + k * CH
        pages[(bus, cau)][o:o + 1024] = data[:1024]
        pages[(bus, cau)][o + 1024:o + 1040] = meta
        pages[(bus, cau)][o + 1040:o + CH] = data[1024:]
    return pages


def build_runs(seq, runs, flag=0):
    """Like build(), for a superblock made of several LBA runs: runs = [(first_lba, [4096-byte data, ...]), ...] with
    4092 chunks in all (what iOS's garbage collector produces).  Entries are {offset, seq>>16, lba, span}."""
    chunks = [(lba + j, d) for lba, ds in runs for j, d in enumerate(ds)]
    assert len(chunks) == N, len(chunks)
    pages = {(b, c): bytearray(b"\xff" * (128 * PG)) for b in (0, 1) for c in range(4)}
    entries, i0 = [], 0
    for lba, ds in runs:
        entries.append((i0, ((seq + i0) >> 16) & 0xffffffff, lba, len(ds)))
        i0 += len(ds)
    btoc = b"".join(struct.pack("<IIII", *e) for e in entries)
    assert len(btoc) <= 4096
    for i in range(4096):
        page, slot, k = i // 32, (i // 4) % 8, i % 4
        bus, cau = slot % 2, slot // 2
        if i < N:
            lba, data = chunks[i]
            meta = bytes([1, flag]) + (seq + i).to_bytes(6, "little") + struct.pack("<II", lba, ((seq + i) >> 16) & 0xffffffff)
        else:
            meta = bytes([0x1c, (4 << 1) | flag]) + seq.to_bytes(6, "little") + struct.pack("<IHH", N, 4, 0xffff)
            data = (btoc + bytes(4096 - len(btoc))) if k == 0 else bytes(4096)
        o = page * PG + k * CH
        pages[(bus, cau)][o:o + 1024] = data[:1024]
        pages[(bus, cau)][o + 1024:o + 1040] = meta
        pages[(bus, cau)][o + 1040:o + CH] = data[1024:]
    return pages


if __name__ == "__main__":
    a = [x for x in sys.argv[1:] if not x.startswith("--")]
    flag = int(sys.argv[sys.argv.index("--flag") + 1]) if "--flag" in sys.argv else 1
    if flag in (0, 1) and len(a) >= 3:
        out, seq, lba = a[0], int(a[1], 0), int(a[2], 0)
        os.makedirs(out, exist_ok=True)
        for (b, c), img in build(seq, lba, flag).items():
            open(os.path.join(out, f"bus{b}_cau{c}.img"), "wb").write(img)
        print(f"wrote 8 images to {out}: seq {seq}..{seq + N - 1}, lba {lba}..{lba + N - 1}, flag {flag}")
    else:
        print(__doc__)
        sys.exit(2)
