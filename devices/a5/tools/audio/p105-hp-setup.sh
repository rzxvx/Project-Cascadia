#!/bin/sh
# p105-hp-setup.sh -- turn the iPad mini's headphone jack on, from userspace,
# so that the ALSA speaker card (MCA0, CDMA) plays through the headphones too.
#
#   p105-hp-setup.sh            set everything up (codec reset + init)
#   p105-hp-setup.sh vol PCT    headphone volume, 0..100 (0 = mute)
#   p105-hp-setup.sh route      re-point pin group 0 at MCA0 only
#   p105-hp-setup.sh i2s        make the running MCA0 stream codec-shaped (below)
#   p105-hp-setup.sh follow     do that for every new stream (runs until killed)
#   p105-hp-setup.sh mic [DB]   built-in mic on (iOS's 'imic' input writes),
#                               gain DB (default -20; 0 = loudest tried)
#   p105-hp-setup.sh rec SECS FILE
#                               record S16_LE stereo 48 kHz from the mic; the
#                               headphones stop while it runs (see below)
#
# Research tool for docs/research/p105-cs42l81.md, not part of the image;
# needs audmmio and cs42l81-spi (tools/audio) and p105-cs42l81-hp-on.sh
# (iOS's codec sequence, emulated) next to this script or in /root.
#
# How: the codec (CS42L81, SPI2) gets iOS's init and headphone sequence, its
# headset switch closed (state 1) and its audio port (ASP) made a clock
# slave; I2S0 supplies only its 12 MHz MCLK; the i2s-switch puts MCA0's
# clocks and data on pin group 0 as well as pin group 1 (the speakers), so
# whatever the speaker card plays reaches the codec (whose ports resample:
# MCLK and MCA0's clock are not related).
set -e
export PATH=$PATH:/usr/local/bin
A=audmmio
C=cs42l81-spi
HERE=$(dirname "$0")

route() {
    # pin0 = MCA0's clocks and data (0xf014, as pin1), its MCK from aud0
    $A "w 3fa01000 f014; w 3fa01040 1" >/dev/null
}

# The codec's port (as iOS sets it up for I2S0) wants I2S framing with
# 16-bit slots; the kernel driver runs MCA0 for the speaker amps: DSP-style
# frame pulses, 2 x 32-bit slots.  Heard: one channel clean but in the other
# ear, the other static.  iOS's MCA configure for format 0 (I2S),
# 2 x 16-bit (tools/audio/mca-emu.py): +0x0c = 0x0f10100f, +0x18 = 0x10b,
# and the bit clock halved (NCO6 = 64 fs = 3.072 MHz) to keep 48 kHz.  The
# speakers do not play right like this; they are muted for now.
nco() {	# nco N HZ -- PMGR NCO N to HZ, setNCOFrequency's sequence, Fref 342 MHz
    b=$((0x3f100110 + 16 * $1)); inc=$((2 * $2)); dec=$(((2 * $2 - 342000000) & 0xffffffff))
    $A "w $(printf %x $b) 90000000; p $(printf %x $b) 40000000 0
        w $(printf %x $((b + 4))) $(printf %x $inc); p $(printf %x $b) 200 0
        w $(printf %x $((b + 8))) $(printf %x $dec); p $(printf %x $b) 200 0
        w $(printf %x $b) 90000400; p $(printf %x $b) 200 0
        w $(printf %x $b) 90000c00; p $(printf %x $b) 200 0" >/dev/null
}

i2s() {
    $A "w 3419600c 0f10100f; m 34196018 ffe 10a" >/dev/null
    nco 6 3072000
}

follow() {
    # the kernel reconfigures MCA0 at every prepare: catch it and fix it up
    while :; do
        f=$($A "r 3419600c" | awk '{ print $2 }')
        [ "$f" = 0f401007 ] && i2s
        usleep 20000
    done
}

