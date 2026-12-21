# Cascadia on Apple A13 — iPhone 11 (and iPad 9)

The iPad 9 Wi-Fi (J181AP) shares this tree: `./cascadia a13 --device ipad9 ...`, see [docs/ipad9/README.md](docs/ipad9/README.md). The rest of this page is the iPhone 11.

Linux on the iPhone 11 (iPhone12,1 / N104AP, T8030): an Alpine system on the
phone's own internal storage (or in RAM, or over NFS), Wi-Fi and Bluetooth,
XFCE on the screen with multi-touch, an on-screen keyboard -- and after the
boot, no cable.

**Start here: [docs/QUICKSTART.md](docs/QUICKSTART.md)** -- from a clean
machine (macOS or Linux) to a phone that runs on its own.

> **Status: Phase 3.** All six cores, the framebuffer console, USB (shell,
> network, SSH), the touchscreen (its firmware loaded through the controller's
> bootloader by our own driver), Wi-Fi, Bluetooth, the internal storage as
> Linux's disk. No frequency scaling, no native display, no GPU yet. The boot
> is tethered and needs the usbliter8 RP2350 board.

This is the A13 track of [Project Cascadia](../../README.md); the iPad mini 1
(A5) lives in [devices/a5](../a5/README.md). This directory is self-contained,
and every command here runs from the repository's top as `./cascadia a13 …`.

## What works

| | |
|---|---|
| Boot | usbliter8 pwned DFU → patched iBSS → m1n1 as the restore kernelcache → Linux 7.2 (16K pages) |
| Console | simpledrm + fbcon on the framebuffer iBoot left; `earlycon=applefb` draws early boot text on it |
| USB | DWC3 in device mode: ACM serial shell + CDC-ECM network, DHCP for the host, dropbear SSH |
| Clock, timer | arch timer at 24 MHz (FIQ through the AIC), PMIC RTC sets the wall clock |
| SMC | RTKit, GPIO, RTC, reboot / poweroff, power-button events |
| Storage | the internal NVMe (ANS2): iOS is left alone unless you give the storage to Linux (`periphery`, type `ERASE`) -- then namespace 1 is one ext4 root; a write gate in the NVMe driver keeps every other namespace (syscfg, nvram, firmware) unwritable |
| CPU | all six cores (4x Thunder, 2x Lightning), started by m1n1 through the PMGR |
| Touch | multi-touch on `/dev/input/eventN` ("Apple iPhone touchscreen"): our SPI controller driver for `spi-1,samsung`, then our driver loads the controller's firmware (from your IPSW) through its HBPP bootloader and reads Apple's HID-over-SPI; a pointer in X with libinput. Polled (~5 % of a core when idle) |
| Desktop | XFCE on simpledrm with the touchscreen (the Alpine root needs eudev; `a13-init` starts udevd) |
| Wi-Fi | BCM4378 on PCIe: our m1n1 patch brings the T8030 controller up from the ADT's tunables, `pcie-apple` powers the module through the SMC, brcmfmac with the IPSW's firmware and the phone's own calibration; `wifi` to use it (below). L1 ASPM is off for now |
| Bluetooth | the same module's second function, `hci_bcm4377`: `hci0` comes up |
| Without the cable | after the boot: the Alpine root in RAM (an iBoot ramdisk) when there is no NFS root, Wi-Fi, ssh over Wi-Fi; the on-screen keyboard on the screen console |
| Not yet | cpufreq (parked, `cpufreq.off=1`: the clusters' DVFS hangs now and then), internal storage of its own, audio, native display, GPU |

The DCSD cable carries the s5l UART0: m1n1 and then the whole kernel log
(`earlycon=applefb keep_bootcon`, 115200 8N1).

## Boot it

You need: an iPhone 11 (iPhone12,1), the usbliter8 board, a Mac or Linux host
with Docker, `dtc`, `ipsw` 3.1.714, `irecovery`, Python 3 with pyusb; on macOS
also Homebrew `llvm` + `lld` and Rust (m1n1 builds on the host there, in a
container on Linux). The packages per system:
[docs/QUICKSTART.md](docs/QUICKSTART.md).

```bash
./cascadia a13 doctor                         # check everything
```

1. **Inputs** — the Apple-derived files the boot needs (iBSS, DeviceTree,
   trust cache), downloaded and prepared from
   Apple's CDN (nothing from Apple is in this repository). The IM4M cannot be
   made up -- iBoot needs a real iPhone12,1 manifest (with `rdtr`, `rtsc`,
   `rkrn` entries), e.g. from a saved SHSH blob; give it once:
   ```bash
   IM4M=/path/to/IM4M ./cascadia a13 inputs   # downloads, decrypts, patches
   ```
2. **Periphery** — touch, the on-screen keyboard (it asks; Enter = yes),
   Wi-Fi/Bluetooth with `iw` and `wpa_supplicant`: the firmware from Apple's CDN (the Wi-Fi firmware needs the
   4.9 GB root filesystem image, downloaded once into `build/cache/`), and the
   phone's own Wi-Fi/BT calibration from its syscfg -- read over ssh once the
   phone has booted, so run it again after the first boot. Optional: without
   it the phone boots without these.
   ```bash
   ./cascadia a13 periphery
   ```
