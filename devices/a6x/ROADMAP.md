# A6X roadmap — iPad 4 P103

Target: iPad 4 Wi-Fi + Cellular, iPad3,6 / P103AP. The A6X directory in
`main` contains P103 board inputs, firmware preparation, rootfs assembly,
kernel/loader source build and host commands. The source-built image has booted
on the P103 over USB/SSH; the revised one-command route needs a full rerun.

## Roadmap

### iPad 4 — A6X (experimental)

- **Phase 1 ✓ — Linux in RAM.** A manual clean-DFU boot reached Linux 6.12 on
  the P103 using the host-side A6X checkm8 handoff, a P103 iBEC and the Linux
  bundle from the existing bring-up work.
- **Phase 2 ✓ — USB access and board identity.** SSH worked over USB Ethernet
  at `10.55.0.2`. The live DeviceTree identified `apple,ipad3,6`,
  `apple,p103ap`, `apple,s5l8955x`. The root was in RAM; NAND was not used or
  modified.
- **Phase 3 ✓ — Touchscreen input.** The matching files were placed in a
  rebuilt P103 ramdisk; `z2-boot -J` reached `READY`, and Linux delivered 33
  contact starts and releases with coordinates through `event0`. Check UI
  orientation and edge behavior next. See the [touch bring-up notes](docs/touch-bringup.md).
- **Phase 4 — A6X path in main.** P103 DeviceTree and kernel config
  have been carried into `devices/a6x` and built; source compatibility review
  remains. The first main-tree command,
  `./cascadia ipad4 firmware`, now extracts the pinned IPSW inputs, touch,
  Wi-Fi/Bluetooth candidates, SGX554 and modem firmware, then derives the
  patched P103 boot chain. `bootchain` repeats just the latter step.
  `./cascadia ipad4 kernel` prepares a separate Linux 6.12 source tree.
  `./cascadia ipad4 doctor` checks inputs; `./cascadia ipad4 rootfs` now
  assembles the A6X Alpine tree with touch, SSH and NFS client support.
  `link`, `net`, and `nfs` use the P103 gadget and separate host state.
  `flash` supports clean DFU through ipwnder and `--kdfu` through a jailbroken
  iOS. P103 iBSS/iBEC patching reproduces the previously booted manual DFU
  images from the stock IPSW. `./cascadia ipad4 build` compiles Linux 6.12,
  the P103 DTB and A6X loader into a main-tree bundle. A step-by-step boot of
  that bundle reached Linux and SSH on the current P103. The revised `boot`
  wrapper passed a dry run; repeat its full clean-DFU route to finish this phase.
  See the [P103 rootfs plan](docs/rootfs-bringup.md) for the next build inputs.
- **Phase 5 — Peripheral bring-up.** Verify the display/backlight, Wi-Fi,
  Bluetooth, sensors, speakers, GPU and remaining USB functions individually
  on this unit. Existing fork notes report results for some peripherals, but
  those are not yet reproduced here.
- **Phase 6 — Storage and untethered use.** First enable and validate the
  P103-specific NAND geometry read-only. Check recovery and data-preservation
  paths before attempting writable storage or an install next to iOS.

## Peripheral handoff: fork work and main-tree work

The middle column records **danrogit's P103 fork notes**, not tests of each
peripheral on our current source-built image. Our checks on this iPad are
called out separately. The source record is [P103 status](docs/research/p103-status.md),
with focused [GPU](docs/research/p103-gpu.md),
[audio](docs/research/p103-audio.md) and
[Bluetooth](docs/research/p103-bluetooth.md) notes. Credit for the fork's
substantial iPad 4 work belongs to **danrogit**.

| Peripheral | Work recorded in the fork | What remains for us in `main` |
|---|---|---|
| CPU and USB | Both cores boot; USB serial, Ethernet and SSH work. | Source-built Linux 6.12 reached SSH here. Repeat the revised one-command DFU boot and keep USB recovery reliable. |
| Display and backlight | Framebuffer console and D2018 backlight control. | Check the new image's screen, rotation, dimming and wake on this panel. |
| Touch | Z2 boot helper and P103 firmware path; the first fork RAM image lacked panel calibration. | A later calibrated fork-based image delivered events on this iPad. `./cascadia ipad4 mtcal` now captures this panel's calibration like A5. Recheck the new source-built image, coordinates, edges and orientation. |
| Home, volume and power buttons | GPIO numbers and active-low behavior mapped. | Verify key events and userspace actions; do not assume working buttons from the mapping alone. |
| Accelerometer | Device reads near `(0, 0, -1 g)` when flat; mount matrix documented. | Check readings and automatic rotation in the new image. |
| Battery and charging | HDQ battery gauge and PMU/backlight path described. | Verify charge state, percentage and safe low-battery behavior on this unit. |
| Wi-Fi | BCM4334 path, matching firmware/NVRAM requirement and WPA2 scan/join recorded. | Identify this unit's Centennial/Randall module, install its matching files, then repeat association and throughput tests. |
| Bluetooth | Chip powers and `hci_bcm` binds, but UART3 receives no HCI reply. | Resolve UART clock, pins or reset path, load matching patchram, then test pairing. |
| Speakers | Both CS35L19 speakers played; gain capped in the P103 tree. | Confirm audio, volume limits and mute on the main-tree build. |
| SGX554 GPU | Four cores, microkernel and 2D self-tests passed; a separate kernel tested the rotated scanout copy. | Recheck those stages here, integrate scanout acceleration and build the 3D/Mesa path. |
| NAND | P103 geometry, read-only VFL/SFTL and iOS HFS+ reads were explored. | Keep the main-tree NAND node disabled until read-only validation and recovery checks; writable storage comes later. |
| Cellular modem | Firmware package identified; no Linux data path established. | Bring up the modem and test radio, SIM and data functions separately. |
| Cameras, microphones and headphones | Listed as open in the P103 fork status. | Identify sensors/codecs, extract matching firmware where needed, and implement/test each path. |
| Poweroff | Reboot works; A6X poweroff handler is missing. | Implement and test a clean poweroff. |

## Open work

- Check touch orientation and edge behavior in the Linux UI using the
  [touch bring-up notes](docs/touch-bringup.md).
- Run the revised `./cascadia ipad4 boot` from clean DFU end to end and compare
  touch with the prior manual image.
- Recheck peripheral results on the current P103; radio association, audio,
  GPU stages and NAND are not part of the confirmed RAM-boot result.
- Investigate cellular modem, cameras, microphones, headphone jack and
  poweroff after the basic board path is stable.

## Recommended next step

Verify the revised clean-DFU command end to end, then check touch on the new
source-built image. Keep extracted Apple firmware and panel calibration local
and ignored. Touch orientation and edge behavior still need a Linux UI check.

Evidence and details: [P103 status](docs/research/p103-status.md),
[P103 boot notes](docs/research/p103-boot.md), and
[A6X directory overview](README.md).
