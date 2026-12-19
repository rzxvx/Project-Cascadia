# Cascadia on Apple A5 — iPad mini 1

Mainline Linux 6.12 on an iPad mini 1 (iPad2,5 / S5L8942X), booting to an
interactive shell — on the glass and over USB — and on to a Wayland desktop
(labwc, on the GPU) you drive with your fingers. It lives on the iPad's own flash, next to iOS, and
starts with one tap in the Cascadia app: no computer, no cable. This is the A5 tree of
[Project Cascadia](../../README.md); every command here runs from the
repository's top as `./cascadia a5 …`.

**Start here: [docs/QUICKSTART.md](docs/QUICKSTART.md).**

> **Status: Phases 1 to 3 complete.** Linux boots on both cores, takes
> interrupts, keeps time, gives you a shell and a network over the Lightning
> cable, takes multi-touch, brings up Wi-Fi, runs a Wayland desktop (labwc)
> on the GPU with an on-screen keyboard, and keeps
> its root on the iPad's NAND beside iOS,
> started from an iOS app.

Photos: [gallery/](../../gallery/README.md#ipad-mini-1-a5).

## What is this?

Cascadia is an attempt to run native, mainline Linux on Apple A5-based devices —
starting with the iPad mini 1 (iPad2,5).

As far as I can tell, no prior Linux port exists for the A5 (S5L8942X).
postmarketOS covers A8+, Project Sandcastle targeted A10; the A5 has been a
blind spot. Cascadia aims to change that.

The goal is not just to boot Linux — it's to build a foundation for future
ports to A6, A10 and eventually A12/A13, documenting everything along the way,
including the parts that didn't work.

## Why A5?

- checkm8 BootROM exploit covers A5 (permanent, hardware-level)
- No prior Linux work — genuinely uncharted territory
- A5 uses Samsung-derived IP blocks (UART, cache) with partial open
  documentation — more approachable than newer Apple-custom silicon
- PowerVR SGX543 GPU has some open documentation (future goal)

## Supported Devices

| Device | Model | Chip | Board ID | Status | Where |
|--------|-------|------|----------|--------|-------|
| iPad mini 1 (Wi-Fi) | iPad2,5 / A1432 | Apple A5 (S5L8942X) | p105ap | desktop, touch, Wi-Fi, GPU, both cameras | this README, repository root |
| iPad 2 (Wi-Fi) *(experimental)* | iPad2,1 / A1395 | Apple A5 (S5L8940X) | k93ap | desktop, touch, Wi-Fi, Bluetooth, speaker, headphones, built-in and headset microphones, both cameras, volume buttons, GPU, sensors, the root on a NAND partition of its own (raw NAND); boots from iOS without a computer | [docs/k93-bringup.md](docs/k93-bringup.md) |
| iPhone 11 | iPhone12,1 | Apple A13 (T8030) | n104ap | shell, network over USB, touch, XFCE, Wi-Fi, Bluetooth, internal storage | [`a13/`](../a13/README.md) |

The iPad 2 is the tree's second board, tested on one device (iOS 6.1.3,
jailbroken): it starts from that iOS, which stays installed and working --
see [K93 bring-up and limitations](docs/k93-bringup.md).

## Current Status

- [x] checkm8 via Raspberry Pi Pico (checkm8-a5)
- [x] Full boot chain: checkm8 (Pico) or kDFU → patched iBSS → autogo iBEC → staging-bundle → Linux
- [x] Linux 6.12 boots on hardware
- [x] Apple DeviceTree fully parsed, all hardware addresses extracted
- [x] Custom Linux DTS (memory, UART0, AIC1, simplefb, PL310 L2, dwc2, SPI, I2C)
- [x] Custom AIC1 interrupt controller driver
- [x] **Interrupts actually reach the CPU** — see *The AIC problem* below
- [x] **A working system tick** — the AIC's own timer, read out of iBoot; see *The timer problem* below
- [x] **Correct wall-clock time** — calibrated 24 MHz clocksource + sched_clock
- [x] Serial output via DCSD cable — kernel logs confirmed
- [x] simplefb framebuffer — `/dev/fb0`, Tux on screen, blinking cursor
- [x] Alpine Linux 3.24 embedded initramfs
- [x] Interactive shell on tty0 (framebuffer console)
- [x] **USB gadget enumerates** — dwc2 peripheral mode, full SET_CONFIGURATION
- [x] **Interactive shell over USB** — CDC ACM, `screen /dev/cu.usbmodem* 115200`
- [x] **USB networking** — CDC ECM on the same port as the console (`g_cdc`),
      10.55.0.2, ~0.7 ms RTT to the host
- [x] **SSH** — dropbear, key-only, over the USB link
- [x] **`apk` works on the device** — the whole Alpine repository, over the cable
- [x] **NFS root** — the root filesystem lives on the host's disk, so installed
      packages survive a reboot and the disk is no longer 512 MB of RAM
- [x] `/bin/peek` — MMIO poke tool in the initramfs for live hardware probing
- [x] **The boot chain regenerates from a stock IPSW** — `./cascadia a5 firmware`
      decrypts and patches iBSS/iBEC from the user's own firmware, verified
      byte-for-byte and booted on hardware. No Apple binaries in this repository
- [x] **Touch** — multi-touch on `/dev/input/event0`, 60 Hz, up from boot. The
      digitizer is brought up the way iOS does it, recorded from iOS's own
      driver trace. The digitizer's firmware comes out of the user's IPSW with
      the boot chain; the panel's calibration is a default one, or the iPad's
      own from its jailbroken iOS (`./cascadia a5 mtcal`, optional). See
      `docs/research/p105-z2-boot.md`
- [x] **On-screen keyboard** — `fbkeyboard` under the console on the glass,
      in the image and up from boot, NFS root or not (navigation gestures:
      the upper terminal screen acts as an invisible 3×3 directional touch grid:
      top/bottom for Up/Down arrow history, left/right for Left/Right cursor movement,
      center for Enter, and corners for Home/End/PageUp/PageDown)
- [x] **A desktop** — Wayland: labwc on the GPU, started at boot, waybar
      with Wi-Fi and Bluetooth menus, wvkbd as the keyboard, fuzzel as the
      apps' list, task-killer as the way out of a program that holds the
      screen (`tools/desktop/labwc/`, `desktop`); see QUICKSTART
- [x] **Linux hosts** — build, flash, `./cascadia a5 net` and `./cascadia a5 nfs` on
      Linux as well as macOS (walked on Arch; Ubuntu used by a second tester)
- [x] **Both cores** — CPU1 comes up at boot, idles the way XNU does, and
      hotplugs off and on; see *The idle problem* below
- [x] **The L2 cache** — 1 MB, set up the way iOS does it; gzip runs 2.4×
      as fast as before. See *The cache problem* below
