# P105 NAND: behavioural and on-media specification

Linux PPN NAND driver and Swiss FTL with write support, for the iPad mini 1
(P105AP / iPad2,5, A5), iOS 8.4.1 12H321 on the media.

This document is the only input needed to implement the driver. It states what
the hardware does, what is on the flash, what iOS accepts, and what Linux must
do. It carries **facts and required behaviour**, each with its evidence. It
contains no driver code and no pseudo-code of any existing driver.

Credits: the write path that first proved all of this possible, and the
observation that this package's on-media format is the same on the A5 as on
the iPhone 5, are the work of **crystal-lized** (iPhone 5 S5L8950X series,
October 2026). crystal-lized allows the work to be used and is to be credited
in whatever is built from this spec.

## 0. Evidence and notation

Every fact below ends with its evidence in square brackets.

| tag | meaning |
|---|---|
| `[iBEC 0x…]` | code or data at that address of the iOS 12H321 iBEC, decrypted image (`devices/a5/build/firmware/iBEC.dec`, 282624 bytes, SHA-256 `30c04005…78ec`, load base `0x9ff00000`, Thumb-2; disassembled with `objdump -D -b binary -m arm -M force-thumb --adjust-vma=0x9ff00000`) |
| `[KC …]` | iOS 12H321 kernelcache, Mach-O (`devices/a5/build/firmware/kernelcache.12H321.macho`, SHA-256 `db1ddc83…dd2c`): VA or file offset |
| `[W0C …]` | raw dump `w0c` of 2026-10-27 (on the Mac, `~/cascadia-root BACKUP/srv/nand/w0c`, taken before any FTL write), one nand page = 16448 bytes as it came off the bus, status byte per page in the `.st` sidecar. Location: `<bus>-cau<c> block <b> page <p>`, in `bus{N}-cau{C}.b{S}.bin` (S = 0, 500, 1000), at file offset `((b−S)·256 + p)·16448` |
| `[THIS: r6pre …]` | raw dump `r6pre-20261114` of 2026-11-14, taken read-only with the clean-room driver after ladder rung 5 (`~/cascadia-root/srv/nand-dumps/r6pre-20261114`), same layout as `w0c`; parsed by this spec's author |
| `[DEV date]` | a measurement on the actual iPad, recorded in the project notes on that date (`docs/research/p105-nand*.md`, `p105-data-resize-plan.md`) |
| `[EARLIER]` | behaviour of the earlier driver, stated here as a fact about what a working read did; proven by that driver's device results, not confirmed independently from a binary or a dump. Treated as §9 treats unverified items |
| `[EARLIER DRIVER]` | order, values and waits taken from the earlier driver for the path from probe to the end of the second page read only (§2.9), by the user's limited permission of 2026-11-09. To be confirmed on the device; §9 |
| `[THIS]` | established independently while writing this document, with fresh scripts over `[W0C]` and `[iBEC]`, and (`[THIS: run]`) by running kernelcache functions unchanged under an emulator (§6.6); the numbers are reproducible and listed in §8 so they can serve as acceptance values |

A statement that is known only from an earlier driver and could not be
confirmed from a binary, a dump or a measurement is **not** in the main text:
it is in §9 "Unverified".

Words used here (none of them is a driver identifier):

- **bus**: one FMI/FMC pair. There are two, bus 0 and bus 1.
- **CE**: chip enable; here every bus has one populated CE.
- **CAU**: the package's concurrent addressable unit (a die, 2 per CE).
- **bank**: one CAU seen by the FTL (bank = cau·2 + bus; §3.2).
- **block / page**: physical; 16 KiB page, 256 pages per MLC block.
- **LBA**: 4 KiB logical unit; 4 per page.
- **VBA**: FTL virtual address of one LBA; `superblock·4096 + offset` (§3.3).
- **superblock (SB)**: the set of physical blocks with one number, striped over
  the banks that have a usable block with that number.

## 1. Controller (FMI/FMC), PIO only

DMA is deliberately out of scope. The rewrite moves data by PIO only and
does not need the CDMA channels or the FMI sequencer. Everything below is
sufficient for PIO on the A5.

### 1.1 Addresses and clocks

| item | value | evidence |
|---|---|---|
| FMI windows | bus 0 at `0x31200000`, bus 1 at `0x31300000` | `[iBEC 0x9ff050ec, 0x9ff03964]` compare the running base against them |
| FMC window | FMI + `0x40000` | `[iBEC 0x9ff07bb6 literal 0x40014]`, all FMC accesses use base+0x4xxxx |
| ECC window | FMI + `0x80000` | `[iBEC 0x9ff07462 literal 0x8002c]`, ADT `reg`, recorded `[DEV 2026-09-27]` |
| interrupts | AIC `0x21` / `0x22` (polling is sufficient) | ADT, `[DEV 2026-09-27]` |
| PMGR gates | `0x3f1010c4`, `0x3f1010c8` (FMI0), `0x3f1010cc`, `0x3f1010d0` (FMI1); on when iBEC hands over | ADT and PMGR notes, `[DEV 2026-09-27]` |
| block reset | pulse bit 31 of `0x3f1010c4` (FMI0) / `0x3f1010cc` (FMI1) | `[DEV 2026-09-27]` |
| populated CEs | ADT `ce-bitmap = 0x101`: CE0 on bus 0 and CE0 on bus 1 (logical CE 0 and 8) | ADT, `[DEV 2026-09-27]` |

A package with no chip behind a CE wedges the bus (FMC waits forever for DQS):
never select a CE outside the bitmap; the only way out is the block reset of
§1.3 `[DEV 2026-09-27]`.

### 1.2 Registers used

Offsets from the FMI base (`F+`) or from the FMC base (`C+` = FMI + 0x40000).
Registers not listed are not needed for PIO. iBEC's NAND code touches no FMC offset other than
those listed here: `0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x40, 0x44, 0x48, 0x4c, 0x70, 0x74, 0x78`
plus `ON` `[THIS: census of the iBEC NAND code's FMC offsets]`.

| register | behaviour | evidence |
|---|---|---|
| `F+0x00` CONFIG | 0 for read-ID transfers; **5 for PPN data-out** | `[iBEC 0x9ff075ee]` writes 5 before data-out; read ID `[DEV 2026-09-27]` |
| `F+0x04` CONTROL | 3 = start PIO receive, 5 = start PIO transmit (host to NAND), **6 = reset / stop the FMI** | `[iBEC 0x9ff07610 (3), 0x9ff0764a (6)]`, 5 `[DEV 2026-09-27: set-feature TX]` |
| `F+0x0c` STATUS | bit 1 = transfer done, write-1-clear | `[DEV 2026-09-27]` |
| `F+0x10` INT enable | `0x100` = FMC event | `[iBEC 0x9ff0808a]` |
| `F+0x14` DATA | the PIO FIFO: each read pops a word, each write pushes one | `[iBEC 0x9ff07d18]` (DMA target = base+20), `[DEV 2026-09-27]` |
| `F+0x1c` DMA status | bits 3–4 = data ready to pop | `[DEV 2026-09-27]` |
| `F+0x34` PIO config | `(bytes << 8) & 0x7fc00 \| sectors` (one burst, `bytes` ≤ 1024, multiple of 4) | `[iBEC 0x9ff07602–0x9ff0760c]` |
| `C+0x00` ON | 1 = SDR, 5 = DDR; reads 2 straight after reset | `[iBEC 0x9ff050f8]`, `[DEV 2026-09-27]` |
| `C+0x08` IF_CTRL | bus timing, §1.4; bit `0x100000` is cleared before a status poll | layout `[iBEC 0x9ff03dc4–0x9ff03de8]`; bit `[iBEC 0x9ff08096]` |
| `C+0x0c` CE_CTRL | `1 << ce`, 0 to deselect | `[iBEC 0x9ff059d0–0x9ff059f0]` |
| `C+0x10` RW_CTRL | phases: 1 cmd1, 2 cmd2, 8 addr; `0x50` = poll status; 0 stops a poll | `[iBEC 0x9ff0789c, 0x9ff07a70, 0x9ff080bc, 0x9ff080ee]` |
| `C+0x14` CMD | `cmd1 \| cmd2 << 8` | `[iBEC 0x9ff0783c (0x7d77), 0x9ff07a74]` |
| `C+0x18/0x1c` ADDR0/1 | address bytes, little-endian | `[iBEC 0x9ff07aa0, 0x9ff07abc]` |
| `C+0x20` ADDRNUM | `(addr_bytes + 7) & 7` | `[iBEC 0x9ff07ac0]` |
| `C+0x24` DATANUM | 0 before a status poll | `[iBEC 0x9ff080b2]` |
| `C+0x40` INT mask | `0x20` = status match | `[iBEC 0x9ff080ba]` |
| `C+0x44` STATUS | phase-done bits (1, 2, 8), `0x20` status match; write-1-clear | `[iBEC 0x9ff0785c, 0x9ff07ae2, 0x9ff080c8]` |
| `C+0x48` NAND status | last status byte; read after a poll | `[iBEC 0x9ff080cc]` |
| `C+0x4c` status mask | `0x4040` = wait for bit 6 | `[iBEC 0x9ff080a2]` |
| `C+0x70/74/78` toggle | `00c40000 03020100 01011d0b` restored by iBEC after a block reset; only needed if DDR is used | `[iBEC 0x9ff05bec–0x9ff05bfa]`, values `[DEV 2026-09-27]` |

### 1.3 Reset and bring-up

Required sequence for a bus, in this order:

1. Pulse the block reset bit (§1.1), then `CONTROL = 6`, then `ON = 1` (SDR)
   `[iBEC 0x9ff05100–0x9ff0510e]`.
2. Restore the timing (§1.4): a block reset clears `IF_CTRL`, and every operation
   that does a block reset must put the working value back `[DEV 2026-10-27]`.
3. NAND reset, opcode `0xFF` on the CE, waited on as a command phase; iBEC's
   wrapper is at `[iBEC 0x9ff052cc]`. A NAND reset drops the package to the async
   (SDR) interface; there is no need to re-enter DDR for PIO, and the same
   reset is the only known way out of a general-error state `[DEV 2026-09-27]`.
   Re-entering DDR through feature `0x180` alone is not enough (status reads
   return junk `0xbf`) `[DEV 2026-09-27]`.
4. Set feature `0x180` to 2 (async) on each CE, once all buses are reset, then
   write `IF_CTRL` again `[iBEC 0x9ff095e4, 0x9ff08c0a]`, `[EARLIER]` for the order.
   No other feature is needed before array reads `[EARLIER]`.
5. Read ID (§1.5) and device parameters (§2.1), then confirm the values of §2.1.
6. Two independent command streams on one FMC corrupt each other and leave the
   package answering `0x11`/`0x51`; one bus must be driven by one thread at a time
   `[DEV 2026-09-27]`.

The boot chain leaves `IF_CTRL = 0` and DDR on both buses
`[DEV 2026-10-26]`. Boot-page reads with FMI ECC need SDR and are not needed by
this driver: pages of blocks owned by the FTL are always PPN pages.

### 1.4 Timing

`IF_CTRL` is five 4-bit fields:

| bits | field |
|---|---|
| 19:16 | `dc`, read data capture delay |
| 15:12 | `rs`, read setup |
| 11:8 | `rh`, read hold |
| 7:4 | `ws`, write setup |
| 3:0 | `wh`, write hold |

Layout `[iBEC 0x9ff03d8e–0x9ff03e2e]` (each field inserted at bit 16/12/8/4/0);
meaning of the fields from the device sweeps below.

**The working value is `0x23210`** (`dc 2, rs 3, rh 2, ws 1, wh 0`) `[DEV 2026-11-08]`.

- The read fields were swept on the device: data correct for `dc` from 0 up to
  `rh + 2`, at any `rs`; from `dc = rh + 3` every byte is one place late. The
  centre of the window is `dc = (rh + 2) / 2`, which with `rh 2` is `dc 2`. A value
  on the last good `dc` (`0x43241`) produced transient bit-6 flips (DQ6) in the
  first minutes after a boot, with status `0x40` on every read; `0x23241` removed
  them `[DEV 2026-10-27]`. Read clocks were not swept further than this; §9 lists it.
- The write fields were swept for write speed: `ws 1, wh 0` gives a page transfer of
  0.73 ms instead of 1.33 ms, and page programs of 1.23 ms total
  `[DEV 2026-11-08]`. Real FMI clock: about 114 MHz, not 300 MHz `[DEV 2026-11-08]`.
- Timings derived for a too-fast clock can read **consistently shifted** data: a
  read that repeats is not a read that is correct. Any timing change is tested
  by comparing data against a reference, not by re-reading `[DEV 2026-10-27]`.

### 1.5 Elementary sequences

All addresses little-endian. After each phase wait for the phase bits in
`C+0x44` and clear them.

- **Command only**: `CMD = op`, `RW_CTRL = 1`, wait bit 0 `[iBEC 0x9ff0789c]`.
- **Command + address + command**: `CMD = op1 | op2<<8`, `ADDR0/1`,
  `ADDRNUM`, `RW_CTRL = 0xb`, wait `0xb` `[iBEC 0x9ff07a70]`.
- **Command + address** (for program): `CMD = op`, addresses, `RW_CTRL = 9`,
  wait `9` `[iBEC 0x9ff07e70]`.
- **Status poll**: clear pending FMC events, `F+0x10 = 0x100`, clear `IF_CTRL`
  bit `0x100000`, `C+0x4c = 0x4040`, `C+0x24 = 0`, `C+0x40 = 0x20`,
  `RW_CTRL = 0x50`, wait for status match (bit 5 of `C+0x44`) with a timeout,
  read `C+0x48`, then `RW_CTRL = 0` `[iBEC 0x9ff0807c–0x9ff080ee]`.
