# iPad 4 (A6X / P103) roadmap

Target: iPad 4 Wi-Fi + Cellular, iPad3,6 / P103AP. A checked item has been
demonstrated on P103 hardware or completed as a build tool. An unchecked item
still needs implementation or a device test. Separate checks distinguish a
working foundation from the full feature.

## Current Status

- [x] A6X checkm8 handoff from clean DFU with host-side ipwnder.
- [x] P103 boot chain from the stock iOS 8.4.1 (12H321) IPSW: patched iBSS,
      autogo iBEC, Linux bundle. The derived DFU images match the manually
      booted images byte for byte.
- [x] Linux 6.12 boots on iPad3,6 from RAM; both CPU cores come up.
- [x] P103 DeviceTree and kernel configuration for memory, interrupts, timer,
      framebuffer, USB, SPI, I2C and board peripherals.
- [x] Source build of the P103 kernel, DeviceTree, loader and RAM bundle through
      `./cascadia ipad4 build`.
- [x] `./cascadia ipad4 boot` reaches Linux from clean DFU.
- [x] `./cascadia ipad4 boot --kdfu` reaches Linux from jailbroken iOS.
- [x] Alpine 3.24 RAM root with an interactive framebuffer console.
- [x] USB gadget serial console (CDC ACM), USB network (CDC ECM) and key-only
      SSH at `10.55.0.2`.
- [x] `firmware`, `mtcal`, `rootfs`, `doctor`, `link`, `net` and `nfs` host
      commands are available for P103.
- [x] NFS root boots over USB: `/` mounts from `10.55.0.1` and stage 2 runs
      from that root.
- [x] `apk` installs packages on the iPad's NFS root; `fastfetch` is present
      in its package database and is absent from the embedded RAM rootfs.
- [x] Framebuffer display and D2018 backlight control.
- [x] Calibrated multitouch: `z2-boot -J` reaches READY and Linux exposes
      `/dev/input/event0`.
- [x] On-screen `fbkeyboard`; holding three fingers shows or hides it.
- [ ] Check touch orientation, edge accuracy, idle dimming and wake on this
      panel.
- [x] Home, Hold and volume GPIOs mapped in the P103 DeviceTree.
- [ ] Verify button events and add useful volume, brightness and power actions.
- [x] Accelerometer exposed through IIO and basic readings obtained.
- [ ] Automatic display and touch rotation with a rotation lock.
- [x] Battery gauge and backlight paths identified.
- [x] Charging from a wall charger and a USB host through the D2018's input
      limit.
- [ ] Verify battery reporting and low-battery behavior.
- [x] BCM4334 Wi-Fi enumerates on HSIC. Centennial firmware with
      `heineken-m-ms.txt` NVRAM starts `wlan0` on this unit; scans find 2.4 and
      5 GHz networks from the RAM system.
- [ ] Confirm the module's RF calibration and the iPad's own Wi-Fi MAC, then
      test WPA2 association, DHCP, DNS and throughput.
- [ ] Persist Wi-Fi network settings across RAM boots.
- [x] BCM4334 Bluetooth responds to HCI and BlueZ powers the controller
      without patchram.
- [ ] Resolve the controller address and BlueZ state after loading patchram;
      test discovery, pairing and keyboard input.
- [x] ALSA `iPad4` card plays through both speakers; stereo playback was heard
      on the current iPad.
- [ ] Verify speaker volume limits, mute, headphones and microphones.
- [x] SGX554 microkernel and 2D fill/copy tests have run on P103 hardware.
- [ ] Recheck SGX554 stages in the main-tree build, add accelerated scanout
      and bring up Mesa/3D.
- [x] P103 NAND geometry and read-only access to the iOS System volume were
      demonstrated in a research kernel.
- [ ] Enable and validate read-only P103 NAND in the main-tree kernel.
- [ ] Add a separate writable Linux volume without affecting iOS data.
- [x] Cellular modem firmware package extracted from the P103 IPSW.
- [ ] Bring up cellular radio, SIM and data connectivity.
- [ ] Identify and bring up both cameras.
- [ ] Test external USB host mode through Lightning.
- [ ] Add a desktop suited to the iPad 4 display and input.
- [ ] Implement and test clean poweroff. `reboot` works.

## Credits and details

Substantial iPad 4 groundwork was done by **danrogit** in the
[`ipad4-p103` branch](https://github.com/danrogit/cascadia-ipad4-a6x/tree/ipad4-p103).
Technical records: [P103 status](docs/research/p103-status.md),
[touch](docs/touch-bringup.md), [GPU](docs/research/p103-gpu.md),
[audio](docs/research/p103-audio.md) and
[Bluetooth](docs/research/p103-bluetooth.md). The [A6X README](README.md)
has the current build and RAM-boot instructions.