- [x] **Wi-Fi** — BCM4334 on HSIC behind EHCI (not SDIO, as first assumed),
      firmware and NVRAM out of the user's IPSW; `wlan0` joins 2.4 and 5 GHz
      networks, DHCP and all (`iw` and `wpa_supplicant` are in the image, so
      it works from a RAM boot too; `wifi connect SSID PASSWORD`). WPA2 and open networks; 38 Mbit/s in, 21 out,
      10 minutes of ping without a loss. A chip that does not come back on
      the bus at boot is power-cycled by itself (`wifi reset` by hand). See
      *The Wi-Fi problem* below. The CLM blob does not load (this firmware
      refuses `clmload`)
- [x] **Bluetooth** — the BCM4334's other half, on UART1 at 1.5 Mbaud
      through `hci_bcm`, its patchram cut out of the user's IPSW (iOS's
      BlueTool). LE and classic; an LE keyboard pairs and types into the
      console. bluez is in the image: `bluetooth pair NAME`, `bluetooth auto
      on` to have it back at every boot. See `docs/research/p105-bluetooth.md`
- [x] **Buttons and backlight** — Home, Hold, volume and the side switch are
      `gpio-keys`. The side switch picks what volume up/down set: with its
      orange mark showing, the backlight (32 steps, 1 to 400 nits); the other
      way, the speakers' volume (16 steps of 4 dB, and off). Hold switches the
      screen off and on and ignores the touchscreen while it is dark
      (`/sbin/p105-keys`, started at boot); Home held is the rotation lock.
      The backlight is `/sys/class/backlight/apple-pmu-wled`, 0..2047, the
      PMU's LED current DAC; see `docs/research/p105-backlight.md`
- [x] **The accelerometer, the screen turned with it** — an ST LIS3DSH on
      the third I2C bus, read through IIO (`st_accel`, the part added to
      it). On the desktop the screen and the touch turn with the iPad
      (`autorotate`); the rotation lock is a panel button, or Home held. See
      `docs/research/p105-sensors.md`. The gyro, the light sensor and the
      compass are found, not driven yet
- [x] **On-screen game controls** — `screenpad`: buttons, d-pads and sticks
      of a preset you make on the iPad (`screenpad-editor`), semi-transparent
      over a fullscreen game. The GPU driver blends them into every frame it
      puts on the screen, so no compositor is needed (SuperTux's menu: about
      2% of its frames). They send keys or an Xbox-style gamepad. See
      `docs/research/p105-screenpad.md`
- [x] **Speakers** — ALSA card `iPadMini`: both speakers, DMA, 32/44.1/48 kHz;
      `aplay`, SDL and OpenAL play through it, several at once (dmix);
      alsa-utils and the mixing come with the image. See
      `docs/research/p105-audio.md`
- [x] **Battery gauge** — the bq27540 on its one-wire HDQ bus:
      `/sys/class/power_supply/battery` (charge, voltage, current,
      temperature, cycles), so `fastfetch` and desktop panels show it.
      A full charge lasts about 5½ hours with the screen off, 4½ at medium
      brightness and 2 at full (idle, Wi-Fi up)
- [x] **Charging** — `apple-pmu-charger` (liquidmetal-Hg, issue #23): iBEC
      leaves the PMU's USB input limit (`0x3d`) at about 100 mA, so the iPad
      drained on any cable; the driver ramps it the way iBEC does, to
      1000 mA from boot, and backs off for that cable when the supply sags.
      From a Mac's USB-C port the battery takes +620 to +750 mA (it drained
      at −240 before). `/sys/class/power_supply/apple-pmu-usb`; more than
      1 A from a big charger by hand (`max_input_ma`, `input_current_limit`)
      — a host port and a charger are not told apart yet. See
      `docs/research/p105-charging.md`
- [x] **Power off** — `poweroff` switches the PMU off the way iOS does
      (`apple-pmu-i2c.c`); Hold starts the iPad again, into iOS. No restart
      yet: `reboot` powers off as well, and says so
- [x] **iOS's own files, read-only, straight off the NAND** — `ios mount`
      puts iOS's System partition on `/mnt/ios`: the NAND's PPN protocol,
      iOS's FTL, LwVM and HFS+ including HFS+ compression. Linux never writes
      to iOS's partitions. See *The NAND problem* below. iOS's Data partition
      is encrypted file by file and does not mount yet
- [x] **The NAND as Linux's own disk, next to iOS** — a kernel driver for
      the PPN chips and iOS's own flash translation layer
      (`drivers/mtd/nand/apple`, written from a specification), writing only
      to a volume of its own: the installer shrinks iOS's Data and adds an
      LwVM volume "Linux" (8 GiB by default), ext4. iOS keeps working and
      keeps its data. Checked on iOS 8.4.1 only; other versions were not
      tried and most likely do not work, but a jailbroken iOS 9 goes back to
      8.4.1 with Legacy iOS Kit through kDFU, no microcontroller needed
      ([docs/research/p105-nand-other-ios.md](docs/research/p105-nand-other-ios.md)).
      See *Where Linux keeps its files* below
