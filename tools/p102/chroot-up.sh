#!/bin/sh
# Runs ON THE iPad 4 (RAM root): mount the host's NFS root by hand and make /newroot a chroot.
#   chroot /newroot /usr/local/bin/desktop      # XFCE, after tools/desktop/xfce-setup.sh
# Booting with the NFS root (/etc/nfsroot) hangs on the A6X -- the first big read after the mount
# stalls the USB link -- but a mount made after boot carries 30 MB reads and a 350-package apk
# install fine (MEMORY.md 2026-11-15).  Needs `wifi up` (or the cable's NAT) for apk.
mkdir -p /newroot
grep -q " /newroot " /proc/mounts || mount -t nfs -o nolock,vers=3,proto=tcp,rsize=8192,wsize=8192,hard,timeo=100,retrans=3 10.55.0.1:/srv/cascadia-root /newroot || exit 1
for d in dev proc sys tmp run; do grep -q " /newroot/$d " /proc/mounts || mount --bind /$d /newroot/$d; done
grep -q " /newroot/dev/pts " /proc/mounts || mount -t devpts devpts /newroot/dev/pts 2>/dev/null
cp /etc/resolv.conf /newroot/etc/resolv.conf 2>/dev/null
pkill -x fbkeyboard 2>/dev/null
pidof udevd >/dev/null || chroot /newroot sh -c 'udevd --daemon; udevadm trigger --action=add; udevadm settle -t 10'
echo "chroot ready: chroot /newroot /usr/local/bin/desktop"
