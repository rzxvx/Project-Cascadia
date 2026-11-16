# iPad 4 (p102ap) GPU: PowerVR SGX554MP4

Notebook, newest at the bottom.  The iPad mini's SGX543MP2 work is in [p105-gpu.md](p105-gpu.md), [../GPU.md](../GPU.md) and
[p105-mesa.md](p105-mesa.md); this file is only what is different or new on the A6X.

## 2026-11-15: powered, identified, all four cores answer

- ADT (iOS ioreg, ~/Code/scratch/ipad4_hardware_dump/ioreg_p102ap.txt): `/arm-io/sgx@5100000`, compatible `gpu,s5l8955x`/`gpu,s5l8950x`,
  window 0x35100000 + 0x18000 (same as the A5), IRQ 49 (`interrupts = <0x31>`), a second window 0x3f10b000 that reads zero, kext
  `com.apple.driver.IMGSGX554` / class SGXDriver554 / GL bundle IMGSGX554GLDriver, `opengl-standard` 2, `sgx-*` duty/power constants, no brn_* properties.
- Power: the ADT's `device-clocks` entry for GFX (word 3 = 0xa09: bytes 9 and 10) names the parent power-state registers by index, and
  AppleS5L8950XPerformanceController::_enableDevicePowerGated reads PMGR 0x1000 + idx*4 for them: **0x3f101024 and 0x3f101028, the same two
  registers as on the A5** (they read 0x300 = off at boot).  The registers at 0x3f1010c8 / 0x3f1010cc, which are *table entries* named GFX /
  GFX-FAST, are other devices and read 0x2ff.  (Do not use the device-clocks table position as the register index.)
- With both switched on (the A5 recipe, tools/sgx-probe.sh SGX_READ=1) the master bank answers: CORE_ID **0x011a4301**, CORE_REVISION
  **0x00010205** = 1.2.5; with the gates off every master read returns the floating value 0x0015006b, same as an unmapped address.
- The master CORE_ID core-count field reads **3** on this MP4 (0x4301; the A5's MP2 reads 2 in 0x4201), and MASTER_CORE reads 0x73 (reset default).
  Bringing up 4 cores (DT `apple,cores = <4>`) works: every core bank 0..3 answers CORE_ID 0x011a4301 / rev 0x00010205, MASTER_CORE reads 0x33 after
  the init, MASTER_CLKGATECTL 0x55.  So it is an MP4 and the CORE_ID field is not a plain core count here.
- Kernel (apple_sgx_hw.c, p102ap.dts): accepts CORE_ID 0x011a as SGX554, `apple,cores` overrides the field, no `apple,brn-31195`.  Boot:
  `apple-sgx 35100000.gpu: SGX554MP4 rev 1.2.5, 4 core(s) up, clocks on`, a DRM node appears (/dev/dri/card0), the microkernel boot is skipped
  ("no microkernel for this GPU yet").  The GPU stays powered (die ~48 C right after boot, was ~41 C idle).
- The microkernel: kext IMGSGX554 in the same 12H321 kernelcache: Mach-O at file offset 0xb39000 (vm 0x80b81000, 0x2c000 bytes);
  `__DATA,__data` vm 0x80b93a60 size 0x15574 (file 0xb39000 + 0x12a60), `__TEXT,__const` vm 0x80b91cf4 size 0x300.  The SGX543's were 0x16094 and
  0x730, so scripts/extract-sgx-firmware.py's hashes and the offsets in apple_sgx_hw.c (sgx543.fw) do not carry over.

## What is left (in order)
1. Extract the SGX554 microkernel (`sgx554.fw`), work out where its layout differs from the 543's (the 22 buffers, the 16 LIMM patches, the PDS templates).
2. Boot it on 4 cores (MASTER_CORE/soft reset/SLC settings for the SGX554: sgx544defs.h names are what the driver already uses).
3. The kernel's per-frame data (run IMGSGX554's kext code in the emulator like tools/sgx/mkpack.py does for the 543) and the 2D path (USSE2 code).
4. Mesa: the draw path still needs a USSE shader compiler (p105-mesa.md); nothing there is SGX554-specific except the core count and BRNs.

## 2026-11-15 (later): the SGX554MP4 microkernel boots

`apple/sgx554.fw` (scripts/extract-sgx554-firmware.py, from the user's kernelcache.release.p102; keep it in build/keep/lib/firmware/apple/, not
committed) and `echo 1 > /sys/kernel/debug/apple-sgx/boot` bring the microkernel up on all four cores: `microkernel is up: host[0] 0x00000001`, and a
HWPERF command is taken by it in 7 us (CCB read == write, core0 EVENT_STATUS 0x20000000).  Module parameter `autoboot554` starts it at boot (default off).

