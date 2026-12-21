<!-- SPDX-License-Identifier: GPL-2.0 -->
<!-- Copyright (C) 2026 Danro / danrogit -->
# iPad 4 (P103) boot chain: the iBEC patch sites

Static reading of the P103's own iBEC (iOS 8.4.1 / 12H321, `Firmware/dfu/iBEC.p103.RELEASE.dfu`, decrypted
with the public firmware keys for iPad3,6 12H321; neither the keys nor the image are in this repository).
Nothing here has run on a device.

Identity: `"iBEC for p103"` at 0x200, `iBoot-2261.30.37` at 0x280, image base **0xBFF00000** (word at file
offset 0x20 = 0xBFF00040).  The same iBoot source as the A5 boards' iBEC, an A6X compile: every site below
is the A5 one shifted, the upgrade handler by +0x28.

## Route 1: the P102's USB auto-go hook (`scripts/patch-ibec-autogo-p102.py`)

| item | P103 iBEC | notes |
|---|---|---|
| hook (file offset 0x25AA4) | `1a 48 01 21`, the P102 bytes | matches |
| b.w at hook + 0xE | present | USB_CONTINUE resolves the same way |
| trampoline area (file 0x45400) | zero for 0x54 bytes only, PMGR table data from 0x45455 | **not free**: the 128-byte trampoline would overwrite it |
| NAND init (0xBFF03018) / cache flush (0xBFF231CC) | a run-once wrapper / an ARM clean loop | plausible, unverified as the same functions |

So the P103 needs a trampoline home of its own (the image has longer zero runs, e.g. from file offset
0x478AE, which must first be shown unused at run time) and a check of the two call targets.

## Route 2: the `upgrade` path (as `scripts/patch-ibec-upgrade.py` does for p105/k93)

Board data:

| item | P103 VA | evidence |
|---|---|---|
| STR_UPGRADE | 0xBFF36A27 | C string `upgrade` |
| STR_BOOT_COMMAND | 0xBFF36A68 | C string `boot-command` |
| NAME_UPDATE | 0xBFF46644 | UTF-16LE `Update` |
| BOOT_TABLE | 0xBFF47040 | word = STR_UPGRADE, next = 0xBFF014A5 (handler \| 1) |
| GETENV | 0xBFF19C2C | the `bl` after the dispatcher's `ldr r0, =boot-command` |
| SAVEENV | 0xBFF1E56C | nvram_save |
| REBOOT | 0xBFF2141C | `mov r0, #0x1e00; movs r1, #3; bl; b .` |
| RECORD | 0xBFF01460 | "Recording upgrade failure", setenv x2, then `bl SAVEENV` |

Patch sites (original bytes verified):

| site | P103 VA | original | patched |
|---|---|---|---|
| autoboot | 0xBFF00CDA | `37 d1` bne 0xBFF00D4C | `00 bf` nop |
| command ldr | 0xBFF00D28 | `4b 48` ldr r0, [pc, #0x12c] | unchanged |
| literal | 0xBFF00E58 | &boot-command (0xBFF36A68) | &upgrade (0xBFF36A27) |
| getenv | 0xBFF00D2A | `18 f0 7f ff` bl getenv | nop.w |
| partition | 0xBFF46644 | u"Update" | u"System" |
| no-saveenv | 0xBFF014AE | `1d f0 5d f8` bl nvram_save | nop.w |
| no-record | 0xBFF0152C | `ff f7 98 ff` bl record | nop.w |
| --stay | 0xBFF01538 | `1f f0 70 ff` bl reboot | `98 bd 00 bf` pop {r3, r4, r7, pc}; nop |
| --stop kc | 0xBFF014F2 | `25 49` | `98 bd` (return after the kernelcache load) |

The literal at 0xBFF00E58 is loaded by exactly one `ldr`.  With patches no-saveenv and no-record the upgrade
path writes neither NVRAM nor NAND.  Load limits read from the kernelcache loader (0xBFF1DEF8) are the A5's:
img3 buffer 0x84000000 (max 0x3F00000), Mach-O at 0x80000000 below 0x84000000, device tree 0x87F00000
(max 1 MiB), ramdisk 0x88000000.  The A5's `make-pcless.py` limits apply unchanged.

The upgrade route loads `/boot/{apticket.der,devicetree,ramdisk,kernelcache}` from the partition named
`System`, so it needs plaintext img3 files written there from a jailbroken iOS (remount read-write, sync, and
wait: iBEC does not replay the HFS+ journal).  Untested.
