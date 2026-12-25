#!/usr/bin/env python3
"""Derive the P103 12H321 RAM boot chain from the extracted stock IMG3 files.

The guarded byte changes reproduce the P103 images used for the manual RAM
boot. Stock IMG3 files must never be passed directly to ``flash``.
"""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile


REPO = Path(__file__).resolve().parents[3]
TOOLS = REPO / "devices/a5/scripts"
FIRMWARE = REPO / "devices/a6x/build/firmware"
IBSS_IV = "1d99e780d96c32a25ca7e4b1c7fe14c0"
IBSS_KEY = "4e2c14927693d61e1da375e340061521c9376007163f6ab55afbe1a03b901fd3"
IBEC_IV = "edcb09e4654f10318856f4d27d31d999"
IBEC_KEY = "18898da62750874c3ef2ecd64d8e6dfc3af5f381221e56dcbf16ed36b496a084"

STOCK = {
    "iBSS.p103.RELEASE.dfu": "d5c845da6fa9ed5044e43887aa1f1c593d7094d19ea08f3bdbba9ed59407d470",
    "iBEC.p103.RELEASE.dfu": "6e3facb8954ae944120e280192521bf5012981910b19247859c626c102116294",
}
DECRYPTED = {
    "iBSS": "a9595f7225ab2cc9f9835133935cc3c059ddf0ab1f6d3037696fe245a14b10fa",
    "iBEC": "ec6fc5c1fe041db19369290d22a72a59795e0856b0d30e5d2d6293e5e7ea000d",
}
PATCHED = {
    "iBSS.patched": "e42f5f4357b51edba8592420304d75d64a364d08a6578596c65b9f4e0bc2f3ee",
    "iBEC.autogo.raw": "cd007b6a7934610fc3473c27fcc5d59424a45744bc771887d46d232e0ba1dbf3",
    "iBEC.patched.autogo.dfu": "17e0484d365eec919b46225a09feb4f8cff6407c69dc549ba0a04092a49add94",
    "iBEC.patched.autogo.plain.dfu": "0809c27a22fa26ed5039d39893d8d11784b64b222788fbf5dababb95ef424b1f",
}


def fail(message: str) -> None:
    raise SystemExit(f"error: {message}")


def verify(path: Path, expected: str) -> bytes:
    if not path.is_file():
        fail(f"missing {path}; run ./cascadia ipad4 firmware first")
    data = path.read_bytes()
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected:
        fail(f"{path.name} hash is {actual}, expected {expected}; refusing to patch a different firmware")
    return data


def run(tool: str, *args: object) -> None:
    subprocess.run([sys.executable, str(TOOLS / tool), *(str(arg) for arg in args)], check=True)


def patch(data: bytes, offset: int, old: bytes, new: bytes) -> bytes:
    if len(old) != len(new) or data[offset : offset + len(old)] != old:
        fail(f"unexpected boot image bytes at {offset:#x}; refusing to apply the P103 patch")
    out = bytearray(data)
    out[offset : offset + len(new)] = new
    return bytes(out)


def main() -> None:
    ibss_stock = FIRMWARE / "iBSS.p103.RELEASE.dfu"
    ibec_stock = FIRMWARE / "iBEC.p103.RELEASE.dfu"
    for name, digest in STOCK.items():
        verify(FIRMWARE / name, digest)

    # Work in a private directory; publish only after every hash is checked.
    with tempfile.TemporaryDirectory(prefix="p103-boot-", dir=FIRMWARE) as dirname:
        tmp = Path(dirname)
        ibss_dec, ibec_dec = tmp / "iBSS.dec", tmp / "iBEC.dec"
        run("img3decrypt.py", ibss_stock, ibss_dec, IBSS_IV, IBSS_KEY)
        run("img3decrypt.py", ibec_stock, ibec_dec, IBEC_IV, IBEC_KEY)
        ibss = verify(ibss_dec, DECRYPTED["iBSS"])
        ibec = verify(ibec_dec, DECRYPTED["iBEC"])

        # iBSS: signature-check branch only. The stock USB receive path stays.
        ibss = patch(ibss, 0x69E2, bytes.fromhex("fff799fd"), bytes.fromhex("00201860"))
        ibss_out = tmp / "iBSS.patched"
        ibss_out.write_bytes(ibss)
        verify(ibss_out, PATCHED[ibss_out.name])

        # P103 iBEC: branch to the short-packet auto-go trampoline. The cave
        # ends at 0x45438, before the nonzero PMGR table at 0x45455.
        hook = bytes.fromhex("1ff0acbc")
        trampoline = bytes.fromhex(
            "0c4b98474ff0000007ee150fbff34f8fbff36f8f4ff0004108474bf6b060"
            "cbf6f4700121017005f10800bde8b040dcf7b7bf0000cc31f2bf"
        )
        ibec = patch(ibec, 0x25AA4, bytes.fromhex("1a480121"), hook)
        ibec = patch(ibec, 0x45400, bytes(len(trampoline)), trampoline)
        ibec_out = tmp / "iBEC.autogo.raw"
        ibec_out.write_bytes(ibec)
        verify(ibec_out, PATCHED[ibec_out.name])

        encrypted = tmp / "iBEC.patched.autogo.dfu"
        plaintext = tmp / "iBEC.patched.autogo.plain.dfu"
        run("img3encrypt.py", ibec_stock, ibec_out, encrypted, IBEC_IV, IBEC_KEY)
        run("img3pack.py", ibec_stock, ibec_out, plaintext)
        verify(encrypted, PATCHED[encrypted.name])
        verify(plaintext, PATCHED[plaintext.name])

        for path in (ibss_out, ibec_out, encrypted, plaintext):
            os.replace(path, FIRMWARE / path.name)
            print(f"ready: {FIRMWARE / path.name}")


if __name__ == "__main__":
    main()