- **Operation status**: `CMD = 0x7d77`, `RW_CTRL = 3`, wait 3, then the poll
  above, up to 2 s `[iBEC 0x9ff0829c]`. The poll runs from the FMC's own status match:
  iBEC waits for its interrupt, the device-tested dump tool polls bit 5 of `C+0x44`
  with `F+0x10 = 0x100` set and no interrupt line, so the line is not required
  `[DEV 2026-09-27]`. Issued with no operation outstanding on an idle package it
  returns `0x00` and leaves the package in general error until a full reset
  `[DEV 2026-11-09]`. Status `0x40` = ready, no error `[iBEC 0x9ff07834]`.
- **Read ID**: `CMD = 0x90`, addr byte `0`, `ADDRNUM = 0`, `RW_CTRL = 9`,
  `CONFIG = 0`, `PIO = 0x801`, `CONTROL = 3`, read 8 bytes; returns
  `50 50 4E 01 05 05` ("PPN" 1.5.5). In DDR each ID byte is repeated
  `[DEV 2026-09-27]`, `[iBEC string 0x9ff35ed3]`.
- **Receive**: `CONFIG = 5`, `PIO = (n << 8 & 0x7fc00) | 1` with `n` ≤ 1024 and
  a multiple of 4, `CONTROL = 3`, wait for ready, pop `n` bytes, repeat, then
  `CONTROL = 6` `[iBEC 0x9ff075e4–0x9ff0764c]`.
- **Transmit**: as receive with `CONTROL = 5` and pushes `[DEV 2026-09-27
  set-feature; whole page DEV 2026-10-27]`. Exact CONFIG value on transmit: §9.

### 1.6 Page layout on the bus (the A5 quirk)

One page moves as 16448 bytes = four units of **4112**: **1024 data, 16
metadata, 3072 data**. The metadata does not come after the data on this SoC by
PIO: it comes at offset 1024 of every 4 KiB logical page, in both directions.
A programme with the metadata placed at +1024 of each 4112-byte unit is the
order that reads back correctly `[DEV 2026-10-27, 42/42 program cycles]`; the
receive layout also holds in `[W0C]` (HFS+ node offsets jump by 16 at every
+1024 of each 4 KiB unit, `[DEV 2026-09-27]`).

The metadata is plain: it is neither whitened nor scrambled on the bus
`[W0C: same bytes on all reads]`. It is not metadata-aware at the FMI level: for
PIO the FTL must extract and insert the 16 bytes at each +1024.

## 2. PPN protocol

Addresses in brackets are the operations as iBEC issues them.

### 2.1 Device parameters

Feature/parameter read: `0x92 <1 addr byte 0> 0x97`, status poll, `0x7A`,
receive 512 bytes `[DEV 2026-09-27]`. Layout, confirmed against the values
below on this package (`[DEV 2026-09-27]`, field names validated at
`[iBEC 0x9ff08520–0x9ff08800]` by assertions):

| offset | field | this package |
|---|---|---|
| 0 | ASCII `PPN Device Info` | |
| 0x10 | CAUs per CE | 2 |
| +4 | cau address bits | 4 |
| +4 | blocks per CAU | 1064 (`0x428`) |
| +4 | block address bits | 11 |
| +4 | pages per MLC block | 256 |
| +4 | pages per SLC block | 128 |
| +4 | page address bits | 8 |
| +4 | bits-per-cell address bits | |
| +4 | default bits/cell | 2 |
| 0x34 | page size, counting the 64 metadata bytes | 16448 (`0x4040`) `[DEV 2026-11-09, nand-clean]` |
| 0xa0 | tRC tREA tREH tRHOH tRHZ tRLOH tRP, reserved, tWC tWH tWP (ns) | |
| 0xe0 | queue sizes | |
| 0xf0 | tRST tPURST tSCE (ms), tCERDY (µs) | |

A valid package is identified by read-ID `PPN` 1.5.5 and PPN firmware `040472P_HYNIX_B_`
(feature `0x9080`, 16 bytes, §2.2; `[DEV 2026-09-27]`). Only this package needs to be
supported. A driver refuses other firmware until tested.

### 2.2 Features

**Get feature**: `0xEE <feature, 2 bytes, LSB first> 0xE7` (cmd-addr-cmd),
status poll must return `0x40`, `0x7A`, then one or more receives of ≤ 1024
bytes, `CONTROL = 6`, `0x77` `[iBEC 0x9ff07564–0x9ff07652]`.

**Set feature**: `0xEF <feature, 2 bytes>` (cmd+addr), the value by transmit,
`0xE7`, status `[iBEC 0x9ff076c0]`, shape `[DEV 2026-09-27]`.

| feature | meaning | evidence |
|---|---|---|
| `0x9080` | PPN firmware version, 16 bytes | `[iBEC 0x9ff082dc–0x9ff082ec]`, `[DEV 2026-09-27, 2026-11-09]` |
| `0x84 \| cau<<8` | bad-block bitmap of that CAU, `blocks_per_cau/8` bytes, get | `[iBEC 0x9ff07b04–0x9ff07b60]` |
| `0x3080`, `0x3180`, `0x3280` | program error lists (failed, retire, pending), 512 bytes each, get | `[iBEC 0x9ff0b744–0x9ff0b7e8]` |
| `0x3380` | clears / acknowledges the lists, set | `[iBEC 0x9ff0b814]` |
| `0x0180` | power state: 1 low power, 2 async (SDR), `0xa` DDR. A NAND reset leaves the package in low power. iBEC writes the transition from low power to async as `0x10002` to its helper, and leaves DDR in two steps, `0xa0001` then `0x10002`. While the state is low power iBEC holds `IF_CTRL` at `0xffff`, and it installs the working value when the target state is not 1 | `[iBEC 0x9ff08c0a, 0x9ff08be6, 0x9ff08c60, 0x9ff04d36, 0x9ff04d5e, 0x9ff05bc2, 0x9ff08c28–0x9ff08c34]`; values 2 and `0xa` also `[DEV 2026-09-27, 2026-11-09]` |
| `0x0480`, `0x00a0`, `0x01a0` | optional signal configuration used by iBEC in DDR | `[iBEC 0x9ff08a4a, 0x9ff08a84, 0x9ff08abc]` |

### 2.3 Status bytes

| value | meaning | evidence |
|---|---|---|
| `0x40` | ready, no error | `[iBEC 0x9ff07834, 0x9ff09a78]`, `.st` histogram `[W0C]` |
| `0x42` | read OK, block should be refreshed | `[iBEC string 0x9ff37569]`, `[DEV 2026-10-27]` |
| `0x45` | retired; block must not be used | `[iBEC 0x9ff09a7c]` (erase), `.st` histogram `[W0C]` (2048 pages, e.g. sb775 bank 2) |
| `0x49` | erased, all FF (including metadata) | `.st` histogram `[W0C]`, `[DEV 2026-10-26]` |
| `0x50` | general error during a program, seen on a same-CE batch (§2.8) | `[DEV 2026-11-09]` |
| `0x61` | an **SLC-programmed** page read with an MLC row (bit 23 clear): data come back but the read is by the wrong mode | `.st` of blocks 1055–1063 `[W0C]` |
| bit `0x10` | general error: the package needs recovery (§2.7) | `[iBEC 0x9ff07d9c, 0x9ff0b620]` |
| bit `0x01` | operation failed (program error) | `[iBEC 0x9ff0b628]` |

Any byte other than those above is an error to be reported, never treated as
success `[DEV 2026-10-27]`.

### 2.4 Addresses

Row address, u32 LSB first (4 bytes on PPN ≥ 1.5.0; `[iBEC 0x9ff08502]`; used alone in a program and an erase, inside the full address of §2.5 in a read):

```
page | block << 8 | cau << 19 | (slc ? 1 << 23 : 0)
```

- field widths from §2.1 (8 + 11 bits): `[iBEC 0x9ff07b22–0x9ff07b30]` extracts the
  CAU from the row with shift `page_bits + block_bits` and the mask from `cau_bits`.
- SLC selected with bit 23: `[DEV 2026-10-27]` (SLC and MLC program cycles on the
  six reserved blocks all pass).
- A read with bit 23 clear of a page programmed as SLC returns status `0x61`
  with the data intact, at **MLC page index** `g(k)` for SLC page `k`:
  `g(0..3) = 0,1,2,3` and `g(2j) = 4j−2`, `g(2j+1) = 4j−1` for `j ≥ 1`
  (SLC pages 0..127 land at MLC indices 0,1,2,3,6,7,10,11,…) `[THIS: W0C VFL context
  blocks, statuses of blocks 1055–1063, all four banks]`. This matters only for
  reading dumps taken with MLC rows; the driver uses the SLC bit.

### 2.5 Read

Sequence of a whole-page read in SDR, one operation:

1. Software reset of the bus (§2.5.2), select the CE, clear pending events.
2. `0x0A <8-byte full address> 0x37` (cmd-addr-cmd). Full address = u16 byte
   count (16448 for a whole page), u16 byte column (0 for a whole page), u32 row,
   all LSB first. `0x0A` is the form that ends a multi-page queue, and a single
   page is such a queue of one; `0x07` leaves the package expecting another page
   and must not be used for a lone read. Width and opcode: `[iBEC 0x9ff084d6–0x9ff08508]`
   (row 4 bytes and full address 8 bytes for PPN ≥ 1.5.0, 7 for older),
   `[iBEC 0x9ff0a08a]` (the normal read path sends the full-address width to the
   package), `[iBEC 0x9ff0790c]` (opcodes `0x0A`, `0x37`). Order of the
   fields in the 8 bytes: `[EARLIER]`.
3. Operation status (`0x7d77` + poll): `0x40` good, `0x49` erased; other values as §2.3
   `[iBEC 0x9ff07834]`.
4. `0x7A`, then the transfer of §2.5.1.
5. `0x77` `[iBEC 0x9ff07650]`, deselect the CE, software reset (§2.5.2).

The package has corrected the page. On a status that is not `0x40`, the data
are still clocked out, since the package has committed to send them `[EARLIER]`.

`0x0A <row only> 0x37` also exists: iBEC uses it for boot pages, with `CONFIG = 0xF5`
and the FMI's ECC `[iBEC 0x9ff0790c–0x9ff07918]`. The dump tool read every page
with a row-only address and straight 1024-byte bursts, repeatedly and correctly, but
that was with the boot chain's DDR state left in place `[DEV 2026-09-27, 2026-10-27]`.
There is no evidence that a row-only read is usable for whole PPN pages in SDR, and
`[DEV 2026-11-09]` shows it is not sufficient there: one read succeeds, the next
operation on the CE gets no status. Use the full address.

#### 2.5.1 Moving the page

A page moves as four units of 4112 bytes, each with its own start. For every unit:

- clear pending events (§2.5.2);
- `CONFIG = 5`;
- `F+0x34 = (1028 << 8) | 4`: **four sectors of 1028 bytes** (bits 18:8 hold the
  sector bytes, bits 7:0 the sector count);
- `CONTROL = 3`, one start for the whole unit;
- four times: wait for `F+0x1c` bits 3–4 to become non-zero, then pop 1028 bytes
  (257 words) from `F+0x14`.

No wait on `F+0x0c` bit 1 is done on receive. The 4112 bytes of a unit are a plain
stream in the §1.6 order, and the sector boundaries do not line up with the
metadata: the 16 metadata bytes at +1024 straddle the first and second sector, so
extract them only after the unit has been assembled. `CONFIG = 5` means ECC bypass and a
32-cycle data burst, with no metadata declared; everything goes through the data FIFO.

Evidence: all of this list `[EARLIER]`, with the result proven by device reads
through it: whole-FTL reads correct, file-for-file against the IPSW `[DEV 2026-10-26]`,
PIO read speed 8 MiB/s `[DEV 2026-11-08]`. `CONFIG = 5` and start value 3 also
`[iBEC 0x9ff075ee, 0x9ff07610]` on feature data-out. The burst layout with one
start per ≤ 1024 bytes is what the feature path uses `[iBEC 0x9ff075e4–0x9ff07644]`;
it is **not** the layout of a whole-page read.

#### 2.5.2 Software reset and clearing events

