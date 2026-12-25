# P102AP (iPad 4, A6X) NAND — first poking, read-only (2026-11-17)

Goal: a Linux storage driver for the iPad 4's NAND (32 GB, LwVM/HFS+ under iOS;
no Linux driver yet, so no disk swap and no Android install).

## What the A5 already gives us

The iPad mini has `patches/files/drivers/mtd/devices/mtd-apple-h2fmi.c` (read-only
MTD per die, PIO), `tools/nand/{ppn,nandctl,iosnand}.c` and `docs/research/p105-nand.md`
(whole read stack decoded from iBEC, FTL metadata layout, iosnand block devices).
`config/p102ap.config` already sets `CONFIG_MTD_APPLE_H2FMI=y`, but
`dts/p102ap.dts` has **no NAND node**, so nothing binds.

## A6X differences (ADT / ioreg)

| | A5 (p105) | A6X (p102) |
|---|---|---|
| FMI compatible | fmi,s5l8940x | fmi,s5l8955x / 8950x / 8920x |
| CAUs per CE | 2 | 4 (`caus-ce`) |
| blocks per CAU | 1064 | 2088 (`blocks-cau` 0x828) |
| pages per block | 256 MLC / 128 SLC | 128 MLC (`#block-pages`) |
| page | 16384 + 64 | same; `#ce` 2, one per channel (`ce-bitmap` 0x101) |
| ppn-spec-version | 1.5.5 | 0x05050100, `ppn-ftl-ver` 2 |
| extra | | `reg-dqs-delay` 0xc0000000, `enable-vref`, `enable-diff-dqs/re`, DLL training |

Same reg windows (FMI/FMC/ECC at 0x31200000/0x31300000, +0x40000, +0x80000),
IRQ 0x21/0x22, so the DT node can be copied.

## State left by the iOS -> kDFU -> Linux chain (userspace `nandctl`, read-only)

Built with docker `cascadia-build`, run over `/dev/mem`:

- **FMI0 clock gates are OFF** (PMGR 0x3f1010c4/c8 = 0x200 / 0x2ff); FMI1 gates on.
  `nandctl` refuses to touch FMI0. (A5: both on.)
- FMI1 FMC: ON=5 (DDR), +0x70/74/78 = `c0000000 08050301 05034c1e` (0xc0000000 is the
  ADT `reg-dqs-delay`, so iBoot/IOP did program it; A5 values were `00c40000 03020100 01011d0b`).
- `readid 1 0` answers, but the bytes are the PPN ID doubled **and shifted by one byte**
  (`50 50 50 4e 4e 01 01 05` = doubled `50 50 4e 01 05 05` starting at index 1). The device
  is there (ADT readid is `50 50 4e 01 05 05`); the capture timing is off.
- Every PPN status (`77 7D`) reads **0x50**, not 0x40; get-feature 0x9080, device params
  and page 0 all come back all-zero.  iBEC's `h2fmi_ppn_get_operation_status` (iBEC.dec
  0x9ff07a10) sends `77 7D` then tests **bit 0x10** of the status and records it as an
  error (`fmi->ppn` +0x264/+0x268 = "error pending", then the error list is read).
  So 0x50 = ready + error pending, not "ready".  iBEC's get_device_params requires exactly 0x40.

Reading: the bus is in the state the iOS IOP left it, not the state iBEC's init leaves.
The A5 read path works because iBoot leaves the NAND initialised; here we need to do the
init ourselves (or have our chain run it).

## iBEC reference (p102, build/firmware-p102/iBEC.dec, base 0x9ff00000, literals at 0xbff00000)

Tooling: `tools/p102/kcre/ibec-dis.py` (capstone Thumb, whole image -> ibec.s) and
`ibec-show.sh START END`.  Functions found:

