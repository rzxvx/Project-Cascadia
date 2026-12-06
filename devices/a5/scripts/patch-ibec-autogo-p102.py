#!/usr/bin/env python3
"""
Patch iPad 4 (p102ap / A6X / S5L8955X) iBEC with the auto-go hook.
Hardened version: dynamically derives base, targets, and verifies build tag.
"""
from __future__ import annotations

import argparse
import os
import struct
import subprocess
import tempfile
from pathlib import Path

from capstone import CS_ARCH_ARM, CS_MODE_THUMB, Cs

EXPECTED_BUILD = b"iBoot-2261.30.37"
HOOK_OFF = 0x25AA4
HOOK_ORIG = bytes.fromhex("1a480121")
DEBUG = os.environ.get("AUTOGO_DEBUG") == "1"
DEBUG2 = os.environ.get("AUTOGO_DEBUG") == "2"
TRAMPOLINE_OFF = 0x47900 if DEBUG else 0x45400
TRAMPOLINE_MAX = 300 if DEBUG else (88 if DEBUG2 else 128)
PKT = 0x8000
RETURN = os.environ.get("AUTOGO_RETURN") == "1"
# The hook fires once per upload on this iBEC (not once per 0x8000 chunk), so a length test never sees EOF.
NOTEST = os.environ.get("AUTOGO_NOTEST", "1") == "1"


def iboot_base(data: bytes) -> int:
    val = struct.unpack_from("<I", data, 0x20)[0]
    return val & ~0xFFFFF


def link_asm(va: int, asm: str) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        (root / "patch.S").write_text(asm, encoding="ascii")
        (root / "patch.ld").write_text(f"SECTIONS {{ . = {va:#x}; .text : {{ *(.text*) }} }}\n", encoding="ascii")
        elf = root / "patch.elf"
        subprocess.run(
            [
                "arm-linux-gnueabihf-gcc",
                "-nostdlib",
                "-mthumb",
                "-Wl,--build-id=none",
                "-T",
                str(root / "patch.ld"),
                "-o",
                str(elf),
                str(root / "patch.S"),
            ],
            check=True,
            capture_output=True,
        )
        return subprocess.run(
            [
                "arm-linux-gnueabihf-objcopy",
                "-O",
                "binary",
                "-j",
                ".text",
                str(elf),
                "/dev/stdout",
            ],
            check=True,
            capture_output=True,
        ).stdout