Software reset of a bus: `CONTROL = 6`, `ON = 1`, `IF_CTRL =` the working value.
It involves no PMGR pulse and no NAND reset. It is done **before every operation**
on the bus (before selecting the CE) and **again after every operation** (after
deselecting). `[EARLIER]`, `[DEV 2026-10-27]` (a direct write to `IF_CTRL` "does
not last": every operation's reset writes it back). iBEC's direct paths end the
same way, deselect then a reset of the bus, there with the PMGR pulse included
`[iBEC 0x9ff079e8, 0x9ff079f6, 0x9ff077b0, 0x9ff077be, 0x9ff050e8–0x9ff0511c]`.

Clearing pending events, in this order: `C+0x40 = 0`, `F+0x10 = 0`, `C+0x44 = 0x31ffff`,
`F+0x0c = 0xf` `[iBEC 0x9ff05914–0x9ff0592c]`. iBEC does this right after selecting a CE,
before the command, and again at the start of every status poll
`[iBEC 0x9ff07584, 0x9ff08084]`.

Between reads nothing else is kept or needed. The full reset of §1.3 (PMGR pulse,
NAND reset, power state) is for bring-up and recovery only.

The interface is SDR, `ON = 1`, for all page transfers of a Linux driver: the driver's
probe drops the package to async and everything after it, including the timing
sweeps of §1.4 and all device results quoted here, ran in that state
`[DEV 2026-10-26, 2026-10-27, 2026-11-08]`. DDR was only the boot chain's state and
is not needed.

### 2.6 Program

One whole page, one PPN at a time:

`0x8A <row>` (cmd+addr), transmit 16448 bytes in the layout of §1.6, `0x17`, then
status: `0x79` + poll `[iBEC 0x9ff07d32 (0x8A), 0x9ff07d5a (0x17), 0x9ff07bb4
(0x79 + poll)]`. Status: bit `0x10` general error, `0x01` failed, else the page
is good. A driver that programs one page per CE gets the result from the status alone.

iBEC's multi-page program, on a failure, does the following for each CE whose status had
bit `0x01`: select it, then get feature `0x3080` (pages that failed), `0x3280` (pages still
pending) and `0x3180` (pages that should be retired), 512 bytes each `[iBEC 0x9ff0b720–0x9ff0b7f4]`.
Each list is a u32 count followed by that many u32 row addresses. iBEC matches each row
against the pages of its queue on that CE and flags them (failed and retire with 1,
pending with 4). A row not in the queue is only logged `[iBEC 0x9ff07c0c–0x9ff07c96]`.
iBEC then acknowledges with set feature `0x3380`, 4 bytes, value 1, and returns an error
for the whole operation `[iBEC 0x9ff0b808–0x9ff0b81e]`. It neither retries nor marks a block:
retiring is left to its caller. Not exercised on this device.

- Pages of a block are programmed in **ascending page order**, each page once.
  Any write within a block goes to the next free page. `[DEV 2026-10-27]`,
  and all iOS pages observed in `[W0C]` follow weave order within an SB.
- The whole-page PIO shape (0x8A / data with inline metadata / 0x17) was proven on the
  device on the six reserved blocks and on FTL blocks `[DEV 2026-10-27,
  2026-10-29, 2026-11-07, 2026-11-08]`.

### 2.7 Erase and recovery

**Erase one block**: `0x6A <row with page = 0> 0xD7` (cmd-addr-cmd), wait with
`0x79` + status poll, then `0x77 0x7D` + status poll for the block's result, then
`0x77` `[iBEC 0x9ff07f7e–0x9ff08000]`. Result `0x40` = done, `0x45` = failed, the block
must not be used. Several blocks on one CE go through the same loop with opcode
`0x67` for all but the last and `0x6A` for the last `[iBEC 0x9ff07f7e–0x9ff07f90]`;
one at a time works `[DEV 2026-10-27]`.

**Recovery** from a general error: reset both channels and the buses, run the
init of §1.3 including the power state, then restart the failed operation
`[iBEC 0x9ff09594–0x9ff09634]` (reset-all, device resets, re-init, power-state
set to `0x10002` / `0x1000a`, device resets). A retried operation that fails
again means the operation is abandoned, never silently ignored. §9 lists what
has not been exercised.

### 2.8 Overlap

- **Across chip enables, programs may overlap.** One page programmed on CE0 and one
  on CE1 at the same time works, doubling throughput: 8–10 MiB/s
  sequential write against ~5 MiB/s without `[DEV 2026-11-08]`.
- **Two pages in one operation on one CE does not work.** Every variant tried
  returned general error `0x50`: `0x87` without confirm followed by `0x8A`/`0x17`,
  `0x87 0x17` + `0x8A 0x17`, with reset between, with status between, on SLC and MLC,
  two `0x8A 0x17` without wait `[DEV 2026-11-09]`. The driver programs one page per CE
  at a time. iBEC's own multi-page path uses `0x87` for all but the last page of a CE
  through the sequencer `[iBEC 0x9ff0b3f8–0x9ff0b48a]`; its exact semantics are not
  reproduced by the direct sequences above.

### 2.9 Order of bring-up and reads as the earlier driver ran it

Everything in this section is `[EARLIER DRIVER]` unless another tag is given: the order
of register writes and package commands from probe to the end of the second page read
on a CE, as a driver that read the whole FTL correctly on this iPad ran it, in SDR. It
is listed because §1.3 and §2.5 did not suffice to make a second read work
`[DEV 2026-11-09]`. A build applying it as a whole, with the three differences listed after
step 10, does read consecutive pages `[DEV 2026-11-09, nand-clean 6a67fe8]`. Which step
matters is not established; §9 says what remains to confirm.

Common to every step:

- **Command phases.** `C+0x14`, then the address registers when there are any (`ADDR0`, `ADDR1`
  only when more than 4 bytes, `ADDRNUM = bytes − 1`), then `RW_CTRL`. Wait for the phase
  bits in `C+0x44` up to 100 ms and write exactly those bits back to clear them.
- **Clearing events.** `C+0x40 = 0`, `F+0x10 = 0`, `C+0x44 = 0x31ffff`, and write-1-clear of
  bits 0, 1, 2, 3 and 8 in `F+0x0c`. Same values as `[iBEC 0x9ff05914–0x9ff0592c]` except that
  iBEC writes `0xf` to `F+0x0c`, and iBEC then enables `F+0x10 = 0x100` for its interrupt.
- **Operation status.** `C+0x14 = 0x7d77`, `RW_CTRL = 3`, wait bits 0 and 1 of `C+0x44`, clear
  them. Then: clear events; `IF_CTRL =` working value with bit `0x100000` clear; `C+0x4c = 0x4040`;
  `C+0x24 = 0`; `C+0x40 = 0x20`; `RW_CTRL = 0x50`. Wait up to 2 s for **bit 8 of `F+0x0c`**
  (with `F+0x10` left at 0, no interrupt line). Read `C+0x48`. Write `0x100` to `F+0x0c`,
  `RW_CTRL = 0`, write the working `IF_CTRL` back.
- **Software reset.** `CONTROL = 6`, `ON = 1`, `IF_CTRL =` the current value.
- **Receive start.** `CONFIG = 5` (0 for Read ID), then `F+0x34`, then `CONTROL = 3`. Before
  popping a sector, wait until bits 3–4 of `F+0x1c` are non-zero, up to 100 ms.

In order:

1. For each bus: software reset, with `IF_CTRL` 0 at this point. Then write 0 to `F+0x80014`
   (a register in the ECC window that §1.2 does not list; iBEC writes the same register during
   its init `[iBEC 0x9ff05822]`). No PMGR pulse: this device's DT describes no reset line
   for the controller, so §1.3's pulse was not part of this driver's bring-up on the iPad.
2. For each bus in turn, NAND reset: for each of the 16 chip-enable numbers, write `CE_CTRL`
   (`1 << (n % 8)` for the 8 numbers belonging to this bus, 0 for the others), wait 10 µs,
   send command `0xFF` alone, wait its phase bit, write `CE_CTRL = 0`. Then wait 50 ms and set
   `IF_CTRL = 0xffff` (`[iBEC 0x9ff05bc2]` also uses `0xffff` after reset).
3. Same bus, Read ID on each of the 16 numbers: select, clear events, `0x90` with one address
   byte 0 (`RW_CTRL = 9`), `CONFIG = 0`, `F+0x34 = (8 << 8) | 1`, `CONTROL = 3`, wait for
   bit 1 of `F+0x0c`, pop 8 bytes, deselect, software reset.
4. Device parameters, first CE only, at `IF_CTRL = 0xffff`: select, clear events,
   `0x92 <00> 0x97` (cmd-addr-cmd), operation status must be `0x40`, `0x7A`, one transfer
   of the parameter page (`F+0x34 = (512 << 8) | 1`), `0x77`, deselect. No software reset.
5. Power state, each CE, still at `0xffff`: select, `CONTROL = 6`, `0xEF` with the two
   feature bytes `80 01` (`RW_CTRL = 9`), clear events, `CONFIG = 5`, `F+0x34 = (4 << 8) | 1`,
   `CONTROL = 5`, wait `F+0x1c` bits 3–4, push the word `2`, wait for bit 1 of `F+0x0c` and
   clear it, `0xE7` alone, operation status must be `0x40`, `0x77`, `CONTROL = 6`, deselect,
   software reset.
6. Each bus: write the working timing to `IF_CTRL`; this is the value every later software
   reset puts back.
7. Firmware version, first CE: select, clear events, `0xEE <80 90> 0xE7` wait
   (cmd-addr-cmd), operation status, `0x7A`, then a transfer of 16 bytes
   (`F+0x34 = (16 << 8) | 1`), `CONTROL = 6`, `0x77`, deselect. No software reset. Feature
   data longer than 1024 bytes goes in chunks of up to 1024 bytes, one start per chunk.
8. Bad-block table, each CE, each CAU: as step 7 with feature `0x84 | cau << 8`, 133 bytes.
   These reads therefore always ran before the first page read: 1 firmware read and
   `2 CE × 2 CAU = 4` table reads.
9. First page read: as §2.5 and §2.5.1, in this order: software reset; select; clear
   events; `0x0A <8 bytes> 0x37`; operation status; `0x7A`; for each of the 4 units: clear
   events, `CONFIG = 5`, `F+0x34 = (1028 << 8) | 4`, `CONTROL = 3`, four sectors popped;
   `0x77`, with no `CONTROL = 6` before it; `CE_CTRL = 0`; software reset.
10. Second page read: exactly step 9 again. Nothing else reaches the package between one
    read's `0x77` and the next read's `0x0A`.

The driver's commands on a bus are serialised behind one lock.

Result of following this section on the iPad `[DEV 2026-11-09, nand-clean 6a67fe8]`:
consecutive page reads succeed on both CEs and CAUs, the FTL mounts read-only, and a read of
the whole 16 GB device had 0 errors. That build differs from the steps above in these ways:

- NAND reset and Read ID went only to the populated CE of each bus, not to all 16 numbers.
  This is the required behaviour: it works, and §1.1 forbids selecting any other CE.
- The firmware feature was `0x9080`, bytes `80 90`, as §2.2 gives. It returns the firmware
  string. (Step 7 first said `00 90` here in error.)
- The 133 bytes of a bad-block table moved as 132 bytes and a 4-byte tail.

As in steps 4, 7 and 8, no software reset followed get-feature or device parameters.

## 3. Geometry and layering

### 3.1 Raw geometry

| | value | evidence |
|---|---|---|
| Buses × CE | 2 × 1 | `[DEV 2026-09-27]` |
| CAU/CE | 2 | §2.1 |
| Blocks/CAU | 1064 | §2.1 |
| Pages/block | 256 MLC, 128 SLC | §2.1 |
| Page | 16384 + 64 | §2.1 |
| LBAs per page | 4 | §1.6 |

### 3.2 Bank order

The FTL sees four banks in this order: `(bus 0, cau 0), (bus 1, cau 0), (bus 0, cau 1),
(bus 1, cau 1)`, so `bank = cau·2 + bus`. Stripe order is bank 0, 1, 2, 3: within
a superblock the weaves of consecutive LBAs of one page row run bank 0 → 1 → 2 → 3.
`[THIS: W0C sb519 page 0, four banks, weaves 0x162d1045.. +4 per bank]`.

### 3.3 VBA → physical

`VBA = sb · 4096 + o`. Bank-aligned superblocks have 4 banks and `o` in `0..4095`:

- `lba_in_page = o % 4`
- `bank_index = (o / 4) % width`, where `width` = number of banks with a usable
  block `sb`
- `page = (o / 4) / width`

so a VBA stripes **dense over the banks present**: a superblock with one bank
missing holds `width · 1024` LBAs and its VBAs run contiguously over the three
banks, not with a hole at the missing bank.
`[THIS: W0C sb775, sb991 have bank 2 retired; a 4-bank rule reads LBA 289444 at VBA
0x307000 + 13 (expected 289448), the dense rule reads 289448; sb775's BTOC parses with the dense
rule; 120000 random LBAs of the full map verified, §8]`.

iOS keeps using a superblock with a bad bank at width 3; it does not retire the whole SB.
Between the two dumps, iOS erased and rewrote sb775. Its SB-array erase count went from 78
to 79 and its BTOC from `nb` 4 (flags 9) to `nb` 8 (flags `0x10`). Its data is on banks 0,
1 and 3, bank 2 has none, and the BTOC sits at the last VBA of a 3072-VBA capacity
`[THIS: w0c, r6pre]`. sb 1054 has only bank 3, because banks 0 and 1 hold reserve blocks
(`0xbff0`) at 1054 and bank 2 a special block, and it is in use at width 1 `[THIS]`.

`0x7fffff` is the in-memory "no mapping" sentinel; it never appears as an LBA
and must never appear in metadata `[DEV 2026-10-29]`.

### 3.4 FPart

Block 0 of CAU 0 on both buses, pages 0 and 1 (boot pages with FMI ECC, 3 × (512 + 53))
hold the flash partition table: `ndrG` magic at offset 0, `VgrA` and `sbus` lists,
geometry at `0x200`, and at `0x400` 32 entries of 16 bytes: tag (`boot`, `plog`,
`nvrm`, `firm`, `fsys`, `scfg`, `diag`, `fbbt`), start block, count, flags `[W0C
bus0-cau0 block 0 page 0: ndrG at +0, VgrA at +643, sbus at +913 of the raw page]`, `[DEV 2026-09-27]`. `fsys` (the
FTL) is `(1, 2127)` in units of blocks over the 2128-block device. The driver
needs FPart only to confirm the layout; it must not write block 0.
iOS rewrites block 0 of CAU 0 by itself at times: `ndrG` word `0x10` went `0x0f`
→ `0x11` between two dumps `[DEV 2026-10-27]`; do not treat changes there as Linux's
doing, and do not rewrite it.

### 3.5 SVFL context

Per bank, the VFL block-usage table: blocks **1062–1063** of every bank, SLC,
`[W0C bus0-cau0 block 1063]` is the live one, 1062 erased in this dump.

Metadata of a VFL context page (MLC-index `g(k)` as in §2.4):

| bytes | field | evidence |
|---|---|---|
| 0 | `0x20` | `[THIS: W0C block 1063 banks 0–3, 59 pages]` |
| 1–2 | section: `0xffff` = header, `0..3` = bank table n | same |
| 3 | 0 | same |
| 4–7 | u32 = `~position in the log` (bank table `n` of the latest generation is the page whose complement counts up the log) | same |
| 8–15 | 0 | same |

Header page (latest `0xffff` page of the log):

| offset | field | value | evidence |
|---|---|---|---|
| 0 | u32 | `0xffffffff` | `[W0C]` |
| 4 | u32 | `0x3b9aca` = 3906250 (reported LBAs) | `[W0C]` |
| 8 | u32 | `0x100000` | `[W0C]` |
| 12, 14 | u16, u16 | 1055, 1055 (superblocks) | `[W0C]` |
| 0x100 | (u16 block, u16 bank)×8 | context copies: 0x427 ×4 banks, 0x426 ×4 banks | `[W0C]` |
| 0x200 + 32·n | u32 | log position of bank table `n` (the latest copy) | `[W0C]` |

The superblock count is a property of the unit, not of the package: other
units carry other counts in these two fields (reported: 1054 on an 080100P
unit with the reference geometry, 1047 on a 040471P unit with 1056 blocks).
The context's SB array, user sequences and read counts are sized by it, so a
reader takes it from this header, both fields equal and below the VFL blocks,
rather than from the package.

Bank table page: u16[1064] = per-block usage, then `0xffff` to the end of the page:

| value | meaning | evidence |
|---|---|---|
| `0x0000` | FTL block, part of superblock N | `[W0C]`, `[DEV 2026-10-26]` |
| `0xbffe` | bad when the VFL was formatted ("initial" bad block): iOS's VFL format writes `0xbffe` for a block it is told is bad and `0xbff0` otherwise, and logs it as an initial bad block | `[KC 0x80e22260–0x80e2228e]`, `[W0C]`, `[THIS: r6pre]` (list below) |
| `0xbffd` | grown bad: retired by iOS after a failure. iOS's VFL routine for this takes a (bank, block) pair, moves one block from the bank's usable count to its grown-bad count, writes `0xbffd` into that bank's table in the VFL context, and programs the VFL context. It sends no command to the package. The FPart layer calls it through the VFL's method table (slot `+0x18`) when a special block fails to program; iOS's VFL-context code also writes `0xbffd` when a VFL context block fails | `[KC 0x80e24c74–0x80e24cc6, 0x80e258e4–0x80e2597a, 0x80e22044/0x80e22064 (slot), 0x80e20bae–0x80e20bca, 0x80e2281c]`; iBEC counts it apart from `0xbffe` `[iBEC 0x9ff29e94–0x9ff29eae]`. None on this media `[THIS: w0c, r6pre]` |
| `0xbff0` | available, free | `[W0C]` |
| `0xbff1` | VFL context | `[W0C blocks 1062, 1063 per bank]` |
| `0xb002` | block zero (FPart) | `[W0C]`, `[DEV 2026-10-26]` |
| `0xb003` | NAND boot blocks | `[W0C blocks 1055, 1057–1060]`, `[DEV 2026-10-26]` |
| `0xc101` | signature block | `[W0C]`, `[DEV 2026-10-26]` |
| `0xc104`, `0xc105` | diagnostics, System Config | `[W0C]`, `[DEV 2026-10-26]` |

Rules:

- The superblock `N` is block `N` of every bank whose table has `0x0000` at `N`
  (§3.3). 1055 superblocks, numbers 0..1054, of which 0 has no blocks (its entries
  are `0xb002` or `0xbffe`) `[W0C]`.
- A driver **never writes** the VFL context or any block whose usage is not `0`
  `[DEV 2026-10-27]`. What a driver does on a program or erase failure is in §4.9.
- How iBEC reads a usage word: bit 15 clear means an FTL block. `0xbff0`, `0xbff1`, `0xbffd`
  and `0xbffe` are each counted. Any other value whose bits 8–13 are all set is rejected as
  an unknown marking. Remaining values are special blocks (`0xb002`, `0xb003`, `0xc1xx`)
  `[iBEC 0x9ff29df8–0x9ff29f94]`.

**Bad blocks on this media** `[THIS: w0c 2026-10-27 and r6pre 2026-11-14]`. Eight blocks:
bank 0 blocks 1056 and 1057; bank 2 blocks 0, 775, 991, 1056 and 1057; bank 3 block 0;
none on bank 1. In both dumps these eight blocks, and no others, read status `0x45` on all
256 pages, and exactly these are `0xbffe` in the VFL tables: the package's `0x45` and the
VFL's `0xbffe` agree one to one. The VFL context is byte-identical in the two dumps (same
log positions, same pages), so no block was retired in those three weeks of iOS and Linux
writes. Every older generation of the bank tables still in the log has the same bad lists,
so the log does not show when 775 and 991 went bad. They are `0xbffe`, not `0xbffd`, so
they were already bad when the VFL was formatted.

