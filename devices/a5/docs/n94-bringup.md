# iPhone 4S (iPhone4,1 / N94AP / S5L8940X)

The iPhone 4S is the iPad 2's SoC in a phone: the same A5 (S5L8940X), AIC,
UART, GPIO, PMGR, watchdog counter, PL310, USB OTG and Cortex-A9 pair.  It is
a board of the A5 tree now, built and booted like the iPad 2 with one word
changed:

```bash
./cascadia n94 firmware      # the boot chain out of iPhone4,1's iOS 8.4.1
                             # (12H321), patch iBSS/iBEC, offline and verified
./cascadia n94 kernel        # Linux 6.12, pinned (once)
./cascadia n94 rootfs        # the Alpine rootfs for the initramfs (once)
./cascadia n94 build         # dts/n94ap.dts + config/n94ap.config + the bundle
./cascadia n94 flash --kdfu  # from the iPhone's jailbroken iOS
```

`./cascadia n94 ...` is `./cascadia a5 ...` with `CASCADIA_BOARD=n94`: one
kernel source and one Alpine base for all three boards; the board picks the
device tree, an extra config fragment, the loader's framebuffer geometry,
Apple's files (`build/n94/firmware`) and the machine's own layer
(`build/n94/keep`).  On the device, `cascadia-board` says which machine it
booted on.

> **Status, 2026-12-05: the build and the boot chain are made and verified
> offline; nothing here has been run on an iPhone 4S yet.**  There was no
> device to test on.  The parts below say what is expected to work, what
> certainly does not yet, and what to check on the first boot.

## Where the hardware map comes from

Not from a datasheet and not from the iPad 2.  `./cascadia n94 firmware`
fetches the 82 KB DeviceTree out of Apple's own IPSW with HTTP range requests
and decrypts it with the build's public key
([Keys:Donner 12H321 (iPhone4,1)](https://theapplewiki.com/wiki/Keys:Donner_12H321_(iPhone4,1)),
also in tihmstar's fwkeydb):

```
build/n94/firmware-12H321/adt.txt              Apple's DeviceTree as text
build/n94/firmware-12H321/DeviceTree.n94ap.dec its payload
```

Every address, interrupt and pin in `dts/n94ap.dts` was read out of that,
which is why the 4S's own parts differ from the iPad 2's:

| | iPhone 4S | iPad 2 (k93) |
|---|---|---|
| PMU | Dialog **D1881** (`pmu,d1881`) at i2c0 0x74 | Dialog D1946 |
| display | **640x960** portrait, CLCD at 0x3a100000, "lcd,pinot" on mipi-dsim | 1024x768 landscape |
| buttons | SoC GPIO **0..4** (Home 0, Hold 1, vol- 2, vol+ 3, ringer 4) | GPIO 0/1/57/59/50 |
| touch | `multi-touch,n94` on SPI1, reset GPIO 39, CS GPIO 159 | Z2F13,2, reset 141 |
| Wi-Fi | Broadcom combo on **EHCI/HSIC port 3** (0x05ac:0x12a0) | BCM4329 on SDIO |
| Bluetooth | that combo's half, on UART3 | BCM4329 on UART3 |
| codec | CS42L63 at i2c0 0x4a | CS42L63 |

The SoC blocks that are shared are the iPad 2's, verified identical in the
ADT: AIC 0x3f200000, UART0 0x32500000, UART3 0x32800000, UART5/HDQ
0x32a00000, GPIO 0x3fa00000, watchdog/24 MHz counter 0x3f103020, PMGR
0x3f100000, PL310 0x3e000000 + CIF 0x3fd00000, OTG PHY 0x36000000, dwc2
0x36100000, EHCI 0x36400000, I2C0/1/2 0x332/333/3400000, SPI1 0x32100000.

## What is expected to work on the first boot

- **Serial console** on UART0, the 30-pin connector's serial pair, 115200
  8N1 -- `earlycon` is in the bootargs, so the log starts before the console
  driver binds.
- **Both cores**, the AIC and its 24 MHz timer, the watchdog clocksource,
  the L2 with Apple's CIF and prefetch (the iPad 2's sequence; same block).
- **USB gadget**: CDC ACM console (`/dev/ttyGS0`) and CDC ECM network on
  10.55.0.2, the same cable that flashed it -- `./cascadia n94 ssh`.
- **The panel**, through `simple-framebuffer` at 640x960 (see the caveat
  below), so the kernel console and the loader's status lines appear on the
  glass.
- **I2C sensors**: AK8975B compass, TSL2581 light sensor, LIS331DLH
  accelerometer, L3G4200D gyro -- iBoot's rails are enough.
- **The battery gauge**, the bq27540 on UART5's HDQ bus.
- **The buttons**, as `gpio-keys` (GPIO 0..4), as input events.

### The framebuffer address, measured

The ADT's `/vram` is zero in the static image; iBoot fills it at boot.  The
4S's controller scans **0x9f8f4000**, not the iPads' 0x9f6fc000 -- found on
hardware, after the console came up as a narrow band at the top of the
panel.  The A5 display controller's window 0 base (`CLCD + 0x44`, i.e.
0x3a104044) reads 0x9f8f4000, and its mode registers (`+0x50`, `+0x58`,
`+0x70`) read 0x028003c0 = 640 << 16 | 960, so the panel really is
640x960 portrait with a 2560-byte line.

How it was checked, with a module built against the shipped kernel (no
reflash; `insmod peer.ko`):

* filling 0x9f8f4000 with green paints the whole panel green;
* writing the same pattern through `/dev/fb0` at the old 0x9f6fc000 painted
  nothing -- that buffer was never scanned.

