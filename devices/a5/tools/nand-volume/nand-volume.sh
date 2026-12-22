#!/usr/bin/env bash
# ./cascadia a5 nand-volume -- the Linux volume on the iPad's NAND (spec 6.4, 6.5).
#
#   nand-volume status                 the LwVM layout and Data's HFS (iOS)
#   nand-volume probe                  iOS build and NAND media size (read-only)
#   nand-volume ios9-validator         copy and verify iOS 9's own kernelcache
#   nand-volume preflight32            check exact package and read-only FTL
#   nand-volume create [SIZE]          make the Linux volume (default 8G)
#   nand-volume remove [--saved FILE]  give the space back to iOS's Data
#   nand-volume backup                 copy the Linux root to this computer (Linux)
#   nand-volume fill [TAR]             mkfs.ext4 + a root from TAR (Linux)
#   nand-volume build                  the iOS helper and the header writer module
#   nand-volume release-file NAME OUT  one file of the release (prebuilt/<channel>/
#                                      a5.json, else experimental's), checked by
#                                      sha256: the iOS tools without Xcode
#   nand-volume space                  GiB a new Linux volume can have (iOS)
#   nand-volume ram-image              the NAND image booting its RAM root (for
#                                      the Linux steps once the volume exists)
#
# create and remove are run again after each reboot they ask for; every run looks
# at the iPad, works out the next step and says what it will do before doing it.
# iOS steps go over USB (usbmuxd); Linux steps over ssh to 10.55.0.2 on the NAND
# install's image (./cascadia a5 build with disk=nand: the PPN driver built in,
# the write gates open for "Linux" only).  While there is no Linux volume its
# stage 1 boots the RAM (or NFS) root and leaves the NAND unmounted.
#
# iOS's own LwVM validator runs in Unicorn: on this computer's python3 when it
# has unicorn, else in the build image (cascadia-build), which does.
#
# State lives in build/nand-volume/: stock.bin (the two-volume header read
# before the first creation, kept for remove), from.bin / plan.bin (the header
# a header write starts from and the one it writes), state (step markers).
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
T="$ROOT/tools/nand-volume"
S="$ROOT/build/nand-volume"
KERNEL="${KERNEL:-$ROOT/build/linux}"
IMAGE="${IMAGE:-cascadia-build}"
PY="${PYTHON_UNICORN:-python3}"
LINUX_HOST="${LINUX_HOST:-root@10.55.0.2}"
HFS_MARGIN=262144        # blocks free after a shrink (1 GiB), spec 6.4 step 1
MIN_HFS_BLOCKS=524288    # minimum Data size (2 GiB), as in lwvm.py and cascadia-hfs
mkdir -p "$S"
REPO="$(cd "$ROOT/../.." && pwd)"
# docker as this user on Linux: a plain daemon writes root's files into the
# bind mounts (Docker Desktop on macOS maps them)
DUSER=()
[ "$(uname -s)" = Linux ] && DUSER=(--user "$(id -u):$(id -g)")

# sha1sum (coreutils) where there is one: shasum is perl's, and a minimal
# Fedora has no perl
sha1() { if command -v sha1sum >/dev/null 2>&1; then sha1sum "$1"; else shasum "$1"; fi | cut -c1-40; }

# The iOS side (cascadia-hfs, the app) builds with Xcode's iPhoneOS SDK, ldid
# and dpkg-deb: a Mac that has them.  Elsewhere -- Linux, or a Mac without
# them -- it comes from the release, the same build.
ios_buildable() {
    [ "$(uname -s)" = Darwin ] && xcrun --sdk iphoneos --show-sdk-path >/dev/null 2>&1 &&
        command -v ldid >/dev/null 2>&1 && command -v dpkg-deb >/dev/null 2>&1
}
release_file() {   # NAME OUT
    local ch="${CHANNEL:-stable}" m
    for m in "$REPO/prebuilt/$ch/a5.json" "$REPO/prebuilt/experimental/a5.json"; do
        [ -f "$m" ] && grep -q "\"name\": \"$1\"" "$m" && break
        m=
    done
    [ -n "$m" ] || fail "no release carries $1 yet (prebuilt/*/a5.json), and building it needs a Mac with Xcode, ldid and dpkg"
    python3 "$REPO/lib/prebuilt.py" file "$m" "$1" "$2" || fail "could not download $1 (above)"
}