Signature block: block with usage `0xc101`, bank 2 of this device. Data, u32 LE, at
offset 128: `0x776d7278` (bytes `78 72 6d 77`, 'xrmw'), 0, 6, 1, 1, 0, 2, 2, 0x20000, 0, 1, 0, 16, 2
`[W0C bus0-cau1 block 1061 page 0]`; at offset 32: `1, 0x600`. A driver compares
this exact byte image with the signature it was built for, and refuses to write
if different.

## 4. SFTL on media

### 4.1 Page metadata

16 bytes per LBA. Common: byte 0 = type.

**Data LBA** (`type = 0x01` or `0x02`):

| bytes | field | evidence |
|---|---|---|
| 0 | `0x01` user data, `0x02` internal (hidden LBAs and DELETE tokens) | `[W0C sb1]`, `[THIS]` |
| 1 | flags: `0x00` or `0x01` (static: cold data moved by wear levelling), normally constant in an SB, one sampled SB mixed both | `[THIS]`, `[DEV 2026-10-27]` |
| 2–7 | 48-bit LE weave sequence | `[W0C]` |
| 8–11 | u32 LBA (0..3906265) or token (`0xffff0000` PAD, `0xffff0001` DELETE) | `[W0C]` |
| 12–15 | u32 user sequence | `[W0C]` |

Weave and user rules:

- There is one weave counter for all streams; it advances by 1 per programmed LBA
  and each LBA keeps the value it got. Inside an SB the weave is monotonic but not
  necessarily consecutive: other streams may have used numbers in between
  (seen as "gaps", e.g. sb2, sb4, sb5 with span > VBA count) `[THIS: W0C, 9 of 39
  sampled SBs have gaps]`, `[DEV 2026-10-27]`.
- A new user write carries `user = weave >> 16` taken at the moment of programming
  `[THIS: W0C]`, `[DEV 2026-10-29]`. Data moved by GC keeps the `user` it had.