So `dts/n94ap.dts` puts `framebuffer0` and its reserved region at
0x9f8f4000, and the loader no longer hard-codes an address at all: it reads
`CLCD + 0x44` before drawing (`pongo/linux_boot.c`,
`fb_text_scanout_from_clcd`), so `N94 linux-boot` lands wherever iBoot left
the frame.  The address sits above this board's RAM node (which ends at
0x9f6fc000), so Linux never allocates over the frame it is displaying.

If the panel ever stays dark while the serial/ACM log runs, read the
register again -- that value, not this one, is the truth.

## What does not work yet, and why

The 4S's PMU is a **Dialog D1881**.  It turned out to speak the same
protocol as the iPads' D1946 -- an 8-bit register address, GPIO n at
`0x61 + n` -- so `apple-pmu-i2c.c` binds it (`apple,pmu-d1881`) and its
registers are dumped at boot, and the digitizer's two LDOs are described as
`apple,pmu-pwrsw` children.  What is genuinely this chip's own is its LDO
table: AppleD1881PMU's, 12-byte entries at `0x80ceeed0` in the 12H321
kernelcache, each ending in the group register and mask that turn the rail
on.  For the ADT's indices that matters, LDO 19 is `0x23` bit `0x40` and
LDO 12 is `0x22` bit `0x04`, with LDO 15 (the second 5 V rail no ADT
function names, `0x22` bit `0x02`) going with them; the live chip reads
`0x23` = `0xa0` and `0x22` = `0x2b`, so iBoot left LDO 12 off.  Its voltage
registers sit one lower than the D1946's, `0x2e..0x38`.

Still waiting on this chip, with what each needs:

| | needs |
|---|---|
| backlight control (`/sys/class/backlight`) | the D1881's WLED string enables: the panel is lit by iBoot's strings and the bit the kext calls the enable is clear in all three registers, so this is not the D1946's `0xd2` and is not reversed |
| charging, `poweroff` | the D1881's charger encoding and its shutdown sequence.  The charger's registers are this chip's own: `0x3d` reads `0x99` (not the D1946's `0x02`-style input limit) and `0x0a` has bit 5 set where the D1946 puts VBUS at bit 6 -- so the first step is a plug/unplug trace, not a write |
| the digitizer's firmware | everything electrical is wired (below); what is missing is Apple's firmware for the chip.  `tools/n94-firmware.sh` fetches only the boot chain, so there is no `mtprops` for the 4S to download or to calibrate with |
| Bluetooth half of the combo | PMU GPIO 10 reset |
| audio (CS42L63) | PMU GPIO 8/13, the codec's reset |
| Wi-Fi | the module's NVRAM -- three are on the phone and nothing in software says which one is soldered in (below) |
| the mute switch's wake | PMU GPIO (ADT `function-wake_button_*`), which needs the PMU's interrupt controller |

`poweroff` therefore will not cut power on the 4S yet: `reboot`/`halt` leave
the phone running at the bootloader prompt, and a held Power button is the
way out.  This is the same place the iPad 2's bring-up started; its PMU was
already a known chip.

## The digitizer

The ADT calls the 4S's touch controller `multi-touch,n94` on SPI1, and
`dts/n94ap.dts` now describes everything it names:

| | ADT | in the tree |
|---|---|---|
| SPI1 | `0x2100000` (`0x32100000` physical), IRQ 29, PMGR gate 68 | `spi1` enabled, clocked by `spi1_ps` at `0x3f1010e8` (PMGR + 0x10e8; the ADT's own SPI1 entry) |
| reset | `function-reset` bytes `07 04`, little-endian `0x0407` = port 4 pin 7 | SoC GPIO 39 |
| chip select | `function-enable_cs` bytes `07 13`, `0x1307` = port 19 pin 7 | SoC GPIO 159 |
| attention | `interrupts` `0x15`, `interrupt-parent` the GPIO block | SoC GPIO 21, active low |
| 5 V rails | `function-power_ldo` 19, `function-power_xxx` 12 | `touch_ana` (`0x22` bits `0x06`), `touch_ldo` (`0x23` bit `0x40`) |
| 32 kHz clock | `function-clock_enable` = PMU GPIO 0 | `touch_32k` (`0x61` bit 0), rate from `touchclk` |

`apple-z2.c` asks for those as `hv-supply`/`core-supply`/`pmuclk-supply`,
`reset-gpios`/`cs-gpios`/`irq-gpios` and a clock, so the node is what brings
the chip up: the rails and the clock in `open()`, then the reset, then the
IRQ.  The ATTN line is on the GPIO block, not on the PMU as an earlier
reading of the ADT had it -- the phandle there resolves to the
`gpio,s5l8940x` node.

The first boot with this tree failed at the bus, not at the chip:

    spi1-ps: failed to enable PMGR clock
    spi-s5l8940x 32100000.spi: probe with driver spi-s5l8940x failed with error -110

The gate had been written `0xf1000e8` -- the mini's `0xf1010e8` with a digit
missing -- so the write landed on PMGR + 0xe8, nothing acknowledged it, and
the controller's clock never came up.  The 4S's own ADT names SPI1's gate
`0x3f1010e8` (`adt-pmgr-map.py` prints it as gate 68), which is the same
address the mini uses; the digitizer only binds once that is right.

Apple's firmware for the chip is not in this tree -- it is inside the IPSW's
rootfs, and `tools/n94-firmware.sh` fetches only the boot chain.  A jailbroken
iOS has it, and the phone is in iOS for a flash anyway:

    ./cascadia n94 mtprops      # or IOS_HOST=<the phone's IP> ... over Wi-Fi

`tools/n94-mtprops.sh` reads `/usr/share/firmware/multitouch/N94.mtprops` out
of the phone (84,448 bytes here, iOS 7.1.2), refuses anything without the two
keys the boot needs, and puts it in `build/n94/keep/lib/firmware/`, which every
build lays over the initramfs -- so the same command that brings the phone's
file over also puts it in the next image.  Nothing Apple's is copied into the
repository.  What the file says, and what it settles:

| | |
|---|---|
| `N1F56,1` | the firmware personality, an N1 image |
| `Constructed Firmware` | the image itself, one download packet (`18 e1 30 01 ...`) |
| `PreconstructedBootloadPacketType` = `Z2` | the bootloader is `MTSPIBootloader_Z2`, so `z2-boot -Z` runs the right calibration sequence |

Stage 2 boots the chip the way iOS does, with this board's profile:

    z2-boot -Y -E 0x10001800 -b 9f0b0b02 \
            -c /lib/firmware/N94.cal.bin /lib/firmware/N94.mtprops

`-Y` is the n94 sequence -- the N1 personality, the FLL word iOS's own
bootload writes (`0x16e4`), iOS's reset order, and no write to the
`0x10003518` 32 kHz gate.  `-E 0x10001800` is where iOS starts the image and
`-b 9f0b0b02` the operating-mode word it sends with `e4 bf`.

The ADT's `multi-touch-calibration` is all zeros, so the calibration is not in
the DeviceTree: it is the file iOS keeps for this panel, read out of the
phone's iOS into `build/n94/keep/lib/firmware/N94.cal.bin` (1024 bytes, md5
`f7f2901a6738c3deed73ab780db8bf07`, 1008 bytes plus the 16 that go with them).
Like the firmware it is Apple's, and this panel's, so it stays in
`build/n94/keep/` and never in the repository; every build lays that directory
over the initramfs.

