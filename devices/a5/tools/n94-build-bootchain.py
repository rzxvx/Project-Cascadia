#!/usr/bin/env python3
"""Build the iPhone 4S's RAM boot images from 12H321, offline and verified.

    python3 tools/n94-build-bootchain.py

Needs build/n94/firmware-12H321/ (tools/n94-extract-firmware.py) and
iBoot32Patcher in the build image.  Into build/n94/bootchain/:

    iBSS.sigpatched                raw iBSS with the signature checks off:
                                   what kloader boots (tools/kdfu.sh)
    iBEC.autogo.plain.dfu          iBEC, signature checks off and the auto-go
                                   hook, packed as a plaintext img3: kDFU
                                   leaves the GID key locked, so it must have
                                   no KBAG (scripts/img3pack.py says why)

The hook is the same one the iPad 2's build uses, found at a different place
in this build.  iBEC 12H321's bulk-IN completion handler ends with

    9ff233d0  ldr r0, [pc, #0x68]    ; the done flag, 0x9ff48cb0
    9ff233d2  movs r1, #1
    9ff233d4  strb r1, [r0]
    9ff233d6  add.w r0, r5, #8
    9ff233da  pop.w {r4, r5, r7, lr}
    9ff233de  b.w 0x9ff1fe48         ; the stock Recovery path

-- byte-identical to the iPad 2's tail, so the same trampoline applies: it
jumps only when this completion's byte count ([r4,#0x10]) is short, i.e. at
EOF, and otherwise falls through exactly as stock.  The trampoline sits in
the alignment padding between the end of iBEC's text (0x9ff43730) and the
start of its initialized data (0x9ff44000) -- space startup copies but does
not clear, checked below against every literal in the image.

This build is offline: it reads the decrypted stock images, patches them and
verifies the result byte for byte.  Nothing here touches USB or a device.
"""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
FW = ROOT / 'build/n94/firmware-12H321'
OUT = ROOT / 'build/n94/bootchain'

# The decrypted stock payloads this patch was audited against.  A different
# iBEC is a different hook; refuse rather than guess.
PINS = {
    'iBSS': '6faddfe0f93e1a05126bd2bbf35800f11154909ca005d7822e74b115c0727188',
    'iBEC': '6fe0aaabc2bfd7a8f3e3393467e0423eecb1df5ead037a7584a22675fb07ab28',
}

# iBEC's startup section header, at its own +0x314: image_end, text_end,
# data_start, data_end, bss_start, bss_end (the iPad 2's layout, read out of
# this image).
SECTIONS = (0x9ff44880, 0x9ff43730, 0x9ff44000,
            0x9ff44880, 0x9ff44880, 0x9ff53668)

