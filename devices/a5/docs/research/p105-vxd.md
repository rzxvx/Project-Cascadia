# P105 video decoder: PowerVR VXD390 (first look, 2026-12-23)

> **Resolved 2026-12-23: the decoder's firmware boots on Linux.**  Every hang
> at the core clock enable (0x620) below was the Python tool's register
> access: `struct.pack_into`/`unpack_from` on an mmap of /dev/mem is not one
> 32-bit load/store on musl, and the clocked core hangs the bus on it.  With
> single 32-bit accesses (`tools/vxd/vxd-boot.c`, volatile uint32_t; first
> shown by `tools/vxd/vxd-c.sh` through audmmio) the iOS sequence works as is:
> power (HPERF-NRT, bridge list 1, VDEC), core reset, 0x620 = 003e0041, MTX
> reset, upload (6977 words, 15 ms, read back clean), PC 80900000, MTX
> enable -> **0x2fe0 = a5a5a5a5 after 1.2 ms**, and the registers then match
> iOS's capture word for word (MTX_ENABLE 01029821, 0x620 03be0041,
> MMU_CTRL0 8, 0x2fe4 0400001c, 0x2ff0 047000ff).  No change to the clocks,
> performance states or PMGR globals was needed.  The clock/perf-state/
> bridge sections below are kept as the record; their hang conclusions are
> wrong.  (Whether the bridge replay is needed is untested.)
>
> **Later the same day: it decodes.**  H.264 frames decode on the hardware
> under Linux, bit-exact with ffmpeg.  See "First decoded frames" at the
> end; the key was the firmware's INIT message.


The iPad mini 1's hardware video decoder, looked at from the ADT, the 12H321
kernelcache and the running device (Linux, before any driver).  Nothing here
drives it yet.

## What it is

| Source | Fact |
|---|---|
| ADT `/arm-io/vxd` | `vxd,s5l8940x` / `vxd,s5l8920x`; `reg` 0x38100000, 1 MB; IRQ 50; `clock-gates` / `power-gates` 0x5e (VDEC, 94) and 0x5f (VDEC-FAST, 95); `clock-ids` 0x129; `vxd-version` 2; `h264-playback-level` 0x29 (Level 4.1); `allow-oold` 1; **no `iommu-parent`** (JPEG and the scalers have `dart-nrt` mappers) |
| ADT `/arm-io/vxe` | the encoder, `vxe,s5l8940x`, 0x38000000; gates 0x60 (VENC, 96); `clock-ids` 0x13f, 0x13e |
| kernelcache | `com.apple.driver.AppleVXD390` at 0x80612000 (0x23000): `__TEXT,__text` 0x1524c, `__TEXT,__const` 0x97c8; classes AppleVXD390, AppleVXD390UserClient (and a leftover AppleVXD309 string); `com.apple.driver.AppleVXE380` at 0x80e50000 for the encoder |