say()  { printf '==> %s\n' "$*"; }
note() { printf '    %s\n' "$*"; }
fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
ask()  {
    [ "${YES:-0}" = 1 ] && return 0
    local a; read -r -p "    $1 [y/N] " a || return 1
    case "$a" in y|Y|yes|да|Да|д) return 0 ;; *) return 1 ;; esac
}
lwvm() {
    local args=("$@") docker_env=()
    if [ "${IOS_BUILD:-}" = 13G36 ]; then
        CASCADIA_KC="$ROOT/build/firmware/kernelcache.13G36.macho"
        [ -r "$CASCADIA_KC" ] || fail "missing 13G36 kernelcache: $CASCADIA_KC"
        export CASCADIA_KC
        docker_env=(-e "CASCADIA_KC=$CASCADIA_KC")
        case "$1" in validate|create|remove) args+=(--ios-build 13G36) ;; esac
    fi
    if "$PY" -c 'import unicorn' 2>/dev/null; then "$PY" "$T/lwvm.py" "${args[@]}"
    else
        # Bash 3.2 with nounset treats an empty array as unbound.
        docker run --rm -i ${DUSER[@]+"${DUSER[@]}"} ${docker_env[@]+"${docker_env[@]}"} \
            -v "$ROOT":"$ROOT" -w "$ROOT" "$IMAGE" python3 "$T/lwvm.py" "${args[@]}"
    fi
}
st_get() { sed -n "s/^$1=//p" "$S/state" 2>/dev/null | tail -1; }
st_set() { grep -v "^$1=" "$S/state" 2>/dev/null > "$S/state.new"; echo "$1=$2" >> "$S/state.new"; mv "$S/state.new" "$S/state"; }

lx() { ssh -o ConnectTimeout=5 -o BatchMode=yes "$LINUX_HOST" "$@"; }
in_linux() { lx true </dev/null >/dev/null 2>&1; }

ios_up() {
    . "$ROOT/tools/ios-ssh.sh"
    ios_setup nandvol
    ios_check_model
    local b; b=$(ios "sysctl -n kern.osversion" </dev/null) || fail "no iOS build"
    case "$b" in 12H321|13G36) IOS_BUILD="$b" ;; *) fail "unsupported iOS build $b" ;; esac
}

# Both header copies from iOS's whole-media device into $1; equal or stop.
ios_read_header() {
    local backup_lba
    ios "dd if=/dev/rdisk0 bs=4096 count=1 2>/dev/null" </dev/null > "$1" || fail "reading LBA 0"
    [ "$(wc -c < "$1" | tr -d " ")" = 4096 ] || fail "LBA 0: $(wc -c < "$1" | tr -d " ") bytes"
    backup_lba=$(python3 "$T/lwvm.py" backup-lba "$1") || fail "invalid LwVM geometry in LBA 0"
    ios "dd if=/dev/rdisk0 bs=4096 skip=$backup_lba count=1 2>/dev/null" </dev/null > "$1.backup" || fail "reading LBA $backup_lba"
    [ "$(wc -c < "$1.backup" | tr -d " ")" = 4096 ] || fail "LBA $backup_lba: incomplete read"
    cmp -s "$1" "$1.backup" || fail "the two LwVM header copies differ: a header write was interrupted.
    Boot the Linux image and run this again: it finishes or reports what is on the media."
    rm -f "$1.backup"
}

ios_helper() {
    [ -x "$S/cascadia-hfs" ] || fail "no helper: run 'nand-volume build' first"
    ios "cat > /tmp/cascadia-hfs && chmod 755 /tmp/cascadia-hfs" < "$S/cascadia-hfs" || fail "helper upload"
}
hfs_field() { sed -n "s/^$1=//p" <<< "$HFS" | tail -1; }   # the last report wins
hfs_info() { HFS=$(ios "/tmp/cascadia-hfs info" </dev/null) || fail "cascadia-hfs info: $HFS"; }
ios_fsck() {   # partition -> 0 when clean; output to this computer, never to Data
    local r
    ios "fsck_hfs -n -l /dev/rdisk0s1s$1" </dev/null > "$S/fsck-s$1.out" 2> "$S/fsck-s$1.err"
    r=$?
    cat "$S/fsck-s$1.err" "$S/fsck-s$1.out" > "$S/fsck-s$1.txt"
    return $r
}