3. **Build** (or take the payload from a release and put it in `boot/payload/`):
   ```bash
   ./cascadia a13 build                       # m1n1 + kernel + initramfs
   ```
4. **Pack** — adds your `~/.ssh/*.pub` as root's authorized keys and what
   periphery made, and wraps everything with your IM4M:
   ```bash
   ./cascadia a13 pack
   ```
5. **Boot** — plug in the iPhone in DFU, connect usbliter8, then:
   ```bash
   ./cascadia a13 boot
   ```
6. **Connect** — about 30 s later:
   ```bash
   ssh root@172.16.42.1                      # the Mac gets 172.16.42.2 by DHCP
   screen /dev/cu.usbmodemN104AP_linux1      # serial shell, no password
   ```

The kernel command line is `boot/bootargs.txt`.

**The cable can come and go.** If the phone loses its host for ~10 s (a
flaky Lightning port, an unplugged cable), a small watchdog that runs from
RAM re-plugs the USB gadget in software and keeps `usb0` and the phone's DHCP
server up; the NFS root is a hard mount and carries on where it stopped once
the cable is back. Nothing to do on the Mac: its address comes back by DHCP,
and the NAT and the export go by subnet, not by interface.

**Touchscreen calibration.** The DT carries a calibration made on one phone.
For yours, with the phone booted and the touchscreen up:
```bash
./cascadia a13 recalibrate                    # tap the four corners when asked
./cascadia a13 pack                           # then boot
```

## Wi-Fi

