# iPad 9 (Wi-Fi) on the A13 tree

iPad 9 Wi-Fi: iPad12,1 / J181AP / T8030 (BDID `0x18`). Same SoC as the iPhone 11,
so it uses the A13 tree; this directory holds only what differs. The iPhone 11
(`n104`) stays the default and its build is unchanged.

```sh
./cascadia a13 --device ipad9 COMMAND      # or: A13_BOARD=j181 ./cascadia a13 COMMAND
```

`--device` / `A13_BOARD` choose the board for `doctor`, `build`, `pack` and `boot`;
`iphone11` / `n104` is the default. Both boards write to `build/payload/`, so
rebuild the kernel (and the initramfs) when you switch.

## Where the files are

The iPad's files sit beside the iPhone 11's, named for the board, as in `devices/a12`:

| File | Purpose |
|---|---|
| `dts/t8030-j181.dts` | device tree: USB device mode, framebuffer, Z2 touch (SPI3), Wi-Fi (PCIe), Bluetooth (UART3), the Tristar I2C bus |
| `kernel/extras/apply.sh` | for `j181` also adds the DTS, the iPad's framebuffer to the earlycon, the touch drivers and SPI mode 3 |
| `kernel/extras/apple_z2_j171.c`, `clk-apple-t8020-touch.c` | the A12 iPad 8's Z2 touch driver, reused, and its 24 MHz reference clock |
| `kernel/j181.fragment` | kernel config on top of `n104.fragment`: UART Bluetooth |
| `kernel/patches/*-j181-*.patch` | `hci_bcm` / Apple UART changes for the BCM4355 Bluetooth on UART3 (3 Mbaud, SMC power function, firmware quirks); applied for `j181` only |
| `m1n1/0011-usb-ausb-ipad9-device-mode.patch` | m1n1 puts the USB PHY into device mode the way iOS does, so m1n1's proxy mode (`boot proxy`) has USB on the iPad. Runs only when the ADT is `J181AP`; the iPhone 11 keeps its own sequence |
| `tools/usbphy.c` | built into the initramfs and run at boot: puts the A13 USB PHY into device mode the way iOS does. Without it the UDC stays "not attached" |
| `boot/bootargs-j181.txt` | the iPad's kernel command line (`pd_ignore_unused clk_ignore_unused`, SPI mode) |
| `tools/make-inputs-j181.sh` | `IM4M=/path/to/IM4M ./cascadia a13 --device ipad9 inputs` (an iPad12,1 SHSH blob's ticket); fetches the iPadOS 16.4 iBSS and DeviceTree |

For `j181` the shared scripts also: check iPad12,1 / j181ap / BDID `0x18` in Recovery
(`boot-from-recovery.sh`), skip the GPU firmware images (with them iBoot resets to
iOS), pack `t8030-j181.dtb`, `bootargs-j181.txt` and `j181-mtfw.bin` with an xz
initramfs (`package.sh`), run `usbphy` (Linux; m1n1 does the same in proxy mode) and cap the RAM root at 1900m (3 GB of RAM;
`make-initramfs.sh`), and add `bluez` to the Alpine root.

## Inputs (`boot/inputs/j181/`, yours, not tracked)

The iPad's inputs live in `boot/inputs/j181/`, apart from the iPhone 11's in
`boot/inputs/`: the file names are the same (`IM4M`, `syscfg.bin`, `brcm/`, ...).
If you already have iPad files in `boot/inputs/`, move them to `boot/inputs/j181/`.

`make-inputs-j181.sh` makes `iBSS.j181.20E246.sigpatched.raw`, `IM4M`,
`DeviceTree.j181.rdtr.img4` and `empty.rtsc.img4` there.

`./cascadia a13 --device ipad9 periphery` makes the rest, in `boot/inputs/j181/`:

- `syscfg.bin`: the iPad's touch calibration, Wi-Fi/Bluetooth MAC addresses and Wi-Fi
  calibration, read from iOS's IORegistry with `idevicediagnostics`. This needs the
  iPad **running iOS once**, unlocked, connected and trusting this computer. It never
  reads the NAND: that makes the SEP panic and power the iPad off. Private; keep it.
- `j181-mtfw.bin`: the touch firmware, `J181_Multitouch.im4p` from the iOS 16.4 IPSW
  converted with a12's `makez2fw` (built from `devices/a12/tools/makez2fw` plus
  `tools/makez2fw-j181.patch`) and the calibration above. Without the calibration the
  step waits: run `periphery` again with the iPad connected.
- `brcm/`: the BCM4355 (`longana`) Wi-Fi firmware from the iPadOS 27.2.1 root
  filesystem (7 GB, encrypted: `ipsw` fetches the key and decrypts it; about 17 GB of
  disk while it runs, removed afterwards) and `BCM.apple,j181.hcd`, the Bluetooth
  patchram, made from iOS 16.4's `BlueTool` (4.3 GB download) by corellium's `hcdpack`.
  The Bluetooth module vendor is Murata (`IPAD9_BT_VENDOR=m`, the default); `u` (USI)
  builds the other patchram and is untested.

The Wi-Fi firmware, the patchram and (given the same calibration) the touch firmware
reproduce, byte for byte, the files the iPad was first booted with. On-screen keyboard
and Wi-Fi tools are fetched as for the iPhone 11. No GPU firmware (it makes the iPad's
iBoot reset) and no NVMe step. `recalibrate` is iPhone 11 only; `release` packs either
board (`A13_BOARD=j181 ./cascadia a13 release a13-j181-TAG`).

## Not here

The GPU (no driver; the DTS reserves nothing for it), backlight, audio and the
volume-down key.

**Sensors and cameras do not work.** There is no driver and no device-tree node
for the accelerometer and gyroscope, the ambient-light and proximity sensors,
the magnetometer, or the front and rear cameras (no `/dev/video*`, nothing under
`/sys/bus/iio/devices`). Apple's sensors sit behind the SPU/AOP coprocessor and
the cameras behind the ISP; neither has a Linux driver for the A13. Only the
touch controller, the battery/charger (SMC), Wi-Fi and Bluetooth are wired up.

## Known broken: suspend

**Suspend does not work. Do not suspend the iPad** (not from a desktop's power
menu, not with `echo freeze > /sys/power/state`). `/sys/power/state` lists
`freeze mem` (`mem_sleep` is `s2idle`), but a real suspend leaves the screen on
and black and the iPad unusable until it is re-pwned. Staged with
`/sys/power/pm_test` on a clean boot: `freezer` and `devices` pass (the touch
controller reloads its firmware and comes back, in about 10 s), and
`platform` (the late and no-IRQ device phases) hangs the iPad -- the USB link is
gone and it never resumes. Which driver stalls is not known. On a root where
`/run/cascadia/firmware` is hidden (for example by a second tmpfs on `/run`),
touch also fails to resume (`apple_z2_resume returns -2`).

## Tested on an iPad12,1

Booted with the iPadOS 16.4 chain: the internal NVMe probes (write gate closed
until `pack` opens namespace 1), reads fine, and was given to Linux with the
`periphery` storage step (backup of namespaces 2-7, GPT, ext4 `cascadia-root`,
Alpine); the iPad then boots from it. USB device mode (`172.16.42.1`), the
touch controller registering, Wi-Fi (firmware loads, scans), Bluetooth
(`hci0` up, LE scan) and the battery report all work. Not tested: joining a
Wi-Fi network, NFS root, `recalibrate` (iPhone only). The Linux APFS driver
(linux-apfs-rw) mounts iOS's APFS volumes read-only, but refuses writes on
16 KiB pages; the Data volume is encrypted.
