# Tiled 32 bpp shadow rotation for Xorg on the A6X iPad 4

Xorg (xf86-video-fbdev, `Option Rotate CW`) rotates a shadow framebuffer in software. The stock
`shadowUpdateRotatePacked` (miext/shadow/shrotate.c) reads the shadow with a whole-row stride, so on this
SoC (~150 ns DRAM latency) nearly every read misses the cache. `shrot32tile.h` does the 90/270 degree 32 bpp case
in 16x16 tiles (~15x faster than the stock gather, tools/p102/rotbench.c); `shrotate.patch` routes to it.

Build (on the iPad, in the chroot, needs `build-base xorg-server-dev pixman-dev`):
copy this dir plus the stock miext/shadow sources of xorg-server 21.1.26 and hw/xfree86/dixmods/shmodule.c into
/root/shadow-build, apply shrotate.patch, run build.sh, then install libshadow.so.new as
/usr/lib/xorg/modules/libshadow.so (keep the original as libshadow.so.orig; swap with mv, not cp, while Xorg runs).
The module must keep exporting shadowModuleData, so shmodule.c has to be in the build.

## NEON variant (opt-in, not installed)

`shrot32neon_core.h` + `shrot32neon.h` + `neon/shrot32pack_{90,270}.c` + `build-neon.sh` build `libshadow.so.neon`
(4x4 NEON transposes, 8x32 tiles). Checked against a per-pixel reference on the device (tools/p102/rotneon_test.c:
1600 random cases, 0 mismatches), and unaligned vst1q stores into the mmap'd /dev/fb0 work. Measured full frame
2048x1536 into RAM at 1392 MHz: scalar 16x16 tiles 26 ms, scalar 8x32 22.6 ms, NEON 8x32 19.6 ms (best of 7 shapes).
Plain memcpy of the same data is ~5 ms, so the rotation is bound by the access pattern (8 KB source / 6 KB
destination row strides, probably TLB misses), not by instructions; NEON buys 13-25% of a part that is ~40% of
Xorg during a window drag. Not installed because that is ~2% overall; install only after measuring in situ.