`--all` also takes what the rest of the bring-up will want, into
`build/n94/firmware/` and not the image -- neither radio is powered yet, the
combo's rail being PMU GPIO 7:

| | |
|---|---|
| `wifi/uno3.trx`, `wifi/uno3-{m,s,u}.txt` | the BCM4330B2 firmware and the three NVRAM variants, one per module: Murata boardtype `0x0600`, SEMCO `0x05ff`, USI `0x05fe` |
| `BlueTool`, `bluetooth/BCM4330B1-*.hcd` | iOS's Bluetooth tool, and every distinct UNO3 patchram cut out of it (`scripts/extract-bt-firmware.py`'s reader) |

The module is not in the DeviceTree -- `wifi-chipset = 4330` is all it says,
and unlike the iPads' there is no module name -- so all three are kept:
brcmfmac prints the chip's board type when the radio comes up, and that picks
between them.  `multiple patches per module` is why the patchrams are kept
numbered rather than chosen.

There is no audio file to take.  The codec is a CS42L63, and iOS drives it by
writing registers from `AppleCS42L63Audio` inside the kernelcache: the rootfs
carries no codec firmware, `/System/Library/Extensions` has no audio kext, and
`/System/Library/Audio` holds only `UISounds` (69 `.caf` ringtones).  The
register tables to reverse are in the 12H321 kernelcache this tree already
has.

With the firmware and the calibration in place, stage 2 runs the whole
bootload and `/tmp/z2boot.log` is the record.  `z2-boot` keeps **`-Q`** for
when it does not answer: open the driver, reset the chip, read the
bootloader's HBPP status words, stop.  That one exchange proves the bus, the
rails, the clock and ATTN, and it is what this board was reduced to until the
reset and chip-select pads were found (2026-12-06):

    z2-boot -Q

If it answers with HBPP status words (`18e1`, `1aa1`, `4bc1`, ...) the
controller is a Z2.  If it answers nothing, the next measurement is the pad:
`z2-boot -Q -S` masks the interrupt and watches the pin itself (`/dev/mem`,
so `iomem=relaxed` and no `CONFIG_STRICT_DEVMEM` on that build).

### Measured on the board (2026-12-05)

Four things the tree assumed, checked against the chip itself.  The console
served all of it -- the gadget's ACM port as a serial console, `/dev/hx-touch`
held open by a shell fd, the pads poked through `/dev/mem` -- so none of it
cost a flash cycle.

* **The rails the ADT names are not the digitizer's power.**  Close the
device and the D1881 reads `0x22` = `0x29`, `0x23` = `0xa0`: LDO 15, LDO 12
and LDO 19 all *off*.  Those are iOS's own values, left by iBoot, and iOS
drives the digitizer on them -- so `touch_ana`/`touch_ldo` switch rails this
chip does not need, and whatever does power it is up before Linux starts.
(An earlier note here read `0xa0` as "LDO 19 on"; bit `0x40` is clear.)
* **The 32 kHz bit is not the one the tree drives.**  `0x61` reads `0x10`
with the driver closed and `0x11` with it open: bit 0 is this tree's
`touch_32k`, bit 1 is what the ADT's value word (`0x0002`) names, and **iOS
leaves bit 1 clear**.  Bit 4 is the only bit iOS has set.
* **Reset and chip select looked dead.**  With the fd held open, reset
(pad 60, `0x3fa000f0`) and CS (pad 75, `0x3fa0012c`) were driven in all four
combinations -- reset low/high x CS asserted/deasserted -- and the HBPP
check came back `00` x 16 in every one.  (Bit 0 of a pad is its level,
`0x20` the peripheral function, `0x200` CFG_DONE.)  These were not the
digitizer's pads at all: 60 and 75 are the ADT's `07 04` and `07 13` read the
wrong way round, and the chip answered as soon as 39 and 159 were driven --
see 2026-12-06 below.
* **The controller really shifts.**  16 bytes take 35-83 us through
`/dev/hx-touch`, i.e. 2-3.7 MHz of SCLK, and every transfer completes, so
this is not the dead block the iPad mini's was.
* **The pads cannot say more.**  `peek scan` of all 224 pads during
back-to-back 16 KB transfers reports nothing moving except pins 156 and 157
-- and only when the data is `0xff`.  A peripheral-mode pad's data bit does
not read back the line it owns, so MISO's silence cannot be told apart from
a pad that was never muxed this way.

