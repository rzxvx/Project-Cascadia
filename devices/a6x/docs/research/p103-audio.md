<!-- SPDX-License-Identifier: GPL-2.0 -->
<!-- Copyright (C) 2026 Danro / danrogit -->
# iPad 4 (P103) speakers

`sound/soc/apple/s5l-audio.c`, compatible `apple,s5l8955x-audio`: the iPad mini's card ([p105-audio.md](../../../a5/docs/research/p105-audio.md):
MCA0 for data, I2S1 for the MCLK, AE2, the i2s-switch, two CS35L19 amplifiers on i2c0) at the same addresses.
Both speakers play on a P103.

## What the A6X changes (12H321 kernelcache, P103)

- **NCOs** (banks of 16 bytes at PMGR + 0x2b0, bank n <= 6; NCO 1 for the I2S1 12 MHz MCLK, NCO 6 for MCA0's
  128 fs).  The setter in AppleS5L8950XPerformanceController (0x80da41a8, literal pool 0x80da4358) writes:
  stop `0x82000000`; for a rate `0x92000000`, then +4 = 2 Hz, +8 = 2 Hz - Fref, then `0x92000400`,
  `0x92000c00`, `0x92000800`; off is `0x80010000`.  After every write it waits for `CTRL & 0x40000200` to
  clear.  Reference 342 MHz (PLL4 1026 MHz / 3 as iBoot sets it): `apple,nco-reference-hz`.
- **CDMA version 5** (ADT `/arm-io/cdma`, `cdma-version = <5>`; AppleCDMA 0x80aef85a): the transfer attribute in
  CSR and in data-command bits 27:24 is 0xb for output and 0x7 for input (v3/v4: 0x2 both ways), so CSR
  start is 0x0b1c0009 and a data command 0x0b000103.  DAR takes the FIFO's full physical address
  (0x34196028), not its low 24 bits.  iOS also sets DCR bit 7 (0x80af0dd6); iBoot does not, and the driver
  does not.
- ADT mca0 `dma-channels`: TX channel 0x23, request line 0xb.
- PMGR gates: AUDIO 0x3f1010a0 (parent of I2S1 0x3f1010a8 and MCA 0x3f1010e0), CDMA 0x3f10107c (on from
  iBoot; the driver holds it through an optional `cdma` clock).
- Amps: ADT `audio_speaker0@40` / `audio_speaker1@41`, `audio-control,cs35l19`; shared reset GPIO 205
  (active low), keep-alive GPIO 206 on the first.  `speaker-config` is the board default, 20 bytes each
  (byte 0, boost peak, is 0x00 here, 0xff on the P105).

## Device tree pitfall

`clk-s5l8940x-pmgr` registers each gate under its node name and finds a parent by the parent's
`clock-output-names`.  So a gate's `clock-output-names` must equal its node name (`audio-ps`, `i2s1-ps`,
`mca-ps`, `cdma-ps`); with any other name the children stay orphaned and the audio node never probes.

## Volume and safety

Linux has none of iOS's speaker protection (thermal and excursion model, per-unit SRdc/VPBR/VBST
calibration).  `cirrus,volume-limit` (cs35l19) caps each amp's "Speaker Volume" (0.5 dB steps from -102 dB;
204 = 0 dB, 228 = +12 dB) through `platform_max` and clamps the register at probe, since the amp resets at
0 dB.  The P103 tree sets 192 (-6 dB).  To allow 0 dB, set 204; do not go above it (+12 dB only clips).

The card is `iPad4` ("iPad 4 speakers"), S16_LE/S32_LE, 2 channels, 32 / 44.1 / 48 kHz.  A card-level
`Speaker Playback Volume` (left drives 0x40, right 0x41, dB TLV) forwards to the amps' capped controls; it is
the element PipeWire's `analog-output-speaker` path looks for, so `wpctl set-volume` works without UCM.
