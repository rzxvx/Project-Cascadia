# NAND ladder rung 2: reserved blocks

Test module for step 2 of the device ladder in
`devices/a5/docs/research/p105-nand-spec.md` §8.2: program, erase and read
cycles on the reserved blocks selected for an exact package profile. The reference
Hynix package uses bank 0 block 1054, bank 1 blocks 1054–1056, and bank 3
blocks 1055–1056. The 32 GB SanDisk `040471P_SNDSK_19` profile admits only bank
1 or bank 7 block 1052, with `apple_ppn.allow_32g_test=1`. The physical driver
also refuses program/erase on every other block for that package. The test
refuses a block unless all MLC and SLC pages read status `0x49` and all-FF
data and metadata before it starts.

Build (external module against the A5 kernel tree, after building the driver
in `devices/a5/patches/files/drivers/mtd/nand/apple` so its `Module.symvers`
exists):

    make -C <kernel> M=$PWD ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
         KBUILD_EXTRA_SYMBOLS=<driver dir>/Module.symvers modules

On the device, with `apple_ppn` loaded with `allow_write=1` and the FTL not
loaded:

    insmod ppn_rung2.ko action=survey; cat /sys/module/ppn_rung2/parameters/result; rmmod ppn_rung2
    insmod ppn_rung2.ko action=page bank=1 block=1052 slc=0; cat /sys/module/ppn_rung2/parameters/result; rmmod ppn_rung2

The module always loads, so that busybox `insmod`, which repeats a failed load
through a second system call, cannot run an action twice. The outcome is
`/sys/module/ppn_rung2/parameters/result` (0 passed, negative errno failed) and
the kernel log, lines starting `rung2:`; then `rmmod ppn_rung2`.
`survey` prints a checksum of each reserved block and its neighbours for
comparison before and after the write. A test boot must use RAM/NFS root,
`apple_ftl.auto_mount=0 apple_ftl.enable_write=0`, and the exact package gate.
Read-only FTL mounting can refresh the VFL usage evidence; unmount it before
loading the write test module. A nonzero result stops the sequence.

`apple_ppn.tx_shape` selects the page transmit: 0 (default) one start per
4112-byte unit, four sectors of 1028 bytes, as the receive path; 1 bursts of up
to 1024 bytes, as the feature transmit.
