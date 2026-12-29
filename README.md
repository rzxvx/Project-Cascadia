# Project Cascadia — Native Linux on Apple Silicons

Mainline Linux on Apple's own phones and tablets: a shell on the glass and
over the cable, Wi-Fi, multi-touch, and an XFCE desktop you drive with your
fingers. On the iPad mini 1 it lives on the iPad's own flash next to iOS and
starts from an app on the home screen, no computer needed.

Discord Server ![Discord](https://img.shields.io/discord/1564063823336579072?logo=discord)

Photos and screenshots of every device: [gallery/](gallery/README.md).

## Devices

| Device | Model | Chip | What works | Start here |
|---|---|---|---|---|
| iPad mini 1 (Wi-Fi) | iPad2,5 / A1432 / p105ap | Apple A5 (S5L8942X) | Linux 6.12: both cores, both cameras, usb-host, touch, Wi-Fi, Bluetooth, speakers, battery, the GPU (OpenGL ES 2.0 / GL 2.1), a Wayland desktop (labwc); on the iPad's own NAND next to iOS 8.4.1 (the only version checked), started from the Cascadia app without a computer (or over the cable from an NFS root); iOS's files readable | [devices/a5](devices/a5/README.md) · [quickstart](devices/a5/docs/QUICKSTART.md) |
| iPad 4 (Wi-Fi + Cellular) | iPad3,6 / P103AP | Apple A6X (S5L8955X) | Experimental: Linux 6.12 boots through clean DFU or kDFU, with RAM or NFS root; USB Ethernet/SSH, touch, on-screen keyboard and speakers work; Wi-Fi scans networks; Bluetooth HCI responds. Pairing, Wi-Fi association and GPU integration remain open | [iPad 4 quick start](devices/a6x/README.md#quick-start-ram-boot-over-usb) · [roadmap](devices/a6x/ROADMAP.md) |
| iPad 2 (Wi-Fi) | iPad2,1 / A1395 / k93ap | Apple A5 (S5L8940X) | Linux 6.12: both cores, touch, Wi-Fi, Bluetooth, the speaker, headphones, the built-in and a headset's microphone, both cameras, the volume buttons, battery and charging, sensors (autorotate), the GPU, XFCE over NFS; boots from its jailbroken iOS without a computer | [K93 bring-up](devices/a5/docs/k93-bringup.md) |
| iPhone XR | iPhone11,8 / N841AP | Apple A12 (T8020) | as its author reports it: Linux 7.3, framebuffer, touch, USB networking/SSH, Wi-Fi, UART Bluetooth, Debian/XFCE over NFS -- not built or tested by the maintainer | [devices/a12](devices/a12/README.md) · [Debian/XFCE](devices/a12/DEBIAN_XFCE_NFS.md) |
| iPad 7 (Wi-Fi + Cellular) | iPad7,11 / J171AP + iPad7,12 / J172AP | Apple A10 (T8010) | an open boot chain (checkm8 by gaster, patched iBSS, m1n1, no checkra1n); Linux 7.2 over USB (shell, network, SSH), the internal NVMe (read-only), battery, multi-touch with the on-screen keyboard, Alpine on its own 10 GB partition next to iPadOS (APFS shrunk by iPadOS itself), the Mac's internet over USB, labwc (Wayland) drawn by the CPU, GPU, Wi-Fi and Bluetooth; sound and rotation in progress | [devices/a10](devices/a10/README.md) |
| iPad 8 (Wi-Fi)  | iPad11,6 / A2270 / J171aAP | Apple A12 (T8020) | Contributor-tested Linux 7.3: native display/brightness, touch, USB networking/SSH, Wi-Fi, UART Bluetooth and G11 GPU-accelerated Omarchy over NFS. Internal-speaker audio and volume controls contributor-tested; sustained-rendering fix awaits hardware retest | [devices/a12](devices/a12/README.md) (`--device ipad8`) · [display](devices/a12/DISPLAY.md) · [GPU](devices/a12/GPU.md) · [audio](devices/a12/AUDIO.md) |
| iPhone XS Max | iPhone11,6 / D331pAP | Apple A12 (T8020) | Linux 7.3: all six cores, display, touch, USB networking, Wi-Fi, Bluetooth. On [badapple](https://forgejo.toe.quest/kiki/badapple) also the internal storage as ext4, cpufreq and the GPU (OpenCL, OpenGL ES 2/3 and Vulkan, in progress) | [devices/a12](devices/a12/README.md#xs-max) (`A12_BOARD=d331p`) · [badapple](https://forgejo.toe.quest/kiki/badapple) |
| iPhone 11 | iPhone12,1 / n104ap | Apple A13 (T8030) | Linux 7.2: all six cores, touch, Wi-Fi, Bluetooth, XFCE, the internal storage as Linux's disk, no cable after the boot | [devices/a13](devices/a13/README.md) · [quickstart](devices/a13/docs/QUICKSTART.md) |

## Using it

Run `./cascadia` to see the device table and examples. Device names are the
first argument, independent of the chip family:

```bash
git clone https://github.com/rzxvx/Project-Cascadia.git
cd Project-Cascadia
./cascadia mini1 install      # iPad mini 1: full install, step by step
./cascadia ipad2 firmware     # iPad 2 (experimental): then build and flash --kdfu, from
                              # its jailbroken iOS -- devices/a5/docs/k93-bringup.md
./cascadia xr doctor          # iPhone XR (contributed): check host requirements
./cascadia ipad8 doctor       # iPad 8 Wi-Fi (contributed)
./cascadia xsmax doctor       # iPhone XS Max (contributed)
./cascadia ipad7 doctor       # iPad 7: check host requirements
./cascadia iphone11 doctor    # iPhone 11: check host requirements
./cascadia ipad4 firmware     # iPad 4: find, download or select the P103 IPSW
./cascadia ipad4 mtcal        # optional: this P103 panel's touch calibration from iOS
./cascadia ipad4 bootchain    # derive patched iBSS/iBEC from an extracted P103 IPSW
./cascadia ipad4 kernel       # fetch the P103 Linux 6.12 source tree
./cascadia ipad4 doctor       # check P103 host tools and build inputs
./cascadia ipad4 rootfs       # assemble the P103 Alpine RAM rootfs
./cascadia ipad4 build        # compile P103 Linux, DeviceTree, loader and RAM bundle
./cascadia ipad4 pwner        # prepare ipwnder for clean DFU on macOS (also done by boot)
./cascadia ipad4 link         # set the host USB network address, wait for the iPad
./cascadia ipad4 net status   # host internet-sharing state (on/off/status)
./cascadia ipad4 nfs status   # host NFS export and next-boot root (on/off/status)
./cascadia ipad4 flash        # clean DFU, runs ipwnder by default; requires P103 boot artifacts
./cascadia ipad4 flash --kdfu # from jailbroken iOS, with a plaintext iBEC
```

For a first iPad 4 RAM boot, follow the [P103 quick start](devices/a6x/README.md#quick-start-ram-boot-over-usb).
Panel calibration is optional for USB/SSH; it is required for touch.

Each device name routes to its hardware family's shared code. The previous
SoC-style commands (`a5`, `k93`, `a10`, `a12`, `a13`) remain accepted aliases.
The device used last is remembered, so after the first command a plain
`./cascadia build` means the same device again; `./cascadia device` shows or
changes the selection. Each available quickstart covers host setup on macOS or
Linux (Debian / Ubuntu, Arch or Fedora) for its device profile.

The iPad mini 1's kernel, desktop root and iOS app come ready-made from
[Releases](https://github.com/rzxvx/Project-Cascadia/releases), so `install`
takes minutes rather than hours; only Apple's files are made on your
computer, from your own IPSW. Once Linux is on the iPad, the app updates its
kernel from the newest release itself, and can roll it back.

## What is this?

Cascadia started as an attempt to run native, mainline Linux on Apple
A5-based devices — beginning with the iPad mini 1 (iPad2,5), where no prior
Linux port existed: postmarketOS covers A8+, Project Sandcastle targeted A10,
and the A5 had been a blind spot. The goal is not just to boot Linux, but to
build a foundation for later chips, documenting everything along the way,
including the parts that did not work. The repository now includes device
tracks for A5, A6X research, A10, A12 and A13 hardware.

## Repository layout

```
cascadia        the entry point: ./cascadia <device> <command>
devices/a5/     the A5 tree (iPad mini 1, iPad 2): kernel patches, device
                tree, initramfs, Mesa's GPU driver, tools, docs, research
devices/a6x/    the A6X track (iPad 4 P103): firmware, source build,
                RAM boot, host tools, roadmap and research notes
devices/a12/    the A12 tree (iPhone XR, XS Max, iPad 8 Wi-Fi): shared
                kernel, board-specific boot/DT/firmware, NFS roots, G11 GPU
devices/a13/    the A13 tree (iPhone 11): m1n1 and kernel patches, boot,
                initramfs, Alpine root, tools, docs, research
gallery/        photos and screenshots, by device
```

Each chip-family directory keeps its shared code and device-specific notes;
the available quickstarts and research guides are linked from its README.
Build products and Apple's files stay out of git: each tree builds into its
own `build/`, and the boot chain is derived from an IPSW (or Apple's CDN) on
your machine.

## Roadmap

- **iPad mini 1 (A5)** — phases 1 to 3 done: Linux on the iPad's own NAND
  beside iOS, booted from an iOS app. Next: a write cache for the NAND
  [devices/a5/README.md](devices/a5/README.md#roadmap)
- **iPad 2 (A5)** — experimental, the A5 tree's second board: phases 1 and
  2 done, phase 3 but for the NAND as Linux's storage -- headphones, the
  built-in and a headset's microphone and both cameras included.
  [devices/a5/docs/k93-bringup.md](devices/a5/docs/k93-bringup.md)
- **iPad 4 Cellular (A6X)** — experimental P103 bring-up: the source-built
  Linux 6.12 image boots through clean DFU or kDFU, from RAM or an NFS root.
  USB/SSH, touch, the on-screen keyboard and speakers work; Wi-Fi scans nearby
  networks. See [devices/a6x](devices/a6x/README.md), the
  [roadmap](devices/a6x/ROADMAP.md) and
  [P103 bring-up notes](devices/a6x/docs/research/p103-status.md).
- **iPad 7 (A10)** — bring-up started 2026-11-22: Linux over USB with the
  NVMe, touch, Alpine on its own partition, Wi-Fi & Bluetooth, labwc and GPU up
  on an iPad7,11; Sound and more next
  [devices/a10/README.md](devices/a10/README.md#plan)
- **iPhone XR (A12)** — contributed (#31), experimental: tethered Linux with
  framebuffer/touch, USB, Wi-Fi, Bluetooth and Debian/XFCE over NFS as its
  author reports; it builds on devices/a13's m1n1 patches, which still
  change.
  [devices/a12/LINUX_PLAN.md](devices/a12/LINUX_PLAN.md)
- **iPhone XS Max (A12)** — contributed D331p profile from kieroid: shell/SSH,
  display, touch, Wi-Fi, Bluetooth and GPU render-node bring-up reported by
  its contributor. The merged Cascadia profile has not been independently
  hardware-tested here; BadApple's storage, cpufreq and OpenCL/OpenGL/Vulkan
  results are separate from this profile's reported boot result.
  [XS Max support](devices/a12/README.md#merged-xs-max-support) ·
  [BadApple](https://forgejo.toe.quest/kiki/badapple)
- **iPad 8 Wi-Fi (A12)** — experimental contributed J171 profile: native
  scanout and brightness, touch, USB/NFS, radios and GPU desktop tested by its
  contributor. Internal speakers, live attenuation, volume buttons and Omarchy
  controls are also contributor-tested. Microphone/headphone audio, iOS-style
  speaker protection and full-range brightness calibration remain; the removed
  render-job cap still needs an endurance retest.
  [Display](devices/a12/DISPLAY.md) · [Audio](devices/a12/AUDIO.md)
- **iPhone 11 (A13)** — phases 1 and 2 done; phase 3 up to the internal
  storage; next the native display and the GPU.
  [devices/a13/docs/ROADMAP.md](devices/a13/docs/ROADMAP.md)

### Next devices

In no particular order:
- iPad 6 - A10 (2Gb ram)
- iPad Air 2 — A8X
- iPad mini 4 — A8
- iPad 3 - A5X
- iPad mini 2 - A7
- iPad mini 3 - A7
- iPad Air 3 - A12 (requires additional hardware for booting - RP2350)
- iPad Pro 10.5" 2017 - A10X
- iPad mini 5 — A12 (requires additional hardware for booting)
- iPad 5 — A9
- iPad 9 - A13 (same T8030 as the iPhone 11; notes in `devices/a13/docs/ipad9/`)

## Support the Research

Project Cascadia is and always will be 100% free, open-source, and licensed under GPL-2.0. 

However, testing low-level code on bare metal carries hardware risks, and further research into later Apple silicon (A6X-A13) requires purchasing additional test devices
If you find this work valuable and wish to support ongoing research, donations are greatly appreciated:


| Asset | Address |
| :--- | :--- |
| 🔵 **Litecoin (LTC)** | `LhxwyrfqN64KTfoS8Y8gAxoRjFp4t4RbCf` |
| 🟠 **Bitcoin (BTC)** | `bc1qmuy5zkkq6lyyg3818quuvjehdwrzes6h96ledt` |
| 🟢 **USDT (TRC-20)** | `0x3Df78641E76C7fDD8258E0e7e4389CFC5e7e6498` |

## Background

In May 2026, while looking for an existing Linux port for the iPad mini 1, I
found nothing. postmarketOS stops at A8, Project Sandcastle targeted A10, and
the A5 had been completely ignored — likely because it's 32-bit, old, and "not
worth it".

That's exactly why it's interesting.

This project started as an experiment to see how far you can get. Turns out —
pretty far.

## Credits

- **teutekeune** — iBSSloader: kernel patches, boot chain, the original AIC1 driver;
  the Tux of the GPU demo (`tux-gpudemo`)
- **axi0mX** — checkm8 BootROM exploit
- **LukeZGD** — Legacy iOS Kit, EverPwnage, checkm8-a5 Pico firmware
- **NyanSatan** — checkm8_bootkit, iBoot research
- **iH8sn0w** — iBoot32Patcher
- **Project Sandcastle** — Z2 multitouch driver and protocol, the starting point
- **Larry Ewing** — Tux (made with The GIMP), on the Cascadia app's icon
- **winocm** — kloader, which the Cascadia app starts Linux with
- **Thomas Pornin** — BearSSL, the app's TLS (MIT)
- **crystal-lized** — PPN NAND and Swiss FTL findings (iPhone 5) and the first
  writable path; the iPad mini 1 NAND driver is built on them
- **danrogit** — substantial A6X/iPad 4 P103 board and bring-up groundwork in
  the [`cascadia-ipad4-a6x` fork](https://github.com/danrogit/cascadia-ipad4-a6x/tree/ipad4-p103)

The A13 track's own credits (m1n1, Hoolock, Asahi Linux, usbliter8) are in
[devices/a13/README.md](devices/a13/README.md), the A12 track's in
[devices/a12/README.md](devices/a12/README.md#credits).

## License

GPL-2.0 ([LICENSE](LICENSE)) for every file that does not name a licence of
its own. A file's `SPDX-License-Identifier` header takes precedence over it.

- **The Mesa drivers are MIT**, like Mesa itself: the SGX543 driver
  (`devices/a5/mesa/files/`) and the G9P driver (`devices/a10/mesa/files/`),
  together with Cascadia's changes to Mesa's own files in each track's
  `mesa.patch`. Mesa builds that link LLVM (Apache-2.0) can ship them.
- Kernel files and patches carry the licence their headers name: mostly
  GPL-2.0-only, some dual GPL-2.0 or MIT. The SGX DRM UAPI header
  (`apple_sgx_drm.h`) is MIT, so that Mesa can carry the same file.
- Many GPU tools under `devices/*/tools/` are MIT by their headers.
