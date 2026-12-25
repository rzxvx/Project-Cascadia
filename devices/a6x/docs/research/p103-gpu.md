<!-- SPDX-License-Identifier: GPL-2.0 -->
<!-- Copyright (C) 2026 Danro / danrogit -->
# iPad 4 (P103) GPU: SGX554MP4 bring-up in stages

The SGX543 work is in [p105-gpu.md](../../../a5/docs/research/p105-gpu.md) and [A5 GPU notes](../../../a5/docs/GPU.md); the P102's first look at the 554
(power registers, CORE_ID, the 2D back-end word) is in [p102-gpu.md](p102-gpu.md).  This is the A6X variant of
`drivers/gpu/drm/apple-sgx` ("apple,s5l8955x-sgx") and how it was brought up on a P103.

## What the 554 changes (12H321 IMGSGX554 kext, class SGXDriver554, kext at 0x80b81000)

| | SGX543 (A5) | SGX554 (A6X) |
|---|---|---|
| ADT | `gpu,s5l8940x`, clock-gates 92 | `gpu,s5l8955x`, clock-gates <64 65> (GFX, GFX-FAST) |
| power states | 0x3f101024, 0x3f101028 | the same two registers (GFX carries both indices itself) |
| cores | CORE_ID[11:8] | CORE_ID[11:8] + 1 (0x011a4301: 4 cores) |
| clock gating | master only | per core: CLKGATECTL 0x10155555, CLKGATECTL2 0x05454555 into each core bank |
| SLC_CTRL / bypass | erratum bits (brn_31195) | 0x44ce00, no erratum bits (no brn_* in the ADT) |
| BIF_MMU_CTRL | written | never written |
| 0x804 / 0xa74 / 0xab8 | 0x5e0 / 0x0da08200 / - | 0xc00 / 0x11a08200 / written |
| microkernel `__data` | 0x16094 bytes | 0x15574 (microkernel + boot program end at 0x154c8) |
| transfer command | kernel part as is, tail pair at +0x104 | kernel part +0xc, tail pair at **+0x114** (`strd r0, r1, [r8, #0x114]`, 0x80b8e3bc) |
| PBE word, linear surface | 0x00110000 | **0x00108000** (bits 8-16: pixels per tile 0x80) |
| detail offsets (ctx0/ctx1/busy) | 0x20 / 0xa4 / 0x24 | 0x18 / 0x9c / 0x1c (0x80b88f80) |
| duty values | iOS defaults | the P103 ADT's `sgx-duty-*`, `sgx-max-power`, `sgx-ticks-per-timer` 20625 |

The firmware file is `apple/sgx554.fw` from `scripts/extract-sgx554-firmware.py` and the user's own 12H321
kernelcache (p102 or p103: the 0x154c8 bytes it takes hash the same).

## The stages (`apple_sgx.stage=N`, or `modprobe apple-sgx stage=N` when built as a module)

On the A6X the driver binds and touches nothing by default (stage 0), so an automatic load is harmless.  Each
stage includes the ones before; `rmmod apple_sgx` asks the microkernel to power off, holds the master and all
cores in soft reset, frees the GPU memory and switches both power states off (they read 0x300 again).  The
driver never reads bank 0 and never reads a core bank before MASTER_CLKGATECTL; nothing the GPU touches is
outside its own MMU (bypass is checked off before the first kick).  Debugfs: `apple-sgx/regs`.

| stage | does | P103 result |
|---|---|---|
| 1 (A) | power states on, IDs, `sgx_init` as initSGX does it, every core's ID read back | PASS: 4 cores, rev 1.2.5, CLKGATESTATUS 0x01fbbfff |
| 2 (B) | microkernel loaded and started, heartbeat over 1 s, a no-op transfer through the kernel CCB | PASS: heartbeat gives a core clock of about 330 MHz |
| 3 (C) | 2D engine into GPU-mapped test memory (never the screen): fill, copies, odd x, both quarter turns, zoom 2, the full-screen turned zoom; every pixel checked by the CPU | PASS, 9 of 9; full screen 768x1024 -> 2048x1536 turned and zoomed about 1.6-1.8 ms |
| 4 (D) | simpledrm's turned copy on the 2D engine | PASS on a kernel whose simpledrm has the hook; compiled out here |

Two stage C failures and their causes, for anyone porting another SGX:
- every 2D job hung (the microkernel reported a lockup) while the no-op transfer passed: the transfer
  command's tail pair was written at the 543's offset; on the 554 it moved by 0x10, not 0xc, and the
  microkernel read a non-zero word as "a second register chunk follows".
- every job finished and wrote nothing: the PBE state word was the 543's.

Parameters: `stage`, `clock_khz` (microkernel timer only), `clock_mode` (1 = clocks always on), `selftest_mask`
(stage C cases, bit per case), `render_node` (off on the A6X).

## Not done

- Stage D needs `<drm/simpledrm_accel.h>`: a simpledrm that presents a rotated (and 2x zoomed) mode and hands
  each damaged rectangle to a registered copy routine.  Upstream simpledrm (this tree's 6.12) has neither, so
  the driver builds without it.  Without the GPU, a NEON turned copy that writes straight into a cacheable
  scanout (4x4 transpose with `vtrnq`, the 2x zoom fused with `vzipq`, cache clean of only the written rows)
  brought a full frame from about 54 ms (C, write-combined) to about 19 ms.
- 3D: the render queue path carries the 554 detail offsets, but the RT data and 3D register block for 4 cores
  are not validated; Mesa needs `ncores = 4`, the 554 template pack and the event PDS program from the A6X
  GL driver (`IMGSGX554GLDriver` in the armv7s dyld cache).
- GFX-FAST (clock-gate 65) has no register; iOS votes it on in initSGX.  Linux has no equivalent yet.
