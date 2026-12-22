#!/usr/bin/env python3
"""Extract the exact iPad2,5 13G36 validator kernelcache from its IMG3.

Input is the encrypted kernelcache copied from the installed iOS System or
from the owner's iPad2,5 9.3.5 IPSW. Output stays under build/ (never in git).
The IV and key below are public firmware decryption material, not credentials:
https://theapplewiki.com/wiki/Keys:Genoa_13G36_(iPad2,5)
"""
import argparse
import hashlib
from pathlib import Path
import struct
import sys
import zlib

from Crypto.Cipher import AES

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from img3decrypt import parse_img3  # noqa: E402

SOURCE_SHA256 = "52443f9d86d60cfc2ae4d878813237b9e5a4551c9aaa66aeb23818a1cae60478"
MACHO_SHA256 = "8eae16f060a71d4f3790385951588f8198d0f21cdb74146f9750941a3d764125"
IV = bytes.fromhex("ef7d4528d12537b348ba1efc37990155")
KEY = bytes.fromhex("942fc460cf137f002c50dfec269ebf00ad82cd23889d40f267ab2730db2661c9")


def lzss(comp: bytes, outlen: int) -> bytes:
    """Decode Apple's complzss stream (same format as k93-extract-firmware.py)."""
    window = bytearray(4096)
    r = 4096 - 18
    out = bytearray()
    pos = flags = 0
    while len(out) < outlen and pos < len(comp):
        flags >>= 1
        if not flags & 0x100:
            flags = comp[pos] | 0xFF00
            pos += 1
        if flags & 1:
            c = comp[pos]
            pos += 1
            out.append(c)
            window[r] = c
            r = (r + 1) & 4095
        else:
            if pos + 1 >= len(comp):
                break
            i = comp[pos] | ((comp[pos + 1] & 0xF0) << 4)
            count = (comp[pos + 1] & 0x0F) + 3
            pos += 2
            for k in range(count):
                c = window[(i + k) & 4095]
                out.append(c)
                window[r] = c
                r = (r + 1) & 4095
    return bytes(out[:outlen])


def extract(raw: bytes) -> bytes:
    if hashlib.sha256(raw).hexdigest() != SOURCE_SHA256:
        raise ValueError("IMG3 does not match the measured iPad2,5 13G36 kernelcache")
    ciphertext, plain_len = parse_img3(raw)
    plain = AES.new(KEY, AES.MODE_CBC, IV).decrypt(ciphertext)[:plain_len]
    if plain[:8] != b"complzss" or len(plain) < 0x180:
        raise ValueError("IMG3 did not decrypt to complzss")
    checksum, outlen, packed = struct.unpack_from(">III", plain, 8)
    if packed > len(plain) - 0x180 or outlen > 64 << 20:
        raise ValueError("invalid complzss sizes")
    macho = lzss(plain[0x180:0x180 + packed], outlen)
    if len(macho) != outlen or zlib.adler32(macho) & 0xFFFFFFFF != checksum:
        raise ValueError("kernelcache decompression checksum differs")
    if hashlib.sha256(macho).hexdigest() != MACHO_SHA256:
        raise ValueError("kernelcache does not match the measured 13G36 validator")
    return macho


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("img3", type=Path)
    ap.add_argument("output", type=Path)
    a = ap.parse_args()
    macho = extract(a.img3.read_bytes())
    a.output.parent.mkdir(parents=True, exist_ok=True)
    part = a.output.with_name(a.output.name + ".part")
    part.write_bytes(macho)
    part.replace(a.output)
    print(f"verified {a.output} ({len(macho)} bytes, SHA-256 {MACHO_SHA256})")


if __name__ == "__main__":
    main()