| address | what |
|---|---|
| 0x9ff03060 | h2fmiInit (strings "PPN Device Detected", "missing or corrupted firmware") |
| 0x9ff03c64 area | h2fmiTrainDLL |
| 0x9ff08b30 | h2fmi_ppn_init_channel (allocs error list, then 0x9ff09f40) |
| 0x9ff08bd0 / 0x9ff08c18 / 0x9ff08ccc | per-CE: PPN debug flags (features 0xa0/0x1a0/0x480), `ppn15_enable_optional_signals` (diff DQS, feature 0x4080 ...) |
| 0x9ff07860 | PPN set-feature (fmi, ce, feature, data, len...) |
| 0x9ff0861c | h2fmi_ppn_get_device_params (92 97, status must be 0x40) |
| 0x9ff07a10 | get operation status (77 7D) incl. the 0x10 error bit |
| 0x9ff07a78 | single command byte |
| 0x9ff07c5c | command + address + second command |

## Next

1. Decode `h2fmi_ppn_init_channel` (0x9ff09f40 onwards), `h2fmiTrainDLL` and the PPN 1.5
   optional-signal features; compare to what ppn.c does (A5 had none of that).
2. Prove it from userspace with `nandctl` first (add the init), as read-only.
3. Then DT node + driver changes (4 CAUs, 2088 blocks, 128 pages, FMI0 clock gate), then the
   iosnand-style FTL read on top (A6X FTL is `AppleSwissPPNFTL`, ppn-ftl-ver 2, same family).
4. Alternative cheap route: patch the iBEC we boot Linux from so it runs its own NAND init
   before handoff (iBoot does that on A5); then ppn.c-style reads may work unchanged.

## RESULT (2026-11-17, same day): reads work on the A6X — read-only

Everything below was done with read commands only (read ID, PPN get-feature / device params, page read).
No program, erase or set-feature was issued by us; iBEC's own init does set the PPN's volatile config.

1. **iBEC must run its own NAND init before the handoff.**  `scripts/patch-ibec-autogo-p102.py` has a new
   `AUTOGO_STEPS=nand,flush,icache,jump` step that calls iBEC's h2fmi init wrapper (0x9ff03018, thumb 0xbff03019)
   from the autogo trampoline.  Build: `build/firmware-p102/iBEC.nand.plain.dfu`; boot with
   `IBEC=$PWD/build/firmware-p102/iBEC.nand.plain.dfu tools/p102-run.sh`.  Static call-tree check: nothing
   reachable from it is the erase / write / write-bootpage code.  After it: status 0x40, firmware
   `030800P`, device params read back correctly (4 CAUs, 2088 blocks/CAU, 128 pages/block, 16 KB pages).
   (Needs the docker shims for arm-linux-gnueabihf-gcc/objcopy, see the patcher.)
2. **A6X PMGR gates are shifted.**  ADT device-clocks: FMI0 0x3f1010c8, FMI0-BCH 0xcc, FMI1 0xd0, FMI1-BCH 0xd4,
   FMI-DLL 0xd8 (A5: 0xc4..0xd0).  So "FMI0 gates off" in the first notes was a wrong-register read; both buses
   are on.  `nandctl` takes `PPN_GATE_BASE=0xc8`.
3. **Page-read address is 4 bytes, not 3.**  iBEC: for PPN spec versions above 0x104ff the address is 4 bytes
   (boot page) / 8 (regular, two words); the A5 tool's 3 bytes gets status 0x50 (error) and leaves the PPN
   in a sticky error state (even get-feature then fails until a reboot).  With `PPN_ROWBYTES=4` and
   row = page | block << 7 | cau << 19 a read returns status 0x40 (good) / 0x49 (erased) / 0x45 (retired block).
4. **Format.**  Same 4 x (1024 data, 16 meta, 3072 data) = 16448 bytes as the A5.  Metadata is plain and
   identical in layout (type, flags, u48 seq +1 per 4 KB, u32 LBA, u32 seq>>16).  The System partition data is
   plain HFS+ (UTF-16 catalog names read straight out of the pages); the Data partition looks encrypted
   (entropy 7.99) — expected, it is content-protected.
5. Tools: `tools/nand/ppn.c` got `PPN_GATE_BASE`, `PPN_ROWBYTES`, `PPN_ADDR_HI`.  Remaining A5 constants
   (1064 blocks, 256 pages, 2 CAUs, 4 dies, ppn.h) are still hard-coded in nandctl/iosnand/the kernel driver.

Still read-only.  Writing (an FTL for Linux, or sharing with iOS) is a separate decision: see "Sharing the NAND"
in p105-nand.md — the same risk analysis applies.

