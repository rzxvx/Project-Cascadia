# NAND install on other iOS builds and packages

The original NAND install was developed for iPad2,5 on iOS 8.4.1 (12H321)
with a 16 GB NAND package. One exact 32 GB SanDisk package on iOS 9.3.5
(13G36) has since completed a Data shrink, LwVM header commit, Linux root
fill, Linux boot, return to iOS, and on-device helper boot. Its measurements,
installer path, and limits are in [the 32 GB notes](p105-nand-ios9-32gb.md).

The NFS route works from a jailbroken iOS 7–9.3.6 because it does not write
the iPad's NAND. For another NAND package or iOS build, use NFS until that
exact combination has been checked. An iOS restore wipes the device.

## Why the gates are exact

1. **Boot chain.** kloader starts a patched iBEC from the 8.4.1 IPSW. Its
   fixed-address patch and ability to read `/kernelcache` through the
   installed iOS's FTL, LwVM, and HFS+ must be verified on each build.
2. **LwVM.** A new header is checked by the installed iOS build's own CRC
   and validator functions under Unicorn. The backup header and chunk size
   depend on the media size. The known 16/32/64 GB geometry can be parsed,
   but parsing alone never authorizes a physical write.
3. **FTL.** Its context and block map are global to the entire NAND. A
   write made with the wrong bank layout or context format can prevent iOS
   from reading any partition. Each physical package needs a verified PPN
   profile, a read-only mount, offline writer tests, and a live write gate.
4. **Data resize.** iOS's HFS resize request changes the mounted Data
   volume before the LwVM header changes. Both the HFS layout and the
   reboot/fsck sequence must be checked for each iOS build.

The 13G36 32 GB profile has passed these checks through creation and boot.
Its **remove/grow-back** round trip remains gated. The app's release update
and rollback controls remain off on 13G36 because the published release
images target 12H321. Other iOS 9 builds and the 64 GB physical NAND profile
remain separate work.
