#!/bin/sh
# runs in the chroot on the iPad: build libshadow.so with the tiled 32 bpp rotation
cd /root/shadow-build || exit 1
SRCS="shadow.c sh3224.c shafb4.c shafb8.c shiplan2p4.c shiplan2p8.c shpacked.c shplanar8.c shplanar.c shrot16pack_180.c shrot16pack_270.c shrot16pack_270YX.c shrot16pack_90.c shrot16pack_90YX.c shrot16pack.c shrot32pack_180.c shrot32pack_270.c shrot32pack_90.c shrot32pack.c shrot8pack_180.c shrot8pack_270.c shrot8pack_90.c shrot8pack.c shrotate.c shmodule.c"
gcc -O2 -march=armv7-a -mfpu=neon -fPIC -shared -fvisibility=hidden -I. -I/usr/include/xorg -I/usr/include/pixman-1 \
    -include xorg-server.h $SRCS -o libshadow.so.neon 2>&1 | head -30
ls -la libshadow.so.neon
