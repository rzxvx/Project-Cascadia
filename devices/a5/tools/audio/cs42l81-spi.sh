#!/bin/sh
# cs42l81-spi.sh -- talk to the iPad mini's CS42L81 codec over SPI2 from
# userspace, with audmmio (tools/audio/audmmio.c).  Research tool for
# docs/research/p105-cs42l81.md, not part of the image.
#
#   cs42l81-spi.sh id                 read the device ID (expect 42 a8 1x)
#   cs42l81-spi.sh read REG [N]       read N (hex, default 1) registers from REG
#   cs42l81-spi.sh write REG VAL...   write consecutive registers from REG
#
# REG is a 16-bit register number (page << 8 | offset), all numbers hex.
#
# The frame is iOS's (AppleEmbeddedAudio's SPI read/write, 0x8075ee24 and
# 0x8075eed4 in 12H321): 0x6d read / 0x6c write, the register's high byte,
# its low 7 bits | 0x80 for auto-increment, the count - 1, then the data;
# a read is one full-duplex transfer of 4 + N bytes, the data in the last N.
#
# SPI2: arm-io + 0x2200000 (0x32200000), the same Samsung-style block as
# SPI1 (patches/files-sandcastle-port/drivers/spi/spi-s5l8940x.c); power
# switch PMGR 0x3f1010ec (ADT device-clocks index 69); chip select GPIO 107
# (ADT function-spi_cs0 0xd03), left an output and high by iBoot.
set -e
A=${AUDMMIO:-audmmio}
SPI=322000
CS=3fa001ac

up() {
    # power the block (as the PMGR clock-gate driver does: ask for 0xf, wait
    # for the actual state in bits 7:4), then configure it like SPI1, but
    # with a large divider: SPI2's clock (0x3f1000a4) is left at divider 1
    # by iBoot, SPI1's at 8.
    $A "m 3f1010ec 10f f; p 3f1010ec f0 f0" >/dev/null
    $A "w ${SPI}08 40000f; w ${SPI}30 96; w ${SPI}0c 6; w ${SPI}04 4018; w ${SPI}00 d; d 2000"
}

# xfer BYTE... -- one transfer with CS low; prints the received bytes
xfer() {
    n=$#
    # empty the RX FIFO of whatever an earlier transfer left (STATUS bits
    # 15:11 count it), and clear the latched COMPL (bit 22, write 1) -- else
    # the poll below returns at once, before this transfer is done
    st=$(( 0x$($A "r ${SPI}08" | awk '{ print $2 }') ))
    left=$(( (st >> 11) & 31 )); s="w ${SPI}08 400003"
    while [ $left -gt 0 ]; do s="$s; r ${SPI}20"; left=$((left - 1)); done
    $A "$s" >/dev/null
    s="w $CS 202; w ${SPI}34 $(printf %x $n); w ${SPI}4c $(printf %x $n)"
    for b in "$@"; do s="$s; w ${SPI}10 $b"; done
    s="$s; w ${SPI}04 4038; p ${SPI}08 400000 400000 200000"
    i=0; while [ $i -lt $n ]; do s="$s; r ${SPI}20"; i=$((i + 1)); done
    s="$s; w ${SPI}04 4018; w $CS 203"
    $A "$s" | awk '$1 == "32200020:" { printf "%s ", substr($2, 7, 2) } END { print "" }'
}

hdr() {  # hdr CMD REG N -> the four header bytes
    reg=$((0x$2)); n=$3
    printf "%s %x %x %x" "$1" $((reg >> 8)) $(((reg & 0x7f) | 0x80)) $((n - 1))
}

up
case "$1" in
    id)
        set -- $(xfer $(hdr 6d 1 3) 0 0 0)
        echo "ID: $5 $6 $7" ;;
    read)
        # 8 registers a go: with the 4-byte header a 16-byte transfer fills the
        # FIFOs, and at 16 COMPL never comes (12 bytes is reliable)
        reg=$((0x$2)); left=$((0x${3:-1})); out=""
        while [ $left -gt 0 ]; do
            n=$left; [ $n -gt 8 ] && n=8
            z=""; i=0; while [ $i -lt $n ]; do z="$z 0"; i=$((i + 1)); done
            out="$out $(xfer $(hdr 6d $(printf %x $reg) $n) $z | cut -d' ' -f5-)"
            reg=$((reg + n)); left=$((left - n))
        done
        echo $out ;;
    write)
        reg=$((0x$2)); shift 2
        while [ $# -gt 0 ]; do
            set -- "$@"; chunk=""; n=0
            while [ $# -gt 0 ] && [ $n -lt 8 ]; do chunk="$chunk $1"; shift; n=$((n + 1)); done
            xfer $(hdr 6c $(printf %x $reg) $n) $chunk >/dev/null
            reg=$((reg + n))
        done ;;
    *)
        sed -n '5,9p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
