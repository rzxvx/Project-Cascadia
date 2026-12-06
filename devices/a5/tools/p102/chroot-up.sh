#!/bin/sh
# Runs ON THE iPad 4 (RAM root): mount the host's NFS root by hand and make /newroot a chroot.
#   chroot /newroot /usr/local/bin/desktop      # XFCE, after tools/desktop/xfce-setup.sh
# Booting with the NFS root (/etc/nfsroot) hangs on the A6X -- the first big read after the mount
# stalls the USB link -- but a mount made after boot carries 30 MB reads and a 350-package apk
# install fine (MEMORY.md 2026-11-15).  Needs `wifi up` (or the cable's NAT) for apk.
mkdir -p /newroot
# rsize stays 8192: 64 KB gave no gain (the USB link, ~10-14 MB/s, is the limit; measured).  nocto/actimeo/
# lookupcache=all drop the per-open attribute round trips (~0.7 ms each over USB); this iPad is the only
# writer of the root while it runs, so the stale-cache window only matters for edits made on the laptop side
# (those show up within 5 minutes, or after a remount).
grep -q " /newroot " /proc/mounts || mount -t nfs -o nolock,vers=3,proto=tcp,rsize=8192,wsize=8192,hard,timeo=100,retrans=3,nocto,actimeo=300,lookupcache=all 10.55.0.1:/srv/cascadia-root /newroot || exit 1
for d in dev proc sys tmp run; do grep -q " /newroot/$d " /proc/mounts || mount --bind /$d /newroot/$d; done
grep -q " /newroot/dev/pts " /proc/mounts || mount -t devpts devpts /newroot/dev/pts 2>/dev/null
cp /etc/resolv.conf /newroot/etc/resolv.conf 2>/dev/null
pkill -x fbkeyboard 2>/dev/null
pidof udevd >/dev/null || chroot /newroot sh -c 'udevd --daemon; udevadm trigger --action=add; udevadm settle -t 10'
echo "chroot ready: chroot /newroot /usr/local/bin/desktop"

# Read the desktop's libraries/icons/themes into the page cache in the background, at low priority, so the first
# folder open or app start is not 10 MB/s NFS latency.  ~270 MB of ~700 MB free RAM; cache pages are evictable.
if [ ! -e /run/warm-cache.done ]; then
    ( cd /newroot && nice -n 19 find usr/lib usr/share/icons usr/share/themes usr/share/mime usr/share/glib-2.0 \
        usr/share/applications usr/share/xfce4 usr/share/fonts usr/share/X11 etc -xdev -type f \
        -not -name 'libLLVM*' -not -name 'libwebkit*' -not -name 'libgallium*' -not -path 'usr/lib/gcc/*' \
        -not -path 'usr/lib/python*' -not -name '*.a' -not -path 'usr/lib/gio/*' 2>/dev/null \
        | nice -n 19 xargs cat > /dev/null 2>&1; touch /run/warm-cache.done ) </dev/null >/dev/null 2>&1 &
fi