# vol PCT: the analog stage 0x0227/0x0228 (L/R) fixed at 0x6f -- low nibble
# a gain (0x40..0x4f), bits 5:4 a coarse gain (heard: 0x4f ~ 30 % of what
# the headphones take, 0x5f ~ 70-75 %, 0x6f ~ 85-95 %), bit 6 always set (clear is far
# louder: never used here) -- and the level from 0x0225, a signed digital
# attenuation (0 = none, more negative = quieter, 0xc0 silent): PCT 100 = 0,
# down 60 steps at 1 %.  Provisional, by ear; to be measured.
vol() {
    pct=$1
    if [ "$pct" -le 0 ]; then
        $C write 225 c0
        return
    fi
    [ "$pct" -gt 100 ] && pct=100
    att=$(( (100 - pct) * 60 / 100 ))
    $C write 227 6f
    $C write 228 6f
    $C write 225 $(printf %x $(( (256 - att) & 0xff )))
}

# The mic: iOS's setInputActive with the built-in mic chosen (control 368 =
# 'imic') and its mutes cleared, emulated (tools/audio/p105-cs42l81-emu.py),
# less its headset-switch writes (they would cut the headphones).  0x0208
# (ASP) and 0x0212 (XSP) are the mic's digital gain, ~1 dB a count, 0x00 =
# the loudest tried (heard: too loud, room noise at -27 dBFS); iOS writes
# 0xa0 + control 0x16f.
mic() {
    db=${1:--20}
    for rv in 0205=8c 011f=18 0205=0c 0120=1c 0204=04 0206=00 0207=00 \
              0210=04 0203=c0 020f=04 0231=35 0223=08 0224=09 0006=24 \
              0011=c0 0131=01 0215=80 000e=00 022e=10 0232=19; do
        $C write ${rv%=*} ${rv#*=}
    done
    g=$(printf %x $(( (256 + db) & 0xff )))
    $C write 0208 $g
    $C write 0212 $g
}

# rec: the codec sends only as the port's clock master, so for now the port
# goes back to iOS's arrangement (codec master, I2S0 slave, switch 0x9000)
# while recording, and the headphones' route is put back after.  I2S0 RX by
# PIO (hp-rec): RXCON 0x100f, the samples bit-reversed (LSB first).
rec() {
    $C write 000f 8c
    $A "w 3fa01000 9000" >/dev/null
    hp-rec -n "$1" -c 100f -s -q -o "$2"
    $A "w 34190030 1000" >/dev/null
    $C write 000f 0c
    route
}

case "$1" in
mic)
    mic "$2"; exit 0 ;;
rec)
    rec "$2" "$3"; exit 0 ;;
i2s)
    i2s; exit 0 ;;
follow)
    follow ;;
vol)
    vol "$2"; exit 0 ;;
route)
    route; exit 0 ;;
esac

# I2S0: power state on, MCLK only (CLKCON 0x134: nclk 24 MHz / 2), TX off
$A "m 3f1010a0 10f f; p 3f1010a0 ff ff; w 34190008 0; w 34190034 0; w 34190000 134" >/dev/null
route

# the codec: iOS's reset, init, 48 kHz and headphone start
SEQ=$HERE/p105-cs42l81-hp-on.sh
[ -f "$SEQ" ] || SEQ=/root/hp-on.sh
sh "$SEQ"
# headset switch: state 1 (iOS's Mikey, vt+0x448), the hs-switch workaround
# (vt+0x4c8: 0x0220 bit 6 clear, 0x9906 = 0)
$C write a a6; $C write 9 0; $C write c 0
v=$($C read 220 1); $C write 220 $(printf %x $((0x$v & ~0x40)))
$C write 9906 0
# ASP: clock slave (0x000f bit 7), the clocks come from MCA0
v=$($C read f 1); $C write f $(printf %x $((0x$v & ~0x80)))
vol 60
echo "headphones on: pin0 <- MCA0, volume 60%; plug: $($C read 77 1) (bit 7)"
