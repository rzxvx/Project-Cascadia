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