# Spec 6.5 step 3: before the grow, Data's fsck may exit 8 with exactly the findings of
# a smaller HFS in a larger container.  Reads Data's HFS header and allocation bitmap.
undo_fsck_ok() {   # container blocks
    ios "dd if=/dev/rdisk0s1s2 bs=4096 count=1 2>/dev/null" </dev/null > "$S/data-block0.bin" || return 1
    : > "$S/data-bitmap.bin"
    local start count
    while read -r start count; do
        ios "dd if=/dev/rdisk0s1s2 bs=4096 skip=$start count=$count 2>/dev/null" </dev/null >> "$S/data-bitmap.bin" || return 1
    done < <(python3 "$T/hfs_undo_check.py" extents "$S/data-block0.bin")
    python3 "$T/hfs_undo_check.py" check "$S/fsck-s2.txt" "$S/data-block0.bin" "$S/data-bitmap.bin" "$1" | sed 's/^/    /'
    return "${PIPESTATUS[0]}"
}
ios_boottime() { ios "sysctl -n kern.boottime" </dev/null | sed -n 's/^{ sec = \([0-9]*\).*/\1/p'; }

data_container_blocks() {   # header -> Data's partition size in 4096-byte blocks
    python3 - "$1" <<'PY'
import struct,sys
b=open(sys.argv[1],'rb').read(); e=b[0x280:0x300]
s,en=struct.unpack_from('<QQ',e,32); print((en-s)//4096)
PY
}
nparts() { python3 -c "import struct,sys;print(struct.unpack_from('<I',open(sys.argv[1],'rb').read(),0x28)[0])" "$1"; }
media_size_of() { python3 -c "import struct,sys;print(struct.unpack_from('<Q',open(sys.argv[1],'rb').read(),0x20)[0])" "$1"; }

cmd_probe() {
    local header build
    if in_linux; then
        header="$S/from.bin"; build=$(st_get source_build)
        [ -s "$header" ] && [ -n "$build" ] || fail "boot iOS to identify the NAND before installing"
    else
        ios_up
        ios_read_header "$S/now.bin"
        header="$S/now.bin"; build="$IOS_BUILD"
    fi
    echo "ios_build=$build"
    echo "media_size=$(media_size_of "$header")"
}

cmd_ios9_validator() {
    local src="$S/kernelcache.13G36.img3" out="$ROOT/build/firmware/kernelcache.13G36.macho"
    if [ -s "$out" ] && python3 - "$out" <<'PY'
import hashlib, sys
assert hashlib.sha256(open(sys.argv[1], 'rb').read()).hexdigest() == '8eae16f060a71d4f3790385951588f8198d0f21cdb74146f9750941a3d764125'
PY
    then
        note "the exact 13G36 validator kernelcache is already present"
        return
    fi
    in_linux && fail "boot the iPad into iOS 9 to copy its validator kernelcache"
    ios_up
    [ "$IOS_BUILD" = 13G36 ] || fail "the connected iPad is not on iOS build 13G36"
    ios 'cat /System/Library/Caches/com.apple.kernelcaches/kernelcache' </dev/null > "$src" \
        || fail "copying the installed 13G36 kernelcache"
    mkdir -p "$(dirname "$out")"
    docker run --rm ${DUSER[@]+"${DUSER[@]}"} -v "$ROOT":"$ROOT" -w "$ROOT" "$IMAGE" \
        python3 "$ROOT/tools/ios9-kernelcache.py" "$src" "$out" \
        || fail "the installed kernelcache is not the exact verified 13G36 image"
}

hfs_checks() {   # target blocks -> stop unless Data's HFS looks as spec 6.4 says
    [ "$(hfs_field signature)" = HX ] || fail "Data is not HFSX: $(hfs_field signature)"
    [ "$(hfs_field blocksize)" = 4096 ] || fail "Data's block size is $(hfs_field blocksize)"
    [ $(( $(hfs_field attributes) & 0x2000 )) != 0 ] || fail "Data is not journaled"
    [ "$(hfs_field alt_signature)" = HX ] || fail "Data's alternate header is not HFSX"
    [ "$(hfs_field alt_total)" = "$(hfs_field total)" ] || fail "Data's primary and alternate HFS sizes differ"
}

# ------------------------------------------------------------------ status --
cmd_status() {
    if in_linux; then note "the iPad is in Linux: status reads from iOS"; exit 0; fi
    ios_up
    ios_read_header "$S/now.bin"
    lwvm show "$S/now.bin"
    lwvm validate "$S/now.bin" | sed 's/^/    /'
    ios_helper; hfs_info
    note "Data HFS: $(hfs_field total) blocks of $(hfs_field blocksize), $(hfs_field free) free, alternate header $(hfs_field alt_total)"
    note "Data container: $(data_container_blocks "$S/now.bin") blocks"
}

# ------------------------------------------------------------ Linux's NAND --
# The built-in driver, bound, with the FTL unmounted: what the header writer and
# fill start from.  Stops when the kernel is not the NAND install's or anything
# of the NAND is in use.
lx_nand_ready() {
    lx 'p=/sys/module/apple_ppn/parameters f=/sys/module/apple_ftl/parameters
        [ -d $p ] && [ -e $f/mount ] || { echo "this kernel has no NAND driver: ./cascadia a5 build with disk=nand, flash"; exit 1; }
        [ "$(cat $p/allow_write)" = Y ] || { echo "apple_ppn.allow_write is off: not the NAND install image (disk=nand)"; exit 1; }
        if grep -q "^/dev/ftl" /proc/mounts; then echo "a NAND volume is mounted:"; grep "^/dev/ftl" /proc/mounts; exit 1; fi
        if [ "$(cat $p/hold_probe)" = Y ]; then echo 0 > $p/hold_probe || exit 1; fi
        [ -L /sys/bus/platform/devices/31200000.ppn/driver ] || echo 31200000.ppn > /sys/bus/platform/drivers/apple-ppn/bind || exit 1
        echo 0 > $f/mount' </dev/null | sed 's/^/    /'
    [ "${PIPESTATUS[0]}" = 0 ] || fail "Linux is not ready for the NAND step (above)"
}

cmd_preflight32() {
    in_linux || fail "boot the 32 GB header image into Linux first"
    lx '[ "$(cat /sys/module/apple_ppn/parameters/allow_32g_full_write)" = Y ] &&
        [ "$(cat /sys/module/apple_ftl/parameters/enable_write)" = N ]' </dev/null \
        || fail "this is not the 32 GB read-only header boot image"
    lx_nand_ready                 # the exact package must bind with allow_write=1
    lx 'f=/sys/module/apple_ftl/parameters/mount
        echo 1 > "$f" || exit 1
        [ -b /dev/ftl0p0 ] && [ -b /dev/ftl0p1 ]; r=$?
        echo 0 > "$f" || exit 1
        exit "$r"' </dev/null || fail "the 32 GB FTL did not mount its iOS partitions read-only"
    say "the exact 32 GB package and both iOS partitions passed the Linux read-only preflight"
}

# ------------------------------------------------------------- header write --
run_header_writer() {
    lx sh -s -- "$1" <<'REMOTE'
case "$1" in
    check) param=dry_run=1 ;;
    write) param=dry_run=0 ;;
    *) exit 1 ;;