(`peek` takes its word count in decimal only: `peek scan 3fa00000 224`,
where `e0` parses as 0 and mmap answers `Invalid argument`.)

What was left was whether the digitizer is clocked at all, `0x61` bit 4 being
the only bit iOS sets and nothing in this tree writing it.  It turned out not
to matter: the chip was never asked, because its reset and chip select were
on the wrong pads.  `touch_32k` (bit 1) stays as this tree has it, and the
digitizer runs with iOS's own register values untouched.

### Measured on the board (2026-12-06)

The digitizer answers exactly as it does under iOS.  What settled it, and what
the live bootload says:

* **The pin encoding.**  An ADT `function-*` OIPG record carries a
  little-endian u16, `(port << 8) | pin`, eight pins to a port.  The
  digitizer's `function-reset` bytes are `07 04` -- 0x0407, port 4 pin 7,
  **GPIO 39** -- and its `function-enable_cs` bytes are `07 13` -- 0x1307,
  port 19 pin 7, **GPIO 159**.  Read the bytes as `port, pin` instead (the way
  this tree first had it) they are GPIO 60 and 75, unrelated pads that left
  the chip silent.  The same encoding holds on the boards whose touch already
  works: the iPad 2's `0x0407`/`0x1105`/`0x1307` (39, 141, 159), the iPad 3's
  `0x1407`/`0x0907` (167, 79) and the iPad mini's `0x0c07` for its CS (103).
* **The bootload, with those pads.**  `/tmp/z2boot.log` from a real run
  matches iOS's trace word for word: the firmware's `4bc1` acks (59,980
  bytes), N1 version `0x10008FFC` = `0x6e3101a0`, the four writes
  `0x1000300C <- 0x16e4`, `0x1000305C <- 0x20`, `0x10003058 <- 0x06`,
  `0x10003000 <- 0x03`, `0x10003800` read back as 0, the calibration request
  answered `48 79` with ATTN, calibration ack `4969`, `EXECUTE` at
  `0x10001800` with ATTN, `e2 00 -> e2 56 01 94 02` (family 0x56, max packet
  660), then `e4 bf` and `e4 af` twice.  Every write is acked `4ad1`.
* **Touch reaches userspace.**  `event0` is `S5L8940X Capacitive TouchScreen`,
  and taps in the terminal area above the keyboard drive fbkeyboard's 3x3
  grid, so positions arrive as `ABS_X`/`ABS_Y`/`BTN_TOUCH` plus `ABS_MT_*`.
* **Y was inverted twice.**  With no `touchscreen-inverted-y`, the keyboard
  drawn at the bottom of the screen arrived as `ABS_Y` 415..1125 -- the top
  quarter -- and the top and bottom of the terminal did each other's jobs
  (900 captured reports in `/tmp/ev0.bin`).  This panel's y counts up from the
  bottom, so the touch node now carries `touchscreen-inverted-y`, as
  `p105ap.dts` does for the same reason.

## A desktop on the 4S, measured (2026-12-06)

The phone was taken from "touch works" to a usable Wayland session -- labwc,
`foot` and `wvkbd` on the glass -- and five things were settled by
measurement rather than by reading.  Each one is written so it can be re-run:
same commands, same records, same conclusion.

### 1. Does one tap make one character?

**Question.** The tap deadzone in `apple-z2` (a contact's reported position is
held at its make-touch point until it leaves a 150-unit radius,
`patches/files-sandcastle-port/drivers/input/touchscreen/apple-z2.c`) was
supposed to turn every finger press into exactly one tap.  Does it?

**Method.** Boot from the jailbroken iOS (`./cascadia n94 flash --kdfu`), start
the session, type on the glass, and read four independent records of the same
taps:

| record | how |
|---|---|
| what the shell received | `od -c /tmp/typed.txt` |
| every key `wvkbd` chose | `wvkbd-mobintl ... -o -D` |
| every key event the seat delivered | `wev` |
| every contact the driver saw | `dmesg \| grep apple-z2` |

**Result.** Taps arrived, but each intended key appeared twice, the second copy
capitalised: `aApPkK` for a, p, k and `dXiIlLoO` for x, i, l, o.  The records
separated the suspects:

* `wvkbd`'s log shows **one** key per tap, at that key's own coordinates:
  `get key: +179+216` -> `d`, `release key 32`; then `get key: +496+163` ->
  `i`, `release key 23`.  `wvkbd` is not the source.
* `wev` shows **two** key events per tap, from two different xkb keymaps
  (35356 and 22013 bytes, alternating), the second one always with
  `depressed: 00000009: Shift Mod1`.  That is the capital.
* `ps` names the second typist: `fbkeyboard -d /dev/input/event0 -f
  /usr/share/fonts/dejavu/DejaVuSans.ttf`, the initramfs's own on-screen
  keyboard (`initramfs/sbin/p105-stage2`), which opens the touchscreen's evdev
  node directly.  labwc agrees it is a second keyboard on the seat:
  `Adding fbkeyboard [1:1]`, `configuring input device fbkeyboard (event2)`.

**Conclusion.** One finger press is typed twice: once by `wvkbd` through the
compositor's pointer, once by `fbkeyboard` behind the compositor's back.  Its
latched **Shift+Mod1** is both the capital (`i` -> `I`) and the stray `0x1b` in
earlier transcripts -- Alt+letter reaches the terminal as `ESC` + letter, and
Shift+Return as `ESC [ 27 ; 2 ; 13 ~`.  Neither the digitizer nor `wvkbd` is
involved.

