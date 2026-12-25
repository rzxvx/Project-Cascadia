<!-- SPDX-License-Identifier: GPL-2.0 -->
<!-- Copyright (C) 2026 Danro / danrogit -->
# iPad 4 (P103) Bluetooth: open

The BCM4334's Bluetooth half (Linux calls the B1 silicon "BCM4334B0") on UART3, as on the P102
(`p102ap.dts`).  On the P103 `hci_bcm` binds, the chip powers up, and nothing ever comes back: the port's tx
counter climbs, rx stays 0.  What is known, for whoever picks it up:

- Power: ADT `function-power_enable` = D2018 GPIO 2, config register 0x6a.  iBoot leaves 0x09, iOS with
  Bluetooth on has 0x0b (bit 1 = level); a 0x09 -> 0x0b cycle works.  `bt_wake` is SoC GPIO 5 (active high).
  The D2018 encodes its GPIOs like the D1946: register 0x68 + n, bits 4:2 and 0 kept, level in bit 1 for an
  output, 0x60 for an input (AppleD2018PMU, 0x807d4ab0..0x807d4b6a).
- Pins: UART3 TX 96, RX 97, RTS 98, CTS 99.  The ADT's `function-tx` (0x0c00) and `function-rts` (0x0c02)
  carry flag byte 2 = AppleS5L8930XGPIOIC mode 2 = alternate function 1 = pin register bits [6:5] = 01 plus
  bit 9 (0x220), which is what the pinctrl `periph` function writes.  Muxing them changed nothing.
- Baud clock: `apple,s5l8940x-uart` makes samsung_tty set UCON bit 10, the 24 MHz reference.  iBoot sets it
  only on the ports it uses; iOS's AppleSamsungSerial sets UCON |= 0x405 on every open (0x80c80d72).  The bit
  is written at probe only: if the port's clock is a PMGR gate that pm level 3 drops on close, the block
  resets and the next open runs from the other clock.  So: no UART3 power gate in the tree (it is on from
  iBoot), or restore bit 10 in `startup`.
- 3 Mbaud (the ADT's `transport-speed`) is not reachable with the stock divisor from 24 MHz (24 MHz / 16 =
  1.5 Mbaud).  iOS uses the uart-version 1 oversampling field UBRDIV[19:16] (x8, divisor 1; 0x80c80e1e..
  0x80c80fa2), with the slot registers at +0x34/+0x38 for fractional rates.
- With all of the above (115200 and 3 Mbaud, with and without flow control) HCI Reset still times out.
  Unverified: whether TX/RX reach the chip at all, and whether it needs another reset or clock line.

The patchram (`BCM4334B0.hcd`) comes from the user's own IPSW (`scripts/extract-bt-firmware.py`); it is
Apple's and not in this repository.