What differs from the SGX543 (all from IMGSGX554's loader 0x80b8ae58, setup 0x80b8b540, PDS fill 0x80b8bb50-0x80b8c08a and initSGX 0x80b84abc):
- The firmware "data" that matters ends at 0x154c8 (the rest of __data is the kext's own pointers and differs per kernelcache): microkernel
  0x11558 bytes at data+0x60, a second USSE code buffer 0x3dc8 at +0x115b8, boot program 0x148 at +0x15380, no tables.  PDS templates are in __const
  at 0x84/0x18, 0x9c/0x38, 0xd4/0x18, 0xec/0x134, 0x220/0x9c, 0x2bc/0x44.
- Buffers: the 543's list minus tab 774/784/78c, idx 77c and 794-7a0; control block 0x19c bytes (words from 0xac on are 8 bytes earlier than the 543's,
  plus the ticks-per-timer word at 0xd4); host control block identical.
- Seven LIMM patches in the microkernel (+0x0 0x01001000, +0x10 pds6e0>>4, +0x18 ctl block, +0x58 0x00800900, +0x60 pds6e8>>4, +0xc0 pds6f0, +0xd0 6,
  +0x7ce8 / +0x8418 0x02800900, +0x7d00 / +0x8430 pds6f8>>4), boot program patches at +0x60 (microkernel+0x9a80) and +0x140 (code2+0x70).
- Entry points: core 0 at boot+0x40, the others at boot+0x140.  Command handlers (microkernel offsets): TA 0x1a38, POWER 0x1680, TRANSFER 0x1910,
  RECOVER 0x1c60, HWPERF 0x1c68.
- Registers: SLC_CTRL 0x0044ce00 (not 0x0044c000), 0x804 = 0xc00, 0xa74 = 0x11a08200, extra 0xab8 = 0, no USE_CODE_BASE(1).

Open: the 2D engine's job (a USSE2 program built for the 543's transfer queue) is not done on the 554 (lockups 1, BIF_FAULT 0): the queue contexts
(tq/render CCB layouts) are still the 543's and are not decoded for the 554.

## 2026-11-15 (night): the SGX554 transfer queue works, a draw does not (yet)

The transfer command differs from the 543's by 12 more bytes of register words (kext 0x80b8e27c copies payload +0x54..+0x7b to +0x84..+0xab, and the
per-core dependency pairs start at +0xc4): **size at +0xac, flags at +0xb0, completion {address, value} at +0xb8/+0xbc, dependency count at +0xc0 with
pairs from +0xc4, tail word 0x01800000 at +0x118** (the 543's: +0xa0, +0xa4, +0xac/+0xb0, +0xb4/+0xb8, +0x108).  Found by experiment, not guessed: with
the 543 layout the microkernel read the size from +0xac (it held the scratch address, so the CCB read offset became address & 0xffff = 0x5000, and
the queue was stuck); with this layout `tq 0x20 N` (dummy transfer) completes twice in a row with tq write == read (0x140, 0x280) and no lockups.

Not working: `fill` (a real 2D job, 90 us each for 64x64) completes, with BIF_FAULT 0, but no pixel changes in the framebuffer (compared 12 MB before and
after a 1000x700 fill; only the console's own cursor differs).  Not the system-level cache: tq_cc (module parameter apple_sgx.tq_cc, SGXMKIF_CC_* sent
with each transfer) 0, 4, 8 and 15 all draw nothing.  The likely cause is that this command is the 543's single-core form: the SGX554MP4 splits a
render over four cores and the command has 12 bytes of extra register words (the +0x44..+0x83 block, 0x40 bytes against the 543's 0x34) which the
2D engine leaves zero; what they are needs the kext's GL payload path (IMGSGX554 validateTransferCommand and its caller) decoded, or the kernel's
render-target data run in the emulator as tools/sgx/mkpack.py does for the 543.  Not started.

## 2026-11-15 (late): where the SGX554 2D draw stops

Tools added to the driver (all debug): debugfs cmd `rd OFF [N]`, `wr OFF VAL`, `fillv VA W H STRIDE COLOR` (a fill anywhere in GPU memory),
module parameters `apple_sgx.tq_cc` and `apple_sgx.blt_dbg` (fault injection: 1 quad pixel program, 2 region-header object pointer, 4 quad vertex PDS
pointer, 8 background pixel program, 16 end-of-tile PDS -- each pointed at unmapped memory; the stage that faults was reached).

Measured (fillv into the otherwise unused "r ccb" buffer, read back through debugfs mem):
- A transfer runs on all four cores: after a fill every core bank has the command's words in ISP_RGN_BASE (0x408 = 0x6200), 0x4c4 (BG object), 0x4b8/0x4bc,
  0x410 (region box), pixel PDS 0xa5c/0xa60/0xa64, BIF_3D_REQ_BASE 0xcac, and EVENT_STATUS bit 18 (PIXELBE_END_RENDER) is set on cores 0-3.
- Reached: region header (dbg 2 faults at 0x80206020), the quad's pixel PDS and its USSE code fetch (dbg 1 faults at code 0x401117), the end-of-tile PDS
  (dbg 16 faults, requestor PDS, 0x80166010), and the PBE writes the destination (an unmapped destination faults at dst+0x20).
- Not faulting: the quad vertex PDS pointer (dbg 4) and the background pixel program (dbg 8) -- consistent with the quad hiding the background.
- Result: the whole 32x32 destination is overwritten with ZEROS whatever the fill colour (0xffffffff, 0x01020304, 0x80808080, a pattern pre-written to the
  buffer is gone).  So the PBE emits a tile and the quad's pixel program is fetched, but the colour never reaches the tile.  The system-level cache is not
  the cause (tq_cc, and MASTER_SLC_CTRL_BYPASS 0x07ffffff / 0x0400ffff / 0x04001e7f changed nothing).
- Not checked: that the USSE fill program really executes and what the end-of-tile emit reads (the instruction words are the 543's, from an iOS capture).
  What would settle it is a real transfer captured on the iPad 4 under iOS 8.4.1 (tools/iosgpu, gltrace) -- the payload words, the region header and the
  pixel/emit programs the SGX554's GL driver uses -- not more guessing.