def patch_autogo(data: bytearray) -> bytearray:
    # 1. Verify build tag
    if EXPECTED_BUILD not in data:
        raise SystemExit(f"error: input iBEC missing expected build tag {EXPECTED_BUILD!r}")

    base = iboot_base(data)
    print(f"[*] Verified build tag {EXPECTED_BUILD.decode()}, base = {hex(base)}")

    cs = Cs(CS_ARCH_ARM, CS_MODE_THUMB)

    # 2. Verify hook site bytes
    cur = bytes(data[HOOK_OFF : HOOK_OFF + 4])
    if cur != HOOK_ORIG:
        raise SystemExit(
            f"error: unexpected bytes @ {HOOK_OFF:#x}: {cur.hex()} (expected {HOOK_ORIG.hex()})"
        )

    # 3. Dynamically extract USB_CONTINUE from the b.w at HOOK_OFF + 0xE (0x25AB2)
    cont_off = HOOK_OFF + 0xE
    cont_insns = list(cs.disasm(data[cont_off : cont_off + 4], base + cont_off))
    if not cont_insns or cont_insns[0].mnemonic != "b.w":
        raise SystemExit(f"error: expected b.w at {cont_off:#x}, got {cont_insns}")
    usb_continue_va = int(cont_insns[0].op_str.lstrip("#"), 16)
    print(f"[*] Dynamically resolved USB_CONTINUE = {hex(usb_continue_va)}")

    # 4. Dynamically extract DONE_FLAG from literal pool (pc + 0x68)
    hook_va = base + HOOK_OFF
    pc = (hook_va + 4) & ~3
    lit_va = pc + 0x68
    lit_off = lit_va - base
    done_flag_va = struct.unpack_from("<I", data, lit_off)[0]
    print(f"[*] Dynamically resolved DONE_FLAG = {hex(done_flag_va)}")

    tramp_va = base + TRAMPOLINE_OFF

    # 5. Build trampoline (AUTOGO_STEPS = comma list of: nand, flush, icache, jump)
    steps = os.environ.get("AUTOGO_STEPS", "nand,flush,icache,jump").split(",")
    parts = []
    if "nand" in steps:
        # iBEC's own NAND init (h2fmiInit wrapper at 0x9ff03018, run once): clocks the FMI blocks, resets the
        # bus, reads the PPN ID/params, sets DDR and trains the DLL.  Read side only (no program/erase in it).
        # Without it the PPN answers "ready + error pending" (0x50) and reads zeros.  docs/research/p102-nand.md
        parts.append("    ldr r3, =0xbff03019\n    blx r3\n")
    if "flush" in steps:
        parts.append("    ldr r3, =0xbff231cc\n    blx r3\n")
    if "icache" in steps:
        parts.append("    mov r0, #0\n    mcr p15, 0, r0, c7, c5, 0\n    dsb\n    isb\n")
    if "jump" in steps:
        parts.append("    ldr r1, =0x80000000\n    " + ("blx r1" if RETURN else "bx r1") + "\n")
    eof_body = "".join(parts)
    dbg_eof = dbg_not = ""
    if DEBUG:
        FB = 0xBDB00000
        def mark(row, col):
            a = FB + row * 8192
            return (f"    movw r0, #{a & 0xffff}\n    movt r0, #{a >> 16}\n"
                    f"    movw r2, #{col & 0xffff}\n    movt r2, #{col >> 16}\n    bl paint\n")
        dbg_eof = mark(910, 0xFF00FF00)
        dbg_not = mark(920, 0xFFFFFFFF)
        parts = [x for x in parts if "0xbff231cc" not in x]
        eof_body = "".join(parts)
    print(f"[*] EOF steps: {steps or 'none'}")
    paint_fn = ""
    if DEBUG:
        paint_fn = """
.thumb_func
paint:
    push {r1, r3, r4, r5, lr}
    movw r3, #8192
1:  str r2, [r0], #4
    subs r3, r3, #1
    bne 1b
    movw r3, #0x31cc
    movt r3, #0xbff2
    blx r3
    pop {r1, r3, r4, r5, pc}
"""
    len_test = "" if NOTEST else f"    ldr r1, [r4, #0x10]\n    cmp r1, #{PKT}\n    bhs not_eof"
    tramp_asm = f"""\
.syntax unified
.thumb
.global autogo_eof
autogo_eof:
{len_test}
{dbg_eof}
{eof_body}

not_eof:
{dbg_not}
    movw r0, #{done_flag_va & 0xffff}
    movt r0, #{done_flag_va >> 16}
    movs r1, #1
    strb r1, [r0]
    add.w r0, r5, #8
    pop.w {{r4, r5, r7, lr}}
    b.w {usb_continue_va:#x}
{paint_fn}
"""
    if DEBUG2:
        row = 0xBDB00000 + 500 * 8192
        tramp_asm = f"""\
.syntax unified
.thumb
autogo_eof:
    ldr r1, [r4, #0x10]
    cmp.w r1, #{PKT}
    ite lo
    movlo.w r2, #0xFF00FF00
    movhs.w r2, #0xFFFFFFFF
    adr.w r3, counter
    ldr r0, [r3]
    adds r0, r0, #1
    str r0, [r3]
    lsls r0, r0, #16
    movw r3, #{row & 0xffff}
    movt r3, #{row >> 16}
    add r0, r0, r3
    movw r3, #8192
1:  str r2, [r0], #4
    mcr p15, 0, r0, c7, c10, 1
    subs r3, r3, #1
    bne 1b
    movw r0, #{done_flag_va & 0xffff}
    movt r0, #{done_flag_va >> 16}
    movs r1, #1
    strb r1, [r0]
    add.w r0, r5, #8
    pop.w {{r4, r5, r7, lr}}
    b.w {usb_continue_va:#x}
.balign 4
counter:
    .word 0
"""
    tramp = link_asm(tramp_va, tramp_asm)
    print(f"[*] Trampoline assembled: {len(tramp)} bytes (max {TRAMPOLINE_MAX})")
    if len(tramp) > TRAMPOLINE_MAX:
        raise SystemExit(f"error: trampoline size {len(tramp)} > {TRAMPOLINE_MAX}")

    # 6. Build hook branch
    hook_asm = f"""\
.syntax unified
.thumb
.global _hook
_hook:
    b.w {tramp_va:#x}
"""
    hook = link_asm(hook_va, hook_asm)

    # 7. Verify cave is empty
    cave = data[TRAMPOLINE_OFF : TRAMPOLINE_OFF + len(tramp)]
    if any(b not in (0, 0xFF) for b in cave):
        raise SystemExit(f"error: cave @ {TRAMPOLINE_OFF:#x} is not empty")

    # 8. Apply patch
    data[TRAMPOLINE_OFF : TRAMPOLINE_OFF + len(tramp)] = tramp
    data[HOOK_OFF : HOOK_OFF + 4] = hook

    # 9. Verify hook disassembled
    insns = list(cs.disasm(data[HOOK_OFF : HOOK_OFF + 4], hook_va))
    if len(insns) != 1 or insns[0].mnemonic != "b.w":
        raise SystemExit(f"error: verified hook is not b.w: {insns}")
    target = int(insns[0].op_str.lstrip("#"), 16)
    if target != tramp_va:
        raise SystemExit(f"error: hook target {hex(target)} != {hex(tramp_va)}")

    print(f"[+] Autogo patched and verified at hook {hex(hook_va)} -> tramp {hex(tramp_va)}")
    return data


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("input", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()

    data = bytearray(args.input.read_bytes())
    patched = patch_autogo(data)
    args.output.write_bytes(patched)


if __name__ == "__main__":
    main()
