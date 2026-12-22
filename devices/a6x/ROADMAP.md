# A6X roadmap — iPad 4 P103

Target: iPad 4 Wi-Fi + Cellular, iPad3,6 / P103AP. The A6X directory in
`main` contains research notes and initial P103 board inputs; its build and
boot commands have not been ported there yet.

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
- **Phase 4 — A6X path in main.** Initial P103 DeviceTree and kernel config
  have been carried into `devices/a6x`; they still need a clean build and
  source compatibility review. Next port initramfs and firmware preparation,
  then repeat the clean-DFU RAM boot using only this checkout. Add `doctor`,
  `firmware`, `build` and `boot` commands after the manual path is reproducible.
- **Phase 5 — Peripheral bring-up.** Verify the display/backlight, Wi-Fi,
  Bluetooth, sensors, speakers, GPU and remaining USB functions individually
  on this unit. Existing fork notes report results for some peripherals, but
  those are not yet reproduced here.
- **Phase 6 — Storage and untethered use.** First enable and validate the
  P103-specific NAND geometry read-only. Check recovery and data-preservation
  paths before attempting writable storage or an install next to iOS.

## Open work

- Check touch orientation and edge behavior in the Linux UI using the
  [touch bring-up notes](docs/touch-bringup.md).
- Replace the manual fork-based boot sequence with a reproducible build and
  boot flow in `devices/a6x`.
- Recheck peripheral results on the current P103; radio association, audio,
  GPU stages and NAND are not part of the confirmed RAM-boot result.
- Investigate cellular modem, cameras, microphones, headphone jack and
  poweroff after the basic board path is stable.

## Recommended next step

Next check touch orientation and edge behavior in the running Linux UI. Then
port the smallest known RAM-boot setup into `devices/a6x` and verify it again
from clean DFU. Keep the extracted Apple firmware and panel calibration local
and ignored.

Evidence and details: [P103 status](docs/research/p103-status.md),
[P103 boot notes](docs/research/p103-boot.md), and
[A6X directory overview](README.md).