**Verification.** `kill 167` makes labwc log `Removing fbkeyboard [1:1]`; for
the same taps `wev` then shows one press and one release each, with no modifier
block between them (`key: 10 pressed "1"`, `released`, `key: 11 pressed "2"`,
...).  One character per tap.

**Reproducing it.** The console keyboard has to be off while a session runs on
the glass; `tools/desktop/labwc/labwc-setup.sh` already stops it before it
starts labwc, which is why the tree's own desktop never showed the doubling --
this session was started by hand over ssh.  From a shell use `killall
fbkeyboard`: busybox `pkill -x` compares the whole `argv[0]`, and this one is
started as `/usr/bin/fbkeyboard`.

### 2. How tall is the keyboard?

`wvkbd`'s `-L` is the **landscape** height, so on a portrait panel `-L 300` is
silently no help; the portrait height is `-H`.  Measured with

    wvkbd-mobintl -H 360 --fn "DejaVu Sans 22" -R 10

its log says `Resize 640x360`: four rows of 90 px, keys 64x90 px (the default
height leaves 75 px rows, in which a contact that rolls a few tens of units
crosses a row and types the neighbour).  `foot -f "DejaVu Sans Mono:size=13"`
then gets the 640x600 px above it, about 78x35 characters.  Alpine ships only
`DejaVuSans.ttf`; `apk add font-dejavu` brings the Mono face `foot` wants.

### 3. Why labwc loses the output -- and which VT

After a session dies the console takes the CRTC back, and the next labwc finds
a DRM output that never becomes a `wl_output`:

    wl_output globals a client sees: 0
    foot: err: wayland.c:1827: no monitors available
    labwc: connector Unknown-1 (connected, needs CRTC): no CRTC -> CRTC 35
    labwc: [backend/drm/drm.c:980] connector Unknown-1: Modesetting ...   <- absent

Two things were needed, and the second was only found by trying VTs:

* `echo 0 > /sys/class/vtconsole/vtcon1/bind` -- the framebuffer console must
  let go of the CRTC (`vtcon1` reads `(M) frame buffer device bind=0` after).
* labwc must not be started on the VT the dead session left in graphics state.
  Restarts on tty2 gave 0 `wl_output` on four attempts; `openvt -c 4` (any VT
  not used before) gave 1 `wl_output` at once, with `Modesetting with 640x960 @
  60.000 Hz` in the log.

The display was never in doubt: `modetest -M apple_sgx -s 32:640x960 -P
33@35:640x960` and `cage` both modeset, and
`/sys/kernel/debug/apple-sgx/screen` is the referee -- `updates shown by
pointing the layer` stands still while no output is enabled and climbs as soon
as one is.

### 4. What kills the GUI: `apk`, not the compositor

Every package install tried with the session up ended in the OOM killer, and
the victim is always labwc:

    [1873] update-ca-certi invoked oom-killer ... Killed process 954 (labwc)
    [2319] apk invoked oom-killer ...            Killed process 2079 (labwc)
    [2458] labwc invoked oom-killer ...          Killed process 2323 (labwc)

The budget explains it.  The machine has 469 MB and `/` is the initramfs:
`/usr/lib` alone is 276 MB of it, so 50-72 MB is all that is free, while labwc
alone is ~48 MB resident (249 MB virtual).  `echo 3 >
/proc/sys/vm/drop_caches` does not help -- the initramfs is not cache.  A
trivial `apk add` is enough to go over, and the OOM killer picks the largest
task: labwc, with `wvkbd` and `foot` dying with it as its clients.

Two consequences for how this tree is used:

* install packages with the session **down**, or from the console, never while
  it is up;
* `echo -500 > /proc/$(pidof labwc)/oom_score_adj` once it starts, so a later
  allocation storm takes the installer instead of the screen.

### 5. dillo: X11, and no room for it

`dillo` is X11/FLTK, so under labwc it can only say `Can't open display: :0`.
labwc 0.20.0 here is built `+xwayland`, `Xwayland` is in the image and `xauth`
was the missing piece.  With an X server it works -- under `cage`:

    cage -- sh -c 'Xwayland :0 & sleep 4; DISPLAY=:0 exec dillo http://example.com'
    Nav_open_url: new url='http://example.com'
    Dns_server [0]: example.com is 172.66.147.243 ...
    Connecting to 172.66.147.243:80

and then it does not stay: `X I/O error`, `[xwayland/server.c:215] Restarting
Xwayland (lazy)`, and cage exits with its child.  cage (~15 MB) + Xwayland
(~25 MB) + dillo (~20 MB) does not fit in the 50-70 MB above.  Until the rootfs
is off RAM, a text browser (`lynx`, ~2 MB) in `foot`, or the console, is what
fits.

### The session, as it was run

    ssh root@10.55.0.2
    killall fbkeyboard
    export XDG_RUNTIME_DIR=/tmp/xdg LIBSEAT_BACKEND=seatd \
           SEATD_SOCK=/run/seatd.sock WLR_RENDERER=pixman
    unset WAYLAND_DISPLAY DISPLAY
    echo 0 > /sys/class/vtconsole/vtcon1/bind
    setsid openvt -c 4 -s -w -- sh -c 'exec labwc -d >/tmp/labwc.log 2>&1' &
    sleep 8
    echo -500 > /proc/$(pidof labwc)/oom_score_adj
    setsid wvkbd-mobintl -H 360 --fn "DejaVu Sans 22" -R 10 >/tmp/wvkbd.log 2>&1 &
    setsid foot -f "DejaVu Sans Mono:size=13" >/tmp/foot.log 2>&1 &

`wayland-info | grep -c wl_output` says 1 when the session has the panel, and
`/sys/kernel/debug/apple-sgx/screen` shows the frames arriving.

