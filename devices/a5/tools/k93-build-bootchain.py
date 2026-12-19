#!/usr/bin/env python3
"""Build K93/12H321 RAM boot images. Offline only: no USB or storage writes.

BOARD_MODEL=iPad2,2 builds the iPad 2 GSM's (K94AP): the same iBoot build
(2261.30.37) with the same layout, so every offset and guard below is the
K93's and only the stock images and their pins differ."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
FW = ROOT / 'build/k93/firmware-12H321'
OUT = ROOT / 'build/k93/bootchain-v2'
MODELS = {
    'iPad2,1': ('k93', {
        'iBSS': '5f28aa43dba148c1a8ee77fb0d3f065751e3c86139c5ce802b4cb5239389de28',
        'iBEC': '8c033bd9a90ab80329ae205152337052ca95d87266c2c75fce65fe980b440c4d',
    }),
    'iPad2,2': ('k94', {
        'iBSS': '9d30c291c0b8fca156f3ade63b4b22b78e5cbb866d3cb485cea4104ba7e1c1a8',
        'iBEC': '89017d6b1489cf0cfa1b555021c7b36fcf30ced1d0c73c47c1137cf6f74abdb9',
    }),
}
MODEL = os.environ.get('BOARD_MODEL') or 'iPad2,1'
if MODEL not in MODELS:
    raise SystemExit(f'BOARD_MODEL={MODEL}: iPad2,1 or iPad2,2')
BOARD, PINS = MODELS[MODEL]

def main():
    OUT.mkdir(parents=True, exist_ok=True)
    for name, pin in PINS.items():
        src = FW / f'{name}.{BOARD}.RELEASE.dfu.dec'
        data = src.read_bytes()
        if hashlib.sha256(data).hexdigest() != pin:
            raise SystemExit(f'{name}: incorrect stock firmware')
        subprocess.run(['iBoot32Patcher', str(src), str(OUT / f'{name}.sigpatched')], check=True)
    spec = importlib.util.spec_from_file_location('autogo', ROOT / 'scripts/patch-ibec-autogo.py')
    patch = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(patch)
    patch.HOOK_OFF = 0x2366c
    patch.TRAMPOLINE_OFF = 0x45c80
    patch.CACHE_FLUSH = 0x9ff20f84
    patch.DONE_FLAG = 0x9ff4b2b0
    patch.USB_CONTINUE = 0x9ff200e0
    data = bytearray((OUT / 'iBEC.sigpatched').read_bytes())
    stock = (FW / f'iBEC.{BOARD}.RELEASE.dfu.dec').read_bytes()
    # Startup's ARM code copies [base, image_end), then clears [bss_start,
    # bss_end). File-tail zeros are NOT a code cave: the first experiment put
    # the trampoline exactly at BSS start and startup erased it. Use only the
    # alignment padding after immutable text and before initialized data.
    image_end, text_end, data_start, data_end, bss_start, bss_end = struct.unpack_from('<6I', stock, 0x314)
    if (image_end, text_end, data_start, data_end, bss_start, bss_end) != (
            0x9ff46e80, 0x9ff45c74, 0x9ff46000, 0x9ff46e80, 0x9ff46e80, 0x9ff4cd38):
        raise SystemExit('Unexpected K93 startup section layout')
    cave_start = patch.IBOOT_BASE + patch.TRAMPOLINE_OFF
    cave_end = cave_start + patch.TRAMPOLINE_MAX
    if not text_end <= cave_start < cave_end <= data_start <= bss_start:
        raise SystemExit('Trampoline is outside preserved text alignment padding')
    for off in range(0, len(stock)-3, 4):
        if cave_start <= struct.unpack_from('<I', stock, off)[0] < cave_end:
            raise SystemExit(f'Stock image references candidate cave at {off:#x}')
    # Verify the entire overwritten original ep4 tail, including its literal
    # and continuation, not just the four-byte hook.
    expected = bytes.fromhex('1a480121017005f10800bde8b040fcf731bd')
    if stock[0x2366c:0x2367e] != expected:
        raise SystemExit('K93 ep4 tail differs from the audited firmware')
    if struct.unpack_from('<I', stock, 0x236d8)[0] != patch.DONE_FLAG:
        raise SystemExit('K93 done flag differs')
    if any(data[patch.TRAMPOLINE_OFF:patch.TRAMPOLINE_OFF+128]):
        raise SystemExit('Code cave is not zero-filled')
    info = patch.patch_autogo(data)
    # Model startup relocation followed by BSS clearing. The old 0x46e80
    # location fails this check; the new trampoline must survive byte-exact.
    runtime = bytearray(bss_end - patch.IBOOT_BASE)
    copied = image_end - patch.IBOOT_BASE
    runtime[:copied] = data[:copied]
    runtime[bss_start-patch.IBOOT_BASE:bss_end-patch.IBOOT_BASE] = bytes(bss_end-bss_start)
    begin, end = patch.TRAMPOLINE_OFF, patch.TRAMPOLINE_OFF + info['tramp_size']
    if runtime[begin:end] != data[begin:end]:
        raise SystemExit('Startup would erase or fail to copy trampoline')
    allowed = set(range(patch.HOOK_OFF, patch.HOOK_OFF+4)) | set(range(patch.TRAMPOLINE_OFF,patch.TRAMPOLINE_OFF+info['tramp_size']))
    original = (OUT / 'iBEC.sigpatched').read_bytes()
    if len(data) != len(original) or any(a != b and i not in allowed for i,(a,b) in enumerate(zip(data,original))):
        raise SystemExit('Patch changed unexpected bytes')
    (OUT / 'iBEC.autogo').write_bytes(data)
    sys.path.insert(0, str(ROOT / 'scripts'))
    from img3pack import pack_plain, parse_tags
    packed = pack_plain((FW / f'iBEC.{BOARD}.RELEASE.dfu').read_bytes(), bytes(data))
    if any(tag == b'GABK' for _,tag,_,_ in parse_tags(packed)):
        raise SystemExit('kDFU iBEC must not contain a KBAG')
    for off,tag,total,size in parse_tags(packed):
        if tag == b'ATAD' and packed[off+12:off+12+size] != data:
            raise SystemExit('Repacked plaintext differs')
    (OUT / 'iBEC.autogo.plain.dfu').write_bytes(packed)
    manifest = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in OUT.iterdir() if p.is_file() and p.name != 'manifest.json'}
    (OUT / 'manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print(f'{BOARD.upper()} bootchain built and verified offline; hardware boot NOT yet tested')

if __name__ == '__main__':
    main()