## iosnand on the A6X: iOS 8.4.1's System partition mounts (2026-11-17)

`tools/nand/{ppn.h,nandctl.c,iosnand.c}` take `-DPPN_A6X` (4 CAUs x 2088 blocks x 128 pages, row = page | block << 7 |
cau << 19, 4 address bytes; `./cascadia build` passes it for BOARD=p102ap).  The A6X is auto-detected at run time from
`/proc/device-tree/compatible` for the PMGR gate base and the row length.

- First `iosnand scan` (every block's page 0, then every page's metadata of the data blocks): **820 s**;
  9379 blocks with data, 7201 erased, 116 retired; 1 193 065 of 7 812 500 LBAs live (the rest are trimmed / never
  written).  The page table is 51 MB (`/var/lib/iosnand/pages.v1`, RAM root, so it is lost at reboot; a copy is kept
  on the laptop in `~/Code/scratch/p102-nand/pages.v1`).
- LwVM on the A6X: media size 32 000 000 000, **32 MiB chunks** (A5: 16 MiB), System 78 chunks = 2491 MB, Data 868
  chunks = 27 748 MB (the iOS sizes).
- `iosnand serve System` -> `/dev/nbd0`; `mount -t hfsplus -o ro,force /dev/nbd0 /mnt/ios` works:
  `SystemVersion.plist` = iPhone OS 8.4.1 (12H321), kernelcache, 73 frameworks.  The Data partition is content-protected.

Kernel: `patches/files/drivers/mtd/devices/mtd-apple-h2fmi.c` now takes its geometry from the match data
(`apple,s5l8940x-fmi` = A5, `apple,s5l8955x-fmi` = A6X: caus, blocks, pages_shift, row_bytes) and `dts/p102ap.dts` has
the `nand` node (8 MTDs, one per CAU, read-only).  Built; not yet booted.

### Booted with the MTD driver (2026-11-17)

`/proc/mtd`: 8 devices `apple-nand0..7`, 4.08 GiB each (2088 blocks x 2 MiB), one per (bus, CAU); dmesg
`apple-h2fmi: 8 dies, 2088 blocks of 2048 KiB each, read-only`.  `dd if=/dev/mtd0ro bs=16384 skip=$((54*128))` is
byte-identical to the userspace `nandctl` read of the same page.  Reading an odd page (block 81, page 0: metadata type 0)
trips `WARN_ON_ONCE` in `mtd_read()` (short read with -EBADMSG/-EUCLEAN): core noise for a page the PPN does not call good,
not a driver fault.  Do not use `nandctl`/`iosnand` while the MTD driver is bound and busy: one command sequence per bus.

Nothing in this work programs or erases the NAND; the kernel driver has no write path and `MTD_NO_ERASE`.

## Write path: what iBEC does (decoded 2026-11-17, nothing sent to the NAND yet)

Method: iBEC.dec (p102) run under unicorn (`tools/p102/kcre/ibec-emu/`), FMI/FMC/sequencer MMIO hooked, so the register
stream is captured instead of read off the disassembly.  Only command bytes are trusted; the sequencer's DMA-length words
depend on fake struct fields.

**Erase** (`h2fmi_ppn_erase_blocks`, 0x9ff080f0), for blocks A, B (same row format as reads, page 0):

    CE select
    67 <A: 4 address bytes> d7        FMC_CMD = 0xd767, ADDR0 = row, ADDRNUM = 3, RW_CTRL = 0xb
    79                                 RW_CTRL = 1, then the status poll (FMC_STATUS_MASK 0x4040, RW_CTRL 0x50)
    6a <B: 4 address bytes> d7        0x6a instead of 0x67 for the LAST block of the batch
    79 + status poll
    77 7d (RW_CTRL 3) + status poll    operation status; bit 4 (0x10) = general error
    77                                 end of operation

**Program, one page** (`fmiss_ppn_write_multi` 0x9ff0af08 with 1 page; the same shape as `h2fmi_ppn_write_bootpage`):

    CE select, 8a <4 address bytes> (RW_CTRL 9), data in, 17, 79 + status poll (bit 0 = program failed, bit 4 = error;
    then PPN feature 0x3380 holds the error detail)

