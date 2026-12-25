# P103 touchscreen bring-up

## Confirmed failure point

The confirmed Linux 6.12 RAM boot reached stage 2, but the touch command was
skipped because the ramdisk did not contain `P103.mtprops` or `mtcal.bin`.
That boot did not test the P103 digitizer or `z2-boot -J`.

## Files the next boot needs

- `P103.mtprops`: Apple digitizer firmware at
  `/usr/share/firmware/multitouch/P103.mtprops` in the matching iOS rootfs.
- `mtcal.bin`: calibration for this physical panel. Prefer the device's own
  calibration from its jailbroken iOS; do not assume another iPad's panel is
  equivalent.

Keep both extracted files in ignored build output, not in Git. Before using
them in an image, record byte counts and SHA-256 hashes so later boot logs can
be tied to the exact inputs.

## Captured from this P103

On 2026-12-22, the jailbroken iPad3,6 running iOS 8.4.1 was reachable over
SSH. Its own firmware file was copied from the path above. The panel
calibration was read from the iOS `AppleMultitouchSPI` service with a fresh
armv7 build of `mtcal.c`; the older checked-in prebuilt did not check the
P103's SPI3 fallback.

Both files are in the ignored local directory `devices/a6x/build/touch/`:

| File | Size | SHA-256 |
|---|---:|---|
| `P103.mtprops` | 70,336 bytes | `2d3c60af96fe72f30b8be5ebe0400a9379fb9825eb2bfca4beaee1536aec2e1f` |
| `mtcal.bin` | 1,024 bytes | `f2d40260f42935cdfd6cb9fb7a53d407bc4e7f3a28afe14a67074e84e1057eb3` |

## RAM boot result

The files were copied into the fork build's local `build/keep/lib/firmware/`
and the P103 kernel/initramfs bundle was rebuilt. The boot used kDFU from the
jailbroken iOS and a plaintext P103 iBEC. Linux came up from `/dev/ram0`; the
Mac enumerated `CDC Composite Gadget` from `Linux 6.12.0-dirty`.

`/tmp/z2boot.log` showed the firmware accepted, the 1024-byte calibration
accepted, the calibration sequence completed, and `READY`. Linux registered
`S5L8940X Capacitive TouchScreen` as `/dev/input/event0`. A 20-second event
capture while touching the panel contained 3,060 input records, 33 contact
starts and 33 releases. Reported event coordinates spanned X 66–3918 and
Y 453–4096. This confirms touch input reaches Linux; final UI orientation and
edge behavior still need checking.

This boot was rebuilt and launched from danrogit's P103 fork checkout. The
same firmware blobs remain in this repository's ignored
`devices/a6x/build/touch/`; no Apple firmware or panel calibration was added to
Git.

## Extraction path

The main A5 tree has a read-only IPSW rootfs extractor at
`../../a5/scripts/rootfs-extract.py`. The P103 command wraps that shared
extractor with the iPad3,6 / iOS 8.4.1 rootfs name and key, and also copies the
P103 boot inputs unchanged. Run `./cascadia ipad4 firmware`; it searches
`devices/a6x` for the expected IPSW, then offers to download it or open a
folder picker. You can also pass a path explicitly:

```sh
./cascadia ipad4 firmware /path/to/iPad3,6_8.4.1_12H321_Restore.ipsw
```

The outputs are under ignored `devices/a6x/build/firmware/`. For this panel's
calibration, boot its jailbroken iOS with OpenSSH and run:

```sh
./cascadia ipad4 mtcal
# Or over Wi-Fi: IOS_HOST=<iPad address> ./cascadia ipad4 mtcal
./cascadia ipad4 rootfs
./cascadia ipad4 build
```

This uses the A5 iOS SSH transport and the same open-source `mtcal.c` reader,
rebuilt with the P103 SPI3 fallback. It checks for `iPad3,6`, saves only this
unit's calibration under ignored `devices/a6x/build/touch/`, and keeps a copy
of a previous calibration before replacing it. The armv7 helper is included
for users without Xcode; it can be rebuilt on a Mac with
`bash devices/a6x/tools/build-mtcal.sh`. A missing calibration does not block
USB/SSH boot, but stage 2 then leaves the touchscreen off.

## Controlled test

For a repeat test, place them in the P103 ramdisk at
`/lib/firmware/P103.mtprops` and `/lib/firmware/mtcal.bin`, then repeat the
same clean-DFU RAM boot. Capture the full stage-2 and `z2-boot` logs. A useful
result should continue to show that the command starts, the controller
firmware loads, and Linux registers an input device. Check event coordinates,
orientation and edge behavior after changes to the firmware, calibration or
`-J` preset.