`./cascadia a13 periphery` gets the firmware and the phone's calibration (see
Boot it). On the phone:
```bash
wifi                            # where things stand
wifi scan                       # networks in range
wifi connect "My network" PASS  # join, get an address, remember it
wifi auto on                    # join the remembered networks at boot
```
`wifi up`, `wifi down`, `wifi forget SSID`, `wifi reset` (restarts the chip).
When Wi-Fi is up, the internet goes over it and the cable stays the second
way out. `iw` and `wpa_supplicant` come with the image (periphery fetches
Alpine's, with their libraries and loader), so Wi-Fi works without the USB
network, in a RAM boot and under any root. wlan0 comes some 15 s after boot.

## A real system: Alpine over NFS

The initramfs is a small RAM system. For a persistent one (`apk add` that
survives a reboot), the phone can run Alpine Linux from a directory on the Mac:

```bash
./cascadia a13 build rootfs                  # Alpine 3.24 aarch64 -> devices/a13/build/alpine-a13.tar.gz
./cascadia a13 nfs on                        # sudo: unpack, export over the USB network (macOS or Linux)
./cascadia a13 pack                          # picks the export up; boot as above
./cascadia a13 net on                        # sudo, after boot: NAT for apk
```

The initramfs brings up USB, waits for the Mac's DHCP address, mounts the
export and switches to it. Without it (packed with `NFSROOT=none`, or no
cable, or the Mac not there) the phone runs the same Alpine in RAM: `pack`
makes `boot/out/alpine.rdsk.img4` from `build/alpine-a13.tar.gz`, `boot`
sends it as an iBoot ramdisk (iBoot refuses a kernel image that large), m1n1
hands it to Linux, and the initramfs unpacks it into a tmpfs -- changes last
until the next boot. Only without that tarball does it stay in the small
initramfs. So: boot with the cable, pull it, and work over Wi-Fi.

## Layout

```
boot/        package.sh, boot-from-recovery.sh, bootargs.txt, the LZSS IMG4 fix,
             overlay_cpio.py (your SSH keys), make-release.sh;
             inputs/README.md: what you provide
m1n1/        our patch to HoolockLinux/m1n1 (idevice) + build-m1n1.sh
kernel/      build-kernel.sh (yhavry/Hoolock-linux t8030, pinned), n104.fragment
             on top of Hoolock's config_16k, patches/ (n104 DT: cpufreq, spi1,
             AOP GPIO, I2C2, the touchscreen), extras/ (framebuffer earlycon,
             spi-apple-s5l, apple_hidspi_touch, apple_smc_keys for bring-up)
initramfs/   make-initramfs.sh: busybox, USB gadget (configfs), udhcpd, dropbear,
             wifi (the Wi-Fi command),
             the switch to an NFS root
rootfs/      build-alpine-rootfs.sh + overlay/ (inittab, a13-init): the NFS root
host/        mac-nfs-export.sh, linux-nfs-export.sh (nfsd),
             mac-share-internet.sh (pf NAT), linux-share-internet.sh (iptables/nft)
docs/QUICKSTART.md  start here
dts/         our first, ADT-derived minimal DT (historical; the kernel's
             t8030-n104.dts is the one used)
tools/       make-inputs.sh, ipsw-partial.py, mtfw.py (touch firmware plist ->
             Z2FW); fb-stubs/: bare-metal payloads used to prove the hand-off
             works; peek/: peek (physical read/write), dvfs-time, spin, and the
             touch bring-up tools spix, hbpp-load, spihid (on the phone)
docs/        ROADMAP.md, research/ (one file per investigation, the first dmesg),
             ipad9/ (iPad 9, same T8030: README, recon notes); its files are the *j181* ones in dts/, kernel/, boot/, tools/
```

Build output goes to `devices/a13/build/` (not tracked).

## Decisions

- **No home-made bootloader.** Apple's iBSS stays in the chain; our code starts
  at m1n1. Replacing it means redoing DRAM training, PMU voltages and panel
  bring-up for nothing a user would notice; the boot is tethered either way.
- **Nothing from Apple is shipped.** You make the inputs from your own IPSW.
- **The entry is an external tool.** usbliter8 is used as it is.
- **Fix drivers, not programs**, as on the A5.

## Credits

- **yhavry** — [Hoolock-linux `t8030`](https://github.com/yhavry/Hoolock-linux/tree/t8030)
  (the A13 kernel and device trees) and [Hoolock-Docs-A13](https://github.com/yhavry/Hoolock-Docs-A13)
  (`config_16k`, the boot method)
- **Hoolock Linux** — [m1n1 `idevice`](https://github.com/HoolockLinux/m1n1/tree/idevice)
- **Asahi Linux** — m1n1, and the Apple silicon drivers Hoolock builds on;
  `apple_z2` (Sasha Finkelstein) and asahi-installer's multitouch firmware
  converter, whose formats the touch driver uses
- **Corellium** — Project Sandcastle's SPI controller driver, which `spi-apple-s5l` is based on
- **Paradigm Shift** — usbliter8
- **pwnerblu** — [surrealra1n](https://github.com/pwnerblu/surrealra1n) (iBSS key and patcher)
- **blacktop** — [ipsw](https://github.com/blacktop/ipsw)

## License

Our files: GPL-2.0, as the rest of Cascadia. The m1n1 patch follows m1n1's MIT
license. Release payloads contain GPL-2.0 Linux (source: the pinned commit in
`kernel/build-kernel.sh` + `kernel/`), MIT m1n1 (source: the pinned commit +
`m1n1/`), BusyBox (GPL-2.0) and Dropbear (MIT) from Debian bookworm.