esac
if [ -d /sys/module/ppn_lwvmw ]; then
    echo "a header writer is already loaded; its result belongs to another run" >&2
    exit 1
fi
dmesg -c >/dev/null
insmod /tmp/ppn_lwvmw.ko from=/tmp/lwvm-from.bin to=/tmp/lwvm-plan.bin "$param" || exit 1
result=$(cat /sys/module/ppn_lwvmw/parameters/result) || result=unavailable
dmesg | grep -E 'lwvmw|sftl: (context sb |no usable FTL context )' | sed 's/^\[[ 0-9.]*\] //'
rmmod ppn_lwvmw || exit 1
if [ "$result" != 0 ]; then
    echo "header writer returned '$result'; expected 0" >&2
    exit 1
fi
REMOTE
}

linux_write_header() {   # from plan -> writes plan, or stops
    say "writing the LwVM header from Linux"
    [ -f "$S/from.bin" ] && [ -f "$S/plan.bin" ] || fail "no planned header: run this from iOS first"
    local media_size
    media_size=$(media_size_of "$S/from.bin")
    case "$media_size" in
        16000000000) ;;
        32000000000)
            [ "$(st_get source_build)" = 13G36 ] || fail "32 GB write requires a plan made on iOS 13G36"
            lx '[ "$(cat /sys/module/apple_ppn/parameters/allow_32g_full_write)" = Y ]' </dev/null \
                || fail "the exact-package 32 GB full-write gate is closed"
            ;;
        *) fail "the $media_size-byte NAND header is not cleared for a physical write" ;;
    esac
    lwvm show "$S/plan.bin" | sed 's/^/    /'
    lx_nand_ready
    [ -f "$S/mods/ppn_lwvmw.ko" ] || fail "no ppn_lwvmw.ko: run 'nand-volume build' first"
    lx "cat > /tmp/ppn_lwvmw.ko" < "$S/mods/ppn_lwvmw.ko" || fail "upload ppn_lwvmw.ko"
    lx "cat > /tmp/lwvm-from.bin" < "$S/from.bin" && lx "cat > /tmp/lwvm-plan.bin" < "$S/plan.bin" || fail upload
    run_header_writer check \
        | sed 's/^/    /'
    [ "${PIPESTATUS[0]}" = 0 ] || fail "the checks before writing failed (above): nothing was written"
    ask "write this header (backup, then primary) and commit?" || fail "stopped: nothing written"
    run_header_writer write \
        | tee "$S/write-$(date +%Y%m%d-%H%M%S).log" | sed 's/^/    /'
    [ "${PIPESTATUS[0]}" = 0 ] || fail "the header write failed (above).  Do NOT boot iOS; run this again from Linux."
    st_set header_written "$(sha1 "$S/plan.bin")"
    say "header written and committed"
}

