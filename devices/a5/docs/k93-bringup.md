# iPad 2 Wi-Fi (K93AP)

The iPad 2 Wi-Fi (iPad2,1, K93AP, S5L8940X -- the original 45 nm A5) is a
board of the A5 tree now, built and booted like the iPad mini 1 with one
word changed:

```bash
./cascadia k93 firmware   # the boot chain out of iPad2,1_8.4.1_12H321_Restore.ipsw,
                          # touch/Wi-Fi/BT files and the panel's calibration out of
                          # the iPad's own jailbroken iOS (tools/k93-firmware.sh);
                          # without it, all but the calibration out of the IPSW
./cascadia k93 build      # the A5 kernel + config/k93ap.config, dts/k93ap.dts
./cascadia k93 flash --kdfu   # from the jailbroken iOS: kloader, iBEC, the bundle
```

`./cascadia k93 ...` is `./cascadia a5 ...` with `CASCADIA_BOARD=k93`: one
kernel source and one Alpine base for both iPads; the board picks the device
tree, an extra config fragment, the loader's framebuffer geometry, Apple's
files (`build/k93/firmware`) and the machine's own layer (`build/k93/keep`:
the ssh host key, this panel's touch calibration).  On the device,
`cascadia-board` says which iPad it booted on, and the helpers that only one
of them can run ask it first.  The NAND tools go by the flash itself: iPad2,1
ships with raw NAND and with PPN, and each reader tells the kind by its READ
ID before anything else, refusing the other's (tools/nand/ppn.c,
tools/nand/k93nand.c).

## Where it stands (2026-12-19, one iPad2,1 on iOS 6.1.3, p0sixspwn)

