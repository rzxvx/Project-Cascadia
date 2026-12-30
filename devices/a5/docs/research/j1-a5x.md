# J1 (iPad3,1, Apple A5X) — the mini's drivers on the iPad 3 (2026-10-24)

The iPad 3 Wi-Fi (iPad3,1, board J1AP, S5L8945X) runs Linux 6.12 from RAM
with this repository's drivers: the gadget console and network over the
30-pin cable, SSH, the framebuffer iBoot left, multi-touch, Wi-Fi,
Bluetooth, the speaker, the built-in microphone, and the GPU (2D engine,
KMS and OpenGL through Mesa). iOS 9.3.5 stays on the NAND and is what
starts it. `dts/j1ap.dts` is the tree it boots with. These are the
differences from the mini measured on one iPad. Issue #22 asked about
this machine.

## What carries over unchanged

The A5X is the A5's two Cortex-A9s with a bigger GPU and memory, and most of
arm-io is where the mini has it: AIC `aic,1` at `0x0f200000`, UART0 at
`0x02500000` (IRQ 21), DWC2 at `0x06100000` (IRQ 11, 14 endpoints, fifo
`0x820`), the OTG PHY at `0x06000000`, PMGR at `0x0f100000`, the watchdog
tick at `0x0f103020` (IRQ 4), the PL310 at `0x3e000000`, and GPIO at
`0x0fa00000` (`gpio,s5l8945x`, IRQ 119, 28 ports of 8). The AIC, gadget,
PHY, tick, GPIO, I2C and SPI drivers bind as they are, by their s5l8940x
compatibles. UART0 is in the tree but disabled: the 30-pin cable does not
carry it, so it has not been tried.

## Boot chain

The same method as the mini's (a signature-patched iBSS, a plaintext iBEC,
then a loader and the kernel), with iOS 9.3.5 (13G36) images and the public
iPad3,1 13G36 keys. Here it starts from a jailbroken iOS with kloader rather
than from checkm8: kloader puts the patched iBSS in RAM, iBSS waits on USB,
and the host sends iBEC, `setenv loadaddr 0x80000000`, the loader with the
zImage and DTB behind it, and `go`.

What does not carry over from the mini's chain:

- **Link addresses.** iBSS is at `0x34000000` (SRAM). iBEC and iBoot are
  linked at `0xBFF00000`, 1 MiB under the end of a 1 GiB window from
  `0x80000000`; the mini's 512 MiB iBEC is at `0x9FF00000`.
- **iBoot-2817, not 2261.** Both images are iBoot-2817.60.2, so the mini's
  auto-go offsets do not apply. `iBoot32Patcher` finds `verify_shsh` in both
  (iBSS file offset `0x66fe`, iBEC `0x1a08c`).
