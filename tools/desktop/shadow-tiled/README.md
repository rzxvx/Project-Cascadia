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
