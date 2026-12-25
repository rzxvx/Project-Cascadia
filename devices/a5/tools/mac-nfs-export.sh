#!/usr/bin/env bash
#
# Put the iPad's root filesystem on this Mac and export it over the ECM link.
#
#   ./tools/mac-nfs-export.sh on      # copy the rootfs, export it, point /init at it
#   ./tools/mac-nfs-export.sh off     # stop exporting, go back to the RAM rootfs
#   ./tools/mac-nfs-export.sh status
#
# Why: the initramfs lives in RAM, so it is also the disk.  `apk add` evaporates
# on reboot and 512 MB is the ceiling for the system and its data together.  An
# NFS root fixes both, over a link that already exists.
#
# v3, because macOS's nfsd serves v2/v3 -- neither exports(5) nor nfsd(8) on
# macOS mentions v4.  v3 needs a userspace RPC handshake for the root file
# handle, which is why mount.nfs has to be in the initramfs:
#   bash scripts/add-apk-packages.sh nfs-utils
set -euo pipefail

ROOT="${CASCADIA_DEVICE_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
NFS_STAGE2="${CASCADIA_NFS_STAGE2:-p105-stage2}"
COMMAND_DEVICE="${CASCADIA_COMMAND_DEVICE:-a5}"
KEEP="${BOARD_KEEP:-$ROOT/build/keep}"     # survives a rootfs rebuild; the assembly
                                           # copies it back over the fresh tree (the
                                           # board's: the iPad 2's is build/k93/keep)
SRC="${SRC:-$ROOT/build/initramfs-root}"   # the tree ./cascadia a5 rootfs builds and
                                           # ./cascadia a5 build embeds -- pointing this
                                           # anywhere else writes /etc/nfsroot into a
                                           # tree nothing ships
DST="${DST:-$HOME/cascadia-root}"          # deliberately not under Desktop/Documents/
                                           # Downloads: those are TCC-protected and
                                           # nfsd cannot read them
# A new root starts from the desktop root when there is one: built here
# (./cascadia a5 desktop-root), else a release's (./cascadia a5 get).
DESKTOP_TAR="${DESKTOP_TAR:-$ROOT/build/desktop-root.tar}"
[ -f "$DESKTOP_TAR" ] || DESKTOP_TAR="$ROOT/build/prebuilt/current/desktop-root.tar.xz"
LAN_NET="${LAN_NET:-10.55.0.0}"
LAN_MASK="${LAN_MASK:-255.255.255.0}"
IP_HOST="${IP_HOST:-10.55.0.1}"

# Our line in /etc/exports is identified by the exported path and nothing else.
# There is no marker comment because macOS cannot carry one: exports(5) says
# "Lines that BEGIN with a # are considered comments", so a trailing "# cascadia"
# is not a comment at all -- every field after the options is a host name, and
# nfsd duly tried to resolve "#" and "cascadia" and rejected the whole export.
ours() { awk -v p="$DST " 'index($0, p) != 1' "$1" 2>/dev/null || true; }

[ "$(uname -s)" = "Darwin" ] || { echo "this one runs on the Mac, not the device" >&2; exit 1; }
fail() { echo "error: $*" >&2; exit 1; }