So: an Imagination **PowerVR VXD390** (the MSVDX family's successor), with
an embedded **MTX** processor that runs firmware the kext loads at power-up
("APPLEVXD390 start ::: ... Powering up & loading firmware").

## The firmware

`AppleVXD390`'s `__TEXT,__const` (0x80628830, 0x97c8 bytes, 5.9 bits/byte)
holds the MTX firmware and its tables (H.264/MPEG-4 scan orders are visible
in it).  The kext's strings give Imagination's release tag
**`REL_1472.1_10__FSA`, built `24_09_2012-19:00:06`**, and MPEG-4 error names
(`VXD_MPEG4_*`).  The kext also references FairPlay and KeyDelivery
(protected playback).  Decoding itself is driven from userspace through
AppleVXD390UserClient and IOCoreSurface (VideoToolbox's decoder, in the
IPSW's root filesystem, not looked at yet).

## Power and clocks (`scripts/adt-pmgr-map.py`'s table)

    VDEC (94)        power state 0x3f101030, parent HPERF-NRT (43)
    VDEC-FAST (95)   no register
    HPERF-NRT (43)   power state 0x3f10102c, clock 0x3f100078 (MANAGED0-3)
                     -- the non-realtime media fabric: VDEC, VENC, JPEG

As iBoot leaves it: VDEC `0x300` and HPERF-NRT `0x300` (off), HPERF-NRT's
clock `0xa0000013`.  **VDEC on alone is not enough**: the window then reads
one drifting value everywhere (0x0015006b ...), not registers.  With
HPERF-NRT on as well (`m 3f10102c 10f f; p 3f10102c f0 f0`, then VDEC the
same way) the block answers.

## The register window

32 KB, **mirrored 32 times** over the 1 MB `reg`.  In each copy:

| Offset | Seen | Likely (MSVDX/VXD layout) |
|---|---|---|
| 0x0000-0x03ff | all zero | MTX control: stopped, no firmware |
| 0x0400-0x0bff | 45 non-zero registers | core, VEC, VDMC/VDEB, DMAC |
| 0x2000-0x2fff | 4 KB of random words | on-chip RAM (VEC local RAM), uninitialised |

Values at power-on:

    0x04b0 00038000  0x04b8 c0000000  0x04bc 0000b000
    0x0518/0x0538/0x0558/0x0578 00000007, 0x0524/0x0544/0x0564 00100000
    0x0584 06020000  0x0588 00010200  0x05b8/0x05d8/0x05f8 00000007
    0x0604 67000139  0x0608 01000000  0x0620 00000001  0x0624 79670000
    0x0628 00000040  0x0630 03039bc7 (core ID?)  0x0634 00000080
    0x0640 00030007 (core revision?)  0x0644 00000040  0x064c 00000001
    0x066c ffffffff  0x0678 0000ffff  0x0680 0f000000  0x0684 c000000c
    0x06ec 8000aa00  0x06f0 0b0c0404
    0x080c 00000001  0x0814 00000010  0x081c/0x082c 00ffffff  0x085c 00000018
    0x0860 0bea20f9  0x086c 00050001  0x089c 0147040c  0x0950-0x0964 00101010

## What a Linux driver would need

1. The power sequence above (HPERF-NRT, then VDEC), as clock gates in the DT.
2. The MTX firmware out of the kext (`__TEXT,__const`), and AppleVXD390's
   load-and-start sequence: run it in the emulator the way the audio kexts
   were (tools/audio/p105-cs42l81-emu.py).
3. The host side of the decode: the VXD is a hybrid decoder -- the host
   parses headers and builds the per-picture command and parameter buffers,
   the MTX and the entropy/reconstruction hardware do the rest.  That host
   side is Apple's userspace decoder plus the user client's protocol: the
   bulk of the work.
4. Memory: no IOMMU on the VXD, so physically contiguous (CMA) buffers.
   (Wrong, as it turned out: the core has a two-level MMU of its own, and
   the driver maps scatter-gather buffers through it. See "The Linux
   driver" at the end.)

## How AppleVXD390 boots the MTX (12H321, read from the kext)

Register accessors 0x80614f68 / 0x80614f88 (base + offset, no byte swap on
this SoC); poll helper 0x8062299c (reg, mode, value, mask, tries, delay).

**Firmware header** at 0x806329b8 (pointer at 0x80632108); format in
`scripts/extract-vxd-firmware.py`, which writes `build/firmware/vxd390.fw`.
Text 0x546c bytes, data 0x1898 bytes at data-RAM 0x5470, five firmware
variables (id, data address): (6,0x54c0) (2,0x551c) (3,0x5520) (4,0x5524)
(5,0x5530).

**Image** (0x80616d5c): a 0xa000-byte buffer, filled with 0xcd, text at 0,
data at 0x5470, 0x10101010 in the last word.  Two more buffers are allocated
with it: 1 MB and 256 KB (0x806166a4) -- their device addresses go to the
firmware in the init message.

**Power-up** (0x806165a4):

    core reset (0x80616624): 0x600 = 0x11110100, wait 0x600 bit 8 clear,
                             0x600 = 0, 0x610 = 0, 0x60c = ffffffff
    0x620 = 0x003e0041   clock enables
    0x60c = 0x4000, 0x680 = 0, 0x6d4 = 4, 0x690 = 0, 0x2fdc = 0
    MTX start (0x80616ddc), then 0x610 = 0x4000 (MTX interrupt on)

**MTX start** (0x80616ddc):

    0x200 = 1                               MTX soft reset
    0x2fe0, 2fe8, 2fec, 2ff4, 2ffc = 0      message area in VEC RAM
    0x2ff8 = 8
    upload (0x80616f00): DMA, see below
    MTX register 5 (PC) = 0x80900000        (0x80616b3c: 0xf8 = value,
                                             0xfc = reg, wait 0xfc bit 31)
    0x000 = 1                               MTX enable
    wait 0x2fe0 == 0xa5a5a5a5               the firmware's signature
    0x2ff0 / 0x2fe4: (offset << 16 | size) of the to-MTX / to-host rings
    init message: 0x14 bytes, type 0x80, the two buffers' device addresses,
                  0x100, 256K >> 12

**MTX access handshake** (0x80616a84 / 0x80616ac0): `0x6f0 = 6`, wait
`0x6f0 & 0x18 == 0`, save 0x108; afterwards restore 0x108 and `0x6f0 = 4`.
RAM bank size is `1 << (0x6f0[19:16] + 2)` (64 KB here).

**DMA upload** (0x80616f00): 0x344 = MTX address, 0x340 = words | 0x10000
(MTX CDMA), 0x600 &= ~0x1000, DMAC channel 0 at 0x500 (address = the
buffer's *device* address, count, 0x508 = 0x01000000, 0x514 = 0x350),
wait 0x50c bit 17 and 0x348 == 1.  0x688 = 0 and 0x694 = the page directory:
**the VXD has its own MMU**, so device addresses are VXD-virtual.

**PIO** routines exist too: 0x80616b98 writes MTX RAM
(`0x108 = addr | id << 20 | 2`, then each word to 0x104, wait 0x10c == 1),
0x80616c7c reads it back (`| 3`) to verify.  The message queue to the MTX
(0x806168ac) uses the same routines' ids: 0x10 code RAM, 0x18 data RAM.

Messages to the MTX go into VEC RAM at 0x2000 + ring offset, write index at
0x2ffc, read index at 0x2ff4, then `0x80 = 1` (MTX kick).  Replies:
0x2fe8/0x2fec indices, types 0xc0 and 0xc7 seen in the reader (0x80616760).

## First boot attempt (2026-12-23): bus hang

`tools/vxd/vxd-boot.py` (PIO upload, otherwise the kext's sequence) hung the
whole SoC -- no ping -- somewhere after the power gates; its output was
buffered and lost.  The tool now logs and fsyncs each write to
`/root/vxd-boot.log` on the NFS root and takes `--until N` to stop before
step N, for a step-by-step retry after the reboot.

## Second attempt (2026-12-23): the hang is the core clock enable

Stepwise, logged to /var/log/vxd-boot.log on the NFS root.  Power alone
(HPERF-NRT, VDEC) is fine, and so is the core reset.  Then:

    w 0620 = 003e0041     clock enables
    w 060c = 00004000     logged, never completes: the SoC stops

So the block's register interface lives on a clock that runs, and the
clocks 0x620 turns on do not.  Suspect: HPERF-NRT-CLK (0x3f100078) reads
0xa0000013 -- enabled, but its source looks like MANAGED1 (0x3f100030 =
0x00000008, no enable bit), while MANAGED3 (0x3f100038 = 0x90011041) is the
one that runs.  iOS sets the VDEC clock through the platform expert before
the kext powers the core; that setup is the next thing to read.  Until
then, do not write 0x620 from userspace.

## How iOS enables device clocks (AppleS5L8940XPerformanceController, 12H321)

From agy's start (scratch: agy-vxd/HANDOFF.md, disassembly files beside it)
and a read of the methods it found:

- **Reference-counted enable** (0x80b8c974, vtable +0x494 in agy's map): per
  device clock, a count; on 0 <-> 1 it switches the power gate (+0x448),
  enables the parent clocks (entry bytes 8..11, recursively through +0x3e8),
  and sets bits in two masks: a 64-bit one at this+0x568 from entry bytes
  0x10..0x13 (6-bit indices) and a 96-bit one at this+0x578 from bytes
  0x0c..0x0f.  (Entries are the controller's own 0x2c-byte table at
  this+0x564, built from the ADT's device-clocks.)
- **Commit** (0x80b8cbf0): for each changed bit i (1..0x33) of the 64-bit
  mask, register PMGR + 0x38 + 4*i -- the leaf clocks, 0x3c and up -- gets
  bit 31 set or cleared, then **wait until bit 30 clears**.  Bit 30 is
  "change in progress".  Then the 96-bit mask drives the power states
  (+0x488, ids 1..0x57, nibble 0xf / 4 / 0).
- MANAGED0..3 (0x2c..0x38) are not written there.  0x80b8cdbc writes
  MANAGED3 (0x38) for frequency changes; the rest come from the PERF_STATE
  table (0x200..0x308) -- not yet decoded.

So **0x40000000 (MANAGED2, PREDIV4) is a clock stuck mid-change**, and
HPERF-NRT-CLK (0xa0000013) selects MANAGED2.

Experiments (live, 2026-12-23):

| Write | Reads back | Note |
|---|---|---|
| HPERF-NRT-CLK = 0xb0000013 (to MANAGED3) | 0xf0000013 | busy, never clears |
| MANAGED2 = 0x90011041 | 0x80000041 | enable + low byte only; select fixed |
| MANAGED2 = 0x80000041 | 0x80000041 | not busy |
| HPERF-NRT-CLK = 0xa0000013 / 0x20000013 again | 0xe0000013 / 0x60000013 | still busy |

The fabric clock's mux took the change to MANAGED3 while its source was
MANAGED2 (dead), and stays wedged until reset; nothing running uses it.
Next, on a clean boot: switch HPERF-NRT-CLK once, from its boot value, to
MANAGED0 (0x80000013: runs, feeds LPERFS/GFX/ISP) or start MANAGED2 FIRST
and then leave the select alone -- and only retry VXD+0x620 when bit 30 of
0x3f100078 is clear.

### More of the controller (same day)

- `+0x490` / `+0x494` are the plain PMGR read / write (agy's map of those
  two slots was off; the method bodies above were read directly).
- The apply method (0x80b8d8a4) restores every leaf clock 0x3c..0x104 from a
  saved table (this+0x5a8), whole values -- select fields included -- with
  bit 31 from the enable mask, each followed by the bit-30 wait.  It also
  rewrites the PERF_STATE rows (0x200..0x300, 3 words each, saved from the
  hardware at init into this+0x678/0x738).
- generatePerformanceStates (0x80b8c580..) makes a leaf clock depend on the
  parent its **saved select field** picks (bits 29:28), with indices 0xb..0xf
  (registers 0x2c..0x3c, the MANAGED clocks) taken from a separate table: the
  decoder's chain is VDEC -> HPERF-NRT -> HPERF-NRT-CLK -> MANAGED2.
- The PERF_STATE rows hold 5- and 7-bit divider fields (masks 0x1f1f1f1f,
  0x037f1f00, 0x7f7f7f7f at 0x80b8d5e8); iOS turns them into frequencies
  (the 0x08421085 multiply is a divide by 31).  Not decoded further yet.

`tools/vxd/vxd-boot.py` now checks the chain before 0x620: starts MANAGED2
if it reads busy, never changes HPERF-NRT-CLK's select, and refuses to turn
on the core's clocks unless bit 30 is clear on both and HPERF-NRT-CLK is
enabled.

## Third attempt and the performance states (2026-12-23)

With MANAGED2 started by hand (0x80000041, not busy) and HPERF-NRT-CLK left
at its boot value (0xa0000013, not busy), the core clock enable still hung
on the next access.  A started-by-hand MANAGED2 is not enough.

The other half of the decoder's clocks is **VDEC-FAST (id 95, device-clock
word 0x5f000001: type 1)**.  Type 1 (dispatcher 0x80b8d0a0) sets bit
16 + entry[5] in a mask (this+0x7fc, 0x80010000 at init) and waits for those
bits to clear in PMGR 0x2104.  0x80b8deb4 is the performance-state switch:
domain 1 -> PMGR 0x2100 (busy 0x10000), domain 0 -> 0x2104 (busy = that
mask); it writes a value from the controller's generated per-state table
(this+0x20c + domain*0x310 + 0x1e0, entry*8 + 4), then polls.

As booted (read-only dump, scratchpad pmgr-perf-boot.txt):

    0x2100 = 2      domain 1 (CPU) state
    0x2104 = 1      domain 0 (bus/media)
    0x2108 = 0xf0   iOS's apply writes 0x51
    0x300  = 2
    PERF_STATE row 1 (0x210) = 00000004 03010100 00000000: almost no
    dividers -- and the ADT's firmware-m-perf-states = 2,3,4,5 says iOS
    runs domain 0 only in rows 2..5

Writing 0x2104 = 2 (with the user's OK -- it is the domain that clocks the
buses): no hang, nothing busy, but it reads back 0 and no PREDIV/MANAGED
register moved.  Restored to 1.  So 0x2104 does not take a row number
directly, or the engine needs more set up first (0x2108 = 0x51?).

Next, offline: decode generatePerformanceStates (0x80b8c38c) far enough to
know the value iOS writes to 0x2104 for each state and what 0x2108 does,
and which PERF_STATE field feeds MANAGED2.  Then retry: 0x2108, 0x2104,
wait, check MANAGED2 runs, then the decoder.

## Bus bridges (bridge-settings) and the fourth attempt

- pmgr `reg` has 7 ranges: map 0 = PMGR, then the bridges 0x38c00000,
  0x38d00000, 0x38e00000, 0x38f00000, 0x3a500000, 0x3a600000.
- `bridge-settings` is empty in the IPSW's ADT; **iBEC fills it** (0x9ff1e9fc
  copies 0x170 bytes from 0x9ff427ec).  Its format (controller start,
  0x80b8bf48): `#bridges` lists of (bridge << 16 | offset, value) pairs, each
  ended by (0, 0); bridge n is reg range n+1.
- Clock entries of type 2 (byte 4) replay list byte-5 on enable (0x80b8d240
  through the +0x498 writer): DART-NRT -> list 0 (0x38c/0x38d), **HPERF-NRT
  -> list 1**, HPERF-RT -> list 2 (0x3a5/0x3a6).  List 1:

      38e00010=1010 38e00014=808 38e00028=1010 38e0002c=808
      38e00000=3f3f 38e00004=f0f
      38f00408 = 0, 01000001, 02000002, 03000003   (indexed table)
      38f0040c = 0, 01000001, 02000002, 03000003
      38e00048=0 38e00018=3 38e00030=3

  After HPERF-NRT's power-up the bridge reads its reset values (3834, f0b,
  100c...), so Linux never had iBoot's values there.
- vxd-boot.py now replays list 1 after HPERF-NRT (--no-bridges to skip).
  The values stick.  **The core clock enable still hangs** on the next
  access: the bridges were not (or not alone) the problem.

Reading of the hang now: 0x620 turns on the core's clocks, and the
register interface then runs from HPERF-NRT-CLK -> MANAGED2.  MANAGED2's
divider comes from the domain-0 performance state, which iBoot leaves at
row 1 (no dividers), so "started" (0x80000041, not busy) still means no
clock.  Switching HPERF-NRT-CLK to another source wedges it (a glitch-free
mux needs the old source running).  Next: the value iOS writes to 0x2104
(the controller's generated per-state table, this+0x20c + domain*0x310 +
0x1e0, word +4 of 8-byte entries; low 16 bits compared) and what 0x2108
(0xf0 as booted, iOS writes 0x51) gates.

## The clock theory is wrong (fifth attempt)

- Register = 4 x the clock entry's byte 0x10.  **LPERFS-CLK (0x088 =
  a0000002) selects MANAGED2**, and HPERF-RT-CLK (0x06c = 90000002) selects
  MANAGED1 (0x030 = 00000008).  The UART/SPI/I2C fabric and the display
  fabric plainly run, so MANAGED registers reading 0x40000000 / 0x00000008
  are running: bits 31/30 there are not enable/busy.  The decoder's
  clock source was never the problem, and the performance-state detour
  (0x2104) was beside the point.  The tool no longer writes MANAGED2.
- Power-state bit 8 is the hardware's: writing iOS's (v & ~0x10f) | 0xf
  (0x20f) still reads back 0x1ff.
- DART-NRT's bridges (list 0, 0x38c/0x38d) were at reset values too
  (0x38c00004 = 120e, ...).  With **both** list 0 and list 1 replayed, the
  core clock enable (0x620 = 0x003e0041) still hangs the SoC.

Everything iOS does from power-up to 0x620 is now reproduced (power,
bridges, reset sequence, same register base), and it still hangs.  What is
left is what iOS does *outside* the decoder driver before it: the VDEC-FAST
gate (id 0x5f; empty clock entry, so whatever it does is in the performance
controller), the node's clock-ids <0x129>, and anything the boot-time
_initPMGRState/apply writes (0x1180 |= bit 31, 0x1200 = 0x7ffe,
0x1204 = 0x3fff8001, 0x1010/14/18 = 0x0014000f, 0x107c = 0x100000,
0x2108 = 0x51, 0x3100-0x3108) that Linux never does.  The 0x10xx writes are
in the power-state block and look like global power-gating controls --
the first thing to read (read-only) next boot.

**Correction to the section above:** LPERFS-CLK (0x088) reads 80000004
(source 0 = MANAGED0), not a0000002 -- misread.  Of the fabric clocks that
pick from MANAGED0..3 (LPERFS 0x088 sel 0, HPERF-RT 0x06c sel 1, GFX 0x070
sel 0, GFX_SYS 0x074 sel 1, ISP 0x07c sel 0, IOP 0x080 sel 3), **only
HPERF-NRT-CLK selects MANAGED2**, the one that reads 0x40000000.  So MANAGED2
being dead stands, and it fits everything: switching the mux away from it
wedged (a glitch-free mux needs the old source), and even 0x620 = 1 (core
clock alone; iOS's idle value) hangs at the read-back.

Next: `vxd-boot.py --nrt-clk` moves HPERF-NRT-CLK to HPERF-RT-CLK's
setting (90000002) *before* powering the fabric, disabled while switching.

## The clock tree, from iBEC (supersedes the MANAGED2 sections above)

The GPU work decoded iBEC's clock tree (docs/research/p105-gpu.md, "iBoot/iBEC
clock RE" and "The GFX clock tree"): 0x00-0x28 are the root PLLs, a mux
clock's source is a 2-bit select into iBEC's descriptor table (2261 iBEC:
0x9ff42974, 12 bytes an entry: reg, type, 4 parent indices), and with the
corrected root map (index 1..6 = PLL@0x00, 0x08, 0x10, 0x18, 0x20, 0x28;
checked by GFX-CLK = 0x48 = PLL@0x18 / 5 = 102.6 MHz, measured):

    PLL@0x00 500 MHz, @0x08 off, @0x10 200 MHz, @0x18 513 MHz,
    @0x20 off, @0x28 240 MHz
    HPERF-NRT-CLK 0x78 (entry 0x1d) parents [ref, PLL@0x10, PLL@0x18, PLL@0x20]
      a0000013 = select 2 = PLL@0x18 / 0x13 = ~27 MHz -- RUNNING

So the decoder's clock is alive (slow); the ADT's MANAGED names do not map
onto these registers the way the sections above assumed, and the MANAGED2
theory is withdrawn.  The old wedge is explained: 0xb0000013 is select 3,
PLL@0x20, which is off.  Open: why the core clock enable still hangs.

kDFU boot (from jailbroken iOS 8.4.1, 2026-12-23) leaves PMGR identical to a
Pico/DFU boot (scratchpad pmgr-perf-kdfu.txt vs pmgr-perf-boot.txt): iBSS
resets what iOS set.

### Moving HPERF-NRT-CLK: wedges even to a running PLL (2026-12-23)

`vxd-boot.py --nrt-clk`, fabric unpowered: 0x78 = 20000013 (disable) took
cleanly; 0x78 = 10000002 (select 1 = PLL@0x10, 200 MHz, running; /2) left
bit 30 set for good (50000002); writing back 20000013 / a0000013 gives
60000013 / e0000013.  Only a reboot clears it.  So the select of this clock
cannot be changed by a direct write, whatever the target -- like GFX-CLK
(0x70), whose writes do nothing because it is an output of the performance
state (p105-gpu.md: changed through its byte in the current PERF_STATE row
and a re-apply, state number to 0x300).  HPERF-NRT-CLK is very likely the
same: any change of its rate goes through the PERF_STATE row's field for
it.  Untested: which byte of row 2 (0x220: 01220001 00210122 00000021) that
is.  The 27 MHz it runs at may well be fine; the hang is still unexplained.

## Reading iOS's own registers (2026-12-23)

iOS 8.4.1 + EverPwnage (daibutsu) on the iPad; tools built on Linux in the
Theos container (`localhost/theos-armv7:ubuntu20.04`: the sbingner clang 10 +
ld64 + ldid with `LD_LIBRARY_PATH=$THEOS/toolchain/linux/iphone/lib`, the 9.3
SDK; no Mac/Xcode needed).  Sources in `tools/iosread/` (build.sh runs in the
container with /out = the sources, /ent = tools/mtdump for tfp0.entitlements).

- task_for_pid(0) works.  `mach_vm_region_recurse` (64-bit) on the kernel
  task lists ~700 regions (the 32-bit `vm_region_recurse` in kmap/tfp0probe
  lists none -- why Route B stalled for the GPU).
- IOKit's device mappings are top-level entries with no resident pages.
  **PMGR was at 0x92043000** this boot (first words a001a7d1 00010960 =
  PLL0, as on Linux).  1 MB device mappings at 0x91ec3000, 0x9205d000,
  0x92de8000 = vxe/vxd/isp in some order -- not yet told apart.
- **Never read outside a listed region**: a raw vm_read of the gap at
  0x94501000 (guessing the kernel text) panicked iOS.  `kread` refuses
  unless the range is inside one region; KREAD_RAW bypasses that -- do not.

iOS idle (no video), `docs/research/p105-pmgr-ios-idle.txt`:
- 0x2100 = 2, 0x2104 = 1 (as Linux), **0x2108 = 0x51** (Linux 0xf0),
  0x300 = 0x0a; 0x1180 = 800f231e (bit 31 set), 0x1200/04 = 7fbc.
- PERF_STATE rewritten: rows 4..15 are iOS's own combinations.
- HPERF-NRT-CLK 0x78 = a0000013, as on Linux; unused leaf clocks have bit 31
  cleared (iOS gates them).  VDEC power (0x1030) 0x300 = off while idle.
Next: the same dump while a video plays (Photos, a clip from Camera), plus
the decoder's 0x600-0x6f0 once its mapping is known.

## iOS playing video: the capture (2026-12-23)

Finding the mappings without touching a device: `kregions 1` lists the
device mappings (top level, share 3, no resident pages); `kscan <their VAs>
0x38100000 0x3f100000` finds the IOMemoryMap objects (vtable, 00010002,
fMemory, 0, 0, 0, VA, 0, length) and the descriptors' inline ranges; a
range belongs to the map whose fMemory + 0x34 is the word four before it.
(Two panics this session came from reading device mappings picked by size
alone -- one of them assumed to be the powered display controller.  Do not.)

`vxdsnap PMGR DECODER` (tools/iosread) waits for VDEC's power state, then
dumps -- full output in `docs/research/p105-vxd-ios-playback.txt`.  While a
clip plays in Photos:

- decoder up: 0x2fe0 = a5a5a5a5 (firmware signature), MTX 0x0 = 01029821
- **0x78 HPERF-NRT-CLK = a0000013, the same as Linux**: the clock is not it
- 0x620 = 03be0041 (ours 003e0041; bits 23-25 probably the firmware's)
- MANAGED3-ish 0x38 = 90011042 (idle 90011041): the fabric sped up a step
- power states on that are off when idle and that Linux never turns on:
  **0x1034 = SCALER0 (gate 0x0d, parent HPERF-NRT)** and
  **0x1048 = HPERF-ISP (gate 0x12)**; VDEC 0x1ff and HPERF-NRT 0x3ff as ours
- MMU 0x680-0x69c set (page table 81863000), 0x6f0 MTX_DEBUG etc.

Next on Linux: `vxd-boot.py` now also powers HPERF-ISP and SCALER0
(--no-extra-ps to skip) before the core clock enable.

**Caveats on that capture.**  It fired 4.8 s after starting, while Camera
was still open, not during the Photos playback meant: the decoder was live
(signature, clocks, MMU are real decoder-on values), but HPERF-ISP (the
camera's fabric) and SCALER0 may have been the camera's.  A clean rerun
(Photos only) saw VDEC come on 0.5 s after play and go off again before the
power states were read: iOS gates VDEC between bursts within milliseconds.
A sampler that read the decoder whenever PMGR said VDEC was on hung iOS
(a read raced the gating): **never read the decoder under iOS except in a
one-shot like vxdsnap, and expect even that to be a gamble.**  vxdwatch now
reads only PMGR (always on) unless VXDWATCH_DECODER is set -- do not set it.

### Clean playback, PMGR only (vxdwatch; p105-vxd-ios-playback-pmgr.txt)

Photos playing the clip, Camera closed, 20 s sampled: only HPERF-NRT (3ff)
and VDEC (1ff, gated off and on between bursts) come on -- **SCALER0 and
HPERF-ISP stay off** (they were the camera's in the first capture; the tool
no longer powers them).  Diff of all of PMGR, Linux boot vs iOS decoding:
the decoder's power states, HPERF-NRT-CLK (a0000013) and the effective
performance row (iOS state 0x0a = row 0x2a0 = 01220001 00210122 00000021, the
same values as Linux's state 2, row 0x220) are identical.  iOS gates many
unused clocks (bit 31 clear) and domains (0x244).  The only other
differences are two globals iOS's controller writes once at start-up:
**0x2108 = 0x51 (Linux 0xf0)** and **0x1180 bit 31 (Linux clear)**.
vxd-boot.py --ios-globals sets both before the power-up.

## Step 3: the host <-> firmware protocol (first pass, 2026-12-23)

Firmware booted on Linux with tools/vxd/vxd-boot.c.  The comms area at the top
of the decoder's shared window (same layout as Imagination's MSVDX):

| Offset | Meaning | Linux after boot | iOS while decoding |
|---|---|---|---|
| 2fe0 | signature | a5a5a5a5 | a5a5a5a5 |
| 2fe4 | to-host ring: byte offset from 0x2000 << 16 \| size in words | 0400001c -> 0x2400, 0x1c words | same |
| 2fe8 / 2fec | to-host read / write index | 0 / 0 | 0 / 0 |
| 2ff0 | to-MTX ring, same encoding | 047000ff -> 0x2470, 0xff words | same |
| 2ff4 / 2ffc | to-MTX read / write index | 0 / 0 | **f / f** |
| 2ff8 | (host writes 8) | 8 | 8 |

The firmware writes 2fe4/2ff0 itself at start (they were garbage before).
The two rings abut (0x2400 + 0x1c*4 = 0x2470).

**Framing** (kext reader 0x80616760, writer 0x806168ac): word 0 = size in
bytes (byte 0) | type (byte 1) | sequence/fence (half 1, from the client's
counter at +0xa90).  The writer pads with a type-0 message to the ring's end
instead of wrapping one, waits up to 25 x 500 us for space, and fails with
0xcd.  The reader acknowledges INT_STATUS bit 14 (0x60c = 0x4000) and treats
to-host types **0xc0** (completion, carries a half at +2), **0xc5** and **0xc7**
specially.

**Host -> firmware messages** -- only one builder, 0x80613e0c, from a user
request (magic 0xabcdefab at +8, version 0x80000007 at +0, kind at +0xc):
- **0x81**, 20 bytes (kind not 2/4): +4 half flags (0x2000 | 0x4004 first time
  | 0x10 | request+0x14), +6 half = request+0x1c >> 2 (command buffer size in
  words), +8 = request+0x20 (command buffer device address), +0xc = an
  address from 0x8062823c(client+0xaac) (likely the MMU directory or a
  context buffer), +0x10 = request+0x18.
- **0x83**, 48 bytes (kind 4): the same header plus 9 more request fields.
- kind 2 goes elsewhere (0x80614034).

iOS's to-MTX index of 0xf is three 0x81 messages (5 words each).  So the
kernel side is thin: **the real decode programming is in the command buffer,
which iOS user space builds** (VideoToolbox's VXD390 decoder plugin), and the
buffer is reached through the decoder's own MMU (0x680-0x69c; iOS:
0x680 = 8, 0x684 = c000000c, 0x694 = 0x69c = 81863000).

Next: pull the user-space decoder plugin off the iPad under iOS; set up the
decoder MMU on Linux; send a trivial 0x81 and look for a 0xc0 back.

### First message round trip (tools/vxd/vxd-msg.c; p105-vxd-msg1/2.txt)

Pages for the decoder come from 0x9f600000-0x9f6fbfff: not System RAM (the
gap below simplefb), mapped uncached through /dev/mem thanks to
iomem=relaxed; STRICT_DEVMEM refuses Linux's own RAM.

**Doorbell**: after the to-MTX write index (0x2ffc), write 1 to 0x80 (kext
writer 0x806169f0).

**MMU format, confirmed by DMA**: two levels, 4 KB pages; directory entry =
table phys | 1 (VA 31:22), table entry = page phys | 1 (VA 21:12).  The
firmware takes the directory from the 0x81 message's +0xc and loads it into
bank 2 (0x69c), as iOS showed (0x694 stays the host's).  INT_STATUS bits
11:8 = MMU fault, 0x68c = fault address (iOS's handler 0x80613cf4 pauses the
MMU with 0x680 = 2, then 6).

Run 1: one 0x81 (seq 1, flags 0x2000, 0 words at VA 0x400000, +0x10 = 0),
VA 0 unmapped -> MMU fault at VA 0 (INT_STATUS 4220), replies:
`0001c010 0 08022440 0` (**0xc0 = completion of seq 1**) and
`ffffc710 0 00000200 ffffffff` (0xc7: an error/status report carrying
INT_STATUS's fault bits).

Run 2: firmware rebooted, a marked page mapped at VA 0 -> no fault; the
hardware **wrote 0x80 bytes of 0x51515151 at VA 0** (so +0x10, or a field
defaulting to 0, names a buffer it initialises); replies `0001c010 0 08022440 0`
and `0001c710 0 04000000 ffffffff` (INT_STATUS bit 26, 04004020).  After the
job the firmware leaves MMU_CTRL0 = 2.

So: rings, doorbell, MMU, completion all work from Linux.  What is still
unknown is the command buffer's contents (built by the kext region
0x80622000-0x80625xxx -- see 0x80622920 / 0x806236b0 / 0x80623a08 -- from
the user client's requests) and the meaning of +0x10 and the flags.

### Who builds the command buffer (kext, 2026-12-23)

The user client's method switch (0x80613bfc, methods 1-11) passes method 4's
request straight to the 0x81 builder: the command buffer's address and size
come from the request, so **iOS user space builds the commands** (the
VideoToolbox decoder plugin) and the kernel only forwards them.  The big kext
region 0x80622000-0x80625xxx is session setup, not a command emitter:
0x806229f0 allocates a session's decoder buffers (two 4 KB, 1 MB, two
0x18000 picture slots, 128 small ones) through 0x80622920 (decoder-visible
allocation); 0x8062294c is a tagged kmalloc (0xabcdef00), 0x8062299c a
register poll.  Next: pull the user-space plugin off iOS.

### Correction: the kernel builds the command buffer (2026-12-23, later)

The user-side library is `AppleVXD390Framework` (iOS 8.4.1 dyld shared
cache, image at 0x2661f000, __text 0x2661fd90-0x2662f3ac; only its 8 exports
are named).  The cache was copied to `build/ios841/dyld_shared_cache_armv7`
(its writable __DATA mapping, file 0x108bc000-0x13184000, reads differently
over time on the device; code is unaffected).  Disassembler for cache code:
`tools/iosread/cdis.py CACHE LO HI [SYMS]`.  H.264 goes through
`/System/Library/VideoDecoders/H264H4.videodecoder` (also in the cache) into
the framework.

The framework's kernel calls (IOConnectCallStructMethod): selector 0
(0xc0 in, 0x48 out), 1 (4 in), **2 = DecodeFrame (0x86c in, 0x41c out;
"kAppleVXD393DecodeFrameFig")**, 3 (8), 4 (4), 7 (open), 9 (4).  The user
client's real method table is at kernelcache file offset 0x5ea8f0 (20-byte
IOExternalMethodDispatch: fn, scalarIn, structIn, scalarOut, structOut);
selector 2 -> 0x80615abc -> 0x806160a0, which hands the 0x86c structure to a
per-session decoder object ([session+0x8c], made by 0x80621c00, vtable
0x80632a98); its +0xc method enters **0x8061b404, the frame builder**.  So
the earlier "user space builds the commands" was wrong: user space parses
the bitstream into a 0x86c-byte picture/slice description, and the kext
turns that into the command buffer.  (0x80613bdc's switch is an internal
command gate, not the method table; its case 3 is the 0x81 sender.)

**Command-stream encoders** (kext):

| fn | emits |
|---|---|
| 0x806172bc | register write: header `0x1NNN_RRRR` (`0x10010000 \| reg & 0xffff`, NNN = count) then the value; a write to the next register in sequence adds 0x10000 to the open header instead of starting a new one |
| 0x80617250 | one raw word |
| 0x80617240 / 0x80617278 | open a block `0x50000000 \| x` / close it: header += (words << 16) - 0x10000 |
| 0x8061721c | `0xa0000000 \| x`, then a word (two-word command) |
| 0x806171f4 | `0xe0000000 \| a \| b`, then a word |
| 0x806172a8 / 0x80617294 | start / finish a stream on a buffer (cursor at +0x54) |
| 0x806171b4 | a side-buffer entry: {tag, size, 0xabcdefab} + payload |

Register ids are `0x0480_xxxx`; seen so far (0x80623024-0x806247b8):
0x8ec-0x90c, 0x92c, 0x930, 0x93c, 0x940, 0xe00-0xe10, 0x80c, 0xa00-0xa18.

Next: walk 0x8061b404 for the whole frame sequence and the 0x86c layout --
or run it under unicorn (the kext's own code with a synthesized 0x86c
input) to get real command buffers; then the framework side for how the
0x86c structure is filled from SPS/PPS/slice headers.

## First decoded frames: bit-exact H.264 on Linux (2026-12-23, evening)

**The VXD390 decodes H.264 under Linux, bit-exact.**  A 176x144 3-frame
baseline clip (I, P, P) decodes on the hardware and matches ffmpeg's decode
byte for byte (25344 luma + 12672 chroma bytes per frame, all three frames).
Each frame takes about 0.23 ms from the doorbell to the completion message.
The command buffers come from iOS's own kext code, run under emulation.  No
part of iOS ships to the device; only the generated command words and
tables do, in a test image.

### Pipeline

1. `tools/vxd/vxdemu.py STREAM.h264 OUT.pkl` runs the 12H321 kernelcache's
   H.264 frame builder under unicorn (with NEON enabled; the stubs and the
   buffer allocator `0x80622920` are hooked).  Its sequence:
   - constructor `0x80621c00(obj, session, W, H, 0)`
   - `+0x30` (init)
   - `+0x1c(obj, i, 0x10000)` for picture buffers 0-15 and the
     compressed-input slot 0x80
   - SPS+PPS as 4-byte-length NALs through `+0x8(obj, data, len | 4 << 24)`
   - each frame (with its SEI) through
     `+0xc(obj, data, len, id, output buffer, aux buffer)`.  The data sits in
     slot 0x80's buffer.

   The kext writes `[obj+8]` as the output buffer for the new DPB slot (table
   `ctx+0x5c`, at `0x8061af76`) and `[obj+0xc]` into `ctx+0x15c`.  With both
   left at 0, every picture lands in buffer 0.  Each submit (`0x8061638c`) is
   pickled with a snapshot of the device memory.
2. `tools/vxd/vxdcmd.py OUT.pkl REQ_DVA N` decodes a submit's command stream.
3. `tools/vxd/vxdprep.py OUT.pkl DIR` writes one image per submit plus a plan
   for vxd-replay.
4. `tools/vxd/vxd-replay.c PLAN OUTPREFIX` (run after `vxd-boot`; `vxd-test.sh`
   runs the whole chain) does the following:
   - copies each image to 0x9fb00000 (unclaimed RAM above simplefb, `iomem=relaxed`)
   - maps it at device VA 0x10000000 through two-level tables in 0x9f600000
   - sends INIT once
   - sends one 0x81 job per frame, with decoded pictures kept across jobs
   - saves each output.

### What was missing: the INIT message

Before any job, iOS's loader (`0x80616ddc`, after the a5a5a5a5 signature)
sends a type-0x80 message (`0x80616eb0`):

    00008014  <dva of a 1 MB buffer>  <dva of a 256 KB buffer>  00400100  0

The last word is `0x100 | (256K >> 12) << 16`.  Both buffers are mapped
through the bank-0 directory (`0x694`; iOS writes it at `0x80616f6a`).

Without INIT, every job returns at once with a completion and status
`04000000`, and nothing runs.  With INIT, the firmware fills the 1 MB buffer
with 0x51cec0de and the 256 KB one with 0x51515151.  Jobs then decode for
real.  The work buffers here are at device VA 0x00800000 (physical
0x9fe00000) and 0x00c00000 (physical 0x9f640000).  RAM from 0x9ff00000 up
holds leftover boot data; avoid it.

### The job message, now understood

    0x81 msg: 00xx8114 | flags | cmd words << 16 | cmd dva | page directory | mode

- **flags:**
  - `0x10 | 1`, plus `0x4004` on the session's first job (iOS uses `0x2000`
    afterwards).
  - `0x4000` makes the firmware send a completion `0xc0`
    (`0001c00c <last MB index> <status>`).  Without it, later jobs complete
    silently.
- **mode:** the H.264 operating mode, built at `0x80624f0e`:
  - `0x10210000`, or `0x10010000 | v << 20` with v = `[ctx+0x44c]`
  - `| bit 13` from `[ctx+0x4a4]`
  - `| (byte 6 of [ctx+0x348] << 8) & 0x3000`

  It is **not an address**: the earlier "0x10211000 = buf#12+0xf000" label
  was a coincidence.  The firmware uses the message's copy.  The copy in
  block 0x1000 has no effect.

  Bit sweep on frame 0 (message copy):

  | Bit | Effect when changed |
  |---|---|
  | 12, 14, 17, 18, 19 | no decode; completion status `68e644d5`, plus `20000000` |
  | 16 | no reply at all |
  | 28 cleared | rows at a fixed 384-byte stride |
  | 0-11, 13, 15, 20-27, 29-31 | none (with bit 28 set) |

  The MSVDX command-register definitions (Intel's MIT-licensed
  `msvdx_cmds_io2.h`, ipvr-vaapi-driver) explain this.  In OPERATING_MODE:

  | Bits | Field |
  |---|---|
  | 28 | USE_EXT_ROW_STRIDE |
  | 27 | CHROMA_INTERLEAVED |
  | 26:24 | ROW_STRIDE (index; 0 = 384) |
  | 21:20 | CODEC_PROFILE |
  | 18:16 | CODEC_MODE |
  | 14:13 | ASYNC_MODE |
  | 12 | CHROMA_FORMAT |

  Bit 28 is not tiling.  With it set, the stride comes from
  EXTENDED_ROW_STRIDE at command offset 0x40: EXT_ROW_STRIDE, bits 15:6, in
  bytes.  The 0x40 layout comes from a summary of the header, unverified;
  the behaviour below confirms it.
- **Picture size and caching:** In block 0x1000, the low digits are
  DISPLAY/CODED_PICTURE_SIZE ((h-1) << 12 | (w-1)).  Next come the luma and
  chroma bases, AUX_MSB at 0x14 and INTRA_BUFFER at 0x18 (the 512K buffer).
  `0x00048004` is MC_CACHE_CONFIGURATION at 0x1c (REF_OFFSET 0x48,
  ROW_OFFSET 4, constants set at `0x80623b0a`), not a stride.
- **Block 0x103c x2** writes offsets 0x3c (alternative output/rotation, 0)
  and **0x40 = EXTENDED_ROW_STRIDE**.  The kext loads the 0x40 value from the
  output picture's descriptor +0x24 (or record +0x28), with the low 6 bits
  cleared.  So **descriptor +0x24 is the picture's bytes-per-row**.  The
  emulator first put an address there (0x101bf800), and `& 0xffc0` turned
  that into the mysterious 0xf800 stride.
- **completion:** word 1 is the last macroblock index decoded: 0x62 = 98 for
  11x9 macroblocks.  A run that faulted reported 0x16, the MMU fault
  address was in `0x68c`, and `INT_STATUS` bit 11 was set.

### Picture layout

With descriptor +0x24 = stride, the kext's own layout is used as is.  Each
picture buffer holds luma at +0 and chroma at +stride x align16(height), both
at the stride, and the mode stays iOS's `0x10211000`.  The emulator lays the
buffers out that way: `VXD_STRIDE` (a multiple of 64), `VXD_NPIC`.  An
earlier workaround (bit 28 clear, fixed 384 stride, chroma moved) is kept in
vxdprep behind `VXD_RELOCATE=1`.  It cannot work above 384 wide: the rows
overlap, and the decoder reads its reconstructed rows back, so the whole
picture comes out corrupt.

### Results (`tools/vxd/vxd-test.sh CLIP W H STRIDE NPIC`)

All bit-exact against ffmpeg, every frame:

| Clip | Profile | Size | Stride | Frames | ms/frame |
|---|---|---|---|---|---|
| t | baseline (CAVLC) | 176x144 | 256 | I P P | 0.23 |
| m320 | main (CABAC) | 320x240 | 320 | I P P P P | 0.48 |
| b640 | baseline | 640x360 | 640 | I P P | 1.15 |

That's about 800 macroblocks per ms.  A 1280x720 frame (3600 macroblocks)
should take about 4.5 ms.  The 3 MB test pool limits the picture count:
16 pictures of 176x144 already overflow it, and vxd-replay now refuses
oversized images.

### Frame command stream (H.264, P frame)

```
90000000 00000009 <buf 4K> 0 0000080a 0 0 0     prologue
e0000410 <buf>                                  load 0x410 bytes of VLC tables (CAVLC) from a 4K buffer
REG 08ec x22                                    default table (0x806311c8)
b0000001 <n>  <bits>
a0000000|bits <bitstream dva>                   slice data (in slot 0x80's buffer)
REG 080c, REG 0a00 x5, REG 0a18                 slice/picture parameters
BLK 0810, BLK 0ad8 x7 (... + a 0x7000 work buffer), BLK 0700 x56 (scaling lists, flat = 0x10)
BLK 0b3c                                        ffffff00 / ffffff01
BLK 1100 x2n                                    reference pictures (luma, chroma) per DPB slot; deadbeef = empty slot
BLK 1000 x10: display size, coded size ((h-1)<<12 | (w-1)), mode, luma, chroma, 0,
              <512K buffer>, 00048004, 0, 00000055
BLK 1400, BLK 103c x2 (0, side area)
60000000 0                                      end
```

### Next

- A kernel driver, or a user-space decoder for mini-aa, would do the following:
  - own the buffers and page tables
  - boot the firmware
  - send INIT
  - build these command streams itself, from SPS/PPS/slice headers, instead
    of the emulator.  The block list above plus the emulator as an oracle
    (any stream in, the exact words out) makes that a checkable job.
- Larger frames, needed for mini-aa's 800x480 / 1280x720 H.264, need more
  RAM than the unclaimed windows.  Options: a reserved region (`memmap=`,
  needs a reboot) or a driver that allocates.  Also more than one 4 MB
  page table.
- B-frames and interlaced streams are untested; Android Auto streams are
  baseline/main without B-frames.

## The Linux driver: apple-vxd (2026-12-23, night)

**FFmpeg's `h264_v4l2m2m` decodes on the VXD390 through a V4L2 driver,
bit-exact.** All 12 test clips match FFmpeg's own decoder byte for byte:
baseline, CABAC, 4 slices, B-frames, a B-pyramid with MMCO, 6 references,
8x8 transform with custom scaling matrices, weighted prediction, and 720p.
No iOS code runs anywhere. The host side is our own:

| File | What |
|------|------|
| `tools/vxd/h264hdr.py`, `h264fe.py`, `vxdbuild.py` | Python model: header parser, POC/DPB/reference lists, command builder |
| `patches/files/drivers/media/platform/apple/apple-vxd-h264.c` | the same, in C, for the kernel (also builds in userspace) |
| `.../apple-vxd-drv.c` | the hardware and V4L2 side |
| `scripts/extract-vxd-firmware.py` | `apple/vxd390.fw`, format 2 |

Format 2 of the firmware file adds two tables that every slice needs: the
0x410-byte VLC table (the stream's `e0000410` command loads it) and the
values of registers 0x08ec..0x0940. Both are Apple's, so they come from the
kernelcache like the firmware and are not in this repository.

Checks, from strongest to weakest evidence:
- On the iPad, `tools/vxd/vxd-avtest.c` decodes each clip through
  `h264_v4l2m2m`, and the output is compared with FFmpeg's `h264`.
- `tools/vxd/vxdc-test.sh` checks the C code against the Python model: every
  word of every slice's stream, plus the output order (12 clips, 546 slices).
- The scratch `testbuild.py` checks the Python builder against iOS's own
  streams: 66/66 slices, word for word.

### The driver

- **Power:** two `apple,s5l8940x-pmgr-clk-gate` nodes.
  - HPERF-NRT, whose `post-up` replays the bridge list.
  - VDEC, under NRT.
  - Both are on while a file handle is open.
- **Boot:** the sequence from "How AppleVXD390 boots the MTX". The firmware
  is loaded at the first open, so the driver works built in, before the
  root filesystem is mounted.
- **MMU:** page tables in coherent memory, mapped as follows.

  | Device address | Mapping |
  |----------------|---------|
  | 0 | a scratch page (the firmware writes there) |
  | 0x00800000, 0x00c00000 | INIT's work buffers |
  | 0x10000000 | intra buffer, context pages, command page |
  | from 0x10100000 | vb2 buffers (gen_pool), each followed by a guard page |

  There is no TLB flush from the host: the DECODE message's flag 0x10 and
  its page-directory word make the firmware invalidate at every job (as in
  Intel's MSVDX driver). The kext's only other 0x680 writes are in its MMU
  fault handler: 2 (pause), read the fault from 0x68c, 6 (resume), then clear
  0x60c bits 0xf00.
- **Jobs:** one DECODE per slice, sent through the ring with the kext's
  padding wrap. IRQ 50 works (AIC edge); polling is the fallback.
- **Errors:** a 16-byte reply, a timeout or an MMU fault reboots the MTX
  before the next job. The picture is returned with V4L2_BUF_FLAG_ERROR. A
  corrupted clip gave 21 errors, 21 recoveries and no hang, and a clean
  decode right after was still bit-exact.
- **V4L2:** a stateful decoder (`dev-decoder.rst`).
  - OUTPUT: H264. Each buffer holds whole NAL units, and the end of a buffer
    ends an access unit, so a picture is output without waiting for the
    next one.
  - CAPTURE: NV12 in one plane, height aligned to 16, stride aligned to 64.
    The crop is given by the compose selection.
  - CAPTURE buffers are the picture buffers, with no copy. The CAPTURE queue
    is MMAP only, because a buffer requeued while its picture is still a
    reference must keep its memory; the decoder does not reuse it until the
    picture leaves the DPB.
  - Output order follows the VUI `max_num_reorder_frames`. It is 0 for POC
    type 2 or baseline; otherwise the DPB size is used.
    `apple_vxd.low_delay=1` forces decode order (Android Auto has no
    B-frames).

### Things found on the way

- **The bitstream address must be word-aligned.** The engine drops the low
  two bits of the `a0000000` address. The Python harness always 4-aligned
  its NALs, so this only showed with FFmpeg's buffers: the first unaligned
  slice decoded as flat grey. The builder now starts at the word below and
  adds 8 bits per byte of misalignment to the bit offset.
- **SOURCE_CHANGE race with FFmpeg.** FFmpeg streams CAPTURE on with the
  format G_FMT gives, and reads the event later. Then it may tear CAPTURE
  down and set it up again, which drops the IDR the driver has meanwhile
  decoded into the old buffers. That cost one frame and corrupted the
  pictures after it. After SOURCE_CHANGE the driver now waits for CAPTURE
  STREAMON and for the client to have dequeued the event, re-checking every
  2 ms (or proceeding after 1 s).
- **Latency:** `h264_v4l2m2m` does not wait for the picture a packet
  produces, so a plain send/receive loop gets every frame one packet late.
  Retrying the receive gives the frame 3 ms after the packet at 640x352 and
  9 ms at 720p; mini-aa does that.

### Speed (iPad mini, decode only, `vxd-avtest CLIP DECODER -`)

| Clip | VXD390 | FFmpeg `h264` (2 threads) |
|------|--------|---------------------------|
| 1280x720, 30 frames | 124 fps, 0.04 s user CPU | 41 fps, 0.76 s user CPU |
| 640x352, 4 slices, 60 frames | 222 fps | 206 fps |

The 0.2 s of system time per run is setup: the firmware upload, plus
FFmpeg allocating its CAPTURE buffers twice.

### Using it

- **Kernel image:** `CONFIG_VIDEO_APPLE_VXD=y`. The DT nodes are in
  `dts/p105ap.dts`. `./cascadia a5 firmware` writes
  `build/firmware/apple/vxd390.fw`, and the overlay installs it.
- **On a running kernel without them:** `tools/vxd/kmod` builds
  `apple-vxd.ko` and `vxd-dt.ko`, which adds the nodes with an
  of_changeset. Run `make modules_prepare` once, then build in the
  container:

  ```
  make -C build/linux ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
      KBUILD_MODPOST_WARN=1 M=/cascadia/tools/vxd/kmod modules
  ```

  `v4l2-mem2mem.ko` comes from `M=drivers/media/v4l2-core`. On the iPad:
  `insmod v4l2-mem2mem.ko; insmod vxd-dt.ko; insmod apple-vxd.ko`. The
  device is `/dev/video2`. `/sys/bus/platform/devices/38100000.video-decoder/stats`
  counts errors and recoveries.
- **mini-aa** (`src/av_output.c`) opens `h264_v4l2m2m` with the stream size
  it asked the phone for, and falls back to FFmpeg's decoder. It uploads
  NV12 with `SDL_UpdateNVTexture`. `MINIAA_DECODER=sw|hw` forces one.

Limits: progressive streams only (field pictures and MBAFF are refused), up
to 1920x1088, 8-bit 4:2:0.
