#!/bin/sh
# display-tune -- the iPad mini's colour, live, from the panel's own calibration
#
#   display-tune [--gain R G B] [--gamma G] [--contrast C] [--black B]
#   display-tune --reset            iBoot's curves (this panel's calibration) again
#   display-tune --show             the curves in use, a few points of each
#   display-tune --save ...         also kept for the next boots (CONF below;
#                                   p105-stage2 runs --load at boot); with
#                                   --reset, forgotten
#   display-tune --load             the kept settings, if any
#
# The display controller has one gamma curve per channel (257 points,
# 0..1023), which iBoot loads with this panel's calibration and
# arch/arm/mach-apple/display_pm.c keeps across suspend to RAM.  This makes
# new curves FROM iBoot's (gamma/boot_*) and writes them to gamma/red,
# green, blue: on screen at once, and kept after a sleep (not a reboot).
#
#   --gain R G B   each channel's top, 0..1 (white point: 1 0.97 0.92 warmer)
#   --gamma G      the midtones: >1 darker, deeper; <1 lighter (1 = as iBoot's)
#   --contrast C   an S-curve: 0 none, 0.2..0.4 punchier, <0 flatter
#   --black B      the black level, 0..0.1 lifted (0 = as iBoot's)
#
# Curves per channel only: white point, gamma, contrast -- no saturation
# (that mixes the channels, which a per-channel curve cannot).
set -eu
CONF=/etc/cascadia/display.conf

D=$(find /sys/devices -type d -path '*display-pm/gamma' 2>/dev/null | head -1)
[ -n "$D" ] || { echo "display-tune: no display-pm gamma/ (an older kernel?)" >&2; exit 1; }

gr=1 gg=1 gb=1 gamma=1 contrast=0 black=0 act=set save=0
if [ "${1:-}" = --load ]; then
    [ -s "$CONF" ] || exit 0
    # shellcheck disable=SC2046 -- the kept options, word-split
    set -- $(grep -v '^#' "$CONF" | head -1)
fi
while [ $# -gt 0 ]; do
    case "$1" in
        --gain) [ $# -ge 4 ] || { echo "--gain R G B" >&2; exit 2; }
                gr=$2 gg=$3 gb=$4; shift 4 ;;
        --gamma) gamma=$2; shift 2 ;;
        --contrast) contrast=$2; shift 2 ;;
        --black) black=$2; shift 2 ;;
        --reset) act=reset; shift ;;
        --show) act=show; shift ;;
        --save) save=1; shift ;;
        -h|--help) sed -n '2,24s/^# \{0,1\}//p' "$0"; exit 0 ;;
        *) echo "display-tune: what is $1? (--help)" >&2; exit 2 ;;
    esac
done

case $act in
reset)
    echo 1 > "$D/reset"
    if [ $save = 1 ]; then
        rm -f "$CONF"
        echo "display-tune: iBoot's curves again, and at boot"
    else
        echo "display-tune: iBoot's curves again"
    fi
    exit 0 ;;
show)
    for c in red green blue; do
        printf '%-5s ' "$c"
        awk '{ printf "%d %d %d %d %d (boot top ", $1, $65, $129, $193, $257 }' "$D/$c"
        awk '{ printf "%d)\n", $257 }' "$D/boot_$c"
    done
    exit 0 ;;
esac

tmp=$(mktemp /tmp/display-tune.XXXXXX)
for c in red green blue; do
    case $c in red) g=$gr ;; green) g=$gg ;; blue) g=$gb ;; esac
    awk -v g="$g" -v gm="$gamma" -v k="$contrast" -v b="$black" '
    function pw(x, e) { return x <= 0 ? 0 : exp(e * log(x)) }
    {
        top = $NF / 1023                        # the calibrated white: kept
        if (top <= 0) top = 1
        for (i = 1; i <= NF; i++) {
            y = $i / 1023 / top
            if (y > 1) y = 1
            y = pw(y, gm)
            if (k != 0) {                       # S-curve about the middle
                e = 1 + k
                if (e < 0.2) e = 0.2
                y = (y < 0.5) ? 0.5 * pw(2 * y, e) : 1 - 0.5 * pw(2 - 2 * y, e)
            }
            y = b + (1 - b) * y
            v = int(y * top * g * 1023 + 0.5)
            if (v < 0) v = 0
            if (v > 1023) v = 1023
            printf "%d%s", v, (i < NF) ? " " : "\n"
        }
    }' "$D/boot_$c" > "$tmp"
    # one write: the kernel takes a whole curve at once (awk writes in pieces)
    cat "$tmp" > "$D/$c"
done
rm -f "$tmp"
echo "display-tune: gain $gr $gg $gb, gamma $gamma, contrast $contrast, black $black"
if [ $save = 1 ]; then
    mkdir -p "${CONF%/*}"
    { echo "# display-tune --load: the options (display-tune --save writes this)"
      echo "--gain $gr $gg $gb --gamma $gamma --contrast $contrast --black $black"; } > "$CONF.new"
    mv "$CONF.new" "$CONF"
    echo "display-tune: kept in $CONF for the next boots"
fi
