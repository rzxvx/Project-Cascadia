# P103 RAM rootfs and source build

The verified P103 boot used Linux 6.12 with a built-in Alpine initramfs. The
A6X loader jumps to the kernel without the loader step that copies an external
overlay to the DTB's initrd. The device's firmware and calibration therefore
have to be in the built-in rootfs **before** the kernel is compiled.

## Inputs already available

- `./cascadia ipad4 firmware` fills ignored `devices/a6x/build/firmware/`.
  The command has run successfully against the P103 8.4.1 (12H321) IPSW.
- `devices/a6x/build/touch/mtcal.bin` is the 1,024-byte calibration captured
  from this physical panel with `./cascadia ipad4 mtcal`. It is local data,
  not a repository source file. Other users may omit it for USB/SSH-only boot.
- `./cascadia ipad4 kernel` has fetched Linux v6.12 into a separate A6X tree.

## Image contents

1. Build an armhf Alpine base with the shell, serial gadget console, USB
   networking and SSH needed to diagnose a RAM boot.
2. Port the P103 board detection, `init` and stage 2 from danrogit's A6X work
   into `devices/a6x`. The stage 2 touch command uses `z2-boot -J`, the
   P103 firmware and this panel's calibration.
3. Build the A6X `z2-boot` from `tools/p102/z2-boot.c`, then place
   `/lib/firmware/P103.mtprops` and `/lib/firmware/mtcal.bin` in the tree.
   Preserve the expected SHA-256 values from `touch-bringup.md`.
4. Place `/lib/firmware/apple/sgx554.fw` in the tree. The IPSW extractor now
   derives this file from the P103 kernelcache with section hash checks.
5. The first USB/SSH boot identified this unit's BCM4334 as
   `M=HEIN m=6.9 V=m`. Centennial firmware with `heineken-m-ms.txt` appended
   brought up `wlan0` and scanned 2.4/5 GHz networks. Confirm its RF
   calibration and association before treating the selection as final. The
   P103 IPSW also contains Randall candidates; other units may differ.
   Bluetooth answers HCI without patchram on this unit. Centennial-Murata
   patchram loads, but after reload the controller reports a default address
   and BlueZ does not see it. The cause is not yet isolated, so the patchram
   remains out of the RAM image.
6. Keep P103 NAND read-only and optional during the first main-tree RAM boot.

## Order of work

The A6X boot scripts and rootfs builder are now in `devices/a6x`, and
`./cascadia ipad4 rootfs` has produced an armhf tree with touch and SSH.
It also includes `mount.nfs`; `./cascadia ipad4 nfs on` writes the host export
and `build/keep/etc/nfsroot`, which rootfs copies into the next built-in
initramfs. Run `./cascadia ipad4 build` after changing NFS state. The P103
source build now produces a DTB, zImage and loader with that rootfs embedded.
The P103 bundle has booted through both clean DFU and kDFU. The NFS root now
mounts over USB at boot, and the iPad's package database contains packages
installed with `apk`. Keep NAND optional and read-only during this work.

The source clone on the current macOS volume reported case-colliding Linux
filenames. A clean kernel build must account for that filesystem behavior.