- [x] **Started from iOS, no computer** — the Cascadia app (`app/`) runs
      kloader into a patched iBEC that loads Linux from iOS's System
      partition; the app also updates that kernel from the newest release
      (checked by SHA-256, with this iPad's own layer kept) and rolls it
      back
- [x] **USB host mode** — the Lightning port as a host, switched at run
      time (`usb-host on` / `off`, or at every boot with
      `/etc/usb-host/auto`). The host is not dwc2 but EHCI's port 1, with
      OHCI0 for full- and low-speed devices: usb-complex USB_CTL bit 0 hands
      the OTG PHY over, as iOS's USB arbitrator does for a host cable. A
      CP2102 USB-serial adapter is `/dev/ttyUSB0`, 142 round trips a second
      at 250000 baud without a loss; ACM, CH341, FTDI, CP210x, PL2303 and
      USB disks are in the kernel. The
      iPad puts no 5 V on the port: with a plain Lightning–USB-A cable (not
      an OTG adapter, which needs a Tristar driver Linux does not have) and
      5 V spliced into the cable's VBUS, the device is powered and the iPad
      charges while it hosts. See `docs/research/p105-usb-host.md`
- [x] **Cameras** — `/dev/video0` the rear (5 MP, up to 2592x1944) and
      `/dev/video1` the front (1.2 MP), YUYV, V4L2: the A5's camera ISP runs
      iOS's own firmware behind its IOMMU, as on the iPad 2, with the mini's
      sensors, their set-files and MIPI settings, and every size scaled by
      the firmware from the sensor's whole picture. The firmware and the
      set-files come out of the IPSW with `./cascadia a5 firmware`. See
      `docs/research/p105-camera.md`
- [x] Graphical Acceleration (SGX543MP2) — **the GPU draws** (2026-10-02).
      A kernel driver (`drivers/gpu/drm/apple-sgx`)
      powers the GPU with iOS's own sequence and boots **iOS's own GPU
      microkernel** (taken from your IPSW by `./cascadia a5 firmware`); the
      shaders and the frame's state are this repository's own (a USSE
      assembler and PDS builder, checked word by word against iOS's GL
      driver), with the kernel's share computed by running the kext's own
      code under an emulator. On that sat `sgx2d` first, a small 2D
      library (textured quads, colour modulation, three blend modes, full
      screen); OpenGL came after (below). Set up with one command, `./cascadia
      gpu`; details: [docs/GPU.md](docs/GPU.md); how it was found, wrong
      turns included: [docs/research/p105-gpu.md](docs/research/p105-gpu.md)
- [x] OpenGL through Mesa — **the system's OpenGL: ES 1.1 and 2.0, desktop
      2.1 through GLX and EGL** (2026-10-15). A Gallium driver in
      [mesa/](mesa/) with its own shader compiler (NIR to the GPU's USSE code:
      branches, loops, texture lookups, derivatives) on the kernel's DRM
      render node; `./cascadia a5 dev mesa` builds it and makes it the system's.
      **The desktop (labwc) composes on the GPU**, its Wayland programs
      beside it; SuperTux through SDL's GL renderer.
      **`tux-gpudemo`**, the GPU demo: Tux going round, his light baked, at
      about 58 fps fullscreen ([docs/GPU.md](docs/GPU.md#the-demo); the model:
      teutekeune).
      Measured: dEQP-GLES2 16 859 of 16 950 run, piglit's GL profile 774
      passing of the ~960 a 2.1 part runs. Not there yet: flat shading,
      logic ops, discard writing no depth, polygon offset, 3D textures,
      border colours, occlusion queries (most of it waits for a capture of
      iOS's driver). How it was found:
      [docs/research/p105-mesa.md](docs/research/p105-mesa.md)

## Where Linux keeps its files

Two places, and `./cascadia a5 install` asks which (NAND is the one it
recommends):

| | **NAND** (the iPad itself) | **NFS** (your computer) |
|---|---|---|
| Linux's root | an ext4 volume "Linux" on the iPad's flash, beside iOS's | the host's disk over the cable |
| Started by | the Cascadia app on iOS: one tap, no computer | `./cascadia a5 flash --kdfu` (or a Pi Pico) |
| Speed | ~8 MB/s read, 8–10 write (no DMA yet) | 8.9 MB/s read, 7.0 write |
| iOS | stays, with its data; Data is smaller by the volume | untouched |
| The kernel's updates | the app, from the newest release (and back) | the computer |

Without either, Linux runs from RAM and forgets everything at reboot.

**The NAND route is checked on iOS 8.4.1 only.** Other iOS versions have not
been tried, and most likely do not work anyway; the installer and the app
refuse them. Fortunately an iPad on a jailbroken iOS 9 can go back to 8.4.1
with [Legacy iOS Kit](https://github.com/LukeZGD/Legacy-iOS-Kit) through kDFU,
no microcontroller needed. The NFS route works from any jailbroken iOS 7–9.

### How the NAND is shared with iOS

The hard part was never Linux's bytes landing on iOS's: it is that iOS's
flash translation layer is **global**. `ndrG` gives the FTL 2127 of the 2128
blocks, it is log-structured — every 4 KB page carries a sequence number and
an LBA, live data is whichever copy has the highest sequence, and LBAs are
striped across all four dies — so any write allocates blocks, updates the
shared context and levels wear for the whole disk, iOS's partitions included.
A mistake there does not corrupt one partition, it corrupts the map for all of
them, and kDFU with it.

So Linux writes through iOS's own FTL, exactly as iOS would, with its rules
kept: the kernel driver (`drivers/mtd/nand/apple`: the PPN chips and the FTL,
our own, written from a specification) mounts the FTL, writes only to the LwVM
volume named "Linux", and leaves the FTL's context in a state iOS boots from;
iOS has been booted on a context Linux wrote, many times. Making the volume
is the riskiest step and is done once, by the installer: iOS shrinks its own
Data partition (`cascadia-hfs`, on iOS), then Linux writes a new LwVM
partition table that iOS's own validator (run in Unicorn on the computer)
accepts first, and every write asks first. Block 0 (syscfg, NVRAM, the
bootloaders) is never touched. The findings the driver builds on (the PPN
protocol, iOS's FTL, its first writable path) are crystal-lized's.

Starting it without a computer: the Cascadia app runs kloader (as root) into
a patched iBEC, which loads `/kernelcache` from iOS's System partition, a
Linux boot bundle wrapped as one. Its first stage mounts the FTL and switches
to the "Linux" volume.

### How fast each one actually is

Measured on the device, 2026-09-29 (the NFS row again 2026-10-24, the NAND root
2026-11-09):

| Where | Write | Read |
|---|---|---|
| RAM (`tmpfs`) | 272.8 MB/s | 415.4 MB/s |
| NFS root, over the Lightning cable | 7.0 MB/s | 8.9 MB/s |
| The NAND root (ext4 through the FTL driver) | 8–10 MB/s | ~8 MB/s |
| The NAND, read-only, userspace PIO (no FTL) | — | 14.6 MB/s |
| A USB flash drive in host mode | *not measured yet, see below* | |

NFS is not what limits the second row: neither the rsize nor the readahead
changes it, ssh is slower still, the CPU sits idle and the Mac's nfsd at 8%,
and the gadget's ten receive requests are queued at every sample. The USB
controller's DMA is. dwc2 moves what arrives from its 2 KB receive FIFO to
memory in AHB bursts, and `snps,dwc2`'s default is INCR, bursts of no stated
length, which this bus takes a beat at a time: the FIFO drains slowly and the
iPad NAKs the Mac's packets meanwhile. In 16-beat bursts (INCR16) the root
read 27 MB/s and wrote 18, with INCR4 23 -- and for a day the link was CDC
NCM instead of ECM as well. It did not hold: now and then every transfer from
the iPad to the host stopped for good, the network's and the ACM console's
alike, and the NFS root with them -- once 34 s after a boot with nothing else
going on, once overnight, again 35-40 s after a boot with INCR4. Reverted
(2026-10-24): ECM and the default bursts, which ran for weeks. The bursts are
still the way to a fast link, once what stops the transmit side is found.

The NAND's rows are the CPU moving every byte (no DMA yet): the raw read in
the last row shows the chips have more to give than the driver takes today,
and DMA is where the rest is.

### A USB flash drive

Host mode works (`usb-host on`, `docs/research/p105-usb-host.md`), so this is
a measurement nobody has made yet: the port's host is EHCI (USB 2.0 high
speed), and the stick needs 5 V on the cable's VBUS from outside, since the
iPad does not power its own port.

## Seven problems worth reading about

Most of the interesting work in this port was not writing drivers. It was
finding out why perfectly correct drivers did nothing.

### 1. The AIC problem — no interrupt ever reached the CPU

For weeks, `/proc/interrupts` was zero on every line, IPIs included. USB never
enumerated, touch never fired. The working theory was a hardware gap between
the AIC output and the CPU's nIRQ pin.

It was not hardware. `kernel_init()` carries two Apple-specific blocks, and the
second one runs immediately before `do_initcalls()`:

```c
apple_aic1_quiesce();           /* MASK_SET all, TARGET_CPU=0 all, drain, CFG &= ~ENABLE */
apple_aic1_hw_quiesce_quiet();  /* ...and again through a static mapping */
early_boot_irqs_disabled = false;
local_irq_enable();
```

Nothing turns the controller back on. By the time any driver called
`request_irq()`, `AIC1_CONFIG.ENABLE` was 0 and every line's `TARGET_CPU` was 0 —
no core selected. A second, independent bug: `aic1_irq_unmask()` wrote only
`MASK_CLR` and never touched `TARGET_CPU`, so even an unmasked line had no route.

The fix is `apple_aic1_rearm()` — mask every line, point every `TARGET_CPU` at
CPU0, drain `EVENT`, unmask IPIs, re-enable the controller — called right before
`early_boot_irqs_disabled = false`, plus a `TARGET_CPU` write in the unmask path.

```
AIC1-REARM: CONFIG=0x10773 (ENABLE=1) all lines masked, TARGET=CPU0, IPI live
LATE-SMOKE: CPSR=0xa0000053 (I=0) handler_entries=27
IRQ: 50:  116  APPLE-AIC1  11 Edge  36100000.usb
```

27 real hardware interrupts had already been taken before the smoke test even
ran. The hardware had been fine the whole time.

### 2. The timer problem — the timer was in the one block nobody scanned

With interrupts working, the system still had no clockevent: `jiffies` frozen,
`msleep()` never returning, `sleep` hanging forever. Every timer the datasheets
and the device tree pointed at was tried on real hardware, and every one of
them failed (table below).

For a while the tick came from an unlikely place: **the USB controller's
Start-of-Frame interrupt**. At high speed dwc2 sees one SOF per 125 µs
microframe — a free, hardware-accurate 8 kHz interrupt — and a clockevent built
on it made `sleep` work. The first sign it worked wasn't a log line; it was the
framebuffer cursor starting to blink. It also meant no tick at all without a
USB host enumerating the gadget, and 8000 interrupts a second to pay for it.

The real timer lives inside the interrupt controller, and the way to it was to
read iBoot rather than XNU. XNU reaches hardware through IOKit mappings and
never names a register; iBoot uses literal addresses, so its AIC driver in
iBEC reads straight off the page:

```
timer_get_ticks   hi=[AIC+0x28]; lo=[AIC+0x20]; hi2=[AIC+0x28]; retry while hi != hi2
tick_rate         return 24000000
deadline_enter    [+0x2014]=~0; [+0x2010]|=1; [+0x2018]=1; [+0x2014]=deadline-now
timer ISR         [+0x2010]&=~1; [+0x2018]|=1; callback()
IRQ dispatch      EVENT 0x00070001 -> the timer
```

A 64-bit timebase at 24 MHz, and a one-shot countdown that fires as an AIC
event of a type — 7 — the Linux driver had never been told about. Linux drives
it through the per-CPU copy of that block at `AIC+0x5010`; the alias at
`+0x2010` that iBoot uses reads as zeros from Linux. It registers only after a
self-test shot comes back:

```
AIC-TIMER: cpu0 window 0x5000: a 10 ms shot fired after 10003 us (CFG was 0x0)
AIC-TIMER: PASS -- clockevent registered at 24 MHz, rating 400.
```

The SOF tick is kept as the fallback for a boot where that self-test fails.
Otherwise it costs nothing: dwc2 enables Start-of-Frame interrupts only when
the AIC timer did not come up.

### 3. The clock problem — `sleep 1` took 14 seconds

With a tick running, wall-clock time was still wrong by an order of magnitude.
The clocksource was PMCCNTR, the Cortex-A9 cycle counter — and PMCCNTR **stops
in WFI**. Every idle period simply vanished from the kernel's notion of time.

The replacement came out of the failed watchdog investigation. The Apple
watchdog block at `0x3F103020` turned out to contain the only free-running
register in the entire 28 KB PMGR window: a 24 MHz counter. A scan of all 7168
words confirmed there was nothing else.

```
CALIB: 50000549 CPU cycles per 1200013 ticks of 24 MHz => CPU = 1000000146 Hz
```

So PMCCNTR is now calibrated against that counter at boot (the old hardcoded
"1 GHz guess" turned out to be right to 0.6 ppm — but it's a measured fact
now), and the 24 MHz counter itself became the clocksource
(`apple-wdt-24m`, rating 350), `sched_clock` and — since PMCCNTR is per core
and CPU1 does not run it — the delay timer too. It keeps counting in WFI.

Verified by stopwatch.

### 4. The idle problem — the second core died every time it rested

Starting CPU1 turned out to be the easy half. iOS does it by writing the core's
bit to PMGR `+0x1214` and then `+0x1220`, and the core leaves reset at physical
address 0 — an alias of the first page of DRAM, where Linux now keeps a
two-word trampoline. CPU1 printed its banner, took IPIs, went idle — and within
a few milliseconds the whole machine stopped, with no panic and no output.
Onlined by hand on a running system, it stopped at once.

The answer came from a debugger this device turned out to have. CoreSight is
open on it (`DBGAUTHSTATUS = 0xff`), so from userspace on CPU0 the other core
can be halted, its registers and CP15 read, and its MMU asked to translate
(`tools/cpudbg.c`). With that and a bare-metal stub run on CPU1 step by step
(`tools/cpu1probe.c`), the behaviour showed itself:

```
stub on CPU1 reaches WFI      SCU CONFIG 0x531 -> 0x511   CPU1's debug block reads 0
IPI sent to CPU1              starts 1 -> 2               it came back through reset
same stub waiting in WFE      SCU CONFIG 0x531            still on, SEV wakes it
```

**The PMGR powers CPU1 off the moment it executes WFI** — CPU0 is left alone —
and powers it back on, through reset, when an interrupt arrives for it. That is
XNU's deep idle. Linux's idle loop is a plain WFI, so every time CPU1 rested it
lost its L1 cache, dirty lines and all, and the next timer tick sent it through
`secondary_startup` a second time.

So CPU1 now idles the way XNU does: `cpu_suspend()` saves its state, L1 is
cleaned and the core leaves coherency, the trampoline is pointed at a resume
entry, and then WFI. When an interrupt powers it back on, it invalidates L1 and
its SCU tags and returns through `cpu_resume` as if WFI had just finished.
Thousands of power-downs a minute, and a stress test of parallel hashing and
forks runs about 1.9× as fast as on one core, with every result correct.

Two smaller traps on the way. The AIC timer used to register after
`smp_init()`: one core survives the stretch without a tick, but two cannot
finish an RCU grace period, so it registers first now. And reading another
core's AIC `EVENT` register takes its pending interrupt away — an IPI taken
that way left CPU1's IPIs masked for good, which a debug probe did for a
while.

### 5. The Wi-Fi problem — the one line iOS adds

The Wi-Fi chip, a BCM4334, is not on SDIO but on HSIC, port 3 of the EHCI
controller. Its firmware and NVRAM come out of the user's IPSW, picked the way
iOS's own driver table picks them (`wifi/4334b1/borg.trx` with the module's
`borg-t-st.txt`), and `brcmfmac` loads them. Getting that far took a few of
Apple's own habits: HOST_READY on GPIO 50, a forced resume before every reset
of the HSIC port (the ADT's `hsic-port-errata`), and the NVRAM appended to the
TRX image with its length in `offsets[2]`.

Then the firmware started, re-enumerated, answered the bus — and died on the
first command, every time. The console it leaves in chip RAM showed the
Wi-Fi half of it (`wl`) never attaching. One by one, these were ruled out: the
firmware (iOS 6.1's fails the same), the NVRAM pairing, iOS's exact download
sequence, framing, timing, the 32 kHz sleep clock, every LDO the PMU has.

The answer was in a function of iOS's driver called `editFirmwareTRXHeader`,
the one that appends the NVRAM — and in what that NVRAM is missing. Apple's
module files carry no MAC address; it lives in the device's syscfg, and iOS
adds it. Without `macaddr=` the firmware never brings `wl` up, and the first
ioctl lands in an empty protocol layer. One line in the NVRAM:

```
brcmf_c_preinit_dcmds: Firmware: BCM4334/3 wl0: Feb  6 2015 23:29:25 version 6.25.65.182 (r532850)
```

The build uses a locally administered `02:10:5a:05:00:03`; `WIFI_MAC=` puts the
iPad's own in instead.

One more thing stood between that and a network: every join failed with a
lone `SET_SSID` event, status FAIL. The radio was fine — the firmware's own
counters, read through `brcmfmac`'s vendor command, showed probe requests
going out and answers coming back. `brcmfmac` turns cfg80211's "automatic"
authentication into the firmware's `auth = 2` (try shared key, then open), and
this firmware never gets through authentication that way; asked for open
system it connects at once. Without a WEP key there is nothing for "automatic"
to choose, so it is open system now:

```
wlan0: connected to 50:c7:bf:31:b3:03
udhcpc: lease of 192.168.0.195 obtained from 192.168.0.1
round-trip min/avg/max = 2.599/3.383/4.891 ms
```

And one thing between that and a Wi-Fi that is there every time: now and
then the chip did not come back on the bus after its firmware started, and
powering it off and on — the only way back — worked 3 times in 10. A regmap
trace showed the PMU's REG_ON register (0x64) keeping its old value after the
write that clears it. The PMU was not at fault: the I2C driver called a write
done once the controller's FIFO had the bytes, while they still had ~300 µs to
go on the wire, and began the next transfer with a controller reset — cutting
the write off whenever another one followed within that time, as the
regulator core's read of the next register did. With a millisecond after
every write before the next transfer, 10 power cycles in 10 bring the chip
back, and the `wifi` tool does that by itself when it has not come up.

### 6. The cache problem — a megabyte of L2, off the whole time

The A5 has a 1 MB L2 cache, a PL310. For weeks the device tree said iBoot had
already turned it on and Linux should leave it alone. It had not: its control
register read 0. Every cache miss went to DRAM.

Turning it on took what iOS 6.1's own L2 driver does: the latencies from the
ADT, clock gating without standby, and two writes to a block of Apple's next
to the PL310 — the ADT's `pl310` node has two register ranges, and the driver
calls the second one CIF — right before the enable bit:

```
L2 CIF: +0x1020 0x0 -> 0x1, +0x1120 0x0 -> 0x80000100
L2C-310 cache controller enabled, 16 ways, 1024 kB
```

One core was fine at once. Two cores under load crawled: a stress run that
took 82 s without the L2 took 866 s with it, both cores mostly idle, and
`/proc/interrupts` showed not one IPI taken. Counters in the AIC driver told
it plainly — sent, never received — while the very same write from `/dev/mem`
got through.

The register that sends an IPI sits in an AIC window that tells CPUs apart by
who is writing. The kernel mapped the AIC as Device memory, and with the L2 on,
those writes pass through the PL310's store buffer and arrive at the AIC as
nobody's. `/dev/mem` maps strongly-ordered, which the PL310 does not buffer.
So the AIC is strongly-ordered now. Underneath was a second bug that the L2's
timing only exposed: an IPI a CPU sends itself must use the AIC's SELF bit,
not its own number, or it is dropped — and `ipi_mux` never resends an IPI
it believes is pending, so one lost IPI meant that kind of IPI was gone for
good.

| | no L2 | L2 |
|---|---|---|
| `gzip -1`, 16 MB | 9.03 s | 3.83 s |
| `md5sum`, 16 MB | 0.26 s | 0.18 s |
| two-core stress test | 82 s | 64 s |
| CPU0 busy reading over NFS | 96% | 34–47% |

On the desktop it shows as programs starting about twice as fast.

The L2 still prefetched nothing: iOS's ADT has data and instruction
prefetch on, the device tree here had not asked for it. On the iPad 2
(2026-11-12) it does now — musl's `memcpy`, which has no preloads of its
own, copies 3 MB at ~580 MB/s instead of 233
([research/p105-mesa.md](docs/research/p105-mesa.md) M46).

### 7. The NAND problem — reading iOS's disk without iOS

The iPad's 16 GB are two Hynix packages of PPN NAND ("physical page NAND"),
one per bus of Apple's H2FMI controller. PPN puts a controller inside the
package that does ECC and bad blocks and speaks its own command set on top
of Toggle DDR. iOS never drives it from the CPU at all: an I/O coprocessor
does. What does drive it from the CPU is iBEC, which carries iOS's whole read
path to load the kernel with — the H2FMI and PPN drivers, the flash
partitions, the VFL, the FTL, HFS+. Every command sequence here was read out
of it: read ID (the chip answers `PPN` 1.5.5, each byte twice, as DDR does),
`EE <feature> E7` for the firmware version, `0A <row> 37` then `7A` to read
a page. Two lessons came with them: reading from a chip select with no chip
behind it leaves the controller waiting forever for a strobe nobody drives,
and two programs sharing one bus leave both the controller and the chip
confused until the next boot.

A page is 16 KB with 64 bytes of FTL metadata, laid out as four times 1024
data, 16 metadata, 3072 data. The metadata turned out to be plain: a type, a
48-bit write sequence and the LBA. So there is no need to decode Apple's FTL
context at all: the live copy of every LBA is the one with the highest
sequence. `iosnand` reads every page's metadata once (12 minutes), keeps the
table, and on later starts reads only the first page of each block — a block
the FTL erased and wrote again has a new sequence there — plus the write
pointer of the blocks that were still filling: a second when nothing
changed, 19 s after iOS has run for a while. It serves disk0's LwVM
partitions as NBD devices, read-only.

The System partition is HFSX, and 91% of its files (52 580 of 57 965) are
HFS+ compressed — zlib in an extended attribute or in the resource fork, with
an empty data fork, which Linux read as empty files. `fs/hfsplus/decmpfs.c`
inflates them.

Checked against an offline rebuild from a full raw dump of the NAND (17.9 GB,
mounted on the Mac, where the dyld shared cache's own SHA-1 page hashes and
`codesign` agree with it): 17 285 files of the System partition, 596 MB, read
byte-identical on the device, 15 010 of them compressed.

That was reading. Writing came later, and in the kernel: the driver in
`drivers/mtd/nand/apple` speaks PPN and runs iOS's FTL, writes and all, so
that Linux can keep its own root on the NAND beside iOS (*Where Linux keeps
its files*, above). With it, `ios mount` goes through the FTL and takes a
second from the first boot on.

## Negative results

Kept deliberately. Knowing what doesn't work on this silicon is most of the value.
The timer that does work is not in this table — it was never in the search
space; see *The timer problem*.

| Candidate timer source | Verdict |
|---|---|
| Apple watchdog @ `0x3F103020` | 24 MHz counter and comparator both **work** — `RESET_EN` reboots the device on schedule. The interrupt half is simply not wired on wdt v1: every combination of `{+0x04, +0x08} × CTRL {0x1, 0x8, 0x9, 0xc}` was tried, `IRQ_STATUS` never latched, AIC hwirq 4 never fired. PMGR gate for clock-id 4 reads `0x2ff` (on), so it isn't gating. |
| Rest of the PMGR window (28 KB) | Exactly one free-running register in the whole window — the same counter. |
| A9 private timer `PERIPHBASE+0x600` | Reads zero, writes don't stick. PERIPHCLK is not supplied. |
| A9 global timer `PERIPHBASE+0x200` | Same. |
| PMU overflow (nPMUIRQ, hwirq 135) | `PMCR N=6` but `PMCEID0=0x0` — **no architected events implemented at all**, CPU_CYCLES included. The counter never counts, so it can never overflow. |

The A9 private memory region is alive — SCU at `+0x000` reports `CTRL=0x2d`,
`CFG=0x511` (two cores, CPU0 in SMP), and the GIC CPU interface at `+0x100`
answers sensibly. It's specifically the timers that are dead.

**Starting CPU1 took the wrong path for a long time.** ~20 lab iterations
went into PMGR `+0x1008`, start addresses planted at `+0x6008..0x603c` and
AIC `IPI_SEND` before iOS 6.1's kernelcache showed the real sequence
(`+0x1214`, `+0x1220`). The release mechanism was never in SecureROM. The
notebook, wrong turns included, is `docs/research/p105-smp-bringup.md`.

**The touch clock cannot be inherited from iOS.** Reaching DFU through
`kloader`, from a jailbroken iOS where the digitizer is running, does not carry
that state across: SPI1 (`0x32100000`) and the touch clock (`0x33500300`) read
back `0xd00c3ccc` in every word, which is what the bus returns for an address
nobody answers -- an address that is nothing at all returns the same, while
PMGR, GPIO and UART0 read normally in the same boot. iBSS and iBEC reset the
clocks whatever iOS had powered. (Moot now: the clock was never what stopped
touch -- a 5 V LDO no device-tree function names, the calibration, and two
reports iOS userspace sets were.)

**No free USB host port.** The ADT puts the Wi-Fi part (`wlan`) as a child node
of `usb-ehci` — BCM4334 is HSIC-attached, not SDIO — and that is EHCI's only
child: ports 1 and 2 are not described, so nothing is wired to them. Anything
plugged into the Lightning port therefore has to come from dwc2 in host mode,
which is mutually exclusive with the ACM console and the network there.

That was written when the cable was the only way in, and the first half of it
was wrong: the ADT does describe port 1, as `usb-ehci-port1` beside the Wi-Fi
chip's node, with `usb-ohci0-port1` as its companion, and that port *is* the
Lightning port once usb-complex's USB_CTL bit 0 hands the OTG PHY over --
which is how iOS hosts a camera adapter. dwc2 itself refuses to be a host
here (every host register access is a mode mismatch). Nor is VBUS the PMU's
job: a Lightning iPad never puts 5 V on its power pin, only accessory power on
an ACC pin. With a plain cable the device is powered from outside, and the
same 5 V charges the iPad (`docs/research/p105-usb-host.md`).

## Technical notes

Every address below was read out of Apple's DeviceTree, not transcribed from a
datasheet.

| Peripheral | Physical | Notes |
|---|---|---|
| UART0 | `0x32500000` | boot-console, `earlycon=s3c6400`, IRQ 21 |
| AIC | `0x3F200000` | Custom `aic,1` driver (not the arm64 mainline one). 64-bit 24 MHz timebase at `+0x20`; per-CPU timer at `+0x5010` is the tick |
| dwc2 USB | `0x36100000` | IRQ 11 → hwirq 50. Peripheral mode. Its Start-of-Frame is the fallback tick |
| OTG PHY | `0x36000000` | Register map recovered empirically from live iBoot DFU |
| Watchdog / 24 MHz counter | `0x3F103020` | IRQ 4 (dead). Counter is the clocksource |
| PMGR | `0x3F100000` | ADT `device_type = "timer"`. Clocks not modelled — iBoot leaves ours ungated. Core start: mask to `+0x1214`, then `+0x1220`; off `+0x1210` |
| Reset page | `0x80000000` | A core leaves reset at physical 0, an alias of this page; reserved, holds the SMP trampoline |
| SCU | `0x3E100000` | CBAR. `CONFIG` bits 7:4 show which cores are in SMP right now |
| CoreSight | `0x3D230000` | Cortex-A9 debug, CPU0; CPU1 at `0x3D232000`. Fully enabled — `tools/cpudbg.c` |
| PL310 L2 | `0x3E000000` | Off when iBoot hands over; enabled with the ADT's latencies (tag 0x110, data 0x120) |
| L2 CIF | `0x3FD00000` | Apple's, the ADT `pl310` node's second range: `+0x1020 = 1`, `+0x1120 = 0x80000100` before the L2 goes on |
| Framebuffer | `0x9F6FC000` | 768×1024, stride 3072, a8r8g8b8 |
| SPI1 (touch) | `0x32100000` | IRQ 29 |
| EHCI (HSIC) | `0x36400000` | Port 3: the BCM4334 Wi-Fi chip. REG_ON is PMU GPIO 3, HOST_READY SoC GPIO 50 |
| GPIO | `0x3FA00000` | IRQ 119 |
| RAM base | `0x80000000` | 512 MB |

Boot chain: checkm8 (Pico) or kDFU → patched `iBSS` → `iBEC.patched.autogo.lk.dfu` →
`staging-bundle.bin` → `staging-loader.bin` → `zImage-dtb` at `0x80008000`.
Built on teutekeune/iBSSloader.

### apk runs on the device, not on the build host

Worth stating because it caused a wrong turn here: an Alpine armhf `apk` cannot
run on an Apple Silicon build host — there is no AArch32 EL0 on M-series, so no
32-bit ARM code executes there at all, natively or under Docker. That is a fact
about the host and only about the host. On the device `apk` is a native binary,
and the Alpine minirootfs already ships it along with the signing keys and a CA
bundle. Once there was a network, `apk add` simply worked.

What genuinely cannot come from apk is anything needed *before* apk can run:
dropbear (no network shell without it, no convenient apk without a shell) and
`mount.nfs` (the root filesystem cannot be mounted by a binary that lives on the
root filesystem). Those two are unpacked into the initramfs by
`scripts/apk-unpack.py`, which resolves shared-library dependencies out of
APKINDEX and the ELF headers without executing anything. Everything else is
`apk add` over ssh.

### The tick and the USB gadget used to be coupled

With the AIC timer they are not, and this section only matters again on a boot
where its self-test fails and the SOF fallback takes over — which is when it
matters most, so it stays.

On the fallback, the tick is the SOF interrupt; SOFs only arrive once the host
has enumerated the device, and the host only enumerates once a gadget driver
binds and pulls up D+ — **so the gadget must bind before `apple_sof_clkevt`
registers at `late_initcall`.** A legacy gadget (`g_cdc` here) binds from its
own initcall and satisfies that. A configfs gadget is bound by userspace
writing to `$GADGET/UDC`, which happens in `/init`, long after `late_initcall`:
the tick would look for SOFs, find none, decline to register, and the machine
would come up with frozen jiffies. Between a soft disconnect and the reconnect
inside `/init` there are no SOFs either, which is why the waits there are CPU
spins rather than `sleep`.

Two more gotchas worth recording:

- PMCCNTR is 32-bit at ~1 GHz, so printk timestamps wrap every ~4.3 s. A log
  that goes `4.32 → 0.03` is not a reboot.
- A shell arithmetic loop costs about 60 µs per iteration on this CPU. The spin
  delays in `/init` are sized from that measurement, not from a guess — an
  inherited "~200 ms" comment turned out to be 12 seconds and was, by itself,
  the entire slow USB bring-up.

## Building

**`./cascadia a5 install` does all of this in order** (it asks what it
needs and carries on after a stop); **[docs/QUICKSTART.md](docs/QUICKSTART.md)
is the walkthrough** — hardware,
host setup, the IPSW, pwned DFU, the first shell, and what the failures
look like. `install` takes the kernel, the desktop root and the iOS app from
the prebuilt release (`prebuilt/stable/`, `./cascadia a5 get`); what follows is
building them from source.

Needs git, docker (with a running daemon), python3 and rsync.  Everything else
happens inside the build image.  Verified on macOS/arm64 and Arch Linux/x86_64.

```bash
git clone https://github.com/rzxvx/Project-Cascadia.git
cd Project-Cascadia
./cascadia a5 doctor     # says what this machine is missing
./cascadia a5 kernel     # clone Linux, pinned to v6.12
./cascadia a5 rootfs     # build the Alpine armhf rootfs for the initramfs
./cascadia a5 build      # dtb + kernel + output/staging-bundle.bin
```

The iOS side (the Cascadia app, `app/build.sh`, and the volume helper
`cascadia-hfs`) builds on a Mac with Xcode, `ldid` and `dpkg`; BearSSL, the
app's TLS, is fetched on the first build. Elsewhere `install` takes both from
the release. A release itself is `./cascadia a5 dev release` (then
`dev promote` to make it the stable one).

`./cascadia a5 rootfs` also bakes in the two things that cannot be installed
afterwards: dropbear, authorised with this machine's own SSH public key, and
`mount.nfs`. Both need docker, and both are skipped with a warning rather than
a failure if it is not running -- the tree still boots and still gives a
console on the glass and over the cable.

Touch needs one file that cannot come from the IPSW: the iPad's own
multitouch calibration (syscfg `MtCl`). `tools/mtdump` saves it from the
device's jailbroken iOS; put it at `build/keep/lib/firmware/mtcal.bin` before
`./cascadia a5 build` (details in `docs/CASCADIA-CHEATSHEET.md`). Without it the
system boots as before, just without touch. `./cascadia a5 build` then refuses to
ship an archive that is missing stage 1, stage 2, the ACM console or the pinned
address, which is the check that was missing when a clean clone quietly built a
kernel around a pre-USB `/init`.

The kernel pin matters. Every edit to an existing kernel file is one patch
(`patches/tree/0001-cascadia.patch`) applied with `git apply`, so it either
applies or says why. Whole new files are copied separately. This replaced
anchor-matched insertion, which skipped a stale anchor silently — and the first
thing it skipped was the `apple_aic1_rearm()` call, so a clean tree built green
and took no interrupts at all. `./cascadia a5 build` re-checks both the config
symbols and the boot stamps in `vmlinux` for that reason.

Flashing needs the device, a Lightning cable, a way into pwned DFU, and pyusb
(the USB side is `lib/appleusb.py` at the repository's top: no irecovery):

```bash
./cascadia a5 firmware   # patch iBSS/iBEC out of your own IPSW
./cascadia a5 flash      # iBSS -> iBEC -> bundle -> loader
ssh root@10.55.0.2
```

`flash` ends by giving this machine `10.55.0.1` on the gadget's network
interface and waiting for the device to answer; `./cascadia a5 link` does only
that step. It has to happen on every boot, because the interface is recreated
each time the device enumerates, and without it `ssh` does not fail, it hangs.

Reaching pwned DFU has two routes. checkm8 on A5 needs hardware that drives USB
with tighter timing than a general-purpose host manages — a Raspberry Pi Pico,
or an Arduino with a USB host shield. If you have neither, `./cascadia a5 flash
--kdfu` goes the other way: from a jailbroken iOS, `kloader` boots a patched
iBSS directly, with no extra hardware.
[EverPwnage](https://github.com/LukeZGD/EverPwnage) jailbreaks A5 on iOS
7–9.3.6 untethered, so the device comes up jailbroken every time and this stays
a one-command step. Both are ours: the Pico runs LukeZGD's checkm8-a5 build and
`lib/appleusb.py` starts the iBSS on the pwned iPad; `tools/kdfu.sh` runs
kloader (fetched by hash, it has no licence) over ssh through usbmuxd.

The two routes do not take the same image. Anything sent after kDFU has to be
unencrypted: once iOS has booted, the AES GID key is gone, so a stock-layout
KBAG decrypts to nothing and the iBSS jumps into garbage — while the upload
reports a clean 100% upload and the device simply looks switched off. So
`./cascadia a5 firmware` packs the patched iBEC twice, once like the stock image
and once as a plain img3 with no KBAG, and `--kdfu` picks the second. Legacy
iOS Kit's own pwned iBSS is built the same way, which is the reason kDFU works
there at all.

No Apple firmware ships with this repository. `./cascadia a5 firmware` derives the
boot chain from an `iPad2,5_8.4.1_12H321_Restore.ipsw` you supply, and checks
the result against reference hashes. The pin to that build is not arbitrary: the
auto-go hook patches an address inside that exact iBEC.

The host-side network and NFS helpers (`./cascadia a5 net`, `./cascadia a5 nfs`) have
one script per host: `tools/mac-*.sh` (pf, nfsd) and `tools/linux-*.sh`
(iptables or nftables, nfs-utils).

## Repo layout

Paths are relative to `devices/a5/`.

```
patches/files/  new source files, copied verbatim into the kernel tree
                (irqchip/, mach-apple/, phy/, gpu/drm/apple-sgx/,
                mtd/nand/apple/ (the NAND and iOS's FTL), and the render
                node's uapi header) — the core of the port
app/            the Cascadia app for iOS 8: starts Linux, updates its kernel
                (helper.c, pcless.c: the boot file rebuilt on the iPad,
                fetch.c: HTTPS with BearSSL)
patches/*.patch generated diffs of the glue edits, for reference
config/         p105ap.config, k93ap.config — the kernel config fragments
scripts/        patch application + build + bundle scripts
dts/            p105ap.dts, k93ap.dts — hand-written, generated from the Apple
                ADT (k93ap-diag.dts: the iPad 2's first, RAM-only boot)
rootfs/alpine/  the Alpine-side overlay: apk repositories, inittab, motd
initramfs/      stage 1 (/init) and stage 2 (/sbin/p105-stage2) -- the boot
                itself.  ./cascadia a5 rootfs lays both overlays onto the Alpine
                minirootfs; nothing is edited inside build/
tools/          p105-peek.c (MMIO tool), build/flash wrappers, LZSS helpers,
                nand/ (nandctl, iosnand: PPN flash, the mini's, read-only;
                k93nand, k93iosnand: the iPad 2's raw NAND, read-only;
                k93nandw, k93lv: its write side and its Linux volume;
                k93yaftl: writing through iOS's own FTL, the NAND server of
                the iPad 2's Linux partition, with its GC and k93yaftl-sim,
                its host test -- each refuses the other kind of flash),
                nand-volume/ (making and removing the Linux volume: LwVM,
                iOS's validator, cascadia-hfs, the install's NAND steps),
                k93-*.sh (the iPad 2's firmware, its boot from iOS, its root
                image, its LwVM partitions: k93-part.sh with k93-lwvm.py and
                ios/hfs-resize), k93-thrash.c (the memory relief valve),
                hfs-state.c (may Linux write iOS's System: clean, its journal
                empty), audio/ (the speakers, the A5 iPads'),
                sgx/ (the GPU: sgx2d, the SDL shim, pack builder, gl/: the
                driver's tests), iosgpu/ (the iOS capture tool, the kext
                emulator), piglit/ (the OpenGL test suite for the iPad),
                desktop/ (the desktop's setup: labwc, rotation)
mesa/           the GPU's Mesa driver (Gallium: OpenGL ES 1.1/2.0, OpenGL 2.1):
                its files, the patch that registers it, the device build
                (./cascadia a5 dev mesa; mesa/devbuild.sh for a build beside it)
docs/           QUICKSTART.md — clean machine to a shell on the device
                CASCADIA-CHEATSHEET.md — the real reference for working on it
                GPU.md — the GPU: building, playing SuperTux, how it works
                k93-bringup.md — the iPad 2: what differs, what works
docs/research/  one file per investigation; several are dead ends, on purpose
                (p105-mesa.md: the plan for Mesa and OpenGL)
pongo/          pongoOS module (ADT read, DT fixup)
mt-hook/        XNU multitouch hook (RE infrastructure)
attic/          superseded experiments, kept for provenance — see attic/README.md
```

Build products (`output/`) and stock firmware are not tracked; everything in
`output/` is reproducible from `patches/ + config/ + scripts/`.

## Roadmap

### iPad mini 1 — A5

- **Phase 1 ✓** — Linux boots to an interactive shell. Serial logs. Framebuffer console.
- **Phase 2 ✓** — USB gadget, CDC ACM shell, CDC ECM networking, SSH, working
  tick, correct wall clock, `apk`, and an NFS root on the host's disk.
- **Phase 3** — ~~a tick that does not depend on USB device mode~~ (the AIC
  timer) → ~~Touch~~ ✓ → ~~an on-screen keyboard for the console~~ ✓ →
  ~~a desktop~~ ✓ (labwc) → ~~the second core~~ ✓ → ~~Wi-Fi via HSIC/EHCI~~ ✓
  → ~~the L2 cache~~ ✓ → ~~iOS's files off the NAND~~ ✓ (read-only) →
  ~~the GPU~~ ✓ (OpenGL ES 2.0 / GL 2.1) → ~~the NAND as Linux's own disk,
  next to iOS~~ ✓ → ~~started from iOS, no computer~~ ✓ (the Cascadia app) →
  ~~USB host mode~~ ✓ (the Lightning port) → ~~the cameras~~ ✓ (V4L2,
  both).
- **Open** — the NAND install on iOS versions other than 8.4.1
  ([docs/research/p105-nand-other-ios.md](docs/research/p105-nand-other-ios.md)),
  a write cache for the NAND (small fsyncs are slow) and TRIM,
  DMA for the NAND and the USB link, a Tristar driver (a Lightning plug
  put in under Linux, OTG adapters), the headphone jack and
  the microphones, GLSL 1.30 for the GPU.

### iPad 2 — A5 (experimental)

- **Phases 1 and 2 ✓** — the boot from a jailbroken iOS (kDFU from a computer,
  or `linux` on the iPad itself), USB gadget and ssh, the AIC timer, both
  cores, the L2.
- **Phase 3** — ~~touch~~ ✓ → ~~Wi-Fi (SDIO)~~ ✓ → ~~Bluetooth~~ ✓ → ~~the GPU
  and a desktop~~ ✓ → ~~the speaker~~ ✓ → ~~the volume buttons~~ ✓ →
  ~~autorotate~~ ✓ → ~~iOS's files off the NAND~~ ✓ → ~~NAND as Linux's own
  storage~~ ✓ (raw NAND: the Linux volume, then an 8 GB partition of its own
  written through iOS's FTL, with zram swap behind it) → ~~the headphones~~ ✓
  (switching by themselves) → ~~the built-in microphone~~ ✓ → ~~a headset's
  microphone~~ ✓ (biased, capture moving to it) → ~~the cameras~~ ✓ (V4L2,
  both, with their picture controls) → ~~games~~ ✓ (Game Boy, GBA, PSP, by
  touch) → heavy 3D faster on the GPU (the PSP's: God of War's menu 3% →
  ~64% of its speed so far) → USB host.

The iPhone 11 and the devices planned next: the
[project README](../../README.md#roadmap).


## Credits, support, license

In the [project README](../../README.md#credits). GPL-2.0.
