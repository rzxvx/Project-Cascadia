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
| `tools/usbphy.c` | built into the initramfs and run at boot: puts the A13 USB PHY into device mode the way iOS does. Without it the UDC stays "not attached" |
| `boot/bootargs-j181.txt` | the iPad's kernel command line (`pd_ignore_unused clk_ignore_unused`, SPI mode) |
| `tools/make-inputs-j181.sh` | `./cascadia a13 --device ipad9 inputs /path/to/iPad_10.2_2021_27.2.1_24B156_Restore.ipsw` (`IM4M=` for an iPad12,1 ticket) |

For `j181` the shared scripts also: check iPad12,1 / j181ap / BDID `0x18` in Recovery
(`boot-from-recovery.sh`), skip the GPU firmware images (with them iBoot resets to
iOS), pack `t8030-j181.dtb`, `bootargs-j181.txt` and `j181-mtfw.bin` with an xz
initramfs (`package.sh`), run `usbphy` and cap the RAM root at 1900m (3 GB of RAM;
`make-initramfs.sh`), and add `bluez` to the Alpine root.

## Inputs (`boot/inputs/j181/`, yours, not tracked)

The iPad's inputs live in `boot/inputs/j181/`, apart from the iPhone 11's in
`boot/inputs/`: the file names are the same (`IM4M`, `syscfg.bin`, `brcm/`, ...).
If you already have iPad files in `boot/inputs/`, move them to `boot/inputs/j181/`.

`make-inputs-j181.sh` makes `iBSS.j181.24B156.sigpatched.raw`, `IM4M`,
`DeviceTree.j181.rdtr.img4` and `empty.rtsc.img4` there. Nothing in this tree
makes or documents the following; you provide them:

- `j181-mtfw.bin`: the touch controller firmware (the DTS loads `apple/j181-mtfw.bin`)
- `brcm/`: the BCM4355 Wi-Fi firmware (`brcmfmac4355c1-pcie.apple,longana.*`) and
  Bluetooth patchram (`BCM.apple,j181.hcd`)
- `syscfg.bin` (optional): the iPad's own Wi-Fi/Bluetooth calibration and addresses

`./cascadia a13 periphery`, `recalibrate` and `release` are iPhone 11 only.

## Not here

The GPU (no driver; the DTS reserves nothing for it), backlight, audio and the
volume-down key. m1n1 proxy mode (`boot proxy`) has no USB on the iPad: the
m1n1 USB-PHY device-mode patch was not ported; Linux gets USB from `usbphy`. Findings and the A13 gap analysis: [FINDINGS.md](FINDINGS.md), [hoolock_a13_gap.md](hoolock_a13_gap.md).
`periphery`, the NFS/NVMe root, the on-screen keyboard and Wi-Fi tooling are the
iPhone 11's and are untested on the iPad.