# Where the completion handler ends and what it returns to, read above.
HOOK_OFF = 0x233D0
HOOK_ORIG = bytes.fromhex('1a480121')          # ldr r0, [pc, #0x68]; movs r1, #1
DONE_FLAG = 0x9ff48cb0
USB_CONTINUE = 0x9ff1fe48
TRAMPOLINE_OFF = 0x43740                        # padding after text, before data
IBOOT_BASE = 0x9ff00000


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    for name, pin in PINS.items():
        src = FW / f'{name}.n94.RELEASE.dfu.dec'
        if not src.is_file():
            raise SystemExit(f'no {src} -- run tools/n94-extract-firmware.py first')
        data = src.read_bytes()
        if hashlib.sha256(data).hexdigest() != pin:
            raise SystemExit(f'{name}: not the audited 12H321 payload')
        subprocess.run(['iBoot32Patcher', str(src), str(OUT / f'{name}.sigpatched')],
                       check=True)

    stock = (FW / 'iBEC.n94.RELEASE.dfu.dec').read_bytes()
    if struct.unpack_from('<6I', stock, 0x314) != SECTIONS:
        raise SystemExit('unexpected 12H321 iBEC startup section layout')
    if stock[HOOK_OFF:HOOK_OFF + 18] != bytes.fromhex(
            '1a480121017005f10800bde8b040fcf733bd'):
        raise SystemExit('the 12H321 iBEC completion handler differs from the audited tail')
    if struct.unpack_from('<I', stock, 0x2343C)[0] != DONE_FLAG:
        raise SystemExit('the done flag differs from the audited image')

    text_end, data_start = SECTIONS[1], SECTIONS[2]
    cave_start = IBOOT_BASE + TRAMPOLINE_OFF
    cave_end = cave_start + 128
    if not text_end <= cave_start < cave_end <= data_start <= SECTIONS[4]:
        raise SystemExit('the trampoline is outside the preserved text padding')
    if any(stock[TRAMPOLINE_OFF:TRAMPOLINE_OFF + 128]):
        raise SystemExit('the code cave is not zero-filled')
    for off in range(0, len(stock) - 3, 4):
        v = struct.unpack_from('<I', stock, off)[0]
        if cave_start <= v < cave_end:
            raise SystemExit(f'stock image references the candidate cave at {off:#x}')

    spec = importlib.util.spec_from_file_location(
        'autogo', ROOT / 'scripts/patch-ibec-autogo.py')
    patch = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(patch)
    patch.HOOK_OFF = HOOK_OFF
    patch.HOOK_ORIG = HOOK_ORIG
    patch.TRAMPOLINE_OFF = TRAMPOLINE_OFF
    # No callable cache-flush entry in this iBEC; the trampoline issues the
    # maintenance itself (patch-ibec-autogo.py's INLINE_FLUSH).
    patch.CACHE_FLUSH = 0
    patch.DONE_FLAG = DONE_FLAG
    patch.USB_CONTINUE = USB_CONTINUE

    data = bytearray((OUT / 'iBEC.sigpatched').read_bytes())
    info = patch.patch_autogo(data)

    # The same relocation model the iPad 2's build runs: startup copies
    # [0, image_end) and clears bss, so the trampoline must survive both.
    runtime = bytearray(SECTIONS[5] - IBOOT_BASE)
    runtime[:SECTIONS[0] - IBOOT_BASE] = data[:SECTIONS[0] - IBOOT_BASE]
    runtime[SECTIONS[4] - IBOOT_BASE:SECTIONS[5] - IBOOT_BASE] = \
        bytes(SECTIONS[5] - SECTIONS[4])
    begin, end = TRAMPOLINE_OFF, TRAMPOLINE_OFF + info['tramp_size']
    if runtime[begin:end] != data[begin:end]:
        raise SystemExit('startup would erase or fail to copy the trampoline')

    allowed = set(range(HOOK_OFF, HOOK_OFF + 4)) | set(range(begin, end))
    original = (OUT / 'iBEC.sigpatched').read_bytes()
    if len(data) != len(original) or any(
            a != b and i not in allowed
            for i, (a, b) in enumerate(zip(data, original))):
        raise SystemExit('the patch changed bytes it should not have')

    (OUT / 'iBEC.autogo').write_bytes(data)
    sys.path.insert(0, str(ROOT / 'scripts'))
    from img3pack import pack_plain, parse_tags

    packed = pack_plain((FW / 'iBEC.n94.RELEASE.dfu').read_bytes(), bytes(data))
    if any(tag == b'GABK' for _, tag, _, _ in parse_tags(packed)):
        raise SystemExit('the kDFU iBEC must not carry a KBAG')
    for off, tag, total, size in parse_tags(packed):
        if tag == b'ATAD' and packed[off + 12:off + 12 + size] != data:
            raise SystemExit('the repacked plaintext differs')
    (OUT / 'iBEC.autogo.plain.dfu').write_bytes(packed)

    manifest = {p.name: hashlib.sha256(p.read_bytes()).hexdigest()
                for p in OUT.iterdir()
                if p.is_file() and p.name != 'manifest.json'}
    (OUT / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(f'iPhone 4S bootchain built and verified offline: '
          f'hook {HOOK_OFF:#x} -> trampoline {TRAMPOLINE_OFF:#x}')


if __name__ == '__main__':
    main()