case "${1:-}" in
on)
    [ -d "$SRC" ] || fail "no rootfs at $SRC -- run ./cascadia $COMMAND_DEVICE rootfs first (or set SRC=)"
    [ -x "$SRC/sbin/$NFS_STAGE2" ] || fail "$SRC has no /sbin/$NFS_STAGE2 -- stage 1 would refuse it"
    [ -x "$SRC/sbin/mount.nfs" ] || echo "warning: no mount.nfs in the initramfs yet -- run: bash $ROOT/scripts/add-apk-packages.sh nfs-utils" >&2

    # Once the device has booted from $DST, that directory IS the live root
    # filesystem: every `apk add` run over ssh lands there.  An rsync --delete
    # from the initramfs tree would silently destroy all of it, and `on` is
    # exactly the command someone re-runs to "refresh the export".  So seed it
    # once, and refuse afterwards unless asked in so many words.
    if [ -d "$DST" ] && [ -n "$(ls -A "$DST" 2>/dev/null)" ] && [ "${FORCE_SYNC:-0}" != "1" ]; then
        echo "==> $DST already populated -- NOT overwriting it"
        echo "    It is the device's live root now; anything installed there"
        echo "    would be deleted.  To reseed it from the initramfs anyway:"
        echo "      FORCE_SYNC=1 $0 on"
    elif [ -f "$DESKTOP_TAR" ] && [ "${DESKTOP:-1}" != 0 ]; then
        # The root with the desktop (./cascadia a5 desktop-root): built in a
        # Linux container, so owners and modes are already Linux's -- kept
        # by number, there being no messagebus on this Mac.
        echo "==> seeding $DST from $DESKTOP_TAR (the desktop root; DESKTOP=0 for the plain one)"
        # FORCE_SYNC over a populated root: start it empty, as rsync --delete
        # does on the other path -- unpacked over the old one, the two mix
        if [ -n "$(ls -A "$DST" 2>/dev/null)" ]; then
            case "$DST" in /|"$HOME"|"") fail "refusing to empty $DST" ;; esac
            echo "    emptying $DST first (FORCE_SYNC=1)"
            sudo find "$DST" -mindepth 1 -maxdepth 1 -exec rm -rf {} +
        fi
        sudo mkdir -p "$DST"
        sudo tar -xpf "$DESKTOP_TAR" --numeric-owner -C "$DST"
        # a tar from before make-root marked its roots still is the desktop's
        [ -s "$DST/etc/cascadia-root" ] ||
            echo "desktop unknown $(date -u +%Y-%m-%d)" | sudo tee "$DST/etc/cascadia-root" >/dev/null
        sudo mkdir -p "$DST/dev" "$DST/proc" "$DST/sys"
    else
        echo "==> copying $SRC -> $DST"
        [ "${DESKTOP:-1}" = 0 ] || [ -f "$DESKTOP_TAR" ] || echo "    (no desktop yet: ./cascadia a5 desktop-root builds a root with the desktop (labwc), the GPU, SuperTux)"
        sudo mkdir -p "$DST"
        # Device nodes are excluded on purpose: stage 1 mount --moves devtmpfs onto
        # the new root, so an empty /dev is all that is wanted, and macOS has no
        # business trying to reproduce Linux major/minor numbers.  Same for the
        # kernel's own filesystems.
        sudo rsync -a --delete \
            --exclude 'dev/*' --exclude 'proc/*' --exclude 'sys/*' --exclude 'newroot' \
            "$SRC/" "$DST/"
        # The source tree came out of a Docker bind mount and is owned by this user.
        # The device runs as uid 0, and with -maproot=root its writes land as uid 0,
        # so make the existing files agree rather than leaving a tree half-owned.
        sudo chown -R root:wheel "$DST"
        sudo mkdir -p "$DST/dev" "$DST/proc" "$DST/sys"
    fi

    echo "==> exporting to $LAN_NET/$LAN_MASK"
    # Rewrite only our own line, so anything else in /etc/exports survives.
    sudo touch /etc/exports
    sudo cp /etc/exports "/etc/exports.cascadia-backup.$(date +%s)"
    TMP=$(mktemp)
    ours /etc/exports > "$TMP"
    echo "$DST -maproot=root:wheel -network $LAN_NET -mask $LAN_MASK" >> "$TMP"
    sudo cp "$TMP" /etc/exports; rm -f "$TMP"

    sudo nfsd enable  >/dev/null 2>&1 || true
    sudo nfsd start   >/dev/null 2>&1 || true
    sudo nfsd update  >/dev/null 2>&1 || true
    sleep 1
    if ! sudo nfsd checkexports; then
        echo "--- /etc/exports as written ---" >&2
        cat -A /etc/exports >&2
        fail "nfsd rejected the export; the file as it stands is above"
    fi
    showmount -e localhost || true

    # Stage 1 reads this at boot; absent, it stays in RAM.  It goes in the
    # local layer (build/keep -> build/overlay), which the bundle carries
    # next to the kernel: the next ./cascadia a5 build puts it in, in seconds
    # with a prebuilt kernel.  Never into build/initramfs-root, the base a
    # kernel embeds and a release ships.
    mkdir -p "$KEEP/etc"
    echo "$IP_HOST:$DST" > "$KEEP/etc/nfsroot"
    echo
    echo "==> /etc/nfsroot in the local layer = $IP_HOST:$DST"
    echo "    Rebuild and flash for it to take effect:"
    echo "      ./cascadia $COMMAND_DEVICE rootfs && ./cascadia $COMMAND_DEVICE build && ./cascadia $COMMAND_DEVICE flash"
    ;;
off)
    TMP=$(mktemp)
    ours /etc/exports > "$TMP"
    sudo cp "$TMP" /etc/exports; rm -f "$TMP"
    sudo nfsd update >/dev/null 2>&1 || true
    rm -f "$SRC/etc/nfsroot" "$KEEP/etc/nfsroot"
    echo "==> export removed and /etc/nfsroot cleared."
    echo "    $DST is left on disk; delete it yourself if you want it gone."
    echo "    Rebuild and flash to go back to the RAM rootfs."
    ;;
status)
    echo "--- /etc/exports (ours) ---"
    awk -v p="$DST " 'index($0, p) == 1' /etc/exports 2>/dev/null | grep . || echo "(none)"
    echo "--- nfsd ---"; sudo nfsd status 2>&1 | head -3 || true
    echo "--- exported now ---"; showmount -e localhost 2>&1 | head -5 || true
    echo "--- the image's /etc/nfsroot (build/keep, the local layer) ---"; cat "$KEEP/etc/nfsroot" 2>/dev/null || echo "(none: the device boots from RAM)"
    ;;
*)
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
    ;;
esac