# ------------------------------------------------------------------ create --
cmd_create() {
    local size="${1:-8G}"
    if in_linux; then
        [ "$(st_get flow)" = create ] || fail "no creation in progress: start it from iOS"
        [ "$(st_get shrunk_restarted)" = 1 ] || fail "Data's shrink is not confirmed after a clean restart yet: boot iOS and run this again"
        linux_write_header
        note "next: boot iOS (unlock it, cable in) and run 'nand-volume create' again to check"
        return
    fi
    ios_up
    ios_read_header "$S/now.bin"
    local media_size
    media_size=$(media_size_of "$S/now.bin")
    case "$IOS_BUILD:$media_size" in
        12H321:16000000000|13G36:32000000000) ;;
        *) fail "create is not cleared for iOS $IOS_BUILD with $media_size-byte NAND" ;;
    esac
    ios_helper; hfs_info
    if [ "$(nparts "$S/now.bin")" = 3 ]; then
        if [ -f "$S/plan.bin" ] && cmp -s "$S/now.bin" "$S/plan.bin"; then
            say "iOS booted on the new header: checking"
            ios_fsck 1 && ios_fsck 2 || fail "fsck_hfs not clean: see $S/fsck-s1.txt, fsck-s2.txt"
            [ "$(hfs_field total)" = "$(data_container_blocks "$S/plan.bin")" ] || \
                note "Data HFS $(hfs_field total) blocks, container $(data_container_blocks "$S/plan.bin") blocks"
            lwvm show "$S/now.bin" | sed 's/^/    /'
            st_set flow done-create
            say "the Linux volume exists.  Next: boot the Linux image and 'nand-volume fill'"
            return
        fi
        lwvm show "$S/now.bin" | sed 's/^/    /'
        fail "there are three volumes already"
    fi
    lwvm validate "$S/now.bin" >/dev/null || fail "iOS's own validator refuses the header on the media?"
    [ -f "$S/stock.bin" ] || cp "$S/now.bin" "$S/stock.bin"
    cmp -s "$S/now.bin" "$S/stock.bin" || note "the saved stock header differs from the media; planning from the media"
    cp "$S/now.bin" "$S/from.bin"
    local uuid=()
    [ -n "${LINUX_UUID:-}" ] && uuid=(--uuid "$LINUX_UUID")
    lwvm create "$S/from.bin" "$S/plan.bin" --size "$size" ${uuid[@]+"${uuid[@]}"} > "$S/plan.txt" \
        || { cat "$S/plan.txt"; fail "no valid plan for $size"; }
    sed 's/^/    /' "$S/plan.txt"
    local n; n=$(sed -n 's/^Data HFS target: \([0-9]*\) blocks.*/\1/p' "$S/plan.txt")
    st_set flow create; st_set target "$n"; st_set filled ""; st_set source_build "$IOS_BUILD"
    hfs_checks
    local total; total=$(hfs_field total)
    if [ "$total" = "$n" ]; then
        local shr; shr=$(st_get shrunk_at)
        if [ -n "$shr" ] && [ "$(ios_boottime)" -gt "$shr" ]; then
            ios_fsck 2 || fail "fsck_hfs of Data not clean after the restart: $S/fsck-s2.txt"
            [ "$(hfs_field alt_total)" = "$n" ] || fail "alternate HFS header says $(hfs_field alt_total)"
            st_set shrunk_restarted 1
            say "Data is $n blocks, clean after a restart.  Next: boot the Linux image, run 'nand-volume create' again"
        else
            say "Data is $n blocks; restart iOS cleanly (slider, then on) and run this again"
        fi
        return
    fi
    [ "$total" -gt "$n" ] || fail "Data's HFS is $total blocks, smaller than the plan's $n"
    local need=$(( total - n + HFS_MARGIN )) free; free=$(hfs_field free)
    [ "$free" -ge "$need" ] || fail "Data has $free blocks free; the shrink needs $need (with 1 GiB to spare)"
    say "checking Data before the shrink"
    ios_fsck 2 || fail "fsck_hfs -n -l of Data is not clean ($S/fsck-s2.txt): restart iOS cleanly and try again"
    note "Data: $total -> $n blocks ($(( (total - n) / 256 )) MiB to Linux); $free free"
    ask "shrink Data's HFS now (iOS keeps running; takes about a minute)?" || fail "stopped: nothing changed"
    local out; out=$(ios "r=0; /tmp/cascadia-hfs resize $n || r=\$?; sync; sleep 2; sync; /tmp/cascadia-hfs info || r=\$?; exit \$r" </dev/null | tr -d '\000')
    local resize_rc=$?
    echo "$out" | sed 's/^/    /'
    HFS="$out"
    [ "$resize_rc" = 0 ] || fail "HFS resize returned $resize_rc; inspect Data before proceeding"
    [ "$(hfs_field total)" = "$n" ] || fail "the shrink did not take (above); the LwVM header is untouched"
    st_set shrunk_at "$(date +%s)"
    say "Data shrunk.  Restart iOS cleanly (slider, then on), then run 'nand-volume create' again"
}