- Padding of a partially written page: slots are written with LBA `0xffff0000`,
  type 1, flags 0, a fresh weave and `user = weave>>16`; never `0x7fffff`
  `[DEV 2026-10-29]` (iOS's own PAD slot observed then, type 1, flags 0, `user` = weave high).

**BTOC metadata** (`type = 0x1c`), the same on every BTOC VBA of the superblock:

| bytes | field | evidence |
|---|---|---|
| 0 | `0x1c` | `[W0C]` |
| 1 | flags: `nb << 1 \| static`, `nb` = BTOC VBAs | `[THIS: 1033 SBs]` |
| 2–7 | weave of the SB's first data VBA | `[W0C sb1 offset 4088]` |
| 8–11 | u32 `max_weave_add` | `[THIS]`, §4.3 |
| 12–13 | u16 `nb` | `[W0C]` |
| 14–15 | `0xffff` | `[W0C]` |

**Context metadata** (`type = 0x1f`):

| bytes | field | evidence |
|---|---|---|
| 0 | `0x1f` | `[W0C sb519]` |
| 1 | section (§4.4) | `[W0C sb519]` |
| 2–7 | weave, +1 per LBA | `[W0C sb519]` |
| 8–9 | u16 offset of this LBA's part within its section, in entries; 0 in every tree LBA | `[W0C sb519]`, `[THIS: r6pre sb1020]` |
| 10–11 | u16 length of this LBA's part, entries; 0 in every tree LBA | `[W0C sb519]`, `[THIS: r6pre sb1020]` |
| 12–15 | `0xffffffff` | `[W0C sb519]` |

### 4.2 Superblock lifecycle

A superblock is written front to back; the last VBAs of the superblock receive the BTOC.
An SB whose first VBA reads erased is treated as unwritten by a scan
`[THIS]`, `[DEV 2026-10-27: a frontier that left its first VBA clean was read as an erased SB]`.

### 4.3 BTOC

The block table of contents is at the **end** of a closed superblock, at the last
`nb` VBAs of its capacity (`width·1024`), with `nb = 4` or `8` (4 VBAs per
16 KiB page) `[THIS: W0C, 487 + 156 + 390 SBs]`. A reader takes `nb` from the BTOC
metadata and accepts either value.

Entry: 16 bytes, four u32 LE:

| | field | evidence |
|---|---|---|
| 0 | `weave_offset`: weave of the run's first VBA minus the SB's first weave | `[THIS: 39 SBs rebuilt byte for byte]` |
| 4 | user sequence of the run's first VBA | same |
| 8 | LBA (or token) | same |
| 12 | count | same |

Rules, all confirmed by rebuilding the BTOCs of all 1033 closed SBs from page metadata
alone `[THIS: 1026 identical, 7 differ only in `user`, §8.1]`:

- Entries appear in **VBA order**. The position (`VBA` offset) of a run is the
  sum of the counts of the entries before it; the entry itself carries only the
  weave offset, which differs from the position when there are weave gaps.
- A run is a sequence of consecutive VBAs with consecutive LBAs **and**
  consecutive weaves. A change of `user` does not end a run.
- Each `DELETE` is its own entry with count 1 `[THIS: all 339]`.
- A run of `PAD` slots with consecutive weaves is one entry, split every 16 VBAs. All 32
  `PAD` entries on the media have count 16, and all are in one superblock, sb243, so the cap
  of 16 rests on that one SB `[THIS]`.
- A terminator entry with `count = 0` ends the list; the rest of the BTOC is zero.
- `max_weave_add` = last data weave − first data weave + 1, or that plus `nb`; iOS
  writes both forms (21 and 18 of 39 sampled) `[THIS]`. A Linux close writes the
  `+ 0` form `[DEV 2026-10-27]`.

BTOC size: iOS's choice of `nb` is not a function of the entry count. `nb = 4` occurs with
1 to 1022 entries (643 SBs), `nb = 8` with 1014 to 1393 entries (390 SBs) `[THIS]`. One page
holds 1024 slots, so a writer can use 4 when entries + terminator fit a page and must use 8
otherwise. A closed SB holds `capacity − nb` data VBAs, and the counts of its entries sum to
exactly that: iOS leaves no hole before a BTOC `[THIS: all 1033]`.

### 4.4 Context

One context copy occupies an all-4-bank superblock from its first VBA: 24 LBAs of fixed
sections, then the tree. With a 32-LBA tree that is 56 LBAs in 14 pages, written at weaves
+0..+55 from a base weave `W` `[W0C sb519]`. A longer tree makes the context longer (§4.5).
A shorter one makes it shorter: iOS 8.4.1 on a freshly restored, nearly empty disk wrote a
16-LBA tree (7 LBAs used), so a 40-LBA context in 10 pages with pages 10..13 erased
`[iPad2,5 12H321 fresh restore: sb188, then sb344 at a later boot]` (#59). So on this package
too the reader's minimum is 16 tree LBAs (`tree_min`), the tree runs on past it for as long
as the metadata continues the section, and a section shorter than the writer's padding
(`tree_pad`, 32 here) is taken only when its runs cover every LBA; otherwise the next older
context is tried. The writer still pads to 32, which iOS reads (rung 6, and #59's round trip).
The order is:

| section | flag byte | layout | pages | evidence |
|---|---|---|---|---|
| base | 1 | see below | 1 | `[W0C sb519 p0 b0]` |
| stats | 2 | opaque, see below | 1 | `[W0C sb519 p0 b1]` |
| SB array | 3 | 8 bytes per SB, 512 per LBA | 1 (31 entries in the 3rd LBA, 4th LBA len 0) | `[W0C sb519 p0 b2]` |
| user sequences | 5 | 16 bytes per SB, 256 per LBA | 2 | `[W0C sb519 p0 b3 – p1 b0]` |
| read counts | 6 | u32 per SB, 1024 per LBA | 1 | `[W0C sb519 p1 b1]` |
| tree | 4 | §4.5 | 8 for 32 LBAs; more for a longer tree | `[W0C sb519 p1 b2 – p3 b1]`, `[THIS: r6pre sb1020 p1 b2 – p12 b1]` |

Each section starts on a page boundary. Sections shorter than a page are padded
with LBAs of length 0 (`offset` keeps counting in LBA units: SB array offsets 0, 512, 1024,
1536; user sequence offsets 0, 256, …). Bytes after a section's `len` in an LBA carry
no meaning — iOS leaves stale buffer contents there (plain text and PNG bytes
were seen) `[W0C sb519]`. Comparisons of generated contexts ignore them.

- **Base section** (one page): u32 `1`, u32 `519` (this context's own superblock
  number) `[W0C sb519]`, zeros, and u32 `1055` as the last word of the page's
  final LBA `[W0C]`. See §9 for the meaning of the first words.
- **Stats section** (one page): contents opaque; about 920 bytes in the first LBA,
  the rest zero, and u32 `1055` as the last word of the final LBA `[W0C sb519]`.
  A commit writes back the stats page **unchanged**, read from the context it
  replaces, and refuses to commit without one `[DEV 2026-10-27, 2026-10-27 W2 prep]`.
- **SB array**: per superblock `u8 type, u8 btoc_flags, u16 valid, u16 reserved(0),
  u16 erases`:
  - `valid` = number of LBAs the tree maps into this SB, exactly `[THIS: all 1054 SBs]`.
  - `btoc_flags` = the BTOC metadata flags byte of the SB; 0 if not closed
    `[THIS: 1033 closed SBs]`.
  - `erases`: erase count. `reserved` is 0 on all 1055 entries `[W0C]`.
  - `type` values seen `[THIS: W0C]`:

    | value | count | observed state |
    |---|---|---|
    | 1 | 5 | no valid data; awaiting erase (some already erased, some already rewritten after the context) |
    | 3 | 1033 | closed data SB with BTOC |
    | 4 | 3 | open data SB (no BTOC yet, partly written) at context time; iOS continues appending after the context (sb145 and sb599 did) |
    | 5 | 1 | sb764, `btoc_flags = 9`, valid 3888; rewritten after the context. Meaning not fully established, §9 |
    | 7 | 2 | context: sb519 is this context, sb232 was the previous one, already erased |
    | 8 | 1 | sb0, no blocks |
    | 9 | 10 | erased, ready for reuse |
- **User sequences**: per superblock four u32 `min, max, average, count`
  over the BTOC entries of a closed SB `[THIS: all 1033 closed SBs]`:
  `min`/`max` of the entries' user fields, `average = floor(sum/count)` over all
  entries (not weighted by run length), and `count` = number of BTOC entries.
  `[DEV 2026-10-29]` found earlier Linux contexts to be wrong on these summaries:
  they are computed at close, before the context is built.
- **Read counts**: u32 per superblock; opaque to the mapping but carried across commits.

### 4.5 Tree (the map on media)

Every tree LBA: first LBA as u32 (`0` for the first), `0xfffffff0` as a marker,
then **511 runs** of `(u32 vba, u32 span)`, then `0xffffffff` if the LBA is short
`[W0C sb519, THIS]`. Runs are ordered by LBA and cover the LBA space in order
from 0; a VBA of `0x7fffff` means unmapped. Each tree LBA is full except the last
used one; iOS's 13026-run tree used 26 LBAs of 32 (25 full + one with 251 runs).
Unused tree LBAs carry `0xffffffff 0xffffffff` in their first two words and are
written regardless. iOS's contexts have a tree of 32 LBAs `[W0C sb519, DEV 2026-10-27
(sb232, sb519)]`, and Linux commits with 25 LBAs + padding to 32 were accepted by iOS
`[DEV 2026-10-27]`.

32 LBAs is not a format limit: it is the size of iOS's tree in `w0c`. iOS itself writes
longer trees when the map is fragmented:

- Tree LBA `t` is at context VBA `24 + t` for every `t`, past the fixed 14 pages too. Each
  has context metadata (`0x1f`, section 4, weave = base + VBA). The section continues with
  the next weave until the context ends, and erased pages follow.
- The base section stores **no tree length**. A reader follows the page metadata.
- Tree LBAs in a context = `max(32, roundup(used, 16))`, where `used` is the number of tree
  LBAs holding runs. The rest are empty tree LBAs, as above. There is no empty LBA when
  `used` is a multiple of 16.
- The context is `24 + tree LBAs` LBAs long, 4 per page.

Evidence: iOS context sb 1020 in the dump `r6pre-20261114` has 200 LBAs in 50 pages:
sections 1, 2, 3, 5, 6 as in §4.4 and 176 tree LBAs (VBAs 24..199), of which 172 hold runs
and 196..199 are empty. All 200 weaves are `base + VBA`. The base section holds only `1`,
`0x3fc` (its own SB) and `0x41f` at the end. The pages after the context are erased
`[THIS: r6pre]`. Seen on the device: used 26 → 32 (`w0c`), 172, 173, 174 → 176 and 176 →
176 `[DEV 2026-11-14/15, nand-clean]`. Eight iOS contexts rebuilt from their own tables
with this rule are identical to the media: sb 1020, 248, 467, 401, 876, 332, 300 and 208
`[DEV 2026-11-15, nand-clean]`. Linux contexts of this shape (200 LBAs) were accepted by
iOS six times (§5).

The tree spans the whole LBA space including the hidden range (§4.6).
The loaded tree's runs may be split differently from a freshly built one;
two trees are compared by **normalising** adjacent runs that continue each other
`[DEV 2026-10-27]`. Normalised, iOS's 13026 runs are 12938 `[THIS]`.

### 4.6 LBA space, hidden LBAs and tokens

- Reported LBAs: 3906250 (16 000 000 000 bytes) `[W0C VFL header, LwVM media size]`.
- Mapped space (tree total): 3906266 `[THIS]`. The 16 LBAs 3906250..3906265 are
  hidden from the block interface:
  - 3906250..3906264 unmapped in iOS's context `[W0C, DEV 2026-10-27]`.
  - **3906265 is used by iOS** (internal data, type 2): at this dump VBA `0x9157b` in the
    context, moved to `0xa6513` by replay `[THIS]`.
  - A driver never writes the hidden LBAs. Valid data at hidden LBAs **must move
    with GC** as data of type 2 `[DEV 2026-10-27]`.
- Tokens: `0xffff0000` PAD, `0xffff0001` DELETE. iOS writes DELETE as a data VBA of
  type 2 whose 4 KiB payload is `u32 n`, then `n` pairs `(u32 lba, u32 count)`
  `[THIS: W0C sb164 offset 2703, first count 0x1fe]`. On replay the listed LBAs become
  unmapped. Linux need not emit DELETE (a filesystem mounted without discard
  does not need them) but must honour iOS's on replay `[DEV 2026-10-27]`.

### 4.7 Replay of unclean state

Mount sequence (all steps read-only):

1. Find the newest VFL context (§3.5), load the usage tables.
2. Find context SBs: scan the first VBA of every superblock and collect those of
   type `0x1f` with weave `W` (the "base weave" of a context copy); take the newest. Other
   copies are ignored. On this media there can be up to 2 candidates
   `[DEV 2026-11-07]`. Read the 24 fixed LBAs, then tree LBAs while the metadata says
   section 4 with the next weave (§4.5).
3. Load the tree (§4.5) as the map.
4. Replay set = **{SBs whose first-VBA weave > W}** ∪ **{SBs of type 4 or 5 in the
   loaded SB array}** `[THIS: W0C: fresh 764, 164, 166; open 119, 145, 599]`.
5. Process the replay set in ascending first-weave order:
   - **Closed** (last VBA has type `0x1c`) and first weave > W: read BTOC, walk
     entries with cumulative VBA position, map each LBA of each run to its
     VBA (DELETE: unmap listed ranges, PAD: nothing).
   - **Otherwise** (open, or a type-4/5 SB without BTOC, or closed type 4/5 not
     newer than W): walk VBAs in order until an erased VBA or a BTOC page is reached;
     **apply only LBAs with weave > W**; same token handling.
6. Result: the live map. On `[W0C]`: mapped LBAs 747503 → **743683** after replay, and
   **120 000 random mapped LBAs all read metadata matching their LBA** `[THIS, §8]`.

The SB array is not recomputed for a read-only mount; a writer must correct it
(§4.8). A mount that replayed anything is due a checkpoint at the next opportunity
`[DEV 2026-11-07]`.

iOS's own replay handles Linux SBs that are closed with BTOC `[DEV 2026-10-27]`; a Linux SB left open with
no BTOC is replayed by Linux `[DEV 2026-11-07]`; what iOS does with such an open SB is
untested, see §9.

### 4.8 Writing the FTL

Required behaviour (design is free as long as these hold). Each is a
device-proven property of a writer that iOS accepted.

**Frontier**:

- A frontier SB is erased first, then written front to back: data slots in order,
  a page at a time, four LBAs per page.
- Weaves are allocated strictly increasing for each VBA, starting above every
  weave on the media (i.e. above the newest context's base weave after replay
  has advanced past everything seen) `[DEV 2026-10-27]`. The context counts in full: its
  weaves run to base + its last LBA, empty tree LBAs included (e.g. base + 199 for a
  200-LBA context, not base + 55) `[DEV 2026-11-14, nand-clean]`.
- Partial pages are filled with PAD slots (§4.1); a partial page rewrite is
  read-modify-write of the 4-LBA page: read the live siblings, write them with their
  stored user sequence into the new page's slots `[DEV 2026-10-29]`.
- On close: write the BTOC (§4.3) in the last `nb` VBAs, then the tail is done.
  User-sequence summaries (min/max/avg/count) are computed from the BTOC at close
  and carried into the next context `[DEV 2026-10-29]`.
- Never issue a program whose failure would be silently discarded: on any program
  or verify failure, stop the writer (no more acknowledgements) `[DEV 2026-11-07]`.

**Commit (context checkpoint)**:

1. Close the frontier (BTOC). Without a closed frontier nothing committed is
   recoverable by BTOC; an open frontier is replayable only by metadata scan.
2. Build the context: the current SB array (with corrected `valid`, `btoc_flags`,
   `type`), user-sequence summaries, reads, the kept stats page, and the tree, per §4.4
   and §4.5, with as many tree LBAs as the rule of §4.5 gives.
3. Write to a clean, erased spare SB with all four banks: `(24 + tree LBAs) / 4` pages,
   base weave above all weaves on the media. Verify every page by reading it back
   `[DEV 2026-10-27: 14 pages verify clean; 2026-11-14/15: 50 pages, nand-clean]`.
4. Only after the new context verifies: older contexts retire (they may be erased); GC
   victims marked for erase are erased after the commit, never before. If a crash
   happens before step 3 finishes, the old context plus the replay still describes
   a consistent map `[DEV 2026-10-27]`.
5. Retain the previous context SB as a fallback, so at most **2 context SBs** exist at
   any time after a commit; iOS's own rotation already does this `[DEV 2026-11-07]`.

**Garbage collection**:

- Victims are closed, non-static (flags without `0x01`), non-open SBs. Everything
  still mapped into the victim moves, **including hidden LBAs**, keeping each moved
  page's type and original `user` `[DEV 2026-10-27]`.
- DELETE tokens need not be moved: the committed tree already holds the trims
  `[DEV 2026-10-27]`.
- The victim is erased only after the next context is committed.
- A GC's first real run used a victim with few valid LBAs; finding live pages via a walk
  of the map works and iOS accepts the result `[DEV 2026-10-27, 2026-11-08]`.

**Allocation of SBs**: use only SBs with type 9, or type 1 after erasing, with no
bad bank restrictions beyond §3.3. An SB waiting to be erased after the next commit
(a reclaim victim, marked type 1 with nothing valid) is not a spare until that commit
is done. Otherwise the commit's own context can land in a victim and be erased straight
after it, and the next mount falls back to the older context `[THIS: offline, on a w0c
overlay, nand-clean 2139ecf]`. Keep a reserve: at least enough spares for one data
frontier plus one context plus the next context, and don't let the reserve run out
during a reclaim (`[DEV 2026-11-07: reclaim floor 6 spares, up to 4 victims per
reclaim]`).

**Static SBs** are never touched by the writer `[DEV 2026-10-27]`.

### 4.9 Program and erase failures

What is established (§2.3, §2.6, §2.7, §3.3, §3.5):

- On this media iOS records a bad block in the **VFL tables only**. Bad when the VFL was
  formatted is `0xbffe`; retired later is `0xbffd`. Its grown-bad routine sends the package
  nothing `[KC]`. The SB array has no bad-block type: sb775 with its bad bank is type 3 like
  any closed SB `[THIS]`.
- A bad bank does not retire its superblock. The SB continues at reduced width (§3.3).
- Whether `0x45` survives an erase is not known: no `0xbffe` block was ever erased, and the
  `0x45` reads are unchanged after three weeks `[THIS]`. iBEC treats an erase result of
  `0x45` as "must not be used" (§2.7).

Required of a Linux writer:

1. **Never write the VFL context**, and never erase or program a block whose usage is not
   `0x0000` (§3.5). Marking `0xbffd` is iOS's job.
2. On a failed program, data, BTOC or context alike: program nothing more into that
   superblock in this session. Do not close it. Re-program every live LBA already written
   there to the frontier of another SB, keeping its type and `user` (as GC does, §4.8).
   Write a failed context afresh to another spare SB; until then the older context and
   replay stay valid (§4.8 commit, step 4).
3. On a failed erase (`0x45`), do not use the SB in this session.
4. Commit soon after. In the new context, give the failed SB nothing valid, and leave it out
   of the tree and the replay set. Until that commit, replay must take only pages that read
   with status `0x40` or `0x42`, and must let the higher weave of a moved copy win (§4.7).
5. The SB-array type to give the failed SB is **inferred**: type 1 (no valid data, awaiting
   erase), the value already used for retired SBs (§9). With it, iOS will in time erase the
   SB and reuse it. If the block is really bad, iOS meets the failure itself and retires it
   by its own path. That this path covers FTL data blocks is inferred: the routine was
   traced only from the FPart and VFL-context callers. Never set type 2: its meaning is
   unknown (§9).

## 5. Coexistence with iOS (the hard requirement)

Everything observed about iOS meeting Linux's writes. Each is a device measurement.

- iOS boots on contexts written by Linux in the §4.4 format, loads them, and carries on
  **above** the Linux base weave. Twice on 2026-10-27: Linux context sb953 and
  sb166 accepted, iOS later committed its own context above them
  `[DEV 2026-10-27]`.
- iOS treats older contexts as its own: it **erases** them and reuses the SBs as data
  (sb953 → erased; sb350/sb166/sb347 → data) `[DEV 2026-10-27]`.
- A Linux data SB closed with BTOC stays as an ordinary data SB; iOS keeps the
  data (sb134: 7 LBAs read with the same hashes after iOS ran) and frees Linux's context
  SB `[DEV 2026-10-27]`.
- A real Linux GC (victim erased, data moved, commit) followed by iOS boot: iOS took
  its erased victim SB and refilled it; moved LBAs intact `[DEV 2026-10-27]`.
- The context moves between Linux boots; iOS runs between them and commits its own.
  Every mount starts from whatever is newest on the media `[DEV 2026-10-27]`.
- On a writable boot cycle, iOS, after Linux's checkpoint: erased Linux's older context SB,
  reused the SB, kept every byte of the Linux volume (`4e433cd8...` image hash) and all
  88 test files; other LBAs hash the same `[DEV 2026-11-07]`.
- Full cycle with a real root: Linux writes root on the volume, reboot,
  checkpoint, iOS, NAND root again: filesystem clean, journal not recovering
  `[DEV 2026-11-07, 2026-11-08, 2026-11-09]`.
- iOS rewrites its own superblocks freely (block 0 of CAU 0, `[DEV 2026-10-27]`)
  and modifies `Data` content between Linux boots; hash comparisons on `Data` must allow
  for this (LBA 2563470 and similar change on every iOS run) `[DEV 2026-11-07]`.
- Two historic failures, both on **media not in spec format**, that must not recur:
  a third LwVM volume past iOS's limit hung iOS at the logo (§6); a Linux
  install with bad PAD fill and zero user sequences preceded boot loops of
  unproven cause `[DEV 2026-10-29]`. The format rules of §4 exist because of them.
- An iOS fsck after a large Data shrink reports rc 8 until a clean restart; this
  is not a Linux fault `[DEV 2026-11-08]`.

With the clean-room driver, ladder rungs 6–10 `[DEV 2026-11-15, nand-clean]`:

- iOS booted on a Linux context six times (twice at rung 6, then after rungs 7, 8a, 8b and
  after the rung-9 power-offs), took it and committed its own context. Every iOS context
  rebuilt from its own tables was identical to the media.
- iOS commits **once per boot, early**: already during the Apple logo, so before DFU can be
  entered with a cable. Each round showed exactly one iOS commit.
- iOS's new context lists the context it booted on as type 7 next to itself, but that SB is
  already **erased** on the media: iOS erases it right after its commit. At its following
  commit iOS lists it type 1 and reuses it.
- Once an erased former context was listed with SB type **2**. This value is not among those
  of §4.4, and its meaning is unknown (§9).
- A Linux GC superblock closed with PAD to capacity (50 data VBAs, BTOC `nb` 4) is kept by
  iOS as an ordinary closed SB: type 3, 50 valid, BTOC flags `0x8` `[rung 7]`.
- A power-off from Linux writes the shutdown checkpoint: stage 2 turns `reboot` into a
  power-off on this iPad, and the FTL's reboot notifier also runs then. Traced through
  iOS's next context, which listed as its previous context the SB the Linux power-off had
  written; that SB read erased earlier in the same Linux session `[rung 9]`.

## 6. LwVM

LwVM is iOS's volume manager on top of the FTL. It turns the FTL's LBA space into a
virtual space holding up to eight partitions, and maps it in 16 MiB **chunks**
(4096 LBAs). On iOS the whole LwVM disk is `/dev/disk0s1`, System is
`/dev/disk0s1s1`, Data is `/dev/disk0s1s2` `[DEV 2026-10-29]`. In this section, a
"block" is 4096 bytes, the LwVM block size on this media (§6.2).

### 6.1 Header

The header lives at LBA 0 (primary) and LBA 4095 (backup, last LBA of chunk 0);
both copies identical `[THIS: W0C VBA 0x35141a, 0x35141b = bus0-cau1 block 849 page 65
units 2, 3]`. The backup offset is the chunk size minus one block
`[KC 0x80aa1f66–0x80aa1f76]`. 4096 bytes:

| offset | field | evidence |
|---|---|---|
| 0x00 | magic GUID bytes `6a9088cf 8afd630a e351e248 87e0b98b` | `[W0C LBA 0]`, `[KC 0x80aa9f92]` |
| 0x10 | media GUID | `[W0C]` |
| 0x20 | u64 media size, `16000000000` | `[W0C]` |
| 0x28 | u32 number of partitions | `[W0C]` |
| 0x2c | u32 CRC-32 (zlib) of the whole 4096 bytes with this field zeroed | `[THIS]`, `[KC 0x80a9eee6–0x80a9ef26]` |
| 0x30.. | zero | `[W0C]` |
| 0x200 | partition entries, 128 bytes each, eight slots (below) | `[W0C]`, `[KC 0x80a9f32a–0x80a9f3e0]` |
| 0x800 | chunk map: 1024 u16 | `[W0C]` |

The kernel also accepts a second magic, `b189a519 4f594b1d ad441e12 7aaf4539`
`[KC 0x80aa9fb2]`, for which it skips the CRC check `[KC 0x80a9eec4–0x80a9eee4]`.
It never occurs on this media. A writer always uses the first magic and a valid CRC.

Partition entry (128 bytes):

| offset | field |
|---|---|
| 0 | type GUID, stored as raw bytes in text order (HFS+: `48465300-0000-11AA-AA11-00306543ECAC` is bytes `48 46 53 00 00 00 11 aa …`) |
| 16 | unique GUID |
| 32 | u64 start byte offset, in LwVM's virtual space |
| 40 | u64 end byte offset, exclusive |
| 48 | u64 attributes (Data = `0x3000000000000`) |
| 56 | UTF-16LE name, zero-padded to 72 bytes (e.g. `System`, `Data`, `Linux`) |

`[W0C, I1 header of 2026-11-07 (3 volumes)]`.

Attribute bit 48 (byte 54 of the entry, bit 0) marks a partition whose key LwVM keeps
in effaceable storage. The kernel sets an "encrypted partitions present" flag from it
when it loads the table `[KC 0x80aa1fee–0x80aa1ffc]`, and loads keys accordingly
`[KC 0x80aa50ce–0x80aa5112]`. That this bit means "encrypted" is inferred from those
paths. Bit 49 is unknown. A new partition never sets either bit.

Chunk map entries, one per physical chunk of 16 MiB = 4096 LBAs (physical chunk `c`
holds FTL LBAs `c·4096 … c·4096 + 4095`):

| value | meaning |
|---|---|
| `0xF000` | header (chunk 0) |
| `p<<12 \| i` | logical chunk `i` of partition `p` (the bytes at virtual `start + i·16 MiB …`) |
| `0xF111` | free chunk on the media |
| `0xF3FF` | number past the media's end (never on media) |

`[W0C]`: 1024 entries, 133 System, 813 Data, 1 header, six free (947–952,
`0xF111`), 71 past the end (953–1023).

**The map is permuted**: physical chunk numbers do not follow partition chunk indices
(Data chunks 807–812 are at physical 138–143 in one layout). Never infer positions by
counting `[DEV 2026-10-29]`.

### 6.2 What iOS accepts (the validator)

The kernel derives media properties from the FTL's size and block size, then checks a
header against them. Both were run unchanged under an emulator (§6.6); every rule below
was read from the code and then confirmed by running it on a modified header, one rule
at a time `[THIS: KC 0x80a9eb60 properties, 0x80a9ef80–0x80a9f5b6 validator, runs of
2026-11-16]`.

Properties for this media (16000000000 bytes, 4096-byte blocks): block 4096, chunk
16 MiB, **953 chunks** on media (`floor(media / chunk)`), usable virtual space
**(953 − 8) chunks** = 15854469120 bytes. Eight chunks are held back from the virtual
space.

A header is accepted only if all of these hold (validator message in brackets):

1. Magic as in §6.1, else `media header mismatch`. Media size field equals the
   media's size (`media size mismatch`). Partition count at most 8 (`illegal partition
   count`). `[KC 0x80a9ef98–0x80a9f016]`
2. For each partition `p` below the count `[KC 0x80a9f07c–0x80a9f326]`:
   - type GUID and unique GUID not all zero (`has type zero`, `has identity zero`);
   - start ≥ `0x4000 + 2·block` = **24576** (`starts too low`);
   - end ≤ `0x4000 + 2·block + usable` = **15854493696** (`ends too high`): the
     capacity bound;
   - start < end (`start/end not in order`);
   - start and end multiples of the block, 4096 (`not block aligned`);
   - no overlap with any lower-numbered partition (`overlaps partition`). Entries need
     not be sorted by start, and gaps between partitions are allowed;
   - for every `i` in `0 … ceil((end − start) / 16 MiB) − 1`, **exactly one** physical
     chunk `1 … 952` holds `p<<12 | i` (`missing chunk`). A duplicate is reported as
     missing.
3. Entries from the count up to slot 7 have zero type, unique GUID, start and end
   (`partition N orphaned`, or `has type zero` when the count is too high). Their names and
   attributes are not checked. `[KC 0x80a9f32a–0x80a9f3e0]`
4. Chunk 0 is `0xF000` (`chunk zero not marked reserved`). `[KC 0x80a9f3e2–0x80a9f3f2]`
5. Each physical chunk `1 … 952` is `0xF111` or names a partition below the count
   (`claims nonexistent partition`); `0xF000`, `0xF3FF` and other `0xFxxx` values there are
   refused. `[KC 0x80a9f3f6–0x80a9f534]`
6. Each chunk `953 … 1023` is `0xF3FF` (`not invalid`). `[KC 0x80a9f592–0x80a9f5b6]`

Not checked, all confirmed accepted by the run: the media GUID (zero passes), bytes
`0x30–0x1ff`, partition names and attributes, the type GUID's value (any non-zero),
two partitions with the same unique GUID, the physical order of a partition's chunks
(reversed passes).

Tolerated but never to be written: rule 5 checks only that the low 10 bits `i` of an
entry satisfy `i · 16 MiB ≤ end − start` (note `≤`). So an extra entry with index exactly
`ceil(size)` passes when the size is a whole number of chunks, and bits 10–11 of the index
are ignored (`0x2400` passes as an extra entry). A writer gives each partition exactly
its `ceil(size / 16 MiB)` entries, nothing more.

The CRC check is separate `[KC 0x80a9eebc–0x80a9ef2e]`: result 0 = valid, −1 = CRC
mismatch, −2 = neither magic (an all-zero or all-`0xff` block gives −2) `[THIS: run]`.

Accepted today `[THIS: run]`: the `w0c` two-volume header (CRC `12c6adda`), the
96 MiB three-volume header of 2026-10-29 (CRC `dbb005b8`) and today's (CRC `d32fc8ee`).
Refused: Linux's end +96 MiB past the bound (`partition 2 ends too high`), which **hung iOS
at the Apple logo** when it was on the media `[DEV 2026-10-29]`.

### 6.3 How iOS reads and writes the header

At boot `[KC 0x80aa1dbc–0x80aa1eb2, 0x80aa1f50–0x80aa1f8a, 0x80aa4d64–0x80aa4e14]`:

1. Properties from the media (§6.2), a 4096-byte buffer for the header.
2. Read the **primary** (LBA 0) and run the CRC check. If it passes, use it. The backup
   is not read at all.
3. Only if the primary fails (read error, CRC mismatch or no magic): read the backup
   (LBA 4095). If it passes, rewrite **both** copies from it, then use it.
4. Run the validator on the copy in use. If it fails, LwVM does not attach: no System,
   no Data, iOS stops at the Apple logo (the hang of §6.2). Nothing is repaired on this
   path.

The header is then held in memory. iOS rewrites it on the media in three cases only:
the fall-back in step 3, its own repartitioning through a GPT written to the LwVM disk
(below), and a media-key path `[KC calls at 0x80aa1f82, 0x80aa442e, 0x80aa0a72]`. Its own
write `[KC 0x80aa0eb4–0x80aa0f8a]` fills in the CRC, writes the **primary, then the
backup**, reads each back and compares (`media header readback miscompare` on a
difference), then issues one more request to the FTL over LBAs 1 … 4094 (inferred from the
range to be an unmap; not confirmed). A normal boot therefore never writes the header, and a
header written by Linux stays as written `[DEV 2026-11-08; THIS: r6pre, taken after
many iOS boots on 2026-11-14, holds both copies with CRC d32fc8ee]`.

iOS also has its own repartitioning: by its log messages, a GPT written to block 2 of the
LwVM disk is turned into a new LwVM header, run through the same validator and written as above; it can copy
chunk contents while doing so `[KC strings at VA 0x80aa92b7–0x80aa964c, 0x80aa9f03; validator
call 0x80aa43e8]`. It has never been used on this device, and nothing here relies on it.

Consequences for a header written from Linux (backup first, then primary):
- interrupted before the backup write: old layout;
- after the backup, before the primary: iOS uses the old primary; the copies differ,
  and the tool must notice and finish or undo;
- primary torn: its CRC fails, so iOS takes the new backup and rewrites both: new layout;
- both written: new layout.
Each outcome is one of the two layouts, so **both must be safe for the filesystems on
the media at the moment of writing**. That is why Data's HFS is shrunk before the header
that shrinks its container, and grown only after the header that enlarges it.

A raw write to LBA 0 under a running iOS (through `/dev/rdisk0`) is not used. LwVM would
not see it until the next boot, and any of its own writes above would overwrite it from
memory. No such write was ever tried.

### 6.4 Creating the third volume

Starting state: a stock two-volume header, System and Data, Data ending at the capacity
bound (on this media: Data `2224152576 … 15854493696`, 813 chunks, six free chunks
947–952) `[W0C]`. Done on the device once in two steps (96 MiB on 2026-10-29, grown to 8 GiB on
2026-11-08) `[DEV]`; the procedure below is the one-step form of the same operations.

**Sizes.** Choose the Linux size `L`, a multiple of 4096. Then
`Data_end = bound − L`, the HFS target `N = (Data_end − Data_start) / 4096` blocks,
Linux = `[Data_end, bound)`. Data's end is not chunk-aligned and need not be: the
partition's last chunk is partly used `[DEV 2026-11-08: Data_end 7264559104 =
2224152576 + 1230568·4096, 301 chunks]`. For 8 GiB on this media: `Data_end =
7264559104`, `N = 1230568`.

**Step 1. Shrink Data's HFS (on iOS, header unchanged).**

Facts:
- Data is HFSX (signature `HX`, version 5), case-sensitive, journaled, with 4096-byte
  allocation blocks, mounted read-write at `/private/var` from `/dev/disk0s1s2`
  `[DEV 2026-10-29, 2026-11-08]`. Its volume header is at byte 1024 of the partition,
  big-endian: signature at +0, attributes at +4 (observed `0xc0002000`: bit 13 journaled,
  bit 30 content protection), block size at +40, total blocks at +44, free blocks at +48
  `[DEV 2026-11-08]` (layout as in Apple's published HFS Plus format).
- The shrink is **one `fsctl(2)` on the mounted volume**: path `/private/var`, command
  `HFSIOC_RESIZE_VOLUME` = `_IOW('h', 2, u_int64_t)` = **`0x80086802`**, argument a pointer
  to a `u64` holding the new size in bytes (`N · 4096`), options 0. Run by a root process
  on the running iOS (a command-line helper run as root over SSH; the jailbreak runs
  ad-hoc-signed armv7 binaries). The volume stays mounted and in use. `[DEV 2026-10-29:
  3327720 → 3303144 blocks; DEV 2026-11-08: 3303144 → 1230568 blocks, 64 s, return 0, errno 0]`.
  The kernel's HFS control dispatch handles this command `[KC 0x8021332a–0x8021336a]`. The
  command value is the one in Apple's published HFS sources.
- After it, the primary and alternate HFS volume headers both report `N` blocks; files
  that had blocks in the removed tail were moved below `N` with their contents unchanged;
  no bitmap bit at or above `N` is set; the last block (the new alternate header) is
  allocated `[DEV 2026-10-29, 2026-11-08]`. The LwVM container is still the old size, and
  iOS runs normally with the smaller HFS inside it (boots, `fsck_hfs` exit 0)
  `[DEV 2026-10-29 R2, 2026-11-08]`.
- A **live `fsck_hfs -n -l /dev/rdisk0s1s2` right after a large shrink can exit 8**: files
  that were open but unlinked (`temp<cnid>` in the private metadata folder) still have catalog
  extents past the new end, and their blocks show as orphaned (10 files, 25 blocks).
  A **clean restart** (power off with the slider, then on) clears it: exit 0, no extent past
  `N` in any file. Judge the shrink only after a clean restart, never after a forced restart
  `[DEV 2026-11-08]`.

Required order:
1. iOS is `iPad2,5` / `12H321`; Data is mounted as above; its HFS header has the expected
   signature, journal bit and 4096-byte blocks; the LwVM header is two-volume with both
   copies equal and valid.
2. If total blocks already equal `N`, issue nothing (an earlier run got this far).
3. Free blocks ≥ `old_total − N` plus a margin. The kernel needs room below `N` for every
   allocated block it moves. The margin is project policy, not an iOS rule: at least 1 GiB
   (262144 blocks) free after the shrink, and `N ≥ 524288` (2 GiB) `[DEV 2026-11-08]`.
4. Live `fsck_hfs -n -l /dev/rdisk0s1s2`: exit 0 before the shrink. Its output must not go
   to a file on Data itself (`/tmp`, `/var/…` on iOS): a live check of the volume it writes to
   refuses with "output redirected to target volume" and exits 8 `[DEV 2026-11-16,
   nand-clean]`. Send it to the SSH session (stdout) instead.
5. The `fsctl`; on return, re-read the HFS header: total blocks = `N`, else stop with the
   two-volume header untouched.
6. Clean restart of iOS; `fsck_hfs -n -l` exit 0; primary and alternate headers report `N`.

**Step 2. Plan the header (offline).** From the device's current header (both copies
read and equal), change only:
- Data entry: **end only** → `Data_end`. Type, unique GUID, start, attributes and name stay
  `[DEV: today's header differs from the w0c one in count, CRC, Data's end, entry 2 and
  the map only]`;
- entry 2 (Linux): type GUID raw bytes `0f c6 3d af 84 83 47 72 8e 79 3d 69 d8 47 7d e4`
  (`0FC63DAF-8483-4772-8E79-3D69D8477DE4`, Linux filesystem data, written in text order like
  the HFS one), unique GUID non-zero and different from every other partition's (today's
  device: `4c696e75 784e414e 910a3e1b 52c76d0f`; a fresh tool uses 16 random bytes, or
  keeps the old value when recreating), start `Data_end`, end the bound, attributes 0, name
  `Linux`. iOS boots with this entry and leaves it alone `[DEV 2026-10-29 onwards]`;
- count 3;
- chunk map, rule below;
- CRC last.

Media GUID, media size, System's entry and every System and retained Data chunk entry are
unchanged.

**Chunk rule.** Let Data have had `n_old` chunks and keep `n_new = ceil((Data_end −
Data_start) / 16 MiB)`; Linux needs `n_L = ceil(L / 16 MiB)`. Since Data ended at the bound,
`n_L` is `n_old − n_new` or one more.
1. Data's entries with index `≥ n_new` become free: these are the **released** chunks.
2. Linux index `i = 0, 1, …` takes, in this order: the released chunks by **ascending
   physical number**, then `0xF111` chunks by ascending physical number, until `n_L` are
   assigned. Released chunks left over become `0xF111`.

Any assignment meeting §6.2 is accepted by iOS. This rule is chosen because it leaves the
media's stock free chunks free whenever possible, and because it is the rule the 8 GiB
step of 2026-11-08 used: applied as a grow to the 96 MiB header (CRC `dbb005b8`) it
reproduces today's header byte for byte (CRC `d32fc8ee`) `[THIS: run]`. The 96 MiB step
had used the six free chunks (947–952) because Linux data already lay there. A one-step
creation from `w0c` therefore places Linux elsewhere than today's header; values in §8.1.

The chunks given to Linux still hold old Data content in the FTL. Linux overwrites it as it
writes; nothing needs erasing first.

Check the planned header with iOS's validator (§6.6): CRC 0 and validator 0, else stop.

**Step 3. Write it (from Linux).** Done this way on 2026-10-29 and 2026-11-08 `[DEV]`:
1. Load the FTL, read both header copies: they must be byte-equal to the header the plan
   was made from (else stop: something changed since planning).
2. Write LBA 4095 (backup), read it back, compare.
3. Write LBA 0 (primary), read it back, compare. LBAs 1–3 and 4092–4094 unchanged.
4. Commit (close the frontier, write a context: §4.8). iOS's handling of a Linux frontier
   left open is unverified (§9), so iOS never boots between the write and the commit.
5. Reload the FTL read-only: both copies equal the plan; the partition sizes come out as
   planned (`Linux 2097152 blocks, 512 chunks` for 8 GiB).
6. Boot iOS: it boots, `fsck_hfs -n -l` of System and Data exit 0, and reading block `N`
   of `/dev/rdisk0s1s2` returns 0 bytes (the partition's end) `[DEV 2026-11-08]`.

Header writes are never made by the running writer; this is a separate deliberate
operation. Only then is the Linux volume formatted and filled.

### 6.5 Removing the third volume (undo)

Order: the **header first** (it enlarges Data's container), then grow the HFS. A
smaller HFS in a larger container is a state iOS boots and runs in `[DEV 2026-10-29 R2;
DEV 2026-11-08: HFS 1230568 blocks in a 3303144-block container after a clean restart,
live fsck exit 0 (logged); DEV 2026-11-16: HFS 1230568 in 3327720, iOS boots]`. The other
order fails, because the HFS cannot grow past the partition size iOS saw at boot. Done on
the user's iPad on 2026-11-16 `[DEV, nand-clean]`.

1. Linux data that is to be kept is copied off first. It is lost: Data's HFS will
   own those chunks.
2. Header: Linux entry zeroed (all 128 bytes), count 2, Data's end back to the
   bound, Data's indices `n_new … n_old − 1` given chunks again: Linux's chunks, then free
   chunks, each set to `1<<12 | i`. Best: if the current header is the one the tool wrote,
   write back the exact two-volume header saved before creation. For the user's iPad that
   is the `w0c` header (CRC `12c6adda`): System and Data indices `0 … 300` sit on the same
   physical chunks in today's header as in `w0c`, so restoring it is consistent
   `[THIS: compared]`. Otherwise use the inverse rule above. Validate (§6.6); write
   exactly as §6.4 step 3; commit; reload.
3. Boot iOS: Data's partition is now the old size; HFS still `N` blocks. System's live
   fsck exits 0. **Data's live fsck may exit 8** here and this is expected when it shows
   exactly: "Invalid volume free block count (It should be F' instead of F)", the volume
   bitmap needing minor repair for orphaned blocks and under-allocation, and the volume
   header needing minor repair, with `F' = F + (S − N)` for some earlier HFS size `S`
   between `N` and the container's size, and no bitmap bit set at or past `N`
   `[DEV 2026-11-16, nand-clean: F = 956924, F' = 3029500, S = 3303144, the HFS size
   after the 96 MiB shrink of 2026-10-29]`. Anything else is a real fault: stop. Where
   `S` comes from is not established. Most likely an alternate volume header left at the
   container's end by an earlier shrink: the 2026-10-29 shrink rewrote the old alternate
   at the 3327720 end to say 3303144 blocks, and nothing wrote that block again until the
   grow. On 2026-11-08 the container's end held an alternate the shrink had just updated,
   and fsck gave 0. Data is encrypted in the raw dumps, so this cannot be checked offline.
4. Grow the HFS with the **same `fsctl`** and the container's size in bytes as the new
   size (`Data_end − Data_start`; `3327720` blocks on this media). Measured: return 0,
   errno 0, under a second; primary and alternate HFS headers 3327720 blocks, free
   3053024; live `fsck_hfs -n -l` of Data exit 0 straight after `[DEV 2026-11-16,
   nand-clean]`. Then a clean restart and fsck exit 0 again.

If step 4 ever fails, iOS keeps working with the smaller HFS: nothing is lost, the space
is only unused.

The chunks returned to Data still hold Linux data until HFS reuses them, as free space.

### 6.6 Running iOS's validator offline

The functions run unchanged from the 12H321 kernelcache (SHA-256 `db1ddc83…dd2c`, §0)
under a CPU emulator for 32-bit ARM (Unicorn was used); no other part of iOS is needed
`[THIS: runs of 2026-11-16]`.

- Memory: map `0x80000000 … 0x80ffffff` and copy in every `LC_SEGMENT` with a file size
  (its `vmaddr`, `fileoff`, `filesize`); this covers both the kernel and the prelinked
  LwVM code. Separate zeroed regions for the properties (≥ 64 bytes), the header
  (4096 bytes) and a stack (1 MiB, start the stack pointer near its top).
- All three entry points are **Thumb** (enter at address | 1), standard ARM calling
  convention (arguments in r0–r3, result in r0). Set the link register to an unmapped or
  dedicated stop address and stop when execution reaches it.
- Three imported functions are reached through stubs and must be replaced. Hook the stub
  address, compute the result, set r0 and return to the link register:
  - `0x80aa7b4c`: compare 16 bytes at r0 and r1, return 0 if equal, else non-zero;
  - `0x80aa7aac`: zlib CRC-32 with seed r0 over r2 bytes at r1, return the CRC;
  - `0x80aa7abc`: kernel log (printf format at r0, arguments r1–r3), return 0. Record the
    text: it is the refusal reason.
- Calls:
  1. `0x80a9eb60(props, media_size_low, media_size_high, 4096)` → 0. Afterwards the
     properties hold, as u32 words: media size (2 words), usable virtual size (2 words),
     chunks on media, block size, log2 block, chunk size, log2 chunk; for this media
     `16000000000, 15854469120, 953, 4096, 12, 16777216, 24`.
  2. `0x80a9eebc(header)` → 0 valid, −1 CRC mismatch, −2 no magic.
  3. `0x80a9ef80(props, header)` → 0 accepted, −1 refused with one log line.
- Acceptance: both 0 for the header to be written. Test the harness itself on the
  known cases of §8.1 before trusting it.

The harness is new code written for this spec (about 60 lines of Python). It contains
nothing from the earlier driver and may be copied or rewritten from this description.

### 6.7 Linux side

The Linux-side LwVM reader validates CRC and shape against §6.2 and exposes
one block device per partition (`ftl0p0`, `ftl0p1`, `ftl0p2`) `[DEV 2026-10-29]`. The
partition-relative byte `x` of partition `p` is at FTL LBA `c·4096 + (x mod 16 MiB)/4096`,
where `c` is the physical chunk holding `p<<12 | floor(x / 16 MiB)`.

Today's layout (2026-11-08): System 133 chunks, Data 301 chunks with an HFS of
1230568 blocks, Linux 512 chunks (8 GiB), CRC `d32fc8ee`, Data ending at 7264559104,
Linux ending at 15854493696, free chunks 138–143 `[DEV 2026-11-08]`.

## 7. Required Linux-side behaviour

### 7.1 Write scope

Writable data is exactly **one** LwVM volume, named `Linux`. The whole-LBA
device, `System`, `Data`, and any partition with the effaceable attribute are
read-only: requests to write them fail at the block interface (not only by a
read-only disk flag) `[DEV 2026-10-27]`.

### 7.2 Durability

- No volatile write cache: a write bio is complete when its pages are programmed
  (and verified per policy, below). Flush/FUA need no extra work and the queue
  advertises no cache. Do not advertise NOWAIT; operations sleep `[DEV 2026-11-07]`.
- Writes and any operation touching media serialize behind one per-instance lock.
  Detach marks the instance going away, removes disks without holding it, then frees
  `[DEV 2026-11-07]`.
- Checkpoint (close frontier + commit) at unmount and at reboot/power-off for a
  writable mount, even without writes if the mount replayed
  `[DEV 2026-11-07]`. A failed close "wedges" the writer: every later write and
  checkpoint fails until remount; replay recovers what was programmed
  `[DEV 2026-11-07]`.
- Verify policy: read-back of every Nth programmed page, N = 16 by default; the ladder
  (§8) runs with verify on every page first `[DEV 2026-11-08]`.
- Frontier open across flushes: one superblock is not closed per journal commit
  (it would use a 16 MiB SB each time) `[DEV 2026-11-07]`.

### 7.3 Reclaim and checkpoints

When spares fall below the floor (6), at the top of a write: up to 4 victims
(closed, non-static, or the frontier rotated first if residents would not fit), then a
checkpoint, which erases the victims `[DEV 2026-11-07]`. Bounded contexts: 2 SBs at
most; a retired context is erased only after the new one verifies `[DEV 2026-11-07]`.

### 7.4 Write-gate interface used by stage 1

Exact interface of `devices/a5/initramfs/sbin/p105-nand-root`, which must keep working
(the script reads these paths):

| parameter | behaviour |
|---|---|
| `/sys/module/apple_ppn/parameters/hold_probe` | writable; `1` on the command line defers the hardware probe until stage 1 writes `0` (the PPN probe sleeps, so it needs a working tick); `0` releases it |
| driver binding | the platform device `31200000.ppn`, bound through `/sys/bus/platform/drivers/apple-ppn/bind` |
| `/sys/module/apple_ftl/parameters/mount` | write `1` to mount the FTL and create `/dev/ftl0p*`; must be writable (mode `0200` or similar) |
| `/sys/module/apple_ftl/parameters/enable_write` | read-only flag set on the command line; `Y` = the FTL may write |
| `/sys/module/apple_ftl/parameters/write_volume` | read-only, name of the only volume that may be writable; stage 1 requires it to equal `Linux` when `enable_write = Y` |
| `/sys/module/apple_ppn/parameters/allow_write` | read-only; `Y` required when `enable_write = Y`, `N` when not; absent is acceptable only when `enable_write ≠ Y`. Without it set, program and erase return an error |

Stage 1 then expects `/dev/ftl0p2` to exist, `/sys/class/block/ftl0p2/ro` to be `0`
when writable, and mounts ext4 with `rw,noatime,commit=30`.

Kernel command line of the nand-rw profile: `root=/dev/ftl0p2 rw apple_ppn.hold_probe=1
apple_ppn.allow_write=1 apple_ftl.auto_mount=0 apple_ftl.enable_write=1
apple_ftl.write_volume=Linux` `[DEV 2026-11-07, script]`.

Volumes refused even when named: `System`, `Data` (any case), effaceable ones
`[DEV 2026-10-27]`.

### 7.5 Performance targets

| | target | measured with the existing writer |
|---|---|---|
| sequential write, ext4, large | 8–10 MiB/s | 8.0–10.2 MiB/s on root, 9.2 without verify `[DEV 2026-11-08/09]` |
| sequential read | 8 MiB/s | 8.0 MiB/s `[DEV 2026-11-08]` |
| synced 4 KiB (fsync) | ≤ 40 ms | 27 ms `[DEV 2026-11-09]` |
| page program | | 1.23 ms total, 0.73 ms transfer `[DEV 2026-11-08]` |

Measured with the clean-room driver on the NAND root, verifying every 16th page
`[DEV 2026-11-15, rung 10, nand-clean]`:

| | measured |
|---|---|
| sequential write, ext4, 512 MiB, fsync | 8.0 MiB/s (7.3 MiB/s for 256 MiB of random data) |
| sequential read, 512 MiB file, cold cache | 9.6 MiB/s |
| 4 KiB write + fsync, 300 times | mean 13.4 ms, p95 16.1 ms, max 30.7 ms |
| whole `ftl0` (16 GB) read, twice | 22 MB/s, no error |
| one page, one bus, PIO | 2.3–2.4 ms MLC, 1.8 ms SLC `[DEV 2026-11-14, rung 2]` |

The write figures include automatic reclaims, about one per 48 MiB written with spares at
the floor; each ends in a commit that closes the frontier with PAD.

Method: writes gather whole bios (avoid one program per 4 KiB bvec), program up
to 32 pages in one batch, one page per CE at a time with overlap between the
two CEs `[DEV 2026-11-08]`.

## 8. Acceptance tests

All of these need no old code.

### 8.1 Offline against the dump `w0c`

Reader written from this spec, run over the 17 GB dump. Expected values (each
measured in the writing of this spec, `[THIS]`):

| check | expected |
|---|---|
| VFL context live on block 1063, 59 log pages per bank | yes |
| Bank tables: usable block counts | banks 1053 / 1053 / 1051 / 1054 |
| Context SB | 519, base weave `0x162d1045` = 372052037, 56 LBAs, sections 1,2,3,5,6,4 |
| Tree | 13026 runs (12938 normalised), covers exactly `0..3906265`, 26 used LBAs of 32, last used LBA 251 runs |
| `valid` in SB array | matches tree counts on all 1054 SBs |
| Closed SBs | 1033, all with BTOC of `nb` 4 or 8; flags `8:487, 16:390, 9:156` |
| BTOC rebuild from page metadata | all 1033: 1026 byte-identical; sb 158, 299, 349, 486, 610, 612, 745 differ only in the `user` field of 14 entries in all. sb 1054 has one bank (bank 3), capacity 1024 |
| User sequence summaries | `min/max/average/count` from BTOC entries match on all 1033 |
| Tokens in BTOCs | 339 DELETE entries of count 1, 32 PAD entries of count 16 (all in sb243) |
| Replay | fresh: sb764, sb164 (closed), sb166 (open, 1300 VBAs); open at context: sb119 (no newer writes), sb145 (2684 newer), sb599 (3960 newer); mapped 747503 → 743683 |
| Whole-map check | 120 000 random mapped LBAs: metadata LBA equals the mapped LBA, 0 mismatches |
| Hidden LBA 3906265 | mapped at VBA `0x9157b` in the tree, `0xa6513` after replay |
| LwVM at LBA 0 | System 24576..2224152576, Data ..15854493696, CRC valid, primary = backup |

**Golden context**: serialise a context from a context loaded from the dump and
compare byte for byte with iOS's sb519 (metadata in full, data as far as it is content:
stop at `len` for SB/user/read LBAs, at the end of runs for tree LBAs). Repeat for any later iOS
context obtained.

**Golden BTOC**: rebuild the BTOC of closed SBs from their data VBAs' metadata;
identical to the dump on 1026 of 1033 for a full acceptance. On the other 7, every field
matches except `user`, where iOS's BTOC value differs from the page's own metadata; this
cannot be reproduced from page metadata alone. A Linux writer uses the page's `user`.
Whether iOS reads this field back is not known.

**LwVM** (§6.6 harness; headers as 4096-byte files):

| input | expected |
|---|---|
| properties for 16000000000 bytes, block 4096 | `16000000000, 15854469120, 953, 4096, 12, 16777216, 24` |
| `w0c` header (bus0-cau1 block 849 page 65 unit 2 or 3) | CRC `12c6adda`, SHA-256 `8789f149…b45a`; CRC check 0, validator 0 |
| today's header | CRC `d32fc8ee`, SHA-256 `ca0601c0…7426`; 0, 0 |
| today's with Linux's end + 4096 (CRC refreshed) | validator −1, `partition 2 ends too high` |
| today's with one byte changed, CRC not refreshed | CRC check −1 |
| an all-zero block | CRC check −2 |
| §6.4 rule as a grow, applied to the 96 MiB header (CRC `dbb005b8`, SHA-256 `5d22e373…01b3`) with `Data_end = 7264559104` | byte-identical to today's header |
| §6.4 rule in one step from `w0c`, `Data_end = 7264559104`, Linux unique GUID as today's | CRC `f45e7c76`, SHA-256 `afd27ea1…2ec5`; 0, 0; Linux on the 512 released chunks, 947–952 still free |
| §6.5 undo of today's header by restoring `w0c` | `w0c` itself; Data indices 0–300 and all of System on the same physical chunks in both |

Each rule of §6.2 has a refusing case: change one field of today's header, refresh the
CRC, expect the message named there.

### 8.2 Device ladder (writes are not done by this session)

Each step stops on any unexpected status, failed verify or general error; the bank of
tests is reset before proceeding. Ordered, one kind of risk at a time:

1. **Read-only**: mount; replay; `System` file set against the IPSW rootfs (56877/56881
   identical in the earlier run; the four others are the jailbreak); samples equal to
   the iOS view; no write code linked. Run a long read pass right after boot.
2. **Reserved blocks**: program/erase/read cycles (PIO, MLC and SLC, all pages) on the
   six blocks marked `0xbff0` available (bank 0 block 1054, bank 1 blocks 1054–1056, bank 3
   blocks 1055–1056), leaving them erased; neighbours unchanged; iOS boots after.
3. **FTL writes that are undone**: data to a spare SB + BTOC + erase; compare map digest before and after;
   a BTOC parse equals what was written.
4. **Context write, unused**: a whole context on a spare SB, verify each page, erase it.
5. **Linux context**: commit on a spare SB, remount and load it; withdraw it again
   (erase the Linux context, remount: loads the iOS copy). Only in the Linux session.
6. **iOS boot on a Linux context**: then back to Linux: iOS's new context loads; golden
   the new context; check what iOS did with the old ones. Do this twice.
7. **Real GC** + commit + iOS boot. Moved LBAs hash the same.
8. **The volume**: `write_volume=Linux`; ext4 tests, fsync/rename load, crash (no
   checkpoint) replay, checkpoint rotation, reclaim, unmount checkpoint; iOS after each.
9. **Root on NAND**: reboot cycles, Linux↔iOS, boot counts, hashes.
10. **Sustained**: speed vs §7.5; long read passes; iOS after every stage.

All ten rungs passed with the clean-room driver, 2026-11-14 and 2026-11-15
(`nand-clean` up to 06bc182; evidence in that branch's gaps file).

- **Rung 2, page transmit**: the receive shape of §2.5.1 mirrored. For each 4112-byte unit:
  clear events, `CONFIG = 5`, `F+0x34 = (1028 << 8) | 4`, `CONTROL = 5`. Then four times:
  wait for `F+0x1c` bits 3–4 and push 257 words. Then wait for bit 1 of `F+0x0c` and clear
  it. There is no `CONTROL = 6` before `0x17`. It was the first shape tried. Results:
  12 of 12 MLC and SLC cycles on the six reserved blocks, every page with data and all
  metadata read back, and neighbouring blocks unchanged.
- **Rung 1**: 57022 of 57032 System files identical to the IPSW. Not done: a sample
  compare against the iOS `/dev/rdisk0` view.

## 9. Unverified

Facts here are known only from earlier driver behaviour or are inferred, and could
not be confirmed from a binary, a dump or a measurement while writing this spec.

- §2.9, all `[EARLIER DRIVER]` steps. A read-only build following it as a whole reads
  consecutive pages on both CEs and CAUs, mounts the FTL and reads the whole device with 0
  errors `[DEV 2026-11-09, nand-clean 6a67fe8]`. Rungs 1–10 then ran on it, with many
  module loads, System files equal to the IPSW and golden-identical iOS contexts
  `[DEV 2026-11-14/15]`, so the order as a whole is confirmed. Which step lets a second
  read work is not established, because the steps were applied together. Until a step is
  varied alone on the device, a driver keeps them all.
  Cross-checked against iBEC so far: command opcodes, event-clear values, poll set-up
  (iBEC differs: `F+0x10 = 0x100` and an interrupt), `0xffff` after reset, a write to
  `F+0x80014` at init. Not cross-checked: order of the bring-up steps, the 10 µs and 50 ms
  delays, bit 8 of `F+0x0c` as the poll's end condition. The 16-CE reset loop is not needed:
  populated CEs alone work.
- §4.9 points 4 and 5: type 1 for a failed SB, and iOS retiring an FTL data block by its own
  path when it meets the failure. Not exercised. Confirmable only on a block that really
  fails, so in practice by watching for `0xbffd` in later dumps.
- Whether a `0x45` block reads `0x45` again after an erase. Not to be tested: such blocks are
  never erased.
- The polarity of the package's bad-block bitmap (feature `0x84 | cau << 8`) can now be
  settled read-only: compare it with the eight blocks of §3.5 (bank 0 = bus 0 CAU 0: 1056,
  1057; bank 2 = bus 0 CAU 1: 0, 775, 991, 1056, 1057; bank 3 = bus 1 CAU 1: 0; bank 1: none).
- SB-array type **2**: seen once, on an erased former iOS context (sb 467 after rung 7)
  `[DEV 2026-11-15, nand-clean]`. Its meaning is unknown, and a writer never sets it.
- The items tagged `[EARLIER]` in §1.3 and §2.5: the order of the fields of the 8-byte
  read address, the 4 × 1028 transfer shape, software reset around every operation,
  and which of these is what lets the next operation on a CE work (not established:
  they were never varied separately on the device).
- Polarity and encoding of the bad-block bitmap (feature `0x84 | cau<<8`); the driver
  does not need it (use the VFL tables).
- The meaning of base-section words 0 and 1 (`1`, own SB number) beyond their observed
  values on the one iOS context in `[W0C]`.
- SB-array `type` values 1 versus 9 and 5: observed states are listed in §4.4; which value a
  writer should use for a retired context is inferred (iOS re-listed retired Linux
  contexts as erase-before-use); use value 1 for a retired or emptied-but-unerased SB,
  9 for a known-erased SB. Only type 7 (context) and 3 (closed data) are certain.
- Whether `0x87` without confirm (multi-page) can work on this package with a
  sequence not yet tried (`[DEV 2026-11-09]`); unused here.
- Read clock sweeps beyond the data capture delay (`rs`, `rh`, faster read clock):
  never done; read speed is 8 MiB/s.
- What iOS does with a Linux frontier left **open** (no BTOC) by a crash: never tested;
  iOS boots on closed-SB contexts only. Avoid by checkpointing; report if a crash left one.
- Power loss during a multi-page program batch or during a context write: never
  measured on the device (only the unload-without-checkpoint crash test passed).
- Whether DELETE (trim) tokens written by Linux would be accepted by iOS: untested;
  Linux does not emit them.
- §6.5 step 3, why Data's live fsck counts free blocks up to an earlier HFS size (exit 8)
  before the grow: inferred to be a stale alternate volume header at the container's end;
  not checked. The grow of step 4 has run once and cleared it `[DEV 2026-11-16]`.
- §6.1, the meaning of attribute bit 48 ("encrypted", inferred from the key-loading path)
  and bit 49 (unknown). §6.3, that iOS's last request after its own header write is an
  unmap of LBAs 1–4094 (inferred from the range only).
- §6.3, iOS's own GPT repartitioning: read from the kernel's messages and one call only;
  never used here.
- §6.4 step 1, the free-space margin: project policy. Apple's code needs room below the new
  end for the blocks it moves; how much more the 12H321 kernel wants was not measured.
- The reason for the boot loop after the historic W4 install (§5); the format
  corrections made afterwards stopped it but the cause is unproven `[DEV 2026-10-29]`.

## 10. Open questions for the user

1. Is reading the iOS-side `/dev/rdisk0` view for samples acceptable as part of the
   ladder after each iOS boot (iOS SSH), as in earlier runs?
2. Should the rewrite keep the sysfs paths `apple_ppn` / `apple_ftl` exactly (as
   §7.4 assumes) or may stage 1 change with it?
3. Are further raw dumps (a fresh `w0c`-style dump after iOS has run on a Linux context,
   or a full dump of today's state) wanted to complete the golden tests beyond the one iOS
   context available here?
4. Answered: the first version stopped writing on a program error. The user then agreed to
   bad-block handling, and §4.9 gives its rules.
5. Any requirement for the rewrite to emit DELETE tokens (trim / `fstrim`), or remain
   without (recommended, as tokens are untested from Linux)?