## Charging

The battery gauge (bq27540 on UART5's HDQ line) already works: 50 % and
-62 mA while the phone runs off a Mac's USB port, so the charger is putting
nothing into the battery.  The D1881's own charger is a different map from
the D1946's -- `0x3d` reads `0x99`, not the D1946's `0x02`-style input-limit
code, and the status registers do not line up either:

    00: d3 02 24 20 00 00 01 00 4b 05 30 49 00 00 88 ff
    30: 0a 18 0a 10 0f 14 12 06 16 14 0a 0f 0e 99 03 1e

`0x01` holds event bits (`0xd3` with the cable in), and `0x02..0x06` clear
as they are read -- which is why the driver's boot dump starts at `0x10`.
`0x0a` reads `0x30` in a block dump and `0x20` when read on its own, so one
of those bits is a state the single read disturbs.  Nothing in this tree
writes the charger yet: a plug/unplug trace of `0x00..0x0f` is what says
which bit is VBUS and which is the charge state, and writing a current limit
into a charger whose encoding is not known is how a PMU ends up in a state
iBoot cannot leave.  The trace is running on the board (`/tmp/pmu.log`,
`0x00..0x0f` and `0x30..0x3f` every 5 s).

## Wi-Fi

The combo is on EHCI/HSIC port 3 and enumerates as `05ac:12a0`, the same
Broadcom part (BCM4330/2) the iPad 3 runs, so the tree has what the iPads
have -- except the rail, and the ADT says where it is.

Its `function-*` properties are `OIPG` records: a tag, then a little-endian
u16 `(port << 8) | pin`.  The `0x0f` (OIPG) records are SoC GPIOs, so `07 04`
is 0x0407 -- port 4 pin 7, GPIO 39, the digitizer's reset -- and `07 13` is
0x1307, port 19 pin 7, GPIO 159, its CS.  The `0x24` (Lump) records name pins
in 0..10 only, which is the D1881's range
(`pmu_exton` 1, `bb_on` 2, `bb_usb_mux` 3, `battery_swi` 5), so they are
**PMU** GPIOs.  The wlan's `function-device_reset` is one of those, pin 10:
**PMU GPIO 10**, register `0x6b`, which the live chip reads as `0x09` --
the same value the mini's REG_ON pin (`0x64` + 3) holds before Linux raises
it, bit 1 being the level.  So `wlan_reg_on` is an `apple,pmu-pwrsw` at
`0x6b` with mask and enable `0x02`, exactly the mini's, and the host PHY
takes it as `hsic-supply`.  (Reading those two bytes as `port, pin` gives
SoC GPIO 80 instead; that pin is a peripheral on the live board and driving
it left the chip off the bus, which is how the mistake showed up.)

The firmware's handshake lines are SoC GPIOs: `device_ready` port 7 pin 3,
GPIO 59, and `host_ready` port 7 pin 5, GPIO 61 -- either side of the
digitizer's reset, 60.  They hang off a `wifi@3` child of the EHCI node,
which is how the USB core hands a port its node (`usb_of_get_device_node`
matches the child's `reg` against the port) and where brcmfmac finds
`apple,host-ready-gpios`.  The EHCI node also carries `apple,hsic-ports =
<0x4>`: bit 2 is port 3, an HSIC port, which needs 20 ms to end a reset
rather than a wired port's 1 ms.  There is no `function-clock_enable` on
this wlan node -- the combo has its own crystal -- so no LPO regulator is
needed.

`ehci` is therefore `okay`, which is also why `wifi` no longer reports
`No such device`: its `chip_cycle()` unbinds and rebinds the host
controller (it now finds `36400000.usb`, since the SoC node at `0x6400000`
is `0x36400000` once the bus ranges are applied), and a board whose tree
leaves the host controller off says so instead of showing the ENODEV from
the rebind.

The firmware is the iPad 3's `wifi/4330b2/uno3.trx` with the module's NVRAM
baked in by `scripts/trx-add-nvram.py`, installed as
`lib/firmware/brcm/brcmfmac4330.bin` -- the name `patches/tree/0001-cascadia.patch`
gives chip 4330 in brcmfmac's USB table.  All three module files were baked
(`build/n94/firmware/brcmfmac4330-{murata,semco,usi}.bin`); the one in the
image is the **Murata** one, as a provisional pick.  If the combo is a
Semco or USI part, brcmfmac will say so in `dmesg` (a board type/NVRAM
mismatch) and the fix is to `cp` the right one over
`build/n94/keep/lib/firmware/brcm/brcmfmac4330.bin` and rebuild.  The MAC is
locally administered (`02:94:00:00:00:03`): Apple keeps the real one in the
device's syscfg, not in the chip.

## The NAND: PPN 1.0.6, and why the driver stops at the ID (2026-12-06)

The 4S's flash is a PPN part -- its own ADT says so (`ppn-ftl-ver 2`,
`ppn-device 0`, `boot-from-nand 1`) -- but it is not the iPad mini's package,
and the Linux driver accepts only that one.  The writable image
(`dts/n94ap-nand-rw.dts` in `output/zImage-dtb`) boots, and the controller
reads the package:

    apple-ppn 31200000.ppn: bus 0: id 50 50 4e 01 00 06 00 00 (ret 0)

That is **"PPN" 1.0.6**; the iPad mini's package is 1.5.5 (`50 50 4e 01 05 05`).
`patches/files/drivers/mtd/nand/apple/apple_ppn.c:728` requires
`id[3] == 1 && id[4] == 5 && id[5] == 5`, so bring-up stops at the tag, before
`read_params()` and before `check_params()` ever see this package's geometry:

    lwvmw: no PPN controller bound
    lwvmw: done: -19

`/sys/module/ppn_lwvmw/parameters/result` reads `-19` (`-ENODEV`), and there is
no device under `/sys/bus/platform/drivers/apple-ppn/`: `ppn_singleton` is
never set, so `insmod ppn_lwvmw.ko from=... to=... dry_run=1` cannot read a
page, and the initramfs helper falls back as designed:

    p105-nand-root: P105: NAND root unavailable

Nothing was written -- no header commit, no erase, no program -- so iOS, its
Data volume and the DRAv6 partition are untouched.  (The module returns 0 from
`init` on purpose, so `insmod` succeeds; the code is in `result` and dmesg.)

### What Apple's own firmware says about the ID and the geometry

Not a guess: the 4S's DeviceTree, its 12H321 iBEC and its 7.1.2 kernelcache all
say the same thing -- the ID and the geometry come from the package, not from
Apple's configuration.

**The ADT pins nothing.**  12H321's `flash-controller0` (read out as
`build/n94/firmware-12H321/adt.txt`) carries `ppn-ftl-ver 2`, `ppn-device 0`
and `boot-from-nand 1`, and everything that could name the part is zero:

    device-readid = 0000000000000000      ppn-spec-version = 0
    ce-bitmap = 0   #ce = 0   #ce-blocks = 0   caus-ce = 0
    cau-bits = 0   page-bits = 0   block-bits = 0
    mlc-pages = 0   slc-pages = 0   #page-bytes = 0   #spare-bytes = 0
    dbg-chipids = 0 (0x100 bytes)