# ------------------------------------------------------------------ remove --
cmd_remove() {
    local saved=""
    [ "${1:-}" = --saved ] && saved="$2"
    if in_linux; then
        [ "$(st_get flow)" = remove ] || fail "no removal in progress: start it from iOS"
        linux_write_header
        note "next: boot iOS and run 'nand-volume remove' again to grow Data"
        return
    fi
    ios_up
    [ "$IOS_BUILD" = 12H321 ] || fail "iOS 9.3.5 remove remains gated until the 32 GB PPN write path is verified"
    ios_read_header "$S/now.bin"
    ios_helper; hfs_info
    if [ "$(nparts "$S/now.bin")" = 3 ]; then
        cp "$S/now.bin" "$S/from.bin"
        [ -z "$saved" ] && [ -f "$S/stock.bin" ] && saved="$S/stock.bin"
        lwvm remove "$S/from.bin" "$S/plan.bin" ${saved:+--saved "$saved"} > "$S/plan.txt" \
            || { cat "$S/plan.txt"; fail "no valid plan to remove the Linux volume"; }
        sed 's/^/    /' "$S/plan.txt"
        note "everything on the Linux volume will be lost: 'nand-volume backup' first"
        ask "plan the removal (the header is written from Linux next)?" || fail stopped
        st_set flow remove
        say "next: boot the Linux image (nothing of the NAND loaded) and run 'nand-volume remove'"
        return
    fi
    [ "$(st_get flow)" = remove ] && [ -f "$S/plan.bin" ] && cmp -s "$S/now.bin" "$S/plan.bin" || \
        { lwvm show "$S/now.bin" | sed 's/^/    /'; fail "two volumes and no removal in progress"; }
    hfs_checks
    local total want; total=$(hfs_field total); want=$(data_container_blocks "$S/now.bin")
    if [ "$total" = "$want" ]; then
        ios_fsck 2 || fail "fsck_hfs of Data not clean: $S/fsck-s2.txt (restart iOS cleanly, run again)"
        st_set flow done-remove; st_set filled ""
        say "Data is back to $want blocks; the Linux volume is gone"
        return
    fi
    say "growing Data's HFS: $total -> $want blocks"
    ios_fsck 1 || fail "fsck_hfs of System not clean: $S/fsck-s1.txt"
    if ! ios_fsck 2; then
        note "Data's fsck exits non-zero; checking it is only the size mismatch (spec 6.5 step 3)"
        undo_fsck_ok "$want" || fail "Data's fsck shows more than the size mismatch: $S/fsck-s2.txt"
    fi
    ask "grow Data now?" || fail stopped
    local out; out=$(ios "/tmp/cascadia-hfs resize $want; sync; sleep 2; sync; /tmp/cascadia-hfs info" </dev/null)
    echo "$out" | sed 's/^/    /'
    HFS="$out"
    [ "$(hfs_field total)" = "$want" ] || fail "the grow did not take (above); iOS keeps working with the smaller HFS"
    say "Data grown.  Restart iOS cleanly, then run 'nand-volume remove' once more to check"
}

# ------------------------------------------------------------ backup / fill --
cmd_backup() {
    in_linux || fail "boot Linux from the NAND (the daily boot) first"
    local root; root=$(lx "awk '\$2==\"/\"{print \$1}' /proc/mounts" </dev/null)
    [ "$root" = /dev/ftl0p2 ] || fail "the root is $root, not the NAND's Linux volume"
    local out="$S/linux-root-$(date +%Y%m%d-%H%M%S).tar"
    say "copying the Linux root to $out"
    lx "mkdir -p /mnt/rootbind && mount --bind / /mnt/rootbind && tar -C /mnt/rootbind -cf - . ; r=\$?; umount /mnt/rootbind; exit \$r" \
        </dev/null > "$out" || fail "tar failed"
    tar -tf "$out" > "$out.list" || fail "the copy does not read back"
    note "$(wc -l < "$out.list") entries, $(du -h "$out" | cut -f1)"
}