Booted from the jailbroken iOS 6.1.3 to Linux 6.12 -- with `./cascadia k93
flash --kdfu` from a computer (kloader takes 12H321's iBSS from there), or
with `linux` on the iPad itself (below).  iOS stays: Linux reads its System
partition, writes blocks of the NAND that iOS keeps free and never reaches,
and -- through iOS's own FTL, iOS's next boot adopting it -- partitions of its
own (below):

| | |
|---|---|
| both CPUs, MPIDR 0x900/0x901, power-down idle as on the mini | works |
| L2 1 MB + CIF, AIC, its 24 MHz timer (self-test PASS), watchdog clocksource | works; the L2 prefetches data and instructions (2026-11-12, as iOS has it: memcpy 233 -> ~580 MB/s) |
| `reboot` | works: the watchdog's bite, back in iOS by itself in 30-140 s |
| USB gadget (ACM + ECM, `02:93:00:00:00:01/02`), ssh | works; `ssh root@fe80::93:ff:fe00:2%<host interface>` needs no address on the host at all |
| simplefb 1024x768, console | works |
| buttons (gpio-keys) | all work (2026-11-10), through `p105-keys` as on the mini: volume up/down step the speaker's volume -- the CS42L63's master, 16 steps of 4 dB -- or, with the side switch flipped, the backlight, and repeat when held; Hold puts the screen out and back; Home held 0.8 s turns the rotation lock on or off (the backlight dips once or twice) |
| backlight | works over I2C (the PMU's WLED, 0xd0/0xd1/0xd2), 1796/2047 as iOS left it |
| battery (bq27540 over HDQ) | works: charge, voltage, current, cycles |
| charging | works with the charger armed from boot: iBEC leaves the limit at 100 mA, the iPad drained at -750 mA; armed, +340..470 mA |
| accelerometer (LIS331DLH) | works through st_accel; mount matrices in the landscape screen's axes (upright = Home on the left), so autorotate turns the desktop (2026-11-10) |
| gyro (L3G4200D: ADT "ap3gdl", WHO_AM_I 0xd3) | works through st_gyro, I2C2 0x68 |
| compass (AK8975) | works, I2C1 0x0e (uncalibrated: the cover magnets dominate) |
| light sensor (TSL2581) | works through tsl2583, I2C2 0x39 |
| touch | works: the digitizer's frames reach the kernel (24 + 28 n bytes: the Z2F13's touch record is the mini's 30-byte one without its last field, apple-z2.c takes the stride from the frame), and `touchscreen-swapped-x-y` maps the portrait digitizer onto the landscape framebuffer (found with squares in the four corners) |
| Wi-Fi (BCM4329 on SDIO) | works: brcmfmac loads iOS's own firmware at boot; `wifi connect SSID PASSWORD` joins (WPA2-PSK tested, 2-3.5 MB/s from Alpine's CDN), `wifi auto on` joins at every boot |
| booting without a computer | works: `tools/k93-pcless.sh install`, then `linux` as root on iOS -- Linux from the NAND ~30 s after the iPad wakes: the screen goes dark, and a press of Home wakes it (below) |
| Bluetooth (BCM4329C0 on UART3) | works: `bluetooth on` loads iOS's own patchram (BlueTool's `BCM43291A0 ... 2ND`, kept as `brcm/BCM4329C0.hcd`; `patches/tree/0006` tells btbcm the chip and its placeholder address 43:29:1A:0A:00:00, so the tree's 02:93:00:00:00:04 is used); classic only, no LE; pairing not yet tried |
| GPU (SGX543MP2) | works: the microkernel boots, the 2D engine draws (sgx2d's `sprites`: 200 sprites at 206 fps), and the mini's Mesa driver gives OpenGL ES 2.0 / GL 2.1 in the desktop root on the NAND -- labwc's GLES2 renderer, mpv's video |
| NAND (raw, under VSVFL and YAFTL) | on raw NAND (iPad2,1 ships with PPN flash too, which the K93 NAND tools tell apart first and leave alone: below): iOS's System served off the flash and mounted on `/mnt/ios` (`tools/nand/k93iosnand.c`, below): the map in ~5 s, 12 MB/s on both buses, byte-exact against known files; read-only, and read-write on demand (`cascadia-system rw`, 2026-11-16) when iOS left its journal empty.  Data is encrypted by iOS, file by file, and never written.  **Written**: the Linux volume, 333 MB on the 224 blocks of iOS's reserve Linux may own; and, through iOS's own FTL (YAFTL), LwVM partitions of Linux's own -- Linux 8 GB and Swap 1 GB on this iPad, iOS's 20 GB Data shrunk for them -- which iOS's next boot adopts (2026-11-15/16, below) |
| persistent storage | works: the root is ext4 on the 8 GB Linux partition (2026-11-16), written through iOS's FTL at ~1.9 MB/s, read at up to 12 MB/s; before it, the root's changes on the Linux volume (2.7 MB/s writes, ~5 MB/s reads).  Both survive restarts and iOS sessions (below) |
| swap | works (2026-11-16): zram, 1 GB of compressed RAM, with the Swap partition behind it for pages left idle; 400 MB past the RAM in 22 s, cold pages out to the NAND and back, every page checked.  A full memory ends in an OOM kill, not a hang (below) |
| a root bigger than RAM | works: the Linux partition (`cascadia-install-partition` copies the running root into it once); without one, an image on iOS's System partition (`tools/k93-root.sh install`), served off the NAND at boot and mounted under an overlay whose changes are kept on the Linux volume -- from the kernel to stage 2 in ~15 s; ~340 MB of RAM available with the desktop up (below) |
| audio (CS42L63 on I2S0) | works: ALSA card `iPad2`, I2S0 + CDMA both ways at 44.1/48 kHz, the codec run with iOS's own sequences.  The speaker; **the headphones**, playback moving there by itself when a plug goes in and back when it comes out; **the built-in microphone** and **a headset's microphone**: when a plug goes in, the driver measures its mic contact as iOS does, sets the TS3A8235 to the plug's wiring (CTIA or OMTP) and moves capture to a mic it finds, biased while it records -- no clicks going in, recording or coming out ("Headphone Jack", "Headset Mic Jack").  Stereo, iOS's own input-gain tables, "Capture Volume" 0-128 = -96 to +32 dB.  All confirmed by ear and by recording (2026-11-10); a headset's button and Apple's remote not yet ([research/k93-audio.md](research/k93-audio.md) sections 5-6) |
| desktop | works: the mini's -- labwc on the GPU (Wayland), from the root on the NAND, started by itself at boot; touch, the on-screen keyboard, the apps' list, autorotate and its lock, Home three times for the task killer; ~125 MB of RAM in use with it up, ~190 with XFCE, which this iPad had before (below) |
| YouTube | works: YouTube in the apps list (yad search, mpv, yt-dlp): H.264 480p through the GPU with sound, mpv on Wayland itself; ~15-17 s from Play to the picture, ~30 s the first time after YouTube changes its player (below) |
| videos from any site | works (2026-11-17): the desktop's Web browser (WebKitGTK, for touch) hands a video tapped on any page to mpv, with the stream yt-dlp finds that the A5 decodes in real time; tested on PeerTube, archive.org, Wikimedia Commons and plain pages; the page stays behind the player (below) |
| games | work (2026-11-11, on labwc 2026-12-19): Game Boy, Game Boy Color and Game Boy Advance by touch -- Games in the apps list (the games in `~/Games`) starts RetroArch full screen with on-screen controls drawn for this screen, several held at once (our RetroArch build: stock RetroArch reads no touch screen); mGBA and Gambatte at full speed, RetroArch's video on the A5's second core.  PSP games in PPSSPP (our build, four of its bugs fixed, its push buffers mapped, copies it does not need here left out) with its own touch controls, on Wayland itself: the PSPSDK's samples at full speed; a demanding 3D game (God of War: Ghost of Sparta, under X) in its menus at ~64% of its speed (~38 frames/s; 3% at first) -- PPSSPP's emulator thread's frame now, a core of the A5 busy (research/p105-mesa.md M46-M50) -- and in play at ~13-20 frames/s, for ~27 minutes before the RAM runs out (~10 before PPSSPP's cache of a streamed disc was capped; what grows after is PPSSPP's own memory and the GPU's: the driver keeps two GPU copies of each texture; zram, there since 2026-11-16, not yet tried with it).  Games are copied in with `scp` or a file manager's `sftp://`; PSP games, too big for the Linux volume but not for the Linux partition, also stream from a computer (`tools/games/psp-share.py`) |
| clock | set by NTP once there is a network (stage 2); the build machine's time zone |
| cameras (the A5's H4 ISP: sensor 0x9726 rear, 0x7739 front) | work (2026-11-10): V4L2 devices `/dev/video0` (the rear: 1280x720, 1280x800, 640x360) and `/dev/video1` (the front: 640x480), YUYV at 30 fps, both pictures upright on the landscape desktop (the front one unmirrored, as V4L2 has it).  The ISP's own CPU runs iOS 8.4.1's firmware behind its IOMMU (`drivers/media/platform/apple/apple-h4isp.c`): booted when a camera starts streaming, powered down when it stops; one camera at a time.  In low light the firmware's exposure takes the rate down to 15 fps, as iOS lets it; `exposure_auto_priority` 0 holds the mode's rate.  Picture controls (2026-11-11): exposure bias (-2 to +2 EV), brightness, contrast, saturation, hue, sharpness (by default the firmware's own, which follows the light) and the mains frequency (50/60 Hz or the firmware's own detection), kept across streams and changed live.  `mpv av://v4l2:/dev/video1` shows it on the desktop; the firmware and the set-files come out of the IPSW with `./cascadia k93 firmware` ([research/k93-camera.md](research/k93-camera.md)) |
| USB host | not yet: waits for a 30-pin USB adapter |

### Touch: the Z2F13's bootload, as iOS 8.4.1 does it

AppleMultitouchZ2SPI's `MTSPIBootloader_Z2` (12H321, K93 kernelcache), with
`tools/z2-boot.c` options for each step:

1. enable_download asserted around the reset and held through the
   bootload (`-d`); without it the chip never enters HBPP and answers zeros;
2. the firmware (`K93.mtprops`, `Z2F13,2`), then the panel's calibration
   (syscfg MtCl, `mtcal.bin`) to `cal-dl-addr` 0x1000c000 (`-C`);
3. `performCalibSeq`, the Z2 one (`-Z`): unless the chip reads version
   0x5a020028 at 0x10008ffc, `fll-mval` (the K94 personality's 0x18da, `-F`)
   to 0x10001c04 (mask 0x1fff), 0x840000 to 0x10001c08 (mask 0xff0000), 5
   to 0x1000300c (mask 0x85), 0x20 to 0x1000304c; then `1f 01`, 65 ms, ack
   `4969`;
4. EXECUTE at `fw-execute-addr`, the Z2 default 0x10001800 (`-E`), and
   enable_download released at once -- held, the firmware runs for a moment
   and falls back into HBPP (`1f 01` forever);
5. the 32 kHz clock is PMU GPIO 0 at 0x51 (mode bits 7:5 = 010, as on the
   iPad 3's D1974); every other mode tried left the firmware dead (`4f81`).

Then device info `e2` (family 0x13, max packet 4066), GET `d9` (8 bytes:
14745 x 19660, 0.01 mm), SET `bf` = 9f 0b 0b 02 and `af` = 00, READY.

### Wi-Fi: what it took

Four things stood between the BCM4329 and a scan, each found on the iPad
(`tools/k93-sdio-probe.c` drives the controller by hand; booting with
`sdhci_apple_s5l.hold=1` keeps the MMC core off it until `echo 1 >
/sys/module/sdhci_apple_s5l/parameters/release`, so the whole card init can
be traced with the `mmc` trace events):

1. **An SDHCI that is a 2.00 one.**  The IOP firmware drives `arm-io/sdio`
   as an SDHCI 2.00 host.  The version register says 3.00, and the SDHCI
   core then writes Host Control 2 (0x3e) whenever it sets the bus timing:
   that write stops the card clock dead.  The driver reads the capabilities
   with the version forced to 2.00 and sets the clock the IOP's way
   (read-modify-write, power-of-two divisors).
2. **A CIS with no FUNCE.**  Apple's module carries its own common CIS:
   MANFID 02d0:4329, VERS_1 `s=C0 P=K94 m=1.0 V=a`, one vendor tuple (0x80,
   the module serial) and END.  No FUNCE, so Linux never learns a transfer
   speed and set the clock to 0 Hz right after the CIS; and the three
   functions have no CIS at all (FBR 0x109/0x209/0x309 all point at the
   END byte), so no `max_blksize` and 0-byte byte-mode transfers.  The
   driver's `init_card` gives the card the host's `max-frequency` as a
   default and `MMC_QUIRK_BLKSZ_FOR_BYTE_MODE`.
3. **A data buffer that nothing resets.**  The controller's buffer is two
   banks, and neither the DAT-line reset, nor a reset-all, nor the PMGR
   power state going off and on touches them.  A read whose data reached the
   buffer and was not read out -- any read that ends in a data error -- leaves
   the banks one apart, and every read after it returns the data of the one
   before.  brcmfmac runs into this on every boot: the chip answers its read
   of chipcommon `capabilities_ext` (0x180000ac, absent on this old
   chipcommon) with a bad end bit; every register read after it came back one
   late, the read-modify-write of the PMU control register wrote the PMU
   capabilities into it, and the firmware download then hung after two
   blocks with DAT0 held low.  After each DAT-line reset the driver now reads
   two words that never change (the CIS's first, CCCR 0x08..0x0b) with
   4-byte CMD53s; one late, it leaves one read unread across a reset, which
   swaps the banks back (`data buffer one word late after an error:
   realigned` in the log, once per boot).
4. **Apple's firmware** is a 4.221.122 `minioctl` build: no
   `SET_SCAN_CHANNEL_TIME`/`UNASSOC_TIME`, no `per_chan_info`, no
   frameburst, and scan results in the `wl_bss_info` version 108 format.
   `patches/tree/0005-brcmfmac-apple-minioctl.patch` makes brcmfmac take all
   four (108 differs from 109 in no field brcmfmac reads).

The bus runs at 24 MHz, 4 bits, default speed; iOS runs 51.3 MHz high
speed (ADT `sdio.card.clock-rate`, `speed-mode` 17), which needs a faster
base clock than the 48 MHz the capabilities give and the CCCR's high-speed
bit, which Linux ignores on a revision-1.10 CCCR.

### Booting Linux from iOS, without a computer

`tools/k93-pcless.sh install` (the iPad in its jailbroken iOS, on the cable)
puts the boot files on iOS's System partition and a command, `linux`; from
then on, `linux` as root on iOS (a terminal app, or ssh) boots Linux from
the NAND in about 30 s, and Linux's `reboot` returns to iOS.  It is the
mini's route ([research/p105-pcless-boot.md](research/p105-pcless-boot.md)):
kloader starts 12H321's iBEC, patched so that its OTA boot, `upgrade`, runs
by itself from System -- iBEC brings its own NAND, FTL and HFS+ code, so
Linux needs none.  The K93's iBEC is the same iBoot build as the mini's: the
code sites are at the same addresses, only the strings, the boot-command
table, the "Update" name and three call targets moved
(`scripts/patch-ibec-upgrade.py` has both boards).  On iOS:

    /kernelcache /ramdisk /devicetree     System's root, ~32 MB (the bundle
                                          of ./cascadia k93 build, wrapped by
                                          scripts/make-pcless.py --board k93)
    /usr/local/cascadia/kloader           Legacy iOS Kit's, hash-pinned
    /usr/local/cascadia/iBEC.upgrade      Apple's code, patched here
    /usr/bin/linux                        the command

Run `install` again after a build to update the kernel there.  `linux -w`
remounts System read-only before kloader (iOS then flushes its HFS+ journal:
what Linux needs before writing System, below); plain `linux` leaves it as
iOS has it.  This iOS
(6.1.3) has no `awk`, `wc`, `cut`, `head` or `sha1sum`: the installer
checks what arrived with `ls` and `openssl sha1`.  Everything came up on the
first boot this way: the USB gadget (the PHY driver programs the PHY iBEC
leaves off), Wi-Fi joining at boot, Bluetooth, touch.

**The dark screen.**  kloader hands over through iOS's sleep: it asks iOS to
sleep (`IOPMSleepSystem`, again every 3 s) and its trampoline runs when the
iPad *wakes* -- so after `linux` the screen goes dark and iBEC starts only at
the next wake.  Measured from the computer (2026-11-16): iOS's USB device gone
2 s after `linux` every time, the kernel starting 19 s to 13 minutes later --
the short ones when Home was pressed (confirmed), the long ones whenever the
iPad found its own reason to wake.  So `linux` now says: if the screen stays
dark, press Home once.  It was not the NAND: iOS's sleep writes a valid FTL
context, so iBEC quick-mounts in well under a second, and even its full
restore would take seconds here.

**From the iPad's own terminal.**  Run in a terminal app on the iPad
(MTerminal), `linux` failed five times out of five on 2026-11-16 -- a dark
screen that Home did not wake, or the Apple logo when it did (iOS's reset
records: boot stage 80, where a boot that reaches Linux leaves 47) -- while
over ssh it never failed.  kloader copies iBEC into its own memory and hands
over only at the wake, so it has to be alive then; started from the
terminal it was evidently killed on the way to sleep, and the wake jumped
into freed pages.  `linux` now ignores hangups and broken pipes for it (kept
across exec) and sends its messages to `/var/log/cascadia-linux.log`
instead of the terminal: the terminal's next try booted.  A wake scheduled before kloader
(`IOPMSchedulePowerEvent`, through iOS's power daemon) would make it
automatic; not done.

### The GPU: the mini's, as it is

The SGX543MP2 is the mini's, and so is its microkernel: in the K93's 12H321
kernelcache, IMGSGX543's `__const` (the PDS templates) is byte for byte the
mini's, and of its `__data`'s 22565 words three differ (0x1607c, 0x16088,
0x1608c), each by exactly the kext's own displacement in that kernelcache --
kernel pointers, past the 0x15fe8 bytes the driver reads.  So
`scripts/extract-sgx-firmware.py --board k93` checks the used part
(0x16000 bytes) against the hash both share, and the driver needed nothing.
The GL driver's event template (the one PDS program the pack takes from iOS)
is the same 168 bytes, at 0x46dbd8 in the K93's dyld cache instead of the
mini's 0x46ebd8 (found by its hash; the root DMG `058-24482-024.dmg` opens with
its published key, The Apple Wiki's `Keys:Donner_12H321_(iPad2,1)`).  The
pack (`tools/sgx/mkpack.py`) is then the mini's, built from the mini's
kernelcache (the same code) -- and it draws: `sprites /usr/local/lib/sgx2d 200
300` ran at 206 fps on the K93's 1024x768 screen.

### A second iPad 2: iOS 8.4.1, PPN flash (2026-11-15)

@albertogferrario ran this port on a second iPad2,1, booted from jailbroken
iOS 8.4.1 through the same kDFU route (kloader, the 12H321 iBSS, the
plaintext iBEC -- byte-identical there): touch, Bluetooth, the Wi-Fi radio
(scans on 2.4 and 5 GHz), the cameras' device nodes and XFCE on glamor over
an NFS root came up, with every Apple file from the 12H321 IPSW
(`K93_FROM_IOS=0`).  What differed:

- **The flash is PPN**, the iPad mini's kind, not the raw NAND of the iPad 2
  this port was written on: read ID `50 50 4E 01`, and iOS's ADT says
  `flash-controller0/disk` `ppn-device`, 2 CEs of 4128 blocks of 256 x 8 KiB
  pages.  So iPad2,1 ships with both.  The K93 NAND tools are for raw NAND,
  and each of them tells the kind before anything else is sent to the
  flash, by one READ ID of CE0 (a raw part answers with its maker's code,
  never 0x50), and refuses PPN, saying so (`k93nand flash`: `raw` or
  `ppn`); stage 1 then stays off the NAND and boots from RAM or NFS.  A bus
  already in DDR is PPN's (raw NAND never runs DDR) and is refused without
  the READ ID, but that only spares it: on this iPad the 8.4.1 iBEC left
  both buses in SDR (`FMC_ON` 1), and the READ ID is what told it
  (2026-11-24, the write tools left out of the image): `50 50 4e 01`, stage
  1 booted from RAM with no NAND server, and iOS booted as before.  With the
  kernel's PPN driver bound to the controller (`dts/k93ap-nand-ro.dts`) they
  send nothing at all and refuse.  The mini's PPN tools check the other way
  round.  The mini's kernel driver reads this iPad's package read-only (that
  tree); Linux's root on a PPN iPad 2's NAND: not done.
- **The codec's reset is an input** after iOS 8.4.1: PMU GPIO 13 (`0x6e`)
  reads `0xc8` at the handoff, where iOS drives it as `0x0a`.  The PMU's
  gpiochip turns an input into an output only for a pin the tree lists in
  `apple,gpio-output-config` (pairs of pin and output setting:
  `<13 0x08>` here); with it the codec probes (ID `42 a6 30`, revision `b0`)
  and the speaker plays.
- **The GPU pack from the K93's own IPSW**: IMGSGX543 loads at `0x80a34000`
  in the K93's 12H321 kernelcache, `0x1bd000` below where it sits in the
  mini's.  `KC841=<the K93's kernelcache> RT_KEXT_SLIDE=-0x1bd000` for
  `tools/sgx/mkpack.py`, or for `./cascadia a5 dev gpu` and the desktop
  root's `gpu` step, which pass both into the build image (the slide is
  `tools/iosgpu/rtemu.py`'s, 0 by default); the event template is the
  mini's 168 bytes, at `0x46dbd8` in the K93's dyld cache.  `gltri` then passes 11 of 11 and the desktop draws.
  Without a pack, glamor starts and X copies black frames, with no error
  anywhere.
- The 12H321 touch firmware sends 30-byte touch records, the mini's;
  `apple-z2.c` takes the stride from the frame, as it does for 6.1.3's 28.

### iOS's System partition, read from Linux

The flash is raw NAND behind the H2FMI's BCH engines, under Apple's VSVFL
and YAFTL -- not the mini's PPN, so none of the mini's tools apply.  Every
layer is in [research/k93-nand.md](research/k93-nand.md);
`tools/nand/k93nand.c` drives the chips (PIO page reads, the ECC results, the
metadata's whitening, AES-128-CBC with the FTL's two keys), and
`tools/nand/k93iosnand.c` builds the rest on it:

1. **VSVFL**: the context of each virtual CE -- page 0 of blocks 1-199 names
   the four context blocks, the current one has the smallest usn (it counts
   down from 0xffffffff, which is where this iPad's still is), the newest of
   its sets of eight copies is the one, checked by its two checksums.  It
   gives the usable superblocks (1952 of 2048 per bank here) and the
   reserved-block map: blocks 0-19 of every CE (the boot area and the
   context blocks themselves) and 10-26 grown or factory bad blocks per CE
   live in the pool at 3904+.  Without the map, reads in such a block fail
   ECC: that is how it was found (System's dyld cache hit block 3418 of
   vCE 2, replaced by 3936).
2. **YAFTL, by restore**: the FTL's own context is not parsed.  As iBEC's
   "full NAND R/O restore" does: each superblock is classified by its first
   readable page, the user-data ones are walked newest first by the sequence
   number every page of a superblock carries, and each one's table of
   contents (its last page: one LPN per page, META key, IV = row) fills in the
   LPNs not seen yet; the one superblock still being filled is read page by
   page.  ~2 page reads per superblock: the map of all 1.74 M live LPNs in
   ~5 s.
3. **disk0 -> LwVM -> NBD**: a logical page is 8 KB, decrypted with the user
   key, IV = LPN; LwVM's header at LPN 0 has System (1.2 GB, 39 chunks of
   32 MB) and Data; each served partition is a read-only `/dev/nbdN`, and
   System mounts with Linux's hfsplus.

`ios mount` on the iPad (the mini's front end, which now picks the iPad 2's
reader) does it all: System on `/mnt/ios`, read-only.  Checked byte for byte:
`/usr/local/cascadia/kloader` hashes to the SHA-256 tools/k93-pcless.sh pins
it by.  A check that looks like a failure and is not one: the dyld shared
cache hashes differently in iOS (and differently at every iOS boot).  Of the
two 246 MB copies, 2% of the words differ, all in one 27 MB stretch (the
cache's data, 0x9518000-0xafbd558), and 99.5% of those by exactly the same
0x02073000: iOS 6 slides the cache's pointers in its page cache at boot
(ASLR) and its own reads of the file see the slid pages; the rest is the
Objective-C runtime writing into the same pages.  Linux reads the file as it
is on the flash, the same bytes at every boot.  Speed: ~7 MB/s of NAND pages one at a time by PIO, 12.2 MB/s with both buses
at once (`-j2`: FMI1's pages go to a second thread; `k93iosnand -j2 bench
System 1244` read all of System both ways, the same bytes), which `ios` and
the NAND root use.  Two things made it that fast: the AES
is table-driven (the byte-wise one in k93nand.c spent milliseconds a page),
and the map is kept in 8 MB blocks, cut down to what is served (16 MB for all
of disk0, 0.5 MB for System).  Nothing writes to the NAND: k93nand's register
allowlist has no program or erase command.

Data is out of reach: its pages are not under the FTL's user key but under
per-file keys (iOS's content protection), wrapped by keys behind the
device's UID key, so even served raw it would read as noise.

### iOS's System, read-write from Linux (2026-11-16)

Since the NAND server writes through iOS's FTL (below), it serves System
read-write too -- Data never -- but System stays mounted read-only, and
`cascadia-system rw` makes it read-write only when that is safe; `cascadia-
system ro` ends it.  The catch is HFS+'s journal: Linux's hfsplus neither
replays nor writes it (it mounts a journaled volume read-write only with
`-o force`), so a transaction iOS left in the journal would be lost, or
replayed by iOS over what Linux wrote.  iOS goes to sleep for kloader with
System mounted read-write and its journal holding transactions
(`hfs-state`: "NOT cleanly unmounted ... HOLDS TRANSACTIONS"), so `linux -w`
remounts System read-only right before kloader: iOS flushes and closes the
journal and marks the volume clean.  It is not the default -- only a Linux
that writes System needs it, and should kloader not hand over, iOS would go
on with System read-only -- and `cascadia-system rw` asks for `linux -w` when
System was not left clean.  `tools/hfs-state.c` reads the volume header,
the journal info block and the journal header past the page cache (hfsplus
writes its header with bios of its own, and a cached read once showed the
header from before Linux's mount) and says yes only for a cleanly unmounted
volume with an empty journal; `cascadia-system rw` asks it with System
unmounted, then mounts it `rw,force`.  Going back is an unmount, not a
remount: hfsplus marks the volume clean again only then, and stage 2's
shutdown unmounts a read-write System the same way.  Read-write only for the
time it is needed: a Linux that stopped while System was read-write would
leave iOS's root marked not cleanly unmounted.  Not with the image root,
which keeps `/mnt/ios` busy.

Checked: a 37 MB file and a small one written to System from Linux read back
right after the page cache was dropped, then in iOS (`openssl md5`), and iOS's
own `fsck_hfs -fn` (System remounted read-only for it) found the volume OK;
iOS mounts it journaled as before.

### The root on the NAND

RAM is 512 MB, and a desktop with a video player does not fit in it next to
itself.  So the big root is a squashfs image on iOS's System partition --
which Linux reads (above) but never writes -- under an overlay whose changes
are kept on the Linux volume (below):

    tools/k93-root.sh tree       the desktop root, built here (tools/desktop/
                                 make-root.sh: labwc with touch, the task
                                 killer, Mesa on the GPU, the GPU's pack,
                                 screenpad, YouTube, games, the web
                                 browser), no SuperTux
    tools/k93-root.sh install    squashfs (zstd 19), copied to iOS as
                                 /cascadia/root.sqfs, checked, synced twice
    tools/k93-root.sh remove     back to the RAM root

At boot `initramfs/init` (`nand_root`) runs `k93nand id`, starts
`k93lv serve System` -- k93iosnand's reader serving System, plus the Linux
volume; `k93iosnand serve` when there is no k93lv -- in its own session, out
of the OOM killer's reach (every page the root reads goes through it), mounts
System read-only on `/mnt/ios`, the image on a loop device, the overlay's
upper layer (the Linux volume, else a tmpfs) over it, and switches root;
stage 2 is the image's own, refreshed from the initramfs like an NFS root's,
with the Wi-Fi networks of the keep layer.  `/run` -- the server's bus
locks (`/run/k93nand`), pid and log -- moves along, and `ios` knows the root
stands on System and will not unmount it.  Without the image, if anything
fails, or with `cascadia.root=ram` on the command line, the RAM root boots
as before.  First boot this way (a 16 MB test image of the RAM root itself,
2026-11-09): `linux` on iOS to stage 2 in 11 s, Wi-Fi joined, touch up, and
430 MB of RAM free instead of ~150 -- the initramfs is let go.

Since 2026-11-10 the overlay's changes are kept: `k93lv` (below) serves the
Linux volume next to System, and the init puts an ext4 on it (once, mke2fs)
and the overlay's upper layer in it.  `cascadia.lv=off` keeps them in RAM for
one boot; `cascadia-volume` says how full it is, `cascadia-volume reset`
empties it at the next boot.  A new root image gets an upper layer of its own
(the old one is kept as `old-upper`, its /home and /root move across), so old
changes never hide a newer image's files.

On either NAND root -- this image, or the Linux partition's ext4 (below) --
stage 2 keeps the ACM console, a root shell with no login, off, as on the
mini's NAND install: whatever the iPad is plugged into would have root
through it.  ssh and the shell on the glass are there as before;
`/etc/cascadia/acm-console` on the root, or `p105.acm_console=on` on the
command line, turns it on.

### Audio: the speaker, as iOS drives it

The iPad 3's: `sound/soc/apple/s5l-audio.c` (its S5L8940X variant) and
`sound/soc/codecs/cs42l63.c`, one driver for both boards, from
[research/k93-audio.md](research/k93-audio.md).  There is no MCA on the
original A5: I2S0 is the port, clock master, 16-bit stereo I2S, MCLK 6 MHz
(nclk/4) for the codec, BCLK from NCO 0 at 32 fs; CDMA channel 0x1f
(request line 1) feeds its TX FIFO and channel 0x20 (request line 0) empties
its RX FIFO, each with its own ring and hrtimer.  iOS's driver writes the
iPad 3's values to I2S0 and the codec, and the port runs as on the iPad 3:
from the moment the codec has MCLK, carrying silence between streams.  The
CS42L63 has no datasheet; the codec driver replays what iOS's
AppleCS42L63Audio does, step for step -- its sequences, taken by running
iOS's code in an emulator, compiled in from `cs42l63-seq.h`
(`tools/audio/k93-seq2c.py`, the same steps `k93-seq2sh.py` makes shell
scripts of).  iOS 9.3.5 on the iPad 3 writes the same power-up, speaker and
power-down sequences; what only the iPad 2 has -- the reset line, the
microphones, the headset jack -- the device tree names (`reset-gpios`,
`apple,internal-mic`, `headset-switch`), and the driver does it only there.
Reset is PMU GPIO 13, the speaker amplifier's enable SoC GPIO 39, both
through their gpiochips.  The controls, in iOS's units (0-62): `Master
Playback Volume` (the mixer's attenuation, the one the volume buttons move;
48 at boot), `Speaker Playback Volume` and `Headphone Playback Volume` (A
and B, iOS's levels, the speaker's at its top).  `/etc/asound.conf` makes
"default" a 48 kHz dmix on card 0, on either iPad.

Checked on the iPad (2026-11-09): the card probes (`CS42L63, device ID 42 a6
30, revision b0`), `aplay` of a 3 s tone takes 3.13 s, and while it plays
the codec's registers are iOS's playing state (06=1e 07=67 08=7c 11=09 1d=19
1f=20=00 21=22=7f 3b=01), I2S0 runs (CLKCON 0x181, TXCOM 0x01feca06), the
switch routes pin group 0 (0x44, MCK 1), GPIO 39 is high (low again after).
And it is heard: every tone played through the driver came out of the
speaker.

### The desktop

The mini's: labwc on the GPU (Wayland), with its panel (waybar), on-screen
keyboard (wvkbd) and apps' list (fuzzel), autorotate and its lock, and Home
pressed three times for the task killer -- how it is used is in
[QUICKSTART.md](QUICKSTART.md#a-desktop).  Nothing in it is the iPad 2's
own: labwc draws through the same KMS driver (apple-sgx, here the 1024x768
panel), finds the touch screen by the same name, and p105-keys hears Home.
`tools/k93-root.sh tree` builds it as make-root.sh's root with `BOARD=k93`
-- labwc with touch, the task killer, autorotate, Mesa on the GPU, the
GPU's pack from the K93's own IPSW, screenpad -- without SuperTux, for room
on iOS's System partition (screenpad's SuperTux entry comes only with
SuperTux now); with YouTube, the games and the browser (below), a 714 MB
tree and a 267 MB image.  Stage 2 starts it at the end of every boot, as on
the mini's root; `desktop auto off` keeps the text console at the next boots
(`desktop auto on`: the desktop again).

Until 2026-12-19 this iPad had XFCE on X (Xorg's glamor on the same GPU).
Measured on the iPad 2 with labwc, on the Linux partition: ~125 MB of RAM in
use with the desktop up (the total less MemAvailable), against ~190 with
XFCE; the panel 5.6 s after stage 2 starts the desktop, 33 s after the
kernel.  A fresh image root (`cascadia.root=image cascadia.lv=off`) is about
the same: ~130 MB in use, ~340 MB available, the panel 5.4 s after stage 2
starts the desktop, 31 s after the kernel.  make-root.sh keeps XFCE as steps
of its own (`xfce` and `patched` in place of `labwc` and `taskkiller`): on a
root with XFCE alone `desktop` starts it, and stage 2 leaves that root at
its text console.

### YouTube

YouTube in the apps list (`tools/desktop/youtube-setup.sh`, the root's
`youtube` step): a search box and a list (yad, touch-sized), then mpv, with
yt-dlp finding the streams.  What it took on this CPU, measured:

- **The picture.**  480p H.264 decodes at 2.5x real time (FFmpeg's NEON
  code, chosen at run time even in Alpine's armhf build), but mpv's GPU
  output managed 30 s of video in 150 s: its default float framebuffers
  are copied by the SGX's Mesa on the CPU at every frame.  `fbo-format=rgba8`
  (and the fast profile) in /etc/mpv/mpv.conf: real time.  Software
  conversion is no way round it (80 ms a frame: FFmpeg's NEON YUV-to-RGB
  wants widths in 16s and BGRA).
- **On Wayland itself.**  mpv makes its OpenGL context on Wayland
  (`gpu-context=wayland`), not on X through Xwayland: the first frame 0.6 s
  after mpv starts, against 2.6, and as smooth -- a 480p30 file with its
  sound, 16 frames of 1200 dropped (13 through Xwayland; 1 without the
  sound).  Under XFCE it takes X's at once.
- **The sound**: AAC stereo (the best m4a is often 5.1).
- **20 s read ahead, no more** (`cache-secs`): a source that sends as fast
  as the Wi-Fi takes it was read at full speed for minutes, and the Wi-Fi's
  packets are work for these two cores -- the driver's, then TCP's and
  TLS's -- that the decoder needs: such a 480p30 stream dropped 178 frames
  in 40 s, 38 with the cap.  YouTube sends its own at ~2.5 times the
  video's pace.
- **The wait.**  yt-dlp has YouTube's JavaScript challenge solved by Node:
  20 s on the A9s for each video, most of it parsing the 2.5 MB player.
  yt-dlp can keep the parse but ships with that off (big files, never
  rotated); the `cascadia_ejs_cache` plugin turns it on and lets a parse go
  after 30 days, so a video starts ~15-17 s after Play, ~30 s the first
  time after YouTube changes its player.  That is every week or two, and a
  yt-dlp older than the change cannot solve the new player's challenge
  (2026.10.21 on player 32ecd6ef: 30-40 s to the picture, HTTP 403 at
  times; 2026.11.23 solves it): the setup brings yt-dlp up to date each
  time it runs.  The app clients that skip the challenge get no video
  without a "PO token" now (android_vr: HTTP 403; ios: images only).
- **By touch.**  wvkbd types the search, and its Enter starts it; labwc fits
  the list above the keyboard.  A tap shows mpv's controls, a double tap
  leaves full screen, and the window's close button ends it.

### Videos from any site: a browser that hands them to mpv (2026-11-17)

**Web** in the apps list (`tools/desktop/web-setup.sh`, after
`youtube-setup.sh`; the files in `tools/desktop/web/`): a WebKitGTK browser
made for the touch screen, in which a video started on any site plays in
mpv as YouTube's do -- a stream the A9s decode in real time, drawn by the
GPU -- with the page where it was behind the player.  Firefox and Chromium
have no armhf build in Alpine; WebKitGTK does, and with the pieces below
it fits next to the player in the iPad's RAM.

- **The hand-over.**  `hook.js`, in every frame before the page's scripts:
  the moment a video starts it is paused, and what the frame knows of it
  goes to the browser -- the frame's address (an embedded player's page is
  the video's page), the video's own address when it has one (not the
  `blob:` of a Media Source player), the HLS/DASH playlists the frame
  fetched.  Only a tap's: transient user activation, or a tap on something
  player-like in the last 90 s (Wikimedia Commons loads its player 52 s
  after the poster is tapped here), and the browser checks that a touch
  came.  Autoplays and muted previews stay stopped.  A video WebKit cannot
  play at all is handed over by the `play()` or the load error a tap causes.
- **The player.**  `cascadia-play`: mpv on those addresses in turn, each
  through yt-dlp (the stream choice below) with the browser's cookies -- a
  site that plays only to a signed-in visitor plays once you have signed in
  there -- and the page as referer.  A page yt-dlp has no extractor of its
  own for goes after the video's own addresses; a plain file goes to mpv
  directly.  While mpv starts and plays, the page processes are stopped
  (SIGSTOP) and their memory pushed to zram (`process_madvise`,
  MADV_PAGEOUT), the idle warm yt-dlp's once it plays (not the browser's
  own: it runs meanwhile and took pages back at once, and zram compressed it
  all on the decoder's cores as mpv started -- 39 frames dropped at the start
  of a 480p30 clip on average, 23 without, on labwc), and zram's
  writeback to the NAND is held off (`cascadia-zram`, below): a heavy page
  frozen behind a 20 s clip had the NAND server writing it back at 35-135%
  of a core, and mpv dropped 252 frames of 600; held, 21-38.
- **The keyboard.**  labwc's wvkbd comes up for a page's field and the
  address bar, and goes when the page is tapped: the browser shows and hides
  it by its signals (SIGUSR2, SIGUSR1) -- the wvkbd of this compositor, once
  it reads them (one sent earlier kills it).  Under XFCE: svkbd.
- **yt-dlp kept warm** (`cascadia-ytdl`).  yt-dlp needed 13.7 s to say that
  a plain MP4 file is one: ~2 s of imports, then each of its ~1750
  extractors' URL patterns compiled until one matched -- the generic one
  comes last, YouTube's nearly.  The browser keeps one with all of that
  done (and the extractors' embed patterns, for pages it reads generically)
  and forks it for each request, which mpv runs in yt-dlp's place: 2.6 s for
  a page no extractor knows, 2.2 s for an HLS playlist.  53 MB, at a low
  priority while it warms up (~11 s).
- **The stream.**  `ytdl-format` in `/etc/mpv/mpv.conf` (youtube-setup.sh
  has the decoding speeds it is made from): H.264 up to 480p and 30 fps,
  then VP9/VP8/AV1 there, then 360p at any frame rate, AV1/HEVC at 360p30,
  whatever is left up to 480p30, 240p, the smallest -- "480p" as the short
  side, so a phone's portrait video gets its 480x854.  A frame rate a site
  does not give counts as over 30 (Commons' 60 fps films; HLS says when it
  is).  Measured with yt-dlp: PeerTube 480p H.264, archive.org 360p,
  Commons' 60 fps film 240p VP9, HLS test streams 480p and 432p, YouTube's
  formats 480p H.264 with AAC as before.  `hls-bitrate=1600000`: a playlist
  mpv opens itself got the 1080p variant otherwise.  `vo=gpu` with OpenGL
  through EGL named, on Wayland (on X under XFCE): mpv tried Vulkan twice
  and libplacebo first, 1.3 s of every start.  Over 30 frames a second,
  every other frame goes, evenly (an mpv profile): the screen shows ~30, and
  mpv left to drop what it could not show dropped unevenly and more --
  360p60 H.264 showed 292 frames of 1200; halved, 562 of 600.
- **JavaScript with a JIT.**  Alpine's armhf WebKit is built for ARMv6,
  which has no JIT: JavaScriptCore's C interpreter runs every page.  The
  ARMv7 build of the very same version (2.48.7) runs on the same libraries
  -- one musl, which takes `libc.musl-armv7.so.1` for itself, one C++ ABI --
  and JavaScript in a page runs 2.3 times as fast (a benchmark of objects,
  JSON, maps, regexps and DOM: 1.85 s against 4.3 s).  web-setup.sh fetches
  it from the same mirror, checks it against Alpine's ARMv7 key (alpine-keys
  carries every architecture's) and runs JavaScript through it before it
  keeps its two libraries in `/usr/lib/cascadia-web`; the launcher uses
  them only while the system's WebKit is still that version.
- **Pages drawn on the CPU**: a scripted scroll at 18.6-18.9 frames a second
  with no frame over 82 ms, against 17.3-18.2 and stalls up to 427 ms
  through the GPU's compositing, which also took ~50 MB more RAM.  Memory
  pressure settings make WebKit give back caches from 106 MB.
- **A phone's user agent**, Chrome's on Android: sites send their lighter
  pages.  Not Safari's or an iPhone's: WebKitGTK plays no HLS by its
  address, and players that see Safari give it just that.  Ads are blocked
  at the network: Peter Lowe's list (3565 servers) as a WebKit content
  blocker, fetched by web-setup.sh.
- **A WebKit crash, avoided**: WebKitGTK 2.48 with GStreamer 1.28 crashes the
  page process as its pipeline makes the source for a video from a Blob's
  address (`URL.createObjectURL` of a Blob, not of a MediaSource) -- in
  GObject, under urisourcebin.  archive.org's mobile page does it to test
  autoplay, and the page died with either WebKit build.  hook.js gives such
  a video no source: as a format WebKit does not play.

Measured on the iPad under XFCE (2026-11-17), on a phone's Wi-Fi hotspot
where each HTTPS request took 1.4-2.4 s: a local page's video plays 11 s
after the tap (on labwc ~6.5 s, 2026-12-19); archive.org's Big Buck Bunny
16 s; PeerTube's (framatube.org, 480p H.264 at 24 fps) 27 s -- yt-dlp's
calls to PeerTube's API and the HLS start, network-bound -- with 40 frames
dropped in 111 s, all in the first minute.  The PeerTube page itself loads
its player in ~60 s and takes ~220 MB in its page process; the desktop
~150 MB (XFCE), the browser ~80 MB, mpv 60-85 MB.  Vimeo now plays to
yt-dlp only signed in ("The web client only works when logged-in", embeds
HTTP 401): sign in to Vimeo in the browser first.  DRM video (Netflix and
the like) does not play.

### Games: the Game Boy, the GBA and the PSP by touch

`tools/desktop/games-setup.sh` (the root's `games` step): RetroArch with
Gambatte (Game Boy, Game Boy Color) and mGBA (Game Boy Advance) from Alpine,
our own touch controls, PPSSPP for the PSP (below), and a launcher -- Games
in the apps list, or `games [GAME]`, from ssh too: a touch-sized list of the
games in `~/Games` (yad) that starts one full screen and holds the screen
in its landscape while it runs.  What it took, measured:

- **The touch screen.**  Alpine's RetroArch (1.22.2) saw no touch screen at
  all: its udev input driver opens touch screens only when built with
  `UDEV_TOUCH_SUPPORT`, which nothing defines; built with it, a touch
  screen's pointer queries returned nothing (a `break` before the switch)
  and there was one pointer, not one a finger, so an overlay's controls
  could not be held together.  `tools/desktop/retroarch/build.sh` builds
  Alpine's package with the define and `retroarch-udev-multitouch.patch`
  (each finger down is a pointer of its own), for the A5 (ARMv7, NEON) and
  without Qt (30 MB less) -- 35 minutes under emulation.  Checked with
  touches written into the touch screen's event device (protocol B, as
  the panel reports them) and Tonc's `key_demo`, which shows the keys a
  game sees: D-pad + A, and L + R + START, held together.
- **Speed.**  Unthrottled on the GPU (the gl driver, the SGX's Mesa), mGBA
  draws 84 frames/s with the video on the emulator's thread, 104 with
  RetroArch's video on a thread of its own -- the A5's second core (under
  X: 64 and 98; Gambatte 68 and 440, gpSP 247 with its own) -- against the
  GBA's 59.7; playing, RetroArch takes 65% of one core.  In a GBA game's
  busiest screen (uCity Advance's city) the emulator's thread alone is
  full: 57.9 of 60 frames a second shown with the video on it, 59.2-60 with
  its own.  That thread dropped about one frame a second where the
  emulator kept up, title screens showing 59.2-59.4: with vsync RetroArch
  hands it a frame if it is free within a frame's time of the last
  hand-over, and on labwc it is free again one display frame after it took
  the last one (Mesa's swap waits for labwc's frame callback) -- the very
  moment the wait runs out.  `retroarch-threaded-video-wait.patch` waits
  half a frame's time more while the thread keeps up, a frame's time after
  a dropped frame as before: 60.00 frames a second, 1-3 of 1200 dropped as
  RetroArch starts.  Two frames' time ended the drops too, but held the
  emulator to a thread that cannot keep up: a minimized RetroArch, whose
  swap waits, ran at half speed.  (On labwc, measured with the kernel's
  page flips at the display's 60 Hz, a fix of its own: before it labwc
  flipped ~53 times a second.)
- **The picture and the controls.**  The controls
  (`tools/games/make-overlays.py`, drawn for 1024x768; one image a
  control, so RetroArch lights it while it is held) sit in the margins
  of the picture at an integer scale: x3 for the GBA (720x480), x4 for
  the Game Boy (640x576).  RetroArch 1.22 adds a custom viewport's x and y
  to the centred position, so 0, 0 is the middle.
- **The screen held still.**  RetroArch reads the touch screen itself, in
  the panel's own landscape, past the compositor's rotation; the launcher
  locks the rotation (`/run/rotation-lock`) while a game runs and autorotate
  takes over again after.
- **Copying games in.**  OpenSSH's `scp` speaks SFTP since 9.0, which
  dropbear hands to `/usr/lib/ssh/sftp-server`: `openssh-sftp-server`.

PSP games run in PPSSPP 1.20.4, which Alpine does not have:
`tools/desktop/ppsspp/build.sh` builds it -- the SDL frontend, desktop
OpenGL through GLEW, the ARM JIT, and the FFmpeg 3.0.2 it carries (its media
code wants that API; the release has the source, not the libraries) -- for
the A5, 107 minutes under emulation the first time, minutes after (ccache).
The launcher takes `.iso`, `.cso`, `.chd` and `.pbp` from `~/Games` and
starts PPSSPP full screen with its own touch controls, on Wayland itself:
SDL 3 takes Xwayland by itself where the compositor has no fifo-v1, which
labwc 0.20 has not -- the same frames and CPU there, with an X server more,
45 MB less free (a PSPSDK sample).  On Wayland the samples show 59.8-60
frames a second on a quarter of a core.  What it took:

- **Four bugs of PPSSPP's own**, patched (`tools/desktop/ppsspp/*.patch`):
  - On ARM its CMake turns `USING_EGL` on for every build, and the SDL
    frontend then traded SDL's desktop OpenGL 2.1 context for an EGL
    OpenGL ES one, while the build calls desktop GL through GLEW:
    `glGetShaderPrecisionFormat` (desktop GL only with
    `ARB_ES2_compatibility`) was a null pointer, and the first frame
    crashed.  A desktop-GL build keeps SDL's context now (GLX under X, EGL
    on Wayland).
  - A game streamed over HTTP hung PPSSPP for good wherever less than
    768 MB is free: its disk cache's `InitCache()` holds a mutex while the
    new cache, short of room, garbage-collects old files -- which takes
    the same mutex again.  It is recursive now; the cache turns itself off
    ("Not enough free space") and the game streams through RAM.
  - The touch controls never pressed under X: SDL's finger IDs there are
    X.Org's touch IDs, which only grow (946, 947, ...), and the controls
    index masks and arrays of ten by them -- a touch still woke them up.
    Each finger gets a slot of its own; several held together work, under
    X and on Wayland.
  - Streamed, a game ran the iPad out of memory minutes into play: PPSSPP
    keeps up to 256 MB of a streamed disc in RAM and drops nothing before
    that, and with the disk cache under it off (above), ~470 MB of RAM and
    no swap, every MB streamed stayed -- the kernel's OOM killer ended God
    of War ~10 minutes in, its memory having grown with each MB the Wi-Fi
    brought.  The cache keeps a sixteenth of the RAM at most now (~29 MB;
    `PPSSPP_DISC_CACHE_MB` sets it), a read-ahead making its room as a
    read does (with a cache that small, full all the time, read-ahead
    would stop for good), and its blocks are counted as they go in
    (upstream's count crept past them: an emptied cache's eviction loop
    would never end).  God of War plays ~27 minutes now before the OOM
    killer ends it, not ~10: what still grows in long play is PPSSPP's
    other memory and the GPU's (106 -> 156 MB and 118 -> 152 MB pinned
    over those 27 minutes, under X; not fixed yet)
    (`disc-cache-ram-cap.patch`).
- **The GPU.**  PPSSPP turns depth clamping on for its 3D draws wherever
  the driver has it, and the SGX's Mesa clamps depth on the CPU (its draw
  module, interpreted: research/p105-mesa.md M43) -- so not one of
  PPSSPP's draws had its vertex shader on the GPU, and God of War: Ghost
  of Sparta drew 2-3 frames/s even in its menus (3.3% of its speed), each
  frame ~370 ms of PPSSPP's GL thread.  The driver no longer offers depth
  clamping (the SGX has none; M43), so PPSSPP takes its OpenGL ES 2.0
  way, as on phones -- at first a driconf file hid it from PPSSPP alone,
  and without either God of War's menu falls from ~64% to ~2% of its
  speed today; PPSSPP's hardware transform stays on, vertical sync is
  off (55 frames of 60 with it).  The PSPSDK's samples run at full speed
  (reflection 60/60, spharm 21 -> 57-60 frames/s), God of War's menu at
  9%: then its frame was the GPU's pixel programs, not its vertices
  (M46).  The driver now lets opaque draws through the GPU's hidden
  surface removal, blends PPSSPP's colour masks in one instruction,
  copies PPSSPP's framebuffers on the GPU instead of waiting to copy them
  on the CPU, makes PPSSPP's programs shorter (most of them F16 now, their
  texture lookups the PDS's), writes PPSSPP's uploads straight into GPU
  memory -- with a copy that preloads: musl's memcpy has no preloads and
  the L2 prefetched nothing under Linux, 255 MB/s against 820 (the
  kernel's tree turns the L2's prefetch on now: memcpy ~580) -- and
  lets the GPU read PPSSPP's indices where they are, blends PPSSPP's
  fixed colours (GL's blend colour) by SOP2s instead of ~30 instructions
  more, and copies by the PDS's lookup; the kernel gives the GPU two
  renders at once (apple_sgx.inflight, 2 by default), and PPSSPP maps its push
  buffers here (`gl-map-push-buffers.patch`: its emulator thread decodes
  the vertices straight into the GPU's copy of the buffer, which the
  driver hands out for a map that discards the old content -- no 1.75 MB
  copy a frame on the GL thread), and the lookups PPSSPP's effect programs
  make at clamped coordinates run in F16 too -- or, where the draw's
  coordinates never leave the clamp's rectangle (or leave it only at the
  texture's own edge), without the clamp, by the PDS; the vertex
  programs are ~60% shorter (fused multiply-adds, constants without
  loads, varyings made where they go out; dot products one instruction on
  the GPU's internal registers, arithmetic two lanes an instruction, each
  comparison one instruction).  Under X, Games hides the cursor while
  a game runs (`xhidecursor`) and the kernel offers async page flips, so
  X flips the game's frames onto the screen instead of copying them (and
  the cursor) each frame (labwc hides its cursor at the first touch); and
  PPSSPP no longer copies a target before a draw that samples it where the
  draw reads none of what it draws
  (`gl-self-texture-no-copy.patch`, M48: God of War's glow, six renders a
  frame), and the kernel shows a flipped frame by pointing the display at
  it -- a contiguous buffer Mesa asked for -- instead of copying it onto
  the boot framebuffer (M49), and PPSSPP's alpha-tested glow is an F16
  program (M50): the menu at ~64% (~38 frames/s on the screen), play at
  ~13-20 frames/s (God of War measured under X, 2026-11).  What is left is
  in M50.
- **Games from a computer.**  PSP games are bigger than the Linux volume:
  `tools/games/psp-share.py DIR`, on a computer, serves its disc images the
  way PPSSPP's own "Share games" does (a listing, byte ranges; the
  computer's firewall has to let TCP 9123 in), and the launcher lists them
  too when `~/Games/psp-server` holds its address.  Over the Wi-Fi a game
  loads at ~1.1 MB/s.  A `.pbp` cannot be streamed -- PPSSPP runs one from
  its folder -- so those are copied in.
- **Leaving a game.**  The ≡ at the top opens PPSSPP's pause menu; its Exit
  (`--pause-menu-exit`) ends the game back in Games.  The touch controls
  fade after 8 s without a touch, and the first touch brings them back.

### Writing the NAND: the Linux volume

At first, writing through iOS's FTL looked out (iOS mounts from its own
context and would erase what Linux wrote -- the next section has the way
round it); [research/k93-nand-write.md](research/k93-nand-write.md) has the
first way: the program and erase sequences out of the I/O
processor's firmware (the A5's NAND driver runs there, not in the kernel),
and the VSVFL's reserve of spare blocks, which iOS takes from only when a
block wears out -- a band in the middle of it, 56 blocks per CE, that iOS's
allocator never reaches first.  Its tests T0-T5 passed on 2026-11-10
(`tools/nand/k93nandw.c`; the results are at the top of that note): all 224
blocks of the band free and erased on this iPad, programs and erases as the
IOP does them, and blocks left written came through an iOS session that
wrote 64 MB untouched, iOS's own maps byte-identical.

`tools/nand/k93lv.c` turns the band into a block device: page 0 of each
block a header, 254 pages of two 4 KB sectors with their numbers in the
page's metadata, a summary page; a write is on the flash before it is
acknowledged, garbage collection keeps a quarter of the space; at every
start the pool check runs again and only blocks that pass may be armed.
Its FTL is tested on the host against an in-memory flash with power cuts
(`k93lv selftest`, the -DK93LV_SIM build: 6 x 1000 rounds, 852 cuts, no
sector lost).  On the iPad: 333 MB, mounted in 0.5 s, 2.7 MB/s written
(the AES with tables: 0.4 ms an 8 KB page), ~5 MB/s read.

### Linux's own partitions, through iOS's FTL (2026-11-15/16)

The Linux volume's 333 MB was all the reserve band could give, so the root
moved to partitions of its own, made out of iOS's Data and written through
iOS's own FTL the way iOS comes back from a crash
([research/k93-nand-write.md](research/k93-nand-write.md) section 6): the NAND
server first programs the "stale" marker after iOS's saved FTL context, then
writes only whole superblocks the way iOS's restore reads them, and iOS's
next boot -- a full restore, 50-70 s from the restart -- adopts every page.

    tools/k93-part.sh status            the LwVM table, from iOS
    tools/k93-part.sh create 8G 1G      Data's HFS+ shrunk (tools/ios/hfs-resize,
                                        iOS's own resize), then a RAM-root Linux
                                        writes the new table -- both copies --
                                        and reboots to iOS, which checks it
    cascadia-install-partition --yes    on the iPad, from the image root: ext4 on
                                        the Linux partition, the running root
                                        (image and changes) copied into it

The table is planned and checked by `tools/k93-lwvm.py` against the 6.1.3
kernel's own rules, and checked again on the iPad right before the write
(`k93yaftl lwvm-apply`): one table that broke one of them (0xF3FF inside the
media) cost this iPad a restore on 2026-11-15.  From then on the init boots
the Linux partition when it holds a root (`cascadia.root=image` still boots
the image); `tools/nand/k93yaftl.c` serves System read-only and the Linux and
Swap partitions read-write, iOS's own partitions never.  The root reads at
up to 12 MB/s and writes at ~1.9 MB/s (each page encrypted, programmed and
read back by the CPU); the 624 s copy of the first root was the slowest part.

### Swap: zram, with the Swap partition behind it (2026-11-16)

Swap straight on the Swap partition hung the iPad at the first stress test
(400 MB asked for, 290 MB free): the kernel kept answering pings, no process
ran again.  Swap served by a process is a cycle -- freeing memory waits on
the NAND server's writes, and the server needs memory to finish them --
which the server's mlockall and PR_SET_IO_FLUSHER do not break.  So the swap
is zram (`CONFIG_ZRAM`, lz4: compressed RAM, all inside the kernel), with the
Swap partition as zram's backing device: `cascadia-zram writeback-loop`
(started by stage 2) writes the pages left untouched for a minute out to it
once zram holds 64 MB of RAM.  Nothing that frees memory waits on the server
any more; the writeback is ordinary I/O.  `cascadia-zram` alone shows where
the swapped pages are.

What the stress tests (`swapstress`: pages filled with patterns, every page
checked when it comes back) showed:

- 400 MB past the RAM, compressible about 3 times: done in 22 s, zram holding
  194 MB in 76 MB of RAM;
- 300 MB left alone for 4 minutes while 400 MB more churned in random order:
  the idle pages went out to the NAND (358 MB written) and came back through
  the server (305 MB read), every page right;
- a cap on zram's RAM (`mem_limit`) hung it again: at the cap zram refuses
  every page while the kernel still sees free swap, so it evicted the
  programs' code and read it back through the NAND server for minutes,
  never calling the OOM killer.  Without the cap, more than RAM and zram can
  hold ends in an OOM kill: 5 s for 1 GB that does not compress, 12 to 165 s
  of thrashing for 1.4 GB that does;
- the multi-gen LRU (`CONFIG_LRU_GEN`, on) has a guard against that thrashing,
  `min_ttl_ms`, but at 1000 ms it killed a 300 MB fill, at 200 a 400 MB churn
  that runs in 35 s without it, at 100 a 600 MB one -- so it stays 0, and
  `tools/k93-thrash.c` is the relief valve instead: when MemAvailable stays
  under 48 MB while over 800 file pages a second fault back in for 10 s (the
  stuck case measured ~32 MB and ~2,100 a second), it asks the kernel's OOM
  killer for one victim (`sysrq f`).  It runs locked in RAM, SCHED_FIFO,
  from the initramfs.

The init also sets swappiness 150 (a page re-read through the NAND server
costs far more than one decompressed), page-cluster 0 and min_free_kbytes
8192.  `cascadia.swap=nand` on the command line swaps on the Swap partition
directly again (the hang included), `cascadia.swap=off` not at all,
`cascadia.thrash=off` leaves the valve out.

### Room within a session: the NAND server's GC (2026-11-16)

iOS reclaims space only when it runs, so a Linux session used to have the
free superblocks there were at its start (~1,700 here, ~27 GB of writes)
before writes failed.  Below 48 free, `k93yaftl` now gives superblocks back
itself: those holding only Linux's partitions' pages, fewest current pages
first, copied into the open superblock and erased -- never one of iOS's
([research/k93-nand-write.md](research/k93-nand-write.md) section 6).  Its
host test, `tools/nand/k93yaftl-sim.c`, replays iOS's restore over a model
flash at random power cuts; on the iPad, `echo 16 > /run/ios/gc` gave 14
back (144 MB moved) with every file and package checksum right, and iOS
booted on the result.

## The hardware, out of K93's own ADT

`tools/k93-extract-firmware.py` writes the 12H321 DeviceTree out as
`build/k93/firmware-12H321/adt.txt`; `scripts/adt-pmgr-map.py` reads its
`device-clocks` (44-byte entries here, 36 on the mini).  What it says:

| | iPad 2 (K93) | iPad mini 1 (P105) |
|---|---|---|
| CPU affinity | `0x900` | `0xa00` |
| framebuffer | 1024x768, stride 4096 (landscape scanout) | 768x1024, stride 3072 |
| PMU | Dialog D1946 at I2C0 `0x3c` | the same |
| AIC, GPIO, PMGR, watchdog counter, PL310 + CIF, OTG, SGX543MP2, bq27540 HDQ | the same blocks at the same addresses | |
| Wi-Fi | BCM4329 on **SDIO** (`arm-io/sdio`, SDHC at `0x30000000`, IRQ 39, SDIO-WIFI power state `0x3f1010b8`); REG_ON PMU GPIO 3 | BCM4334 on HSIC |
| Bluetooth | the BCM4329's, on **UART3** (`0x32800000`, IRQ 24); reset PMU GPIO 2, wake GPIO 7; patchram "BCM43291A0 ... Olympic Second Module" in BlueTool | BCM4334 on UART1 |
| touch | Zephyr2 `Z2F13,2` on SPI1 (`AppleMultitouchZ2SPI`, calibration at `0x1000c000`, fll-mval `0x18da`); reset GPIO 141, download GPIO 140, CS 159, ATTN 21; clock PMU GPIO 0, rail PMU LDO index 0 (`0x20` bit `0x20`) | N1 on SPI1, clock from the PWM |
| buttons | Home 0, Hold 1, volume 57/59, side switch 50; Smart Cover = PMU GPIO 14 | 0..4 |
| backlight | the PMU's WLED, level sent through the **DWI** block by iOS | the PMU's WLED over I2C |
| audio | Cirrus CS42L63 codec at I2C0 `0x4a`, on I2S0 | CS35L19 amps on MCA0 |
| sensors | LIS331DLH accel (I2C2 `0x19`), AK8975 compass (I2C1 `0x0e`), TSL2581 light (I2C2 `0x39`), "ap3gdl" gyro (I2C2 `0x68`) | LIS3DSH, gyro, TSL2581 |
| NAND | H2FMI with its BCH engines (`FMIx-BCH` clocks): raw NAND under VSVFL and YAFTL on the iPad tested, PPN on another (iPad2,1 ships with both; iBEC carries both paths) | PPN |

The SDIO host is a standard SDHCI: iOS reaches it only through the IOP, whose
firmware (in the kernelcache, section `fwFirmwareImage`, "EmbeddedIOP for
s5l8940xiop") programs clock control at `+0x2c`, software reset at `+0x2f`,
the interrupt status/enable registers at `+0x30..+0x36` and feeds the data
port at `+0x20` through CDMA -- SDHCI v2's layout.  Linux drives it directly:
`drivers/mmc/host/sdhci-apple-s5l.c`, PIO.

## History: the experimental RAM boot (2026-10)

Hardware tested: iPad2,1, S5L8940 / CPID 8940, BDID 04, K93AP.
This is an initial bring-up, not parity with the P105 port or an installer.
No Apple firmware binaries, device identifiers, credentials, or personal logs
are included. This workflow does not mount or write internal storage.

## Verified on hardware

- Linux 6.12 reaches the embedded `/init` and an interactive root shell over
  CDC ACM (`/dev/ttyACM0` on the Linux host).
- USB gadget enumerates as 0525:a4aa; USB interrupts reach the CPU.
- CPU MPIDR is 0x80000900, not the P105 CPU affinity.
- The watchdog counter at physical 0x3f103020 is a single 16-byte bank running
  at 24 MHz. The existing read-only platform clock code measures CPU frequency
  at approximately 1 GHz and registers the counter as clocksource/delay timer.
- The existing AIC CPU0 timer reports a successful 24 MHz clockevent self-test.
- simplefb registers 1024x768, 32 bpp, stride 4096 at 0x9f6fc000 and switches
  the console to 128x48. GUI4 also rendered a native Xorg/TWM/xterm desktop
  through fbdev; touch and everyday desktop usability remain unverified.
- `/proc/mounts` contains only rootfs and pseudo/RAM filesystems.
- GUI3 now also boots a complete Alpine3.24.2 ARMv7 root as read-only
  SquashFS plus bounded RAM overlay. A small boot payload avoids the observed
  Recovery transfer cutoff; the separate hash-pinned image is pushed over
  direct USB IP, with ACM kept closed during that transfer. Guest hash,
  mount/memory proof and native Xorg/xterm **version execution** are recorded
  in local `build/k93/bundle-gui-v3/root-verified.json`. About387MiB was
  available before starting graphics. Version execution alone is not evidence
  of rendering; the separate GUI4 framebuffer capture below provides that.

Direct USB IP networking is now verified by repeated scoped host/guest ping
tests (V41–V44), without Internet routing. Touch, Wi-Fi, audio, suspend, CPU1,
persistent storage and browser usability are **not verified on K93**.
Do not inherit P105 support claims. Current touch diagnostic sessions reset
after120s; the original V8 session described below used105s. See
the GUI4 evidence section below for the newer userspace result.

## GUI4 native framebuffer desktop (2026-10-18)

On physical K93 hardware, Alpine 3.24.2 ARMv7 ran from a read-only SquashFS
image with a 64 MiB RAM overlay, 96 MiB `/run` and 32 MiB `/tmp`. Xorg
1.21.1.25, TWM and xterm 410 started successfully. A read-only `/dev/fb0`
capture was decoded and visually inspected: the TWM title bar, terminal text
and shell prompt were rendered at 1024x768. This is software framebuffer
graphics, not GPU acceleration or a usable touch/browser demonstration.

The guest diagnostic sources are `rootfs/k93/{squash-init,alpine-init,
desktop-test.sh,xorg-fbdev.conf,twm-test.conf}`. The desktop is manual and
bounded: Xorg has a 35-second limit, clients 30 seconds, private MIT-cookie
authentication and TCP listening disabled. Input auto-discovery is disabled;
the diagnostic terminal runs as root, not as a production browser account.
`tools/k93-fb-read.c` accepts only the verified K93 framebuffer mode and
performs read-only GET ioctls/pixel reads. The decoder requires successful
test/cleanup markers and explicitly requires human/visual review afterward.

Evidence digests from this run:

- Full root image: 67,293,184 bytes, SHA256
  `d7413f2ca57ca2629e624b44e73b6e00d54d889527252eb40b11fdf711fc4d5f`.
- Boot bundle: 11,272,707 bytes, SHA256
  `7a55dbc59c9273ec51c56963c1ba5cf3656a203b5e70ec4ecec0baff7e3c9808`.
- Captured RGB PPM SHA256:
  `10da2714202408d956b5f142643b947615beb9a48421676ea5da7a1a1666a49b`.
- Converted PNG SHA256:
  `07b6cbc65246fbd7c254140b4a6ef570e47aa72749ca8f981842d3ffa304b623`.

All three Recovery uploads reached 100%. Linux USB appeared after 3.321s.
The separate root image was pushed over direct USB IP; the guest checked its
hash before mounting. Keep ACM closed during the bulk ECM transfer: an
earlier overlapping capture stalled the transfer. Root-transfer TCP output
drained before host network cleanup. Subsequent USB ping returned 4/4 packets,
zero loss, average 0.320ms. The watchdog reset at 120.117s; iOS USB returned
at 183.419s, and a new boot with automatic root access was verified afterward.
No internal storage was mounted or written.

The observed Recovery transfer cutoff makes embedding this full image unsafe;
the tested split-image bootstrap receives only on guest USB 10.93.0.2:48932,
with host peer 10.93.0.1. It does not route Internet traffic. The image builders
and diagnostic sources are published here; the experiment-specific kernel
configuration, device-selection/transport harness and jailbreak credentials
are not. This is not a turnkey reproduction recipe or persistent installer.
The original diagnostic build recipe below remains a separate baseline.

Host-only checks (no device or mount access):

```sh
TMPDIR=/var/tmp python3 tools/k93-test-fb-read.py
python3 tools/k93-test-desktop-frame.py
python3 tools/k93-test-squash-init.py
python3 tools/k93-test-alpine-root.py
```

## Important calibration dependency

Without the `apple,s5l8940x-wdt-timer` node, the watchdog clock/delay timer is
not registered. The PMCCNTR fallback skips registration in an SMP build, even
with `maxcpus=1`. Generic delay calibration then waits for ticks before the
later AIC timer initialization can provide them. Hardware trace stopped inside
`calibrate_delay()` in this configuration. Adding the verified counter node
allowed calibration to be skipped using its frequency and userspace to boot.

## Reproducing the tested diagnostic build

Use the upstream toolchain and patched Linux tree at `build/linux`; run build
commands in the same environment/path namespace (e.g. the project's container).
The Python preparation step needs network access for its SHA256-pinned official
Alpine BusyBox package. Firmware extraction also needs PyCryptodome.

```sh
python3 tools/k93-prepare-root.py
CONFIG_FRAGMENT="$PWD/build/k93/k93.config" \
INITRAMFS_DIR="$PWD/build/k93/rootfs" bash scripts/build-kernel.sh
bash tools/k93-build-kernel-trace.sh --late-stages
python3 tools/k93-build-bundle.py --counter-clock
```

Output is `build/k93/bundle-diag-v8-wdt120/`, with a hash manifest. The bundle
contains the loader, padding to the kernel entry, traced zImage, and appended
DTB. The diagnostic loader uses stack 0x80007000, below the kernel at
0x80008000, and the verified physical watchdog base (not the P105 default).

The optional trace mechanically instruments the ignored kernel tree using
unique, prevalidated anchors. It preserves upstream source outside the selected
sites; repeat application is idempotent. It adds temporary identity mappings
for diagnostics and must not be treated as a production MMU configuration.
Late C checkpoints set watchdog reset deadlines to 30/45/60/75/90/105 seconds:
post-console check, before/after delay calibration, before `rest_init`, before
first schedule, and init task before `kernel_init_freeable`, respectively.
These are absolute counter deadlines, not delays at each checkpoint.

## Boot chain

`tools/k93-extract-firmware.py` reads a user-supplied stock
`iPad2,1_8.4.1_12H321_Restore.ipsw` in the repository root. It uses public
firmware decryption material and validates the board. Then:

```sh
python3 tools/k93-extract-firmware.py
python3 tools/k93-build-bootchain.py
```

The latter needs upstream `iBoot32Patcher` and builds into
`build/k93/bootchain-v2`. Its iBEC trampoline sits in preserved text alignment
padding, not the file tail/BSS (which startup erases). Layout, hook bytes,
relocation survival, changed-byte scope and plaintext IMG3 packing are checked.
The plaintext iBEC is for an already exploited kDFU boot chain; stock DFU is
not sufficient. Establishing kDFU is deliberately outside these offline tools.

The tested upload sequence is patched iBEC, wait for Recovery, staging bundle,
then the matching standalone loader if Recovery remains responsive. Select
and verify the exact device before every transfer. Do not run a restore or
flash persistent storage. Open the CDC ACM console promptly: the diagnostic
watchdog still resets the machine at its last checkpoint deadline.

Tested V8 bundle SHA256:
`db114e51c9d2acf1ae3153f68b0ab31b7d3f1d61ab38423fd1f101be320e4281`.
Build timestamps can change the kernel/bundle hash on a rebuild.

## Controlled reboot from a working K93 RAM session

The local `pongo/k93_user_watchdog.S` helper is a tiny static Linux ARM ELF,
built offline by `bash tools/k93-build-user-watchdog.sh`. It first validates
the compatible string `apple,k93ap`, maps only the verified watchdog page,
requires CTRL=0 and checks that CUR_TIME advances. With no arguments it is
read-only and prints `K93_WDT_AUDIT_OK`. Only explicit `--reset` arms a
five-second reset: BITE_TIME=current+120000000, then CTRL=4. It never resets
CUR_TIME, never accesses storage, and refuses deadline addition overflow.

Exit codes:2 invalid arguments,3 wrong/missing board,4 mapping failure,
5 unexpected control state/readback,6 stopped counter,7 impending counter
wrap. Do not bypass these checks or use this helper on another board.
Run the read-only audit first and retain a recovery path. The reset mode was
tested on the live V11 K93 session: it returned `K93_RESET_ARMED_5S`, followed
by USB disappearance and normal iOS enumeration without button presses.
This does not itself prove that untether/root recovery completed.

Validated build:816 bytes, SHA256
`956994bb6482309446f63a83e8a3aecac67aa35e5c51138637da665b246f4c36`.
It can be transferred to `/tmp` over the known USB shell using BusyBox base64;
never write it to internal storage. Invalid-argument and wrong-board guards
were checked with host-side ARM emulation; MMIO/reset execution was only on K93.
