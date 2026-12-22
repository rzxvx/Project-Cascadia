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
5. After the first USB/SSH boot, identify this unit's BCM4334 Wi-Fi/Bluetooth
   module before selecting a TRX/NVRAM pair and patchram. The P103 IPSW
   contains Centennial and Randall candidates, not the Borg image used by the
   A5 example. The Wi-Fi image needs matching NVRAM appended for USB brcmfmac.
6. Keep P103 NAND read-only and optional during the first main-tree RAM boot.

## Order of work

The A6X boot scripts and rootfs builder are now in `devices/a6x`, and
`./cascadia ipad4 rootfs` has produced an armhf tree with touch and SSH.
It also includes `mount.nfs`; `./cascadia ipad4 nfs on` writes the host export
and `build/keep/etc/nfsroot`, which rootfs copies into the next built-in
initramfs. Run `./cascadia ipad4 build` after changing NFS state. The P103
source build now produces a DTB, zImage and loader with that rootfs embedded.
The new bundle has booted on the P103 via a manual ipwnder/iBEC handoff and
answered over USB/SSH. `./cascadia ipad4 flash` follows that sequence; its
revised one-command path still needs an end-to-end check from clean DFU.

The source clone on the current macOS volume reported case-colliding Linux
filenames. A clean kernel build must account for that filesystem behavior.
