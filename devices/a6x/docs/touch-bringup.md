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

The main A5 tree already has a read-only IPSW rootfs extractor at
`../../a5/scripts/rootfs-extract.py`. It accepts an IPSW, rootfs DMG name, rootfs
key, internal path and output path. Its firmware build currently hard-codes
the iPad mini 1's `P105.mtprops`, so do not run the A5 `firmware` command for
P103. Once the P103 IPSW and its BuildManifest rootfs entry are selected, the
same extractor can be called for:

```text
/usr/share/firmware/multitouch/P103.mtprops
```

For `mtcal.bin`, the A5 tree has an armv7 helper that reads the running iOS
IORegistry, but its wrapper also checks for an A5 model and writes under the
A5 build directory. Treat the helper's extraction logic as a candidate only:
first adapt and verify it on P103, then save the result under the A6X build
directory. If the running iOS is available, also compare the captured value
with the live DeviceTree's `multi-touch-calibration` property.

## Controlled test

For a repeat test, place them in the P103 ramdisk at
`/lib/firmware/P103.mtprops` and `/lib/firmware/mtcal.bin`, then repeat the
same clean-DFU RAM boot. Capture the full stage-2 and `z2-boot` logs. A useful
result should continue to show that the command starts, the controller
firmware loads, and Linux registers an input device. Check event coordinates,
orientation and edge behavior after changes to the firmware, calibration or
`-J` preset.