**Program, N pages** (N > 1): the command word is `0x87 | N << 8` (one command byte plus the count), then per-page
address / data / confirm phases, then 0x5104 and 0x8b-style closing phases (not decoded: the sequencer words depend on
the DMA fields).  Not needed for a first test.

The data phase is the raw 16448-byte page (4 x 1024 + 16 meta + 3072), mirror of the read.  The regular read path
uses `07 / 0a <row> 37`; program has no 2nd command byte on the single-page form.

Verified on hardware, see below.  `tools/nand/ppnw.c` is the probe (see its header for the refusals).

## Backup, then the first writes (2026-11-17)

**Backup.**  You said nothing on iOS matters, so the 35 GB full dump was stopped after two dies (bus0 CAU0/CAU1, kept in
`~/Code/scratch/p102-nand/raw/`, with status files) and replaced by what a restore cannot recreate: **blocks 0-31 of all 8
dies** (`~/Code/scratch/p102-nand/boot/*.raw`, 64 MiB each, `.st` status bytes, `SHA256SUMS`).  Block 0 of CAU0 on each bus
holds the boot pages (all 128 pages status 0x40); blocks 2-6 are programmed on every die (NVRAM, firmware, effaceable,
SysCfg: serial / MAC / calibration live in this area and are NOT in an IPSW).  The blocks-0-31 files are byte-identical to
the same range of the full dumps.  System / Data / the FTL can be rebuilt from the iOS 8.4.1 IPSW.

**Writes work.**  `ppnw` (own opcode allowlist, env gate, block must be fully erased and >= 64, one block per run) on an
erased block of every one of the 8 dies, block 1008:
- erase of an already-erased block: `6a <row> d7`, `79` + status poll (0x64), `77 7d` (0x40): ok, block unchanged;
- single page: `8a <row>`, 16448 raw bytes in by PIO (FMI_CONFIG 5, 1 KiB chunks), `17`, `79` + poll -> status 0x62
  (good: only bit 4 = general error and bit 0 = program error are failures), read back status 0x40 and byte-identical;
  iBEC does NOT send `77 7d` after a program (my first version did and timed out: that was the only "error");
- whole block, 128 pages in order, each read back at once: **all 128 verified, 0.36-0.37 s per block** (read-back included);
- erase afterwards: every block read back as fully erased (128 x 0x49, all 0xff), on all 8 dies.

So the PPN protocol for single-page program and block erase is known and the PIO path is enough; nothing in iOS's own
FTL metadata was touched (only blocks the FTL holds erased, put back erased).  Not tried: multi-page `87` programs, the
error-detail feature 0x3380, program/erase error handling and retirement, behaviour over many P/E cycles, how a block's
state interacts with iOS's FTL after a cycle.

## Flash partition table (A6X, read 2026-11-17)