So on this phone there is no expected ID to match and no geometry to read out
of the tree; both have to be discovered from the package at run time.

**iBEC re-derives the address widths from a version it read.**  12H321's iBEC
is Thumb-2 loaded at `0x9ff00000`.  Its PPN init reads the ID the same way the
spec describes (`0x9ff083c6`: command `0x90`, PIO `0x801`, control 3, 8 bytes),
then the device parameters (`0x9ff0846c`: `0x92` / `0x97`), then at
`0x9ff084be` loads the PPN version word (`[controller + 0x200]`, the value its
log prints as `0x%06lx`) and compares it with `0x0104ff` (literal at
`0x9ff08800`):

```
9ff084ba  ldr.w  r0, [r4, #0x1e0]     ; the controller info
9ff084be  ldr    r1, [pc, #0x340]     ; 0x0104ff
9ff084c0  ldr.w  r2, [r0, #0x200]     ; PPN version (its log prints 0x%06lx)
9ff084c4  cmp    r2, r1
9ff084c6  bhi    0x9ff08502           ; above 1.4.ff  -> 4/8
9ff084c8  ...    fields at +0x14, +0x1c, +0x28, +0x2c summed
9ff084d6  adds   r1, #7
9ff084d8  lsrs   r1, r1, #3           ; ceil(bits / 8)
9ff084da  strb.w r1, [r0, #0x260]     ; row-address bytes
9ff084de  movs   r1, #7
9ff0850e  strb.w r1, [r0, #0x261]     ; full address bytes
9ff08502  movs   r1, #4                ; version > 1.4.ff:
9ff08504  strb.w r1, [r0, #0x260]     ;   4-byte row
9ff08508  movs   r1, #8
9ff0850e  strb.w r1, [r0, #0x261]     ;   8-byte full address
```

That is the `4`/`8` our driver sends unconditionally (`ROW_ADDR_BYTES`,
`FULL_ADDR_BYTES`), and it is the *1.5-and-later* shape.  A 1.0.6 part takes
the other branch: its row width is computed from the package's own field widths
(three bytes whenever they add up to 17..24 bits) and the full address is 7
bytes.  The comparison is not a rejection: iBEC's only version strings are
`PPN device reported unsupported PPN version 0x%06lx` and
`PPN device reported an error PPN version 0x%06lx`, it identifies the part as
PPN rather than by a version (`[FIL] PPN Device Detected`, and the `PPN` tag
`0x004e5050` sits among its constants at `0x9ff41ba0`), and this very phone
boots iOS with it.

**The 7.1.2 kernelcache discovers rather than matches.**  11D257's
kernelcache (decrypted in `build/n94/firmware-11D257/`, key in
`docs/kernelcache-keys.txt`) carries `AppleIOPFMI` (AppleIOPFMI-93) and
`IOFlashStorage` (716.10.5).  `AppleIOPFMI` logs the 6-byte ID
(`Chip ID %02X %02X %02X %02X %02X %02X on FMI%lu:CE%lu`), the manufacturer ID
and `PPN Controller Version: %16.16s`, and fills the device with what the
controller reports: `cau-bits`, `blocks-per-cau`, `block-bits`,
`pages-per-block-slc`, `pages-per-block-mlc`, `page-address-bits`, `page-size`,
`#dies`.  Where no ID property exists it says `No NAND Chip ID reported.`; the
only ID-shaped refusal, `NAND device ID 0x%016llX in map 0x%08lx %lu-bus not
supported`, is against the tree's map (`ce-map` / `device-readid`), which is
zero here.  Nothing in it pins PPN 1.5.5; the version and the geometry are
taken from the package.

### What that means for this tree

* The accepted ID is the package's own tag plus its three version bytes.  The
  `1.5.5` equality in `apple_ppn.c` is the mini's package written as if it were
  the family rule; it is the only reason this phone cannot be read.
* The geometry is likewise the package's: feature `0x92` and the version word,
  not the ADT.  The version decides one thing only -- the address shape -- and
  a 1.0.6 part wants the narrow one (row width from its field widths, 7-byte
  full address), not the 4/8 the driver sends today.
* So a **read-only** probe that accepts any `PPN` tag is not a loosened
  hardware guess; it is what Apple's own driver does.  Writing stays gated
  until this package's parameters have been read back and checked against the
  profiles this tree already has (the reference package and 030800P), and its
  own on-media layout has been read.

