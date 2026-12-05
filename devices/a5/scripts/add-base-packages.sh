#!/usr/bin/env bash
#
# The Alpine packages the image carries from the first boot, because each is
# needed before there is a way to install anything:
#
#   nfs-utils           mount.nfs -- an NFS root cannot be mounted by a binary
#                       that lives on it
#   libtirpc-conf       /etc/netconfig, which mount.nfs needs to select TCP.
#                       This data-only dependency is not an ELF DT_NEEDED entry,
#                       so add-apk-packages.sh cannot discover it automatically.
#   busybox-static      stage 2 runs the cable console from a RAM copy of it
#   iw, wpa_supplicant  Wi-Fi.  A RAM boot has no NFS root and no network but
#                       Wi-Fi, and apk cannot fetch what Wi-Fi itself needs
#   fbkeyboard          the on-screen keyboard, the only keyboard there is
#   font-dejavu         its font.  Only DejaVuSans.ttf is kept: the package is
#                       10 MB of variants (apk add font-dejavu for the rest)
#   bluez, dbus         Bluetooth (`bluetooth`): a keyboard is the other way to
#                       type, and in a RAM boot the only one besides the glass.
#                       Their install scripts are not run here, so what they
#                       would have made is made below: the messagebus user
#                       dbus-daemon --system drops to (Alpine's uid and gid),
#                       and the empty state directories
#   i2c-tools           i2cget/i2cset/i2cdump: the PMU and the sensors, read
#                       and set by hand during a bring-up (the iPad 2's PMU
#                       GPIOs, its backlight path) without a new image
#   alsa-utils          the speakers: aplay, speaker-test, amixer, alsamixer,
#                       and alsa-lib, which SDL and OpenAL play through.  The
#                       card is in the kernel and /etc/asound.conf (dmix as
#                       "default") in initramfs/, so sound works from the
#                       first boot, RAM or NFS root, with nothing to install
#   e2fsprogs           mke2fs and e2fsck: ./cascadia a5 nand-volume fill makes
#                       the ext4 of the NAND's Linux volume from the RAM boot
#                       (and the iPad 2's stage 1 checks its own NAND root)
#   mtd-utils-ubi       ubiattach/ubidetach: stage 1 attaches a Linux-only
#   mtd-utils-flash     iPad's UBI root (root=ubi0:rootfs, apple_ftl.mtd=1);
#                       ubiformat/ubimkvol/flash_erase make it from a RAM boot
#
# dropbear comes from add-dropbear.sh.  Called by build-alpine-rootfs.sh, and by
# ./cascadia a5 build for a tree made before this list grew.  An NFS root is
# seeded from the same tree, so a new one has them too; one seeded earlier
# gets them with apk add.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TREE="$ROOT/build/initramfs-root"

bash "$ROOT/scripts/add-apk-packages.sh" \
    nfs-utils libtirpc-conf busybox-static iw wpa_supplicant fbkeyboard font-dejavu bluez dbus \
    alsa-utils i2c-tools e2fsprogs mtd-utils-ubi mtd-utils-flash
[ -s "$TREE/etc/netconfig" ] || {
    echo "missing /etc/netconfig: libtirpc-conf was not installed" >&2
    exit 1
}
find "$TREE/usr/share/fonts/dejavu" -type f ! -name DejaVuSans.ttf -delete
# alsa-utils: what the speakers need is aplay (and arecord), amixer, alsamixer
# and speaker-test.  The rest goes, with the libraries only it uses -- fftw is
# 1.3 MB for alsabat alone -- and speaker-test's spoken samples (-t wav, 1.2
# MB; -t sine needs none).  `apk add alsa-utils` on an NFS root has them all.
( cd "$TREE" && rm -f usr/bin/alsabat usr/bin/alsatplg usr/bin/alsaloop \
    usr/bin/alsaucm usr/bin/aserver usr/bin/axfer usr/bin/iecset \
    usr/bin/aconnect usr/bin/amidi usr/bin/aplaymidi usr/bin/aplaymidi2 \
    usr/bin/arecordmidi usr/bin/arecordmidi2 usr/bin/aseqdump usr/bin/aseqnet \
    usr/bin/aseqsend usr/lib/libfftw3f* usr/lib/libatopology* \
    && rm -rf usr/share/sounds/alsa )
grep -q '^messagebus:' "$TREE/etc/group" \
    || echo 'messagebus:x:101:messagebus' >> "$TREE/etc/group"
grep -q '^messagebus:' "$TREE/etc/passwd" \
    || echo 'messagebus:x:100:101:messagebus:/dev/null:/sbin/nologin' >> "$TREE/etc/passwd"
mkdir -p "$TREE/var/lib/bluetooth" "$TREE/var/lib/dbus"