Read with `nandctl bootpage2 0 0 0 FILE sdr` (bus 0 CE0, block 0 page 0; bus 1 gives the same page).  Not whitened by
software: the FMI undoes the whitening itself (`FMI_CONFIG` 0x41f5, seed = row + sector at FMI+0x3c, ECC block 0x1a8).
Boot pages only decode after iBEC's `transitionWorldFromDDR(2)`: PPN power-state feature 0x180 = 1 while still in DDR,
FMC to SDR (`FMC_ON` 1, `IF_CTRL` 0xffff), then feature 0x180 = 2 in SDR.  Without the second step the sector 0 reads
fine and sectors 1 and 2 come out as noise; with only the first step the PPN answers 0x50 to everything, and only a reboot
(iBEC's init) clears it.  Return path (`transitionWorldToDDR(2)`): 0x180 = 1, then 0xa, then FMC_ON 5, IF_CTRL 0.
Saved copy: `~/Code/scratch/p102-nand/boot/ndrG_bus0_ce0_page0.bin`.

Layout (1536 bytes): `"ndrG"` header and spare/remap lists from 0; device geometry at 0x200 = 1, 2 buses, 0x20a0 (8352)
blocks per CE (4 CAUs x 2088), 128 pages, 32 x 512, 64 spare, 6, 0xdeadcafe; 32 entries of 16 bytes at 0x400
(tag as reversed ASCII, start block, block count, flags).  Block numbers are per bus (CE0), counted across the 4 CAUs.

| tag | start | blocks | flags | meaning |
|---|---|---|---|---|
| boot | 0 | 1 | 0x002 | Boot Block |
| plog | 4 | 1 | 0x108 | Effaceable |
| nvrm | 2 | 3 | 0x108 | NVRAM |
| firm | 2 | 2 | 0x308 | Firmware |
| fsys | 1 | 8351 | 0x006 | Filesystem (the FTL): everything after block 0 |
| scfg / diag / fbbt | 0 | 1 | 0x001 | System Config / Diagnostic / BBT |

So `fsys` owns blocks 1..8351 on both buses: the table has no free space.  A Linux carve-out means shrinking `fsys`
and rewriting this page (and its copies), and nothing can encode a boot page yet (the FMI's BCH encoder for boot pages,
the write-side whitening).  The table says nothing about which of those blocks the FTL actually uses; that is in the
FTL's own metadata.

## FTL page metadata, first offline look (bus0 CAU0, from the raw dump; no device needed)

`tools/nand/ftl-types.py DUMP` tallies the 16-byte metadata of every 4 KB chunk (offset 1024 of each 4112-byte chunk).
On bus 0 CAU 0 (267264 pages, 1069056 chunks):

| metadata byte 0 | chunks | meaning |
|---|---|---|
| 1 | 601048 | user data: type, 48-bit sequence at +2, LBA at +8 |
| 0xff | 458860 | erased |
| 0 | 8239 | all-zero metadata: whole blocks of it (e.g. 81, 256, 264, 272, 280 ...) = the retired blocks |
| 2 | 466 | padding: 1 to 8 per data block, always the tail chunks of a page after the last user chunk, consecutive sequence, constant "LBA" word 0x007735a3 |
| anything else | ~300 | all in block 0 (boot area, other format) |

So on this die there are no FTL index or checkpoint pages: only user data, padding and retired blocks.  The FTL's global
metadata (block states, wear, checkpointed map) must be on the other dies, which are not in the dump.  Bytes +12..+15 of a
user chunk hold a counter that is the same for both chunks of a pair (0xc34 for chunks 0-1, 0xc35 for 2-3 in block 2 page
62), meaning not yet understood.  Next, with the device: find which die/blocks hold the checkpoint (scan for metadata types
other than 1 and 2 outside block 0, die by die), then the FTL restore code in the kernelcache.

## FTL = SFTL ("Swiss" PPN FTL), first look at the kext (2026-11-18)

Source: `AppleSwissPPNFTL` from the device's own iOS 8.4.1 (12H321) kernelcache.  `ipad4_hardware_dump/kernelcache.release.p102`
is iOS 10.3.3 (IOFlashStorage-738.50.2), NOT 8.4.1; use the device's: `/System/Library/Caches/com.apple.kernelcaches/kernelcache`
(read through `iosnand serve System` + `mount -t hfsplus -o ro,force`), saved at `~/Code/scratch/p102-nand/ios841/kernelcache`
(IMG3, encrypted; fwkeydb iPad3,5/0x8955/12H321: iv db33c789914a1c5b6aa78edc87852716, key
3edb2a54b611034334df77fd06b44cd2824e53e3db59521f4759e624ca1cab14 -> `SGX_KC_IV/SGX_KC_KEY` with the extractor's `kernel()`).
8.4.1 kext = IOFlashStorage-722.20.1 at vm 0x80dc0000 (`__text` 0x80dc09b8, 114092 bytes, Thumb-2, symbols stripped).
`tools/nand/kext-tool.py KEXT xref|dis A0 A1` (string xrefs per function via `ldr r,[pc]; add r,pc`, annotated disassembly).

Source files compiled in (from the assert strings): `WhimoryPPN/Core/SFTL/` s_btoc.c, s_cxt.c, s_cxt_diff.c,
s_cxt_load.c, s_cxt_save.c, s_fmt.c, s_gc.c, s_geom.c, s_init.c, s_scan (s_scan_all_sb at 0x811add58), plus an L2V tree
(`L2V.Pool.Node`, spans/"cu"), trim, and the PPN VFL/FPART layers.  Vocabulary: SB = superblock, VBA = virtual block
address, span, weaveSeq, BTOC = block table of contents (written at the end of an SB), CXT = context checkpoint
(base, stats, SB array, userSeq, reads, batch), zone (GC unit).

Confirmed on the dumps (bus 0, CAU 0 and 1):
- A superblock is block number b on all 8 dies.  Within it chunks are woven: a page is 4 chunks with consecutive 48-bit
  sequence numbers (metadata +2), the same page on the next die continues 8 chunks later ... the next page of the same
  die is +32.  CAU1 page 0 = CAU0 page 0 + 8 (so the die slot order is not CAU-major; not yet pinned down).
- Within a page the 4 chunks carry consecutive LBAs, and consecutive pages of one die step the LBA by 32 (a sequential
  write is striped over the 8 dies), so LBA = base + weave position for a sequential run.
- Retired blocks are not "all-zero metadata by design": their status is 0x45 in the `.st` files (ECC error, all pages),
  13 on this die, in a stride-8 pattern (256..312) plus 81, 316, 1093, 1101, 1105.
- Per-SB first-page type bytes seen by s_scan_all_sb: 1 and 2 are data/padding, 0x1f is read with halfword 0x11f
  (CXT?), 0x1c marks something skipped.  None of 0x1f/0x1c occurs on bus0 CAU0/1 outside block 0, so the CXT/BTOC
  superblocks are not in the two dumped dies or use the page type differently.

What this means for writing: iOS's own recovery path (`s_cxt_boot`: "unclean shutdown; adopted %d spans") scans
superblocks newer than the checkpoint and adopts them, so appending a fully woven superblock with higher sequence
numbers may be accepted by iOS without a valid checkpoint.  Not tested, and a bad guess could cost the whole Data volume.

### SFTL on-disk format, decoded from the 8.4.1 kext and checked on the device (2026-11-18)

- Chunk metadata (16 bytes, at offset 1024 of each 4112-byte chunk), user data = type 1:
  `[0]` type, `[1]` flag (0 or 1, set by the caller, bit 1 = uECC), `[2..7]` 48-bit weave sequence (the low 48 bits of
  one 64-bit counter at sftl+0xd50, +1 per chunk, written by the fill routine at 0x80dc9f2c), `[8..11]` LBA,
  `[12..15]` the counter's bits 16.. at the start of the write batch (so it lags `seq>>16` by 1 when a batch crosses 2^16).
  Type 2 is the same record written with the single LBA `reported_lba-1` (0x7735a3 here = 7812515): the stats chunks.
- Superblock (SB) = block number b on all 8 dies.  Weave order is page-major: for each page row 0..127, slot 0..7 =
  `cau*2 + bus` (bus0cau0, bus1cau0, bus0cau1, ...), one page = 4 chunks with consecutive sequence numbers.
- A closed SB ends with its BTOC: the LAST page (row 127) of the LAST slot (bus1, CAU3) = 4 chunks, meta type 0x1c:
  `[1]` 0x08/0x09 (0x10 when the BTOC is 8 chunks), `[2..7]` SB base sequence (= sequence of the first data chunk),
  `[8..11]` sequence range covered (0xffc = 4092 for a pure sequential SB, larger when other streams interleaved),
  `[12..13]` BTOC chunk count (4 or 8), `[14..15]` 0xffff.  Data region: 16-byte run entries
  `{seqAdd, hi, lba, span}`: `seqAdd` = offset of the run's first chunk from the SB base sequence, `hi` = the `[12..15]`
  value of those chunks, `lba` = first LBA of the run, `span` = number of consecutive LBAs; the rest zero.  Example SB 13:
  one entry `{0, 0xc3b, 0x4ea23, 0xffc}`, i.e. LBAs 322083.. in order over 4092 chunks, and 4 BTOC chunks.
- CXT (checkpoint) superblocks are recognised by first-chunk type 0x1f; there are none on this NAND (no type 0x1f on
  bus0 CAU0/1, which hold every SB's first chunk).  So iOS has been recovering by scanning ("unclean shutdown; adopted
  %d spans"), which is the path a Linux-written superblock would take.
- s_scan_all_sb reads the metadata of each SB's first and last chunk: erased = free, type 0x1c last = closed SB (use its
  BTOC), types 1/2 = data, 0x1f = CXT, anything else = "Unknown PageType" (erased by r/w iOS!).
- Still undecoded before anything may be written: how the open SB (no BTOC yet) is adopted, what `[1]` means in data
  chunks (0 in 87 % of chunks, 1 in 13 %), the BTOC `[1]`/`[8..11]` rules, the VFL layer (borrowed/spare blocks,
  "VFLCxt" copies in special blocks, retire lists), and the stats chunks.  Nothing was written.

### SFTL format verified byte for byte (2026-11-18, read-only)

`tools/nand/sftl-check-btoc.py` expands every closed superblock's BTOC (last page of bus1/CAU3, plus the last page of
bus0/CAU3 first when the BTOC is 8 chunks) into per-chunk (sequence, LBA) and compares it with the page table iosnand built
from the chunk metadata: 1391 closed SBs, 624503 run entries, **5678474 chunks match, 0 wrong, 0 missing**.  Census of
the 2088 superblocks: 1391 closed, 674 all-erased, 23 odd (block 0, SBs with retired blocks on some dies, e.g. the
stride-8 group 256..312, and SB 562 = the one open write head, 2 pages per die written, no BTOC).

`tools/nand/sftl-synth-check.py` rebuilds the 16-byte metadata of all 4096 chunks (8 dies) and the BTOC page of a
sequential single-run superblock from just (base sequence S, first LBA, stream flag) and compares with fresh dumps:
SBs 13, 34, 40, 315, 595, 720, 721, 815, **0 mismatches** (6 of them cross a 2^16 sequence boundary):

- data chunk i (i = 0..4091; page row = i/32, slot = (i/4)%8, slot = cau*2 + bus, chunk = i%4):
  `01 F <seq=S+i, 6 bytes LE> <lba=L+i, u32> <(S+i)>>16, u32>`  (F = stream flag, 1 for sequential-run SBs, 0 for the
  fragmented ones; it is per superblock, 157 SBs have 1, 1234 have 0).
- BTOC = the 4 chunks 4092..4095 (row 127, slot 7): meta `1c <(4<<1)|F> <S 6 bytes> <4092 u32> <4 u16> ff ff`, data
  = one entry `{0, S>>16, L, 4092}` then zeros.
- Needed to write one: S larger than every sequence on the NAND (counter +1 per chunk), a superblock whose 8 blocks are all
  erased and none retired.  Not yet needed/understood: stats chunks (type 2), the VFL's spare-block bookkeeping, the open SB.

Consequence for reading: a map of the whole NAND needs only 2088 BTOC pages (+ the open SB) instead of the 14 minute
metadata scan: reading 2 x 2088 pages took about 15 s.

### First superblock written and read back (2026-11-18, user-approved, undone afterwards)

`tools/nand/sftl-mksb.py OUTDIR SEQ LBA` builds the 8 per-die images of a sequential superblock (generator checked: its
metadata and BTOC page for SB 13's parameters equal the real dump's byte for byte).  `ppnw image|unimage BUS CAU BLK FILE`
(same guards as before: env gate, block erased first / block must equal the image before it is erased) programs and
removes it.  Test: SB 1025 (erased on all 8 dies, checked with `ppnw check`), SEQ 213446646 (= highest sequence on the NAND
+ 1), LBA 7807000..7811091 (inside the FTL's 7812500 LBAs but beyond LwVM's last mapped chunk, so no iOS partition uses
it; LBA 7812499 holds something and was avoided), stream flag 1.  Result: all 8 dies, all 128 pages programmed and read
back identical; `iosnand scan` saw exactly the 8 changed blocks, and `iosnand read 7807000 4092` returned the 4092 chunks
of test data with 0 mismatches through the normal FTL map.  Then `ppnw unimage` on all 8 dies: erase ok, fully erased,
`iosnand scan` back to 5430 erased.  iOS has NOT been booted with the superblock present (iOS is the launch pad for
every Linux boot; if its FTL mishandled the block the device could be left needing a DFU restore): that is the open test.
LwVM facts: 947 of the 953 disk chunks are assigned (System 78, Data 868, header 1); 6 chunks (947..952) are type 0xf111
(reserved); nothing is free.

### iOS accepts a Linux-written superblock (2026-11-18, user approved after weighing the restore path)

Wrote SB 1025 again (same image: SEQ 213446646, LBA 7807000..7811091, flag 1), verified the read-back, rebooted Linux ->
iOS 8.4.1 (`reboot`, watchdog), let iOS boot (lockdownd answered, 05ac:12ab), went back to Linux with `tools/p102-run.sh`
and read the NAND again:
- SB 1025 is byte-identical on all 8 dies (md5 of every die against the images): iOS left it alone.
- `iosnand read 7807000 4092` still returns the test data (same md5): the LBAs stay mapped.
- iOS wrote 14 new superblocks during that boot (176, 650, 651, 673, 688, 702, 709, 713, 715, 744, 749, 750, 1464, 1732,
  plus the open heads 562/563); the first has base sequence 213450738 = **our last chunk + 1**, and every new base is
  above our range.  iOS's FTL therefore scanned our SB, accepted it as part of the log (it raised its sequence counter above
  our chunks) and continued after it.  The format is accepted by the real consumer, not only by our own reader.