- **`go` is not a raw jump.** iBoot-2817's `go` bounds-checks `[0x80000000,
  0x83f00000)`, parses an IMG3 there and only then calls the jump helper
  (`0xbff1d89c`), which quiesces the machine and `blx`es the parsed entry. A
  raw loader fails the parse and `go` returns. Eight bytes at iBEC file
  offset `0x119e` (the parser call) become a store of `0x80000000` into the
  entry slot and a branch to the existing jump path. The helper still
  `blx`es the entry, so it must be ARM, not Thumb. Its teardown calls
  before the `blx` (28 bytes at file `0x1d8b0`, USB and the panel) are
  NOPs, so iBoot's scanout is still live for the early console. The
  kernel brings up its own USB gadget (`console=ttyGS0`).
- **The loader** (ARM, at `0x80000000`) stops the watchdog through iBoot's
  mapping (`0x0F103020`; the physical `0x3F103020` is the wrong address while
  the MMU is on), cleans L1 and the PL310, turns the MMU off and enters the
  uncompressed kernel `Image` at `0x80008000` with `r0=0`, `r1=~0` and `r2` =
  the DTB, which it first copies to `0x84000000`, clear of the kernel's BSS.
  It also sets the Cortex-A9 errata bits 743622 and 751472, which the kernel
  only sets after `paging_init` has done the page-table writes they guard.
  A header before the Image (`J1IM`, the DTB's offset and size) says where
  the DTB is. No decompressor runs: an earlier loader entered the zImage and
  had to patch four sites in the decompressor (its `cache_on` MMU enable
  never returned on this board), at offsets that held for one compiler only.
- **The early console.** `earlycon=j1fb`
  (`arch/arm/mach-apple/j1_earlyfb.c`) draws the boot log on iBoot's
  scanout with an 8x8 font at scale 2, putting its section mappings back
  while `prepare_page_table` and `devicemaps_init` clear them. It draws
  portrait (home button at the bottom) and stops once simplefb registers;
  from there fbcon has the panel (`console=tty0 fbcon=rotate:1`), with a
  penguin per core and the log in TER16x32 if the kernel has the font.
  It used to be required: without it the kernel hung before the gadget,
  with a blank screen. Keeping the console registered and taking its parts
  away: a do-nothing console, the section mappings alone, and a cheap one
  (a block per message) all hung; 2 ms of delay per message got past it.
  The block count put the hang between `smp_prepare_cpus()` and the first
  early initcall, where `workqueue_init()` makes kernel threads -- before
  `aic1_timer_init` (an early_initcall) registers the first clockevent.
  There, `kthread_bind()` -> `wait_task_inactive()` sleeps one tick on an
  hrtimer when the new thread was preempted before it slept, and with no
  clockevent that sleep never ends. How slow the console is changes the
  scheduling, and with it whether the boot reaches that sleep.

  Confirmed on the device (2026-11-07). The test used the console that
  draws a block per message, which always hung, with the early timer start
  turned off and a mark drawn on each side of that sleep:
  - With the sleep unchanged, the boot stopped after the first mark of the
    first sleep, and the second mark never appeared.
  - With the sleep replaced by a `yield()`, the boot went on to `/init`.
    The kernel reported 17011 passes through that wait before
    `late_initcall`.

  `kernel_init()` now starts the AIC timer right after the AIC is re-armed
  (in `patches/tree/0001`, `init/main.c`), and the J1 boots with no early
  console.

## Memory

1 GiB (`hw.memsize` 1034944512); the ADT's memory node is zero. The DTS
starts RAM at `0x80200000`: with the no-map CPU reset page at `0x80000000`
inside the memory node, it became memblock region 0, and
`prepare_page_table` clears every kernel mapping past the end of region 0,
the running kernel's included.

iBoot's scanout is at `0xbdb00000`, 2048 x 1536 x 4 (pitch 8192, 12 MiB),
found by searching RAM from the loader; the ADT's framebuffer values are
zero. The memory node stops below it, and `simple-framebuffer` uses it as
is. The mini's framebuffer `memblock_remove` (`0x9f600000`) is ordinary RAM
here and costs about 1 MiB; it was left alone, and the J1 boots with it
in place.

## PMGR: 44-byte device-clocks entries

The pmgr node's `device-clocks` entries are 44 bytes on the A5X (a 28-byte
header and a 16-byte name), not the A5's 36. At +0x0c is the power-state
index (register PMGR + `0x1000` + index x 4), at +0x10 the clock-register
index. A gate id is therefore not a register as it is on the mini:

| device | gate id | power state | |
|---|---|---|---|
| SPI1 (touch) | 68 | index `0x41` → `0x3f101104` | `0x200` off, `0x2ff` after `(v & ~0x10f) \| 0xf` |
| FMI0 / FMI1 (NAND) | `0x3b`..`0x3e` | `0x3f1010e0`..`0x3f1010ec` | all `0x2ff` as iBoot leaves them |

The mini's SPI1 register, `0x3f1010e8`, is a NAND controller's here. With
SPI1 off every SPI read returned one repeated junk byte.

## PMU: D1974

`pmu,d1974` at I2C0 `0x3c` (I2C0 is IRQ 18). It takes the same 8-bit
register addresses as the D1946. It binds as `apple,pmu-d1974`, which
`apple-pmu-i2c.c` treats as a D1946 with its GPIO configuration registers at
`0x64 + n` instead of `0x61 + n` (below), and without
`system-power-controller` (the D1946's power-off is not checked against this
chip).

- LDO index 0 (touch, `function-power_ldo 0x200`): enable `0x23` bit `0x20`,
  voltage `0x31` (2.50–3.00 V), from AppleD1974PMU's LDO table.
- PMU GPIO *n* is configured at `0x64 + n` (the D1946's is `0x61 + n`).
- Backlight: an 11-bit DAC at `0xd3` (bits 10:3) and `0xd4` (bits 2:0), the
  string enable at `0xd5` (`0x3f` lit). The mini's `0xd0`/`0xd1` are
  something else on this chip. `wled@d3` in the DTS binds `apple-pmu-wled`
  with `apple,enable-reg = <0xd5>`; iOS leaves it at 1669 of 2047.
- Input-current limit: `0x3e`. iBEC leaves it at `0x02`, about 100 mA, and
  the battery drains under Linux even on a charger. `0x4a` is 1000 mA: at
  idle that turned about -190 mA into about +210 mA. It is written by hand
  from userspace for now; there is no charger driver.

## CPUs

CPU0's MPIDR is `0x80000900`: cluster 9, not the mini's `0xa`. With the
mini's `0xa00`/`0xa01` in the cpu nodes Linux found no node for the boot
CPU, fell back to one possible CPU, and CPU1 could not even be onlined.
With `0x900`/`0x901` the mini's `platsmp.c` starts CPU1 unchanged (core
mask 2 to PMGR `+0x1214`/`+0x1220`, the trampoline in the reset page at
`0x80000000`), and its power-down idle works the same: about 2 cycles a
second at idle, none lost. Tested with both cores busy, Wi-Fi bring-up and
scans under that load.

## Battery

The gauge is the mini's bq27540 on HDQ through UART5 (`0x32a00000`, pin 196
in peripheral mode), and the mini's driver reads it. The difference: J1's
iBoot sets UART5's registers up but leaves its power state off
(`0x3f101128`, PMGR power-state index `0x4a`, reads `0x200`), so every read
returned nothing. The DTS gives the gauge a `uart5-ps` clock gate on that
register, which the driver turns on when it has one. Design capacity
11560 mAh.

## Touch

`multi-touch,j1` on SPI1 (IRQ 29), a plain Z2 bootloader
(`AppleMultitouchZ2SPI`, personality `Z2F13,3`), not the mini's N1. GPIOs
are (port << 8) | pin: reset `0x1407` = 167, `enable_cs` `0x907` = 79, ATTN
57, `enable_download` `0x1406` = 166.

What it took, against iOS's own byte trace of the bootload (`mtlog`, which
works on 13G36 unchanged):

1. SPI1 powered at `0x3f101104` (above).
2. `enable_download` driven around reset and held through the bootload,
   **active-low**: driven high or left alone, the chip never enters HBPP.
   This is the `download-gpios` property and `HXT_IOC_SET_DL`, in a separate
   PR for `apple-z2.c`.
3. The 32 kHz clock: PMU GPIO 0 (`0x64`) in iOS's mode, `0x51` (bits 7:5 =
   `010`), not driven high. As a high output the bootload completes and the
   firmware never answers after EXECUTE.

Then calibration (to `0x1000c000`) before firmware, as iOS 9 does; a `1f 01`
status of `4969` is normal. With the scan started (`bf 9f 0b 0b 02`, `af
00`), `HXT_IOC_READY` hands the chip to the driver and touches arrive on
`/dev/input/event0`. The panel is 14745 x 19660 (0.01 mm, the J1's 8-byte
`d9` report). The J1 boot tool is not part of this change.

## Wi-Fi

A BCM4330 B2 on HSIC port 2 of a second USB complex (`usb1-complex`,
`0x3f109000`; its EHCI at `0x36c00000`, IRQ 162), not on the mini's EHCI.
iBoot leaves that complex off. The PHY driver
(`apple,s5l8945x-usb1-phy` in `phy-apple-s5l-usb.c`) powers it at boot the
way iOS's setPower(1) does, and EHCI waits for it; `wlan0` is up about 7 s
into the boot. The sequence, first worked out by hand:

1. PMGR: USB1-REG `0x3f1010b4` (the PHY's parent; without it the PHY reads
   bus junk) and USB1-EHCI `0x3f1010a4`, `0x20f` → `0x2ff`.
2. USB_CTL `0x3f109000` = `0x84` (HSIC on, no auto gating).
3. The PHY at `0x36800000`, as iOS's setPower(1) does it: +`0x08` |= `0x3f`,
   +`0x60` = `0x2e0`, +`0x00` = `0x0f`, +`0x04` = `0x11`, +`0x40` = `0x349`,
   +`0x44` = `0x733`, 20 µs, +`0x08` &= ~`0x02`, 1 ms, +`0x08` &= ~`0x08`.
4. REG_ON, PMU GPIO 3 (`0x67` = `0x0b`; the DTS's `wlan_reg_on`).

EHCI +`0xb0` = `0x2` (an HSIC port mask) was part of the hand bring-up and
is not needed: with it at 0 the chip enumerates and its firmware loads the
same.

The boot ROM then enumerates as `0a5c:bd19`. The firmware is iOS's
`4330b2/mike.trx` with its NVRAM (`mike.txt`) and a `macaddr=` appended,
as for the mini. Unlike the mini's 4334, after DL_GO the 4330 keeps the
boot ROM's connection and answers DL_GETVER with `0xa123` on it within a
second; the bus reset brcmfmac does for the 4334 loses it (-71 from then
on). The brcmfmac change is a separate PR. With it, wlan0 scans 2.4 and
5 GHz and joins WPA2.

## Bluetooth

The BCM4330's Bluetooth half, on UART3 (`0x32800000`, IRQ 24, clock gate 75:
power state `0x3f101120`), not the mini's UART1. From the ADT
(`uart3/bluetooth`, "bluetooth,n88", 3 Mbaud):

| Property | Value | Meaning |
|---|---|---|
| uart3 `function-tx` | GPIO `0x0a06` | pin 86; RX 87, RTS 88, CTS 89 |
| uart3 `function-rts` | GPIO `0x0b00` | pin 88 |
| `function-bt_reset` | PMU (`pmu,d1974`), GPIO 2 | REG_ON, config register `0x64 + 2` |
| `function-bt_wake` | SoC GPIO `0x0501` | pin 41 |

The mini's five steps (`p105-bluetooth.md`) carry over. The patchram is
iOS 9.3.5's `/usr/sbin/BlueTool` image "BCM4330B1 37.4 MHz Class 1.5 Olympic
Mike Module" (67030 bytes, sha256 `a88eee64…`; Mike is the J1's module, as
in `wifi/4330b2/mike.trx`), which `extract-bt-firmware.py` cuts out
unchanged and btbcm loads as `brcm/BCM4330B1.hcd`. REG_ON is a GPIO through
`apple-pmu-i2c.c`'s gpiochip, which now knows the D1974's base. With
Apple's patchram the chip reports `43:30:43:30:1F:AC`, the 4330's version of
the 4334's placeholder, and btbcm treats both as one. The UART runs at
1.5 Mbaud for the same reason as the mini's.

Tested: hci0 comes up at boot (chip id 62, build 1367 after the patch),
and a 12 s passive LE scan heard 251 reports from 12 advertisers.

## Audio

The speaker plays and the built-in microphone records: I2S0 carries 16-bit
stereo to and from a Cirrus CS42L63 codec on I2C0 (`0x4a`), and the codec's
line out 2 drives the speaker through an external amplifier. `s5l-audio.c`
has an S5L8945X variant for the SoC side. `cs42l63.c` is the iPad 2's
driver too (#40): iOS 9.3.5's writes on the J1 are the same as iOS 8.4.1's
on the K93 wherever both boards use them, capture included, so the tree
alone says what the J1 has.

The SoC side is not the mini's. The mini sends audio through the MCA; here
it goes through the older I2S0 block at `0x34190000`, fed by CDMA channel
`0x1f`, request 1 (the ADT's `i2s0` `dma-channels`), into the FIFO at
I2S0 + `0x10`. I2S0 is the clock master. What was measured:

| What | Value | Note |
|---|---|---|
| Power states | AUDIO `0x3f1010b8`, I2S0 `0x3f1010bc` | I2S0 is a child of AUDIO in the DT. Otherwise AUDIO is switched off with the unused clocks |
| NCO reference | 342 MHz | Not the A5's 24 MHz: with 24 MHz the port ran 14–17 times too fast. NCO *n* is at PMGR + `0x130` + 16*n* |
| Bit clock | NCO 0 = 32 fs | 1.536 MHz at 48 kHz drained 95,935 words/s |
| MCS + `0x10` + 4*i* | NCO selector for lane *i* | Reset values 0..4. Lane 0 must stay 0; 1–3 stop I2S0 |
| MCLK | CLKCON `0x181`: nclk / 4 | Not from the NCO. 6 MHz if nclk is 24 MHz, as iOS's choice of divider implies; not measured. The codec needs it before it powers up |
| i2s-switch (`0x3fa01000`) | reg 0 = `0x44`, reg 12 (+`0x30`) = 1 | reg 12 enables pin group 0's MCK. Without it there is no MCLK |
| Pads | 115 MCK, 116 LRCK, 117 BCLK, 118 DOUT | |
| TXCOM | `0x01feca06` run, `0x01feca04` idle | BCLK and LRCK run only while TXCOM is not 0. The FIFO drops words while it is 0 |
| FIFO level | STATUS bits 7–12 | Depth 32 |

Between streams, the driver keeps the port at the idle TXCOM value while
the codec has MCLK. If the port stops instead (TXCOM 0), the bit and frame
clocks stop under the codec, and you hear a tick at the end of each stream.
A stream that starts within the codec's power-down delay finds the port
running and leaves it as it is. Only a change of rate configures it again.
With the headset switch in the tree the codec stays powered, so it always
has MCLK and the port's clocks run as long as Linux does.

The CS42L63 is Apple's part and has no public datasheet. Its ID registers
read `42 a6 3x` (revision `b0` on this iPad). Its volume coding and rate
codes are the CS42L73's; its register map is not. The driver writes the
register sequences that iOS's codec driver writes, recorded by running it
in an emulator: iOS 8.4.1's on the iPad 2, which are the same writes as
iOS 9.3.5's here wherever both boards use them (power-up, power-down, the
speaker, the headphones and the mics), but for two registers in the
headset block's power-down: 9.3.5 updates `0x79` (mask `0xe0`) and `0x7a`
(mask `0xfb`) where 8.4.1 writes them whole. The J1's were first played
back by hand on the device. The meaning of most registers is not known.

- Power-up and power-down set bit 7 of `0x62` when they finish (it clears
  when read). Power-up does not finish without MCLK.
- Line out 2's volume is `0x21`/`0x22`: `0x40` mutes, and `0x41`..`0x7f` is
  −76 dB to −1 dB (2 dB steps to −50 dB, then 1 dB steps). iOS goes no
  higher than `0x7f`. The "Speaker Playback Volume" control maps 0..62 onto
  this range.
- GPIO 75 high turns the speaker amplifier on. The ADT's flag reads like an
  active-low mute, but the tone is heard only with 75 high. The driver
  turns it on after the path is up and off before the path goes down.

Tested with the J1's first driver (before #40): 1 kHz sines at 44.1 and
48 kHz, at volumes −32 to −8 dB, through ALSA. There were no underruns,
and the end of a stream does not tick. With #40's driver and no headset
switch in the tree: a 1 kHz sine at 48 kHz and −32 dB, heard, again ten
minutes later after the codec had powered down, with no underruns.

The rest of the codec is described as on the iPad 2:

- `reset-gpios`: the ADT's `function-reset`, PMU GPIO 13, active low. iOS
  9.3.5's iBoot leaves it an input (`0xc8` in `0x71`, the D1974's
  `0x64 + 13`); iOS drives it as `0x0a`. `apple,gpio-output-config =
  <13 0x08>` on the PMU lets Linux make it an output, and after the cold
  power-up `0x71` reads `0x0a`, as under iOS.
- `headset-switch`: the TS3A8235 at `0x3b` on I2C0, between the jack's
  contacts and the codec. With it the codec stays powered, as iOS keeps it,
  to watch the jack, and "Master Playback Volume" becomes the volume.
- `apple,internal-mic`: the built-in mic is on digital mic input B (the
  ADT's `dmicb-intmic`; it also has `mic2-extmic`).
- `apple,capture-dma-channel = <0x20 0>`: the ADT's `i2s0` RX entry,
  channel `0x20`, request 0, out of the RX FIFO at I2S0 + `0x38`, the same
  as the iPad 2's.

Tested: a 10 s recording from the built-in mic at 48 kHz, with no
overruns: the room at −26 to −45 dBFS peak, claps at up to 0 dBFS. With the
headset switch, a 1 kHz tone at "Speaker Playback Volume" 62 and "Master
Playback Volume" 37 (about −26 dB) plays on the speaker.

## GPU

The J1's GPU is an SGX543MP4, revision 1.2.2: the mini's SGX543MP2 with
four cores instead of two. Cascadia's `apple-sgx` driver
([GPU.md](../GPU.md)) runs it with no changes to its register sequence or
microkernel offsets. The driver reads the core count from `CORE_ID`, as
iOS does.

**The microkernel.** iOS 9.3.5's (13G36) `IMGSGX543` kext carries the same
microkernel, byte for byte, as the 8.4.1 (12H321) kext the driver was
written against. Only the three tables after the boot program are in a
different order, and they start 8 bytes earlier. `extract-sgx-firmware.py`
(`--board j1`, or told by the IPSW) reads either build, from the IPSW or
from a decrypted kernelcache. It puts the tables back in 12H321's order
and checks the result by hash. The file holds `__data` only up to the end
of the tables, `0x15fe8`: what follows is the kext's `kmod_info`, which
changes with each kernelcache's load address.
The host-side code in the kext is the same logic in both builds. In 13G36
the `SGXDriver543` fields above about `+0x1e4` sit 4 bytes lower.

| What | J1 | Mini |
|---|---|---|
| ADT `/arm-io/sgx` | `gpu,s5l8945x` + `gpu,s5l8940x`, `0x35100000` + `0x18000`, IRQ 49 | `gpu,s5l8940x`, the same window and IRQ |
| Power states | GFX_SYS `0x3f101024`, GFX `0x3f101028` (device-clocks ids 31 and 32, indices 9 and `0xa`) | the same registers |
| `brn_31195` | not in the ADT: the DT node has no `apple,brn-31195` | present |
| Duty-cycle properties | `sgx-*` in the ADT (KL 1470.0, max power 1470.0) | none: iOS's defaults (1400.0, 1401.0), which the driver uses |
| GPU clock | 256.5 MHz: the microkernel's 1 ms timer gave 20,016 ticks in 20.02 s | 256.5 MHz |

The driver still gives the microkernel the defaults, not the J1's
duty-cycle values.

**On the device:**

- The microkernel answers (`host[0] 0x00000001`) 2 to 100 ms after it is
  started (four boots: 1.6, 1.9, 76 and 103 ms).
- 2D-engine fills and copies are exact to the pixel, up to the full
  2048 x 1536 screen. A 64 x 64 fill takes 370 us; a full-screen fill takes
  about 3.5 ms.
- KMS shows the iBoot scanout through the 2D engine, with no display
  controller programmed. A full-frame SETCRTC was correct in all 3,145,728
  pixels when read back through `/dev/fb0`. 120 page flips between two
  buffers ran at 320 a second, and the screen was still exact after them.
- The background triangle's coordinates (16-bit, `0x4000 + 16 px`) overflow
  for boxes 1536 px or more wide or high (`2w`, `2h` > 3071). The full-width
  and full-screen jobs above were still exact, pixels outside the box
  included.
- The panel is 264 pixels an inch: the node's `apple,pixel-pitch-um = <96>`
  makes KMS report 196 x 147 mm.

**OpenGL.** Mesa's `apple_sgx` driver runs as it is, but for its renderer
name, which now follows the core count (`SGX543MP4`). It takes the core
count and the screen size from the render node, and it builds its own
render targets for any size. From the GPU pack it uses the template frame,
not the pack's 768 x 1024 render-target set. The pack was built with
`SGX_NCORES=4 tools/sgx/mkpack.py`, from the mini's 12H321 kernelcache.
Its GL event template came from the J1's own iOS: the 168 bytes in
13G36's `dyld_shared_cache_armv7` (at `0xfffb950`, in
`IMGSGX543GLDriver`'s `__TEXT`) are the same as 12H321's, by hash. The
userland was an Alpine root over NFS on the gadget's Ethernet.

- `glsize`: 15 of 15 render-target sizes right, every pixel read back,
  1 x 1 to 2048 x 2048.
- `tux-gpudemo` at 2048 x 1536 with the bloom (6 renders and 10 draws a
  frame): about 63 frames a second with two renders in flight and flips
  that point the display at the buffer (#44), about 40 before them. The
  mini did 57-58 at 768 x 1024, a quarter of the pixels, before them. The
  demo draws in the panel's native landscape; the console is turned
  (`fbcon=rotate:1`), so held upright the demo is on its side.
- `glkms`: 300 frames at 2048 x 1536, each shown with a page flip, at
  126 a second, and the last frame right in every pixel of the screen.

The sgx2d demos are still sized for the mini's 768 x 1024 screen.

## NAND

Read-only so far: Cascadia's PPN tool, with the bus power-state set-feature
taken out (the J1 runs SDR). Four Hynix PPN 1.6 chips, 32 GiB, 8 KiB pages;
page reads return status `0x40` and repeat byte for byte.

## Not done

- One hang at 7.2 s, during the touch firmware download, on the 2 ms
  test image above (not reproduced; the AIC timer was up by then).
- A display-controller driver: the panel is eDP (`edp@9500000`) fed by
  CLCD through a highland-park scaler at `0x0b020000`, not MIPI-DSI. KMS
  shows only the scanout iBoot set up.
- A charger driver (the input limit above is set by hand), NAND writes.
- Headphones, headset detection with a plug in and a headset's mic: in the
  tree and the driver, not tried (no headphones here). With nothing plugged
  in, the codec's Mikey `0x77` reads bit 7 clear.