cmd_fill() {
    local tar="${1:-}"
    in_linux || fail "boot the Linux image first"
    [ -n "$tar" ] && [ -f "$tar" ] || fail "usage: nand-volume fill ROOT.tar[.xz]"
    lx 'command -v mke2fs && command -v e2fsck' </dev/null >/dev/null || fail "no mke2fs/e2fsck in this image: ./cascadia a5 build (it adds e2fsprogs), flash"
    # built before anything is written: a stop here leaves the NAND as it was
    say "the GPU's pack (from your IPSW)"
    rm -f "$S/gpu-pack.tar"
    bash "$ROOT/cascadia" dev gpu --tar "$S/gpu-pack.tar" | sed 's/^/    /'
    [ "${PIPESTATUS[0]}" = 0 ] && [ -s "$S/gpu-pack.tar" ] || fail "the GPU pack did not build (above)"
    lx_nand_ready
    lx 'f=/sys/module/apple_ftl/parameters; [ "$(cat $f/enable_write)" = Y ] && [ "$(cat $f/write_volume)" = Linux ] || { echo "the FTL write gates are closed: not the NAND install image"; exit 1; }
        echo 1 > $f/mount && ls -l /dev/ftl0p2' </dev/null | sed 's/^/    /'
    [ "${PIPESTATUS[0]}" = 0 ] || fail "FTL mount (above)"
    ask "format the Linux volume (ext4) and unpack $(basename "$tar") onto it?" || { lx 'echo 0 > /sys/module/apple_ftl/parameters/mount'; fail stopped; }
    lx 'mke2fs -t ext4 -F -L CascadiaLinux /dev/ftl0p2' </dev/null | sed 's/^/    /' || fail mkfs
    lx 'mkdir -p /mnt/nandlinux && mount -t ext4 -o noatime /dev/ftl0p2 /mnt/nandlinux' </dev/null || fail mount
    say "unpacking the root (a few minutes over the cable)"
    case "$tar" in
        *.xz) python3 -c 'import lzma,shutil,sys; shutil.copyfileobj(lzma.open(sys.argv[1]), sys.stdout.buffer, 1 << 20)' "$tar" \
                  | lx 'tar -C /mnt/nandlinux -xpf -' || fail untar ;;
        *)    lx 'tar -C /mnt/nandlinux -xpf -' < "$tar" || fail untar ;;
    esac
    # the GPU's pack: a release's root has none, it is made from this
    # computer's IPSW (as nfs on does for an NFS root)
    lx 'tar -C /mnt/nandlinux -xf -' < "$S/gpu-pack.tar" || fail "GPU pack unpack"
    # stage 1 switches to a NAND root only when it has this entry (rootfs/nand)
    lx 'cat > /mnt/nandlinux/sbin/p105-nand-init && chmod 755 /mnt/nandlinux/sbin/p105-nand-init &&
        rm -f /mnt/nandlinux/etc/nfsroot &&
        sed -i "/the root is NFS/{N;s/the root is NFS\n  from the host.s machine\./the root is on the NAND./}" /mnt/nandlinux/etc/motd' \
        < "$ROOT/rootfs/nand/sbin/p105-nand-init" || fail "p105-nand-init"
    lx 'sync; umount /mnt/nandlinux && e2fsck -fn /dev/ftl0p2; r=$?; echo 0 > /sys/module/apple_ftl/parameters/mount; exit $r' </dev/null \
        | tail -2 | sed 's/^/    /'
    [ "${PIPESTATUS[0]}" = 0 ] || fail "e2fsck of the filled volume is not clean (above)"
    st_set filled "$(sha1 "$S/plan.bin" 2>/dev/null)"
    say "filled: the daily boot (the app or the cable image) can use it now"
}

