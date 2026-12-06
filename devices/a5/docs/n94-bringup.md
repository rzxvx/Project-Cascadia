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
| touch | `multi-touch,n94` on SPI1, reset GPIO 60, CS GPIO 75 | Z2F13,2, reset 141 |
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
| charging, `poweroff` | the D1881's charger encoding (`0x3d` reads `0x99`, not the D1946's input limit) and its shutdown sequence |
| the digitizer's controller | its rails are wired; the 32 kHz clock (ADT `function-clock_enable` = PMU GPIO 0, `0x61` = `0x11`) and its ATTN line, which the ADT hangs off the PMU's interrupt controller, are not |
| Bluetooth half of the combo | PMU GPIO 10 reset |
| audio (CS42L63) | PMU GPIO 8/13, the codec's reset |
| Wi-Fi | the combo's EHCI/HSIC rail (PMU GPIO 7), then brcmfmac |
| the mute switch's wake | PMU GPIO (ADT `function-wake_button_*`), which needs the PMU's interrupt controller |

`poweroff` therefore will not cut power on the 4S yet: `reboot`/`halt` leave
the phone running at the bootloader prompt, and a held Power button is the
way out.  This is the same place the iPad 2's bring-up started; its PMU was
already a known chip.

The digitizer's protocol is also unproven on this board: the ADT calls it
`multi-touch,n94`, and the iPad 2's Z2 boot sequence is the closest thing
this tree has, but whether the 4S's controller is a Z2 at all has not been
checked on hardware.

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
