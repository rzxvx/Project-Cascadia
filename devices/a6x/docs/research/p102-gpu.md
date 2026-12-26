# iPad 4 (p102ap) GPU: PowerVR SGX554MP4

Notebook, newest at the bottom.  The iPad mini's SGX543MP2 work is in [p105-gpu.md](../../../a5/docs/research/p105-gpu.md), [A5 GPU notes](../../../a5/docs/GPU.md) and
[p105-mesa.md](../../../a5/docs/research/p105-mesa.md); this file is only what is different or new on the A6X.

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

## 2026-11-15 (late): where the SGX554 2D draw stopped, and the fix

(Superseded in its conclusion by the section below: the "destination is overwritten with zeros" result was an artifact of the test -- `dd` on debugfs `mem`
fails with "File too large" at addresses above 2 GB, so it read nothing; the GPU's fills never went to the debug buffer I looked at.)

Tools added to the driver (all debug): debugfs cmd `rd OFF [N]`, `wr OFF VAL`, `fillv VA W H STRIDE COLOR` (a fill anywhere in GPU memory),
module parameters `apple_sgx.tq_cc` and `apple_sgx.blt_dbg` (fault injection: 1 quad pixel program, 2 region-header object pointer, 4 quad vertex PDS
pointer, 8 background pixel program, 16 end-of-tile PDS -- each pointed at unmapped memory; the stage that faults was reached).  The injection showed that
the region header, the quad's pixel program, the end-of-tile PDS and the PBE write were all reached on all four cores, and BIF_FAULT stayed 0.

## 2026-11-16: the SGX554 draws -- iOS capture on the iPad 4

Captured on the iPad 4's own iOS 8.4.1 (renderer string "PowerVR SGX 554") with the iPad mini's prebuilt `tools/iosgpu/prebuilt/gltrace` (an armv7 binary runs
unchanged): `logs/ios/ipad4/tq64.txt` (+ gt_iokit_tq64.bin, the 4.8 MB dump of the process's IOKit mappings) and `linear.txt`.  Reaching iOS from this
laptop: `iproxy 2222 22` (Legacy-iOS-Kit/bin/linux/x86_64/iproxy), ssh with `OPENSSL_CONF` pointing at a file that has `rh-allow-sha1-signatures = yes`
under `[evp_properties]` (Fedora's crypto policy refuses ssh-rsa otherwise), password `alpine` through SSH_ASKPASS (no sshpass), push files with
`ssh ... 'cat > file' < file` (scp hangs), run from a fresh /var/root/glN.

What the capture showed, against our driver (copied from the mini):
- The transfer payload has the same layout and the same 0x7c bytes (words 0-31 as the mini's; word 3 = 0x02000f00, word 7 = 0xf200 are just the parameter-page offsets).
- The copy, end-of-tile and emit instruction words are the same as the mini's, in the 554's own GL code.
- **The pixel back end's state word r0 is different: linear surface 0x00108000 (the mini's 0x00110000), twiddled 0x08008000 (0x08010000).**  Bits 8-16 are the
  pixels written per tile: 0x80 on the 554 (0x100 on the mini).  r1 = address, r2 = stride/2 - 1, r3 = 0, r4 = 0, r5 = (h-1)<<12 | (w-1) as before.
- With r0 = 0x00108000 (driver: `emit[4]`, model 554) the 2D engine draws: `fill` and `copy` give exact rectangles (inside pixels right, pixels one outside
  untouched), 1024x768 fills work, 88 us per 64x64 fill.  With the mini's r0 on the 554 a job also finished (BIF_FAULT 0) but wrote nothing visible in the framebuffer.

## SGX554 render path (3D) from an iOS capture (2026-11-16)

Captured on the iPad 4 (`gltrace render`; `logs/ios/ipad4/gt_r_clear.bin`,
`gt_r_tri.bin`, the same dump format as the mini's).  What is known:

- **Render payload**: type 1, `0xe4` bytes = 57 words (the mini: 55).  The kernel
  copies `0xdc` bytes from word 2 on.  Words 2 on the mini map to 4 here for the
  later fields: 3D block w53 (mini w51), details base/entry w54/w55, TA regs
  `0x204` = w39 (w38), `0x250` = w38 (w37), frame size w46/w47 (w44/w45), the
  rest (w2 VDM, w4-w11, w12/13 PDS block, w18-20 background, w27-29 regions)
  unchanged.
- **Kernel-built data** (`tools/iosgpu/rtemu554.py`): the 554 kext's render
  target init (`0x80b88cdc`, same signature and params as the mini's) and
  per-submit 3D block builder (`0x80b87240`) run under unicorn with the mini's
  stubs (alloc `0x80b8f558`, bzero `0x80b8f918`, memcpy `0x80b8f988`).  4 cores.
- **TA command** (`0x80b8db00`): the mini's layout (TA regs from `+0xbc`, the
  microkernel's TA kick reads them in the same order), 4 cores, `+0x14` =
  `0x10000000` (mini `0x0c000000`), size `0x140`, `+0x50..58` = w53..55.
- **GPU memory layout of the capture** (the record table has GPU addresses only;
  mapped by content): PDS programs + vertices (idx 13, `0x980d3000`) = CPU
  `0x6e5000`; 3D PDS block (idx 14, `0x980e4000`) = `0x900000`; indices
  `0x980b1000` = `0x678000`; VDM stream (`0x90010000`) = `0x692000`; USE code page
  = `0x6bb000` (emit program LIMMs at `+0xa48`: r0 = `0x08008000`, r1 = dest
  `0x980b8000`).  GL vertex programs use USE code bases 3 and 7.
- `tools/sgx/rgen554.py` + `tools/sgx/r554/*.sh` replay it.  **Result**: the TA
  runs on all four cores (region headers written, PB descriptor updated, the
  command consumed, completion written), no fault.  **The 3D pass never starts**:
  core 0 raises BIF_INT_STAT `0x00090400`, BIF_FAULT page 0 (`0x00000007`); the
  3D registers (`0x400`, `0x408`, `0xcac`) stay 0; no PIXELBE_END_RENDER.
- Microkernel bisect (self-loop breakpoints with `bp.sh`, uk file offsets):
  after the last TA the EDM reaches `0x5368` (command done), `0x6990`, `0x69d8`,
  `0x6a88`, `0x6ac0`, but the stores patched in at `0x6ad8`/`0x6ae0` never run, so
  the fault comes in `0x6ac0..0x6ad8` (`or x196, r0` with `i1 = sa4 + 0x17`, the
  list-head write after the context is re-queued) or is raised by something
  started before it.  `sa4` is 0 there (read by patching a store at `0x69a8`).
  Not reached: `0x51a0`, `0x54e0`, `0x6b08`, `0x3eb0`/`0x3f50` (TA_FINISHED handler).
- Without the "last TA" bit (`cmd+4` = `0x70/0x71`) the TA never finishes; flags
  `0x73/0x7b/0x77/0x03/0x53` all fault the same way.  An empty VDM stream gives no
  fault and no completion.
- Not yet understood: what `x196` is (an indexed per-channel list head register
  file or a memory access), and what the iOS kernel sets in the context/TA state
  that makes the real flow differ.  Next: decode the context creation in the 554
  kext (the 543's `0x80bfc860`) for fields beyond word 6, and the `0x5bc8` entry
  (sets `sa4` from `r2`).

### SGX554 render replay: follow-up (2026-11-16, later)

- **TA command builder `0x80b8db00` read in full** and compared with the replay's
  command (`rgen554.py`): offsets `+0x00` size, `+0x04` flags (`0x70|1 if not last`,
  `|2` if last, `|0x20000/0x40000` if the PB must grow; `0x80b8eda4` fills `+0x2c..+0x4c`
  only then), `+0x08..10` payload `+0x40..48`, `+0x14` `0x10000000`, `+0x1c` flag bits from
  payload bytes `0x84/0x85/0xd8`, `+0x20` render count, `+0x24` 5th stack argument,
  `+0x28` a GPU address from the kernel context, `+0x50..58` payload `+0xcc..d4`,
  `+0x64` = 1, `+0x68/+0x6c` a {GPU address, value} pair (from the 4th argument, the
  command's sync object), `+0x70` count, `+0x74+8i` resource {address, offset} pairs,
  `+0xbc` payload `+0x94`, `+0xc0..cf` payload `+0x8..0x17`, `+0xd0` `(flags<<21)&0x400000`,
  `+0xd4` a payload word, `+0xd8` `0x1a2`, `+0xdc/+0xec+4i` per-core words from payload
  `+0x64/+0x68` and `+0x18/+0x1c`, `+0xfc/+0x100` `0x1e3ce508`, `+0x104` payload `+0x24`,
  `+0x10c/+0x110` `0x7fffffff`/`0x87800000`, `+0x118` payload `+0x90`, `+0x114` a size test.
  The replay's command matches all of these except `+0x24`, `+0x68/+0x6c` and `+0x70..`
  (zero); setting `+0x68/+0x6c` to a mapped address and 1 changed nothing.
- **Dynamic register capture in the EDM** (patch two instruction slots with
  `st32 [sa0+0x1f0], rN` = `f026000680003e00|N`, `... 3e80|N` for `+0x1f4`, then read GPU
  `0x8001f1f0` after the run): in the post-TA handler at `0x6990..0x69d8`, `r0` = the render
  context (`0x80053000`), `r1` = 0, `sa4` = 0; `r2` = 0x14 at `0x6a88`; the
  list code at `0x69d8..0x6a98` unlinks the context (`+0x2c`/`+0x30`) from the list head in
  `x196[sa4+0x14/0x17]` (empty here).  After the run the context holds `+0x18` =
  cmd`+0x28`, `+0x24`/`+0x28` = cmd`+0x50` (the microkernel stores them).
- NOPing single instructions in `0x6ac0..0x6ad8` changes nothing; NOPing `0x6a98` removes
  the fault but the command then never completes (`EVENT_STATUS` keeps TA_FINISHED
  `0x2000`), so the fault is probably raised before that code and only becomes visible
  there.  The `0x6b98..0x6c98` code (signals the host with master `EVENT_STATUS` `0x4000`)
  does run (master reads `0xa0004000` after a replay).
- Open: which unit faults at address 0.  Candidates: TA/3D requestor not covered by the
  EDM breakpoints; the context creation (the 554 kext's equivalent of the mini's
  `0x80bfc860`, not found: no strings, called from the GL driver side) leaving a field the
  microkernel loads a pointer from (`ctx+0x50`, `+0x2c/+0x30` links).

### SGX554 render replay: the triangle renders (2026-11-16)

**Root cause of the 3D pass not starting**: the render details entry (payload w55)
is at details `+0x18` on the 554 (the 543's is `+0x20`), and its first word is the
hardware render context.  The driver's `rkick` wrote the context at `+0x20/+0xa4`
(543 offsets), so the microkernel loaded a zero context pointer at the 3D start and
faulted at page 0 (BIF_FAULT `0x00000007`).  With the context at `+0x18` (and `+0x9c`,
the 543's `+0xa4` shifted by 8) the 3D pass runs: no fault, TA_FINISHED handled, and
the 64x64 render target at `0x980b8000` holds the iOS result (background `ff330000`,
triangle `ff0080ff`; same colours as the mini's replay).

How it was found: poisoning one zero word at a time with a distinct unmapped pointer
(`FILL=addr=value`, `0x70000000 + off*0x1000`) and reading the new fault address
shows which fields the microkernel dereferences (ctx `+0x2c/+0x30` = list links,
3D block `+0x124` and details `+0x18` = pointers).  A zero details `+0x18` was the
null dereference.  Also found: TA command `+0x1c` bit 0 (payload byte `0xd8`) makes
the microkernel skip the faulting 3D path (no fault, no output).

Done in tree: `tools/sgx/rgen554.py` puts the context at details `+0x18/+0x9c` in the
image (works with the running kernel); `apple_sgx_hw.c` `apple_sgx_render_queue` writes
the 554 offsets and `apple_sgx_render_waiting` looks at details `+0x1c` for the 554
(**driver change not yet built or booted**; `+0x9c` and the `+0x1c` fence are by analogy
with the mini).  `tools/iosgpu/rtemu554.py` also reports what stage 2 changes in buffers.

### SGX554 replay: kernel check, clear, depth (2026-11-16, evening)

- **Driver offsets verified on hardware.**  The kernel built with the 554 details offsets
  (context at details `+0x18`/`+0x9c`) boots, and `rkick` renders the triangle
  without any pre-patched image (replayed 4 times, same pixels, no fault).  The fence
  at details `+0x1c` (instead of the mini's `+0x24`) is still unconfirmed.
- **Clear-only frame** (`gt_r_clear.bin`, profile `clear` in `rgen554.py`) renders: the
  output becomes uniformly `ff330000`.
- **New iOS captures on the iPad 4** (`gltrace depth|tmpl`, `logs/ios/ipad4/gt_d_on.bin`,
  `gt_d_off`, `gt_t_vcolor`, `gt_t_tex`, `gt_t_texblend`).  Each has one render command
  (`tools/sgx/r554/findrender.py DIR` extracts the 57-word payloads from the split dump).
  The record table (`0x6c8000`-type region, entries of 0x114 bytes: `{idx, 0xa, gpu}`)
  gives GPU addresses by index; the CPU region of each is found by content (VDM stream
  `49xxxx0a 12022203 81c00003`, PDS buffer begins `00002000`, 3D PDS block `0000328x`,
  code page `fa440700`).  Profile `depth554` is written from that.
- **Depth replay does not run yet.**  The TA faults (read offset stays 0; BIF_FAULT
  `0x9d409000` -> `0x1fff9000` once that page is mapped; later with all 16 USE code
  bases pointed at our code page, a code fetch at base + `0x9000`).  Poking VDM `+0x1c`/`+0x70`
  (`0x05800202`, `0x1a022201`) changes the fault address, so it follows the VDM's
  PDS-state links.  Not yet understood; probably a buffer the draw reads that is not in the
  window (the dump regions are only the CPU-visible ones), or a different code base than the
  guess.  `poke.sh` (set words after the loads, report the fault) is the tool used.
- **Quirk:** `map VA SZ` entries persist across `boot 0/1` and overlapping maps return
  EEXIST (the later buffers then fault as unmapped): use fresh addresses (`--codebase`)
  or reboot between profiles with different windows.