- Then the SB was erased again with `ppnw unimage` (all 8 dies fully erased, 5374 erased blocks after iOS's writes).
Restore path if iOS had refused (not needed): 10.3.4 is still signed (IPSW + shsh2 for ECID in Legacy-iOS-Kit/saved),
then jailbreak and the earlier kDFU/kuroutadori downgrade to 8.4.1 (the user did that once from iOS 10).

### Linux's persistent store: sftlstore + /persist (2026-11-18)

`tools/nand/sftlstore.c` (includes ppnw.c's program/erase primitives with `-DPPNW_LIB`): `info | read FILE | write FILE`.
The store is the LBA run 7807000..7811091 kept as one closed superblock; `write` picks a random fully erased superblock
(all 8 dies checked erased), sets its sequence to (highest BTOC end on the NAND) + 32768, programs every page and reads
each back, then erases the older store copies.  A failed write erases the partial superblock and leaves the previous
version.  Timing on the device: scan 0.5 s, read 1.4 s, write 4.4 s.  Bug found and fixed while testing: the BTOC meta
bytes 10, 11, 13 must be 0 (they were left 0xff by the 0xff-filled image; the tool then no longer recognised its own
superblock; the fixed tool treats such a block as an old copy and erased it).  Cross-check: `iosnand`'s independent
metadata map returns the same 16 MB (md5) as `sftlstore read`.
`initramfs/sbin/persist load|save|info`: /persist is a tmpfs, saved as a tar behind a 128-byte header (len, sha256);
stage 2 runs `persist load` in the background on the iPad 4; `persist save` writes it back.  Limits: 16760704 bytes of
tar; each save programs one whole 16 MB superblock (wear: the target is random among the ~640 free ones, the old copy
is erased); no periodic save.  If iOS's garbage collector relocates the store's chunks the superblock disappears; see the recovery below.

### Recovery of a relocated store (2026-11-18)

`sftlstore read` falls back to `recover()` when no store superblock exists: every closed superblock's BTOC is read (both
BTOC pages when it has 8 chunks), the chunk number of each run entry is the running sum of the earlier spans (user chunks,
stats chunks lba 0x7735a3 and tokens lba 0xffff000x all take a slot; checked on 5495209 user chunks of the whole NAND,
no mismatch), the sequence is base + seqAdd + offset, and per store LBA the highest sequence wins.  The chunks are then
read, their metadata verified (type 1, sequence, LBA) and assembled; `persist load` then writes a fresh store superblock.
Test (`sftl-mksb.py build_runs`): the store split over two superblocks of 3 runs each (store LBAs 0..2045 / 2046..4091 plus
filler runs in the free tail 7811100..7812399, the second one with a higher sequence), the real store superblock erased
with `sftlstore forget`; `read` found "4092 of 4092 store chunks (0 missing)" in 3.1 s, md5 identical.  Chunks that sit
in an open superblock (no BTOC yet) are not looked at; if any chunk is missing the read fails ("no store yet").
`sftlstore forget` erases every store superblock (needs the env gate).
