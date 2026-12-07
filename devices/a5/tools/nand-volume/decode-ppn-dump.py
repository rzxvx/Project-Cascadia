#!/usr/bin/env python3
"""Turn a ppn_dump dmesg capture into pages on disk, one file per page.

    decode.py block0-end.log out-dir

Lines look like:
    [  303.004663] ppn_dump: bank 0 block 0 page 0 status 0x40
    [  303.007054] ppn_dump: 00000000: 6e 64 72 47 ...
    [  303.087441] ppn_dump meta: 00000000: 3d af c9 08 ...
"""
import re
import sys
from pathlib import Path

HEAD = re.compile(r"ppn_dump: bank (\d+) block (\d+) page (\d+) status (0x[0-9a-f]+)")
DATA = re.compile(r"ppn_dump: ([0-9a-f]{8}): ((?:[0-9a-f]{2} )*[0-9a-f]{2})")
META = re.compile(r"ppn_dump meta: ([0-9a-f]{8}): ((?:[0-9a-f]{2} )*[0-9a-f]{2})")


def main():
    src, out = Path(sys.argv[1]), Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    key = None
    pages = {}
    for line in src.read_text(errors="replace").splitlines():
        m = HEAD.search(line)
        if m:
            key = tuple(int(x) for x in m.groups()[:3])
            pages[key] = {"status": m.group(4), "data": bytearray(8192), "meta": bytearray(32)}
            continue
        if key is None:
            continue
        m = DATA.search(line)
        if m:
            off = int(m.group(1), 16)
            b = bytes.fromhex(m.group(2).replace(" ", ""))
            pages[key]["data"][off:off + len(b)] = b
            continue
        m = META.search(line)
        if m:
            off = int(m.group(1), 16)
            b = bytes.fromhex(m.group(2).replace(" ", ""))
            pages[key]["meta"][off:off + len(b)] = b
    for (bank, block, page), p in sorted(pages.items()):
        name = out / f"bank{bank}-block{block}-page{page}"
        name.write_bytes(bytes(p["data"]))
        (out / f"{name.name}.meta").write_bytes(bytes(p["meta"]))
        print(f"{name.name}: status {p['status']} head {bytes(p['data'][:16]).hex()}")
        print(f"  meta {bytes(p['meta'][:32]).hex()}")


if __name__ == "__main__":
    main()