# ------------------------------------------------------------------- space --
cmd_space() {   # prints max_gib=N for a new Linux volume
    in_linux && fail "the iPad is in Linux: boot iOS"
    ios_up >/dev/null
    ios_read_header "$S/now.bin"
    local media_size
    media_size=$(media_size_of "$S/now.bin")
    case "$IOS_BUILD:$media_size" in
        12H321:16000000000|13G36:32000000000) ;;
        *) fail "NAND install is not cleared for iOS $IOS_BUILD with $media_size-byte media" ;;
    esac
    ios_helper; hfs_info
    hfs_checks
    # Even a nearly empty Data must stay at least 2 GiB after the shrink.
    local total free blocks
    total=$(hfs_field total); free=$(hfs_field free)
    [[ "$total" =~ ^[1-9][0-9]{0,9}$ && "$free" =~ ^(0|[1-9][0-9]{0,9})$ ]] &&
        [ "$free" -le "$total" ] || fail "invalid Data block counts: total=$total free=$free"
    blocks=$((free - HFS_MARGIN))
    if (( blocks > total - MIN_HFS_BLOCKS )); then blocks=$((total - MIN_HFS_BLOCKS)); fi
    if (( blocks < 0 )); then blocks=0; fi
    echo "max_gib=$((blocks / 262144))"
}

# --------------------------------------------------------------- ram-image --
# The NAND install's bundle with root=/dev/ram0 in place of root=/dev/ftl0p2 (same
# length, so nothing else moves): the write gates stay open and stage 1 leaves
# the NAND alone.  For removing a volume that has a root on it, or filling again.
cmd_ram_image() {
    local O="$S/ram-boot"
    mkdir -p "$O"
    python3 - "$ROOT/output/staging-bundle.bin" "$O/staging-bundle.bin" <<'PY' || fail "output/staging-bundle.bin is not the NAND install's (./cascadia a5 build with disk=nand)"
import sys
d = open(sys.argv[1], 'rb').read()
a, b = b' root=/dev/ftl0p2 rw ', b' root=/dev/ram0   rw '
assert len(a) == len(b) and d.count(a) == 1 and d.count(b'root=/dev/ftl0p2') == 1
open(sys.argv[2], 'wb').write(d.replace(a, b))
PY
    cp "$ROOT/output/staging-loader.bin" "$O/"
    echo "$O"
}

# ------------------------------------------------------------------- build --
cmd_build() {
    say "iOS helper"
    if ios_buildable; then
        sh "$T/ios/build.sh" >/dev/null 2>&1 || fail "cascadia-hfs build (needs Xcode and ldid)"
    else
        note "no Xcode/ldid here: cascadia-hfs from the release"
        release_file cascadia-hfs "$S/cascadia-hfs"; chmod 755 "$S/cascadia-hfs"
    fi
    say "the header writer module, for the kernel in $KERNEL"
    local kdir K="$S/kbuild"; kdir=$(cd "$KERNEL" && pwd -P) || fail "no kernel tree at $KERNEL"
    [ -f "$kdir/vmlinux" ] || fail "$KERNEL is not built: ./cascadia a5 kernel, ./cascadia a5 build"
    grep -qx CONFIG_APPLE_PPN=y "$kdir/.config" || fail "$KERNEL has no built-in PPN driver: ./cascadia a5 build again"
    rm -rf "$K"; mkdir -p "$K/patches/files/drivers/mtd/nand" "$K/tools" "$S/mods"
    cp -R "$ROOT/patches/files/drivers/mtd/nand/apple" "$K/patches/files/drivers/mtd/nand/"
    cp -R "$T" "$K/tools/"
    # Module.symvers from this vmlinux (the driver's exports), then the module
    docker run --rm ${DUSER[@]+"${DUSER[@]}"} -v "$kdir":/kernel -v "$K":/b -w /b "$IMAGE" sh -c '
        set -e
        if [ ! -f /kernel/Module.symvers ] || [ /kernel/vmlinux -nt /kernel/Module.symvers ]; then
            make -s -C /kernel -j8 ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules >/dev/null
        fi
        grep -q apple_ppn_read_page /kernel/Module.symvers
        make -s -C /kernel M=/b/tools/nand-volume ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules 2>&1' \
        || fail "module build"
    rm -f "$S/mods/"*.ko
    cp "$K/tools/nand-volume/ppn_lwvmw.ko" "$S/mods/" || fail "ppn_lwvmw.ko missing"
    ls -l "$S/cascadia-hfs" "$S/mods" | sed 's/^/    /'
}

case "${1:-}" in
    status) cmd_status ;;
    probe) cmd_probe ;;
    ios9-validator) cmd_ios9_validator ;;
    preflight32) cmd_preflight32 ;;
    create) shift; cmd_create "$@" ;;
    remove) shift; cmd_remove "$@" ;;
    backup) cmd_backup ;;
    fill)   shift; cmd_fill "$@" ;;
    build)  cmd_build ;;
    space)  cmd_space ;;
    ram-image) cmd_ram_image ;;
    ios-buildable) ios_buildable ;;
    release-file) [ $# = 3 ] || fail "usage: nand-volume release-file NAME OUT"; release_file "$2" "$3" ;;
    *) sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
