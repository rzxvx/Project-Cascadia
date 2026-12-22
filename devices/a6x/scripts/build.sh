#!/usr/bin/env bash
# P103 source build in the repository's existing armhf toolchain container.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
IMAGE="${IMAGE:-cascadia-build}"
JOBS="${JOBS:-4}"

fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
while [ "$#" -gt 0 ]; do
    case "$1" in
        -j|--jobs) [ "$#" -ge 2 ] || fail "$1 needs a job count"; JOBS="$2"; shift 2 ;;
        *) fail 'usage: ./cascadia ipad4 build [-j N]' ;;
    esac
done
case "$JOBS" in ''|*[!0-9]*) fail 'build job count must be a positive integer' ;; esac
[ "$JOBS" -gt 0 ] || fail 'build job count must be positive'
command -v docker >/dev/null 2>&1 || fail 'Docker is required for the P103 build'
docker info >/dev/null 2>&1 || fail 'Docker daemon is unreachable'
[ -s "$ROOT/build/linux/Makefile" ] || fail 'run ./cascadia ipad4 kernel first'
[ -s "$ROOT/build/initramfs-root/init" ] || fail 'run ./cascadia ipad4 rootfs first'
[ -s "$ROOT/build/initramfs-root/lib/firmware/P103.mtprops" ] || fail 'rootfs lacks P103.mtprops; rerun ./cascadia ipad4 rootfs'

IMAGE="$IMAGE" bash "$REPO/devices/a5/cascadia" image >/dev/null
args=(--rm -v "$REPO":/cascadia -w /cascadia -e "JOBS=$JOBS")
if [ "$(uname -s)" = Linux ]; then args+=(--user "$(id -u):$(id -g)"); fi
if [ -L "$ROOT/build/linux" ]; then
    target="$(python3 -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$ROOT/build/linux")"
    [ -s "$target/Makefile" ] || fail "kernel symlink points to missing tree $target"
    args+=(-v "$target":/cascadia/devices/a6x/build/linux)
fi
echo '==> building P103 kernel, DTB and staging bundle'
docker run "${args[@]}" "$IMAGE" bash devices/a6x/scripts/build-inside.sh