### What changed in the driver (2026-12-07)

`apple_ppn.c` now reads any package that answers with the `PPN` tag, as the
firmware above does, and takes its address shape from the version word instead
of assuming 1.5:

* the ID gate is `memcmp(id, "PPN", 3)`; the version is logged as
  `PPN %u.%u.%u` and its bytes are kept;
* `set_addr_widths()` applies iBEC's rule -- above `0x0104ff` the 4/8 shape,
  at or below it `ceil((page + block + cau + slc bits)/8)` row bytes and a
  7-byte read address;
* the 512 bytes of device parameters are logged (`device parameters: ...`)
  before they are checked, so a package whose geometry is unexpected says what
  it has instead of only failing;
* an unlisted package is now a warning, not a probe failure.  Nothing became
  writable: every program and erase path still checks `geo.supported`, and
  `apple_ppn_write_allowed()` still reports false, so `allow_write=1` on the
  command line reaches nothing until a profile for this part exists.

This is compiled (`output/zImage-dtb`, built 2026-12-07) but **not yet booted
on the phone**: the run that reads this package's parameters is the next boot,
and `check_params()` (the `PPN Device Info` string, CAU count 2, and 16480-byte
page) may yet refuse it, in which case the logged 64 bytes are the measurement
to work from rather than a guess.

### Reproducing it

    # the probe, on the booted Linux
    dmesg | grep -i apple-ppn
    dmesg | grep lwvmw; cat /sys/module/ppn_lwvmw/parameters/result

    # the ADT that says the ID and geometry are not in it
    grep -A45 'name = flash-controller0' build/n94/firmware-12H321/adt.txt

    # the version test in 12H321's iBEC
    arm-none-eabi-objdump -D -b binary -m armv7 -M force-thumb \
        --adjust-vma=0x9ff00000 --start-address=0x9ff084b0 \
        --stop-address=0x9ff08510 \
        build/n94/firmware-12H321/iBEC.n94.RELEASE.dfu.dec

    # what the 7.1.2 kernel discovers (strings of AppleIOPFMI/IOFlashStorage)
    strings -a build/n94/firmware-11D257/kernelcache.11D257.n94.macho |
        grep -E 'PPN|Chip ID|device-readid'

## The boot chain

12H321 is iOS 8.4.1 for the iPhone 4S (the same build number as the iPads',
different images and keys).  `./cascadia n94 firmware`:

1. fetches `DeviceTree.n94ap.img3`, `iBSS.n94.RELEASE.dfu`,
   `iBEC.n94.RELEASE.dfu` and `kernelcache.release.n94` out of Apple's IPSW
   with range requests (82 KB + 77 KB + 283 KB + 9 MB, not 1.5 GB);
2. decrypts them with the build's public keys and checks the DeviceTree's
   model is `iPhone4,1`;
3. patches iBSS's signature check with iBoot32Patcher (raw, so kloader can
   boot it);
4. patches iBEC's signature check and adds the auto-go hook, then packs it
   as a **plaintext** img3 -- after iOS has booted the GID key is gone, so
   kDFU cannot decrypt a KBAG.

The hook is the iPad 2's trampoline at a different address.  12H321's iBEC
bulk-IN completion handler ends at `0x9ff233d0`:

```
ldr r0, [pc, #0x68]   ; done flag 0x9ff48cb0
movs r1, #1
strb r1, [r0]
add.w r0, r5, #8
pop.w {r4, r5, r7, lr}
b.w 0x9ff1fe48        ; stock Recovery path
```

The trampoline goes in the alignment padding between the end of iBEC's text
(0x9ff43730) and its data (0x9ff44000), and jumps to the bundle only when
this completion's byte count (`[r4,#0x10]`) is short of 0x8000, i.e. at EOF.
Mid-chunks fall through to stock.  That iBEC has no callable cache-flush
entry at a stable address, so the trampoline cleans and invalidates the
D-cache itself, then the I-cache, before the `blx`.

`tools/n94-build-bootchain.py` verifies all of it offline: the stock
payloads' SHA-256, the section header, the handler's bytes, the done-flag
literal, that the cave is zero and unreferenced, that startup's copy/clear
would preserve the trampoline, and that only the hook and the cave changed.

There is no checkm8/Pico image in this build: the Pico route needs a
signature-patched iBEC packed *with* a KBAG, which the iPad 2's build does
not produce either.  Use `--kdfu` from a jailbroken iOS (EverPwnage covers
A5 on iOS 7-9.3.6; iOS 8.4.1 is what this is pinned to).

## First boot, in order

1. iPhone 4S on iOS 8.4.1, jailbroken (EverPwnage), OpenSSH from Cydia, and
   this computer's key in `~/.ssh/authorized_keys` on the phone (several
   ssh keys need `~/.ssh/cascadia*`).
2. `./cascadia n94 build` -- the device tree, the kernel and
   `output/staging-bundle.bin` for this board (`output/board` says n94).
3. `./cascadia n94 flash --kdfu`.  kloader runs the patched iBSS; the phone
   leaves USB and comes back in DFU.  The screen goes dark.
4. `./cascadia n94 ssh` once the log says the gadget bound (about 20-30 s),
   or watch UART0 on the 30-pin connector at 115200.
5. On the glass: the loader's `N94 linux-boot` lines, then Tux and the
   console if 0x9f6fc000 is right; the serial log either way.

If it stops before Linux: the serial log is the whole story.  `iBEC`'s
output on UART0 says whether the bundle arrived, and the trampoline prints
nothing of its own -- a silent stop after the upload with no `N94 linux-boot`
means the hook did not fire (wrong iBEC) or the jump landed wrong.
