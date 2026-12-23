# P103 charging: the D2018's USB input limit

Like the iPad mini 1 ([p105-charging.md](../../../a5/docs/research/p105-charging.md)),
the iPad 4 did not charge under Linux: the PMU's USB input limit stays at about
100 mA, and the battery drains on a wall charger. The driver
is the mini's, `apple-pmu-charger.c`, with the D2018's registers.

## Registers

| | D1946 (P105) | D2018 (P103) |
|---|---|---|
| USB input limit | `0x3d` | `0x42` |
| VBUS present | `0x0a` bit 6 | `0x0b` bit 6 |
| ADC control | `0x43` | `0x48` |
| input suspend | `0x1b` bit 2 | `0x1f` bit 2 |
| charge current | `0x3f` | `0x44` |

From the 12H321 `iBEC.p103.RELEASE`, loaded at `0xbff00000`:

- **Sag check, `0xbff0d270`:** reads `0x42`; `0x02` there means the PMU dropped
  the limit itself, so it backs off 8 codes and prints "limiting USB input
  current to %d mA".
- **Apply step, `0xbff0cf60`:** code = (8 * mA - 600) / 100, `0x02` under
  100 mA, input capped at 2400 mA, then +8 codes every 10 ms. It also writes
  `0x1f` and `0x44`; Linux finds those at `0x00` and `0x3f`, and the driver
  leaves them alone.
- **Correction, `0xbff0d00c`..`0xbff0d07a`,** by the revision in register `0x00`:

| Revision | Correction |
|---|---|
| low nibble 8, or 9 with the high nibble 3 or less | `0x4a`.. -2, `0x72`.. -6, `0xaa`.. -8 |
| low nibble 9 or more, `0x40` and up | below `0x16` -1, `0x16`.. +1, `0x36`.. +2, `0x72`.. +3 |
| others | none |

The P103 here reads `0x49`, so 500 mA is `0x23` and 1000 mA is `0x4c`.

## Measured

P103AP (A1460), Wi-Fi on, display on, wall charger, battery at 52 %, 29.5 °C.
The limit was set by hand with `i2cset`, in the driver's steps:

| `0x42` | Battery current | Battery voltage |
|---|---:|---:|
| `0x02`, untouched | -613 mA | 3.709 V |
| `0x23`, 500 mA | -72 mA | 3.728 V |
| `0x4c`, 1000 mA | +410..+483 mA | 3.754 V |

Put back to `0x02`, the battery went on draining, at -708 mA.

With the driver, booted from RAM (display at 1200 of 2047, Wi-Fi on, 53 %, 30.5 °C).
iBEC hands over with `0x42` at `0x01`, its correction of `0x02` for this revision:

| Source | `0x42` | Battery current |
|---|---|---:|
| a Mac's USB port, from boot | `0x4c` | +341..+353 mA |
| unplugged | `0x4c` | -779 mA |
| wall charger, plugged in | `0x02`, then `0x4c` within 0.6 s | +328..+388 mA |

The PMU goes back to `0x02` at plug-in, not when the cable comes out.

## Not done

- A charger is not told from a host port, as on the mini: the target is
  1000 mA. More by hand through `max_input_ma` and `input_current_limit`.
- A full charge to 100 % and a source that sags have not been tried here.
- The P102 has the same PMU but its DTS is not changed: not tested.
