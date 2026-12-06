#!/usr/bin/env python3
"""Extract and decrypt the iPhone 4S's stock firmware, for the boot chain.

    python3 tools/n94-extract-firmware.py [IPSW]

IPSW is iPhone4,1_8.4.1_12H321_Restore.ipsw (Apple still serves it; about
1.5 GB).  Without it, the four files already fetched from it are read out of
build/n94/ipsw/ -- what `./cascadia n94 firmware` gets with HTTP range
requests when no whole IPSW is here, since only these four are needed.

Into build/n94/firmware-12H321/:

    DeviceTree.n94ap.img3, iBSS.n94.RELEASE.dfu, iBEC.n94.RELEASE.dfu,
    kernelcache.release.n94      the stock img3s
    *.dec                        their decrypted payloads
    adt.txt                      Apple's DeviceTree as text (src/dtparse.py)
    kernelcache.12H321.n94.macho the kernelcache, uncompressed
    manifest.json                sizes and hashes

The keys are the build's public ones (theapplewiki's Keys:Donner 12H321
(iPhone4,1), the same values in tihmstar's fwkeydb, keys/firmware/
iPhone4,1/0x8940/12H321); nothing here needs a device secret.
"""
from contextlib import redirect_stdout
import hashlib
import io
import json
from pathlib import Path
import struct
import sys
import zipfile

from Crypto.Cipher import AES

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
sys.path.insert(0, str(ROOT / 'src'))
from img3decrypt import parse_img3
from dtparse import parse_node, print_node

IPSW_NAME = 'iPhone4,1_8.4.1_12H321_Restore.ipsw'
PARTIAL = ROOT / 'build/n94/ipsw'
OUT = ROOT / 'build/n94/firmware-12H321'

# Public firmware decryption material, not device/user credentials.
# https://theapplewiki.com/wiki/Keys:Donner_12H321_(iPhone4,1)
PARTS = {
    'DeviceTree.n94ap.img3':
        ('70860c7ffbd16f51b4ac998eda7db70d',
         'ca597a5833a96eafcf4316790a25f37fb2593b2da170b0c5e855c4fab93c2469'),
    'iBSS.n94.RELEASE.dfu':
        ('147cdef921ed14a5c10631c5e6e02d1e',
         '6ea1eb62a9f403ee212c1f6b3039df093963b46739c6093407190fe3d750c69c'),
    'iBEC.n94.RELEASE.dfu':
        ('b9f99de35e106350d89af30482249df3',
         '03d3ecffe7df8729a85df6eafc96ee78bead7822f63ebab21016ac4157dee793'),
    'kernelcache.release.n94':
        ('d98ab32f9db9f1bc72ff25a4c226f3b9',
         '7bdb23aa85a6de247a1aacde70b7ace76b0f4a4c5dd9de4e1e55183cbe4040fd'),
}


def lzss(comp, outlen):
    """Apple's complzss: 4 KiB window, 18-byte matches, flag bit 1 = literal."""
    N, F, THR = 4096, 18, 2
    text = bytearray(N)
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


def read_parts(ipsw):
    """{name: raw img3} from a whole IPSW, or from build/n94/ipsw."""
    raw = {}
    if ipsw is not None:
        with zipfile.ZipFile(ipsw) as archive:
            for name in PARTS:
                entries = [n for n in archive.namelist() if Path(n).name == name]
                if len(entries) != 1:
                    raise SystemExit(f'expected exactly one {name} in {ipsw}, found {len(entries)}')
                raw[name] = archive.read(entries[0])
        return raw
    for name in PARTS:
        p = PARTIAL / name
        if not p.is_file():
            raise SystemExit(
                f'no {name} in {PARTIAL} and no IPSW given.\n'
                f'    ./cascadia n94 firmware downloads the four files it needs;\n'
                f'    or pass a whole {IPSW_NAME}.')
        raw[name] = p.read_bytes()
    return raw


def find_ipsw():
    if len(sys.argv) > 1:
        p = Path(sys.argv[1])
        if not p.is_file():
            raise SystemExit(f'no IPSW at {p}')
        return p
    # devices/a5, then the repository's top (in the build container the tree
    # is mounted at /cascadia, so there may be no parent above it)
    candidates = [ROOT / IPSW_NAME]
    for p in ROOT.parents:
        candidates.append(p / IPSW_NAME)
    for c in candidates:
        if c.is_file():
            return c
    return None


def main():
    ipsw = find_ipsw()
    OUT.mkdir(parents=True, exist_ok=True)
    records = {}
    raw = read_parts(ipsw)

    for name, (iv, key) in PARTS.items():
        data = raw[name]
        cipher, size = parse_img3(data)
        plain = AES.new(bytes.fromhex(key), AES.MODE_CBC,
                        bytes.fromhex(iv)).decrypt(cipher)[:size]

        if name.startswith('DeviceTree'):
            node, end = parse_node(plain, 0)
            if end != len(plain):
                raise SystemExit('DeviceTree has unexpected trailing bytes')
            model = node['props'].get('model', b'').rstrip(b'\0').decode()
            if model.removeprefix('Apple ') != 'iPhone4,1':
                raise SystemExit(f'unexpected board {model!r}, not an iPhone 4S')
            text = io.StringIO()
            with redirect_stdout(text):
                print_node(node, '/')
            (OUT / 'adt.txt').write_text(text.getvalue())
            print(f'Validated Apple DeviceTree: {model}, {end} bytes')

        if name.startswith('kernelcache'):
            if plain[:8] != b'complzss':
                raise SystemExit('kernelcache did not decrypt to complzss')
            outlen = struct.unpack_from('>I', plain, 0x0C)[0]
            macho = lzss(plain[0x180:], outlen)
            if struct.unpack_from('<I', macho, 0)[0] != 0xFEEDFACE:
                raise SystemExit('kernelcache is not a 32-bit Mach-O')
            (OUT / 'kernelcache.12H321.n94.macho').write_bytes(macho)
            print(f'Kernelcache: {len(macho)} bytes, Mach-O')

        (OUT / name).write_bytes(data)
        (OUT / (name + '.dec')).write_bytes(plain)
        records[name] = {'size': len(plain),
                         'sha256': hashlib.sha256(plain).hexdigest()}

    (OUT / 'manifest.json').write_text(json.dumps(records, indent=2) + '\n')
    print(f'Extracted {len(records)} components to {OUT}')


if __name__ == '__main__':
    main()
