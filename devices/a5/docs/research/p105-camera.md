# P105 cameras — the iPad mini's ISP, its sensors and its firmware

**State (2026-11-30): both cameras work as V4L2 devices**, through the same
driver as the iPad 2's (`drivers/media/platform/apple/apple-h4isp.c`):
`/dev/video0` is the rear camera (5 MP, sensor `0x5690`), `/dev/video1` the
front one (1.2 MP, sensor `0x9760`), YUYV, each size scaled by the ISP's
firmware from the whole picture of one of the sensor's modes.  The ISP, its
IOMMU and its firmware are the iPad 2's ([k93-camera.md](k93-camera.md) has
the protocol); this file is what differs on the mini, and how each piece was
found.  Read from the iPad2,5 iOS 8.4.1 (12H321) IPSW: the decrypted ADT
(`build/firmware/DeviceTree.dec`), the kernelcache
(`build/firmware/kernelcache.12H321.macho`) and the root filesystem's dyld
shared cache.

Legend as in [k93-audio.md](k93-audio.md): **[C]** read in the code, **[A]**
by analogy, **[M]** measured on the iPad, **[?]** open.

## What is the same as on the iPad 2

| Block | P105 ADT | As the K93's |
|---|---|---|
| ISP | `arm-io/isp`, `isp,s5l8940x`, `0x3a000000` 1 MB, IRQ 7 and 8, clock-ids 298, clock-gates 110 and 111, power-gates 110, `function-device_reset` PMGR `ARST` 0x12 | yes |
| its IOMMU | `dart-rt` (`dart,s5l8940x`), `0x3a400000` 8 KB, IRQ 117, clock-gates 109, `invalid-translation-target` `0x30000000`, mapper `mapper-isp` on streams 0-3 | yes |
| power state | HPERF-ISP, device-clocks id 45, `0x3f101048` (`scripts/adt-pmgr-map.py`); reads `0x300` (off) as iBoot leaves it [M] | yes |
| firmware | H4ISPServices' `H4ISPFIRMWARE`, 1 409 028 bytes, SHA-1 `f653f9a2...` | byte for byte |

So the S5L8942X (the mini's 32 nm A5) changes nothing here: the same
registers, the same boot handshake, the same rings.  The firmware's banner on
the mini: `HERA-APPLE`, HW `0001004a`, 205.2 MHz, `H4ISP-12.50.00`, Platform
ID `0x0000000b` -- the sensor type the host hands it [M].

## What differs: the sensors and how they are wired

**The sensors** [C]: MediaToolbox's `P105/CameraSetup.plist` names them,
`DefaultSensorIDs`: **rear `0x5690`, front `0x9760`**; the firmware's
CH_INFO_GET finds exactly those [M].  The rear one has a focus actuator
(`FocusScanPositions`, `FocalLengthCharacterization` in the plist; the ADT's
`function-focus_ldo`).

**The ISP node's functions** (ADT, `sensor-type` **11**, the iPad 2's 6):

| Function | P105 | Linux |
|---|---|---|
| `function-power_enable` | `pmuL` 0x30a: LDO 10 | `camera_ldo`, PMU 0x21 bit 0x80 |
| `function-focus_ldo` | `pmuL` 0x309: LDO 9 (none on the K93) | `focus_ldo`, PMU 0x21 bit 0x40 |
| `function-sensor_shutdown` | GPIO 0x804 (pin 68), flags 0x101 | `rear-enable-gpios`, active high |
| `function-sensor_shutdown2` | GPIO 0x806 (pin 70), flags 0x1 | `front-enable-gpios`, active high |
| `function-sensor_extclk` / `_extclk2` | GPIO 0x805 / 0x807 (pins 69, 71), flags 0x2000101 | pinctrl `active` (periph) / `idle` (gpio) |
| `function-saca0` / `saca1` | `sacm` "cam0" / "cam1" | not used: AppleH4CamIn's slow adaptive clocking, which moves the MIPI clock away from the radios' |

A GPIO function's pin is bank * 8 + pin (0x1800 is the K93's 192).

**The PMU's LDO table** [C] (AppleD1946PMU, 12-byte entries at
`0x80ed2ec8` in the 12H321 kernelcache: u16 minimum mV, u8 step, u8 iBoot's
default, u8 count, u8 flags, u16 voltage register, u16 enable register, u16
enable mask):

| LDO | min | step | voltage reg | enable |
|---|---|---|---|---|
| 9 (focus) | 2500 mV | 50 | 0x38 | 0x21 bit 0x40 |
| 10 (sensors) | 1700 mV | 50 | 0x39 | 0x21 bit 0x80 |

The same table gives the touch rails the mini's tree already uses (index 12:
0x22 bit 0x04; 19: 0x23 bit 0x40).  Under Linux before the camera: 0x21 =
`0xb9` (LDO 10 on, LDO 9 off), 0x38 = 2 (2.6 V), 0x39 = 0x16 (2.8 V) [M].

**The enables' polarity** [M]: with the iPad 2's (front active low) the
firmware found the rear sensor and no front one.  iOS does the same thing on
a miss (AppleH4CamIn::ISP_InitialSensorDetection: "flipping polarity of
sensor 1 shutdown gpio") and so does the driver now: one more power-up with
that enable the other way round -- and the front sensor answered.  The tree
has both active high.

**The MIPI receivers** [C]: AppleH4CamIn's power-on (`0x80a26c64`, called
from power_on_hardware after the clocks) writes ISP `0xc0000` and `0xc0004`
by the sensor ID it found on each channel:

| Sensor | `ISP_MIPI(n)` |
|---|---|
| `0x5690`, `0x9762`, `0x149`; `0x9760` but on sensor types 9 and 0x12 | `0xe01` |
| `0x145` | `0x1b01` |
| `0x5650`/`0x5651`, or sensor type 8 | `0xb01` |
| anything else (the iPad 2's two), or no sensor | `0x1201` |

So both of the mini's are `0xe01`.  The driver keeps a table of the sensors
it knows (`h4isp_sensor_table[]`) and the device tree names the board's two
(`apple,sensors = <0x5690 0x9760>`).  Right after that write iOS switches the
focus actuator's supply on for sensor types 7-9, 11, 12 and 18 (a bitmask,
`0x00041b80`); the driver turns `focus-supply` on after the clocks.

## The set-files

H4ISPServices' chooser (`0x292d4ed0` in the P105 dyld cache, run in an
emulator for every sensor and module; it reproduces the K93's `1011_04XX`
and `0011_01XX` for the iPad 2's sensors and modules 1, 1) picks by the
sensor's ID, the ADT's sensor type and two module IDs [C]:

| Sensor | Module | Set-file | In `H4ISPSETFILE` | Linux |
|---|---|---|---|---|
| `0x5690` | 1 | `6521_01XX` | `0x78000`, 0x7764 | `h4isp-setfile-5690-1.bin` |
| `0x5690` | any other | `6522_01XX` | `0x80000`, 0x7764 | `h4isp-setfile-5690.bin` |
| `0x9760` | 3 | `4413_02XX` | `0xba000`, 0x583c | `h4isp-setfile-9760-3.bin` |
| `0x9760` | any other | `4441_02XX` | `0xc0000`, 0x583c | `h4isp-setfile-9760.bin` |

Which of CH_INFO_GET's words is "the module" [C]: AppleH4CamIn's sensor
detection (after its CH_INFO_GET, `0x80a2ae9e`) keeps the answer's +0x20 (the
ID), the low half of +0x14 and the low half of +0x18 in its per-channel
record; H4ISPServices hands the chooser the ID, **+0x18's low half** (the
one the mini's choices test) and +0x14's.  On this iPad [M]:

| Channel | +0x14 | +0x18 | So |
|---|---|---|---|
| 0 (rear) | `0x00010002` | `0x08010001` | module 1: `6521_01XX` |
| 1 (front) | `0x00010001` | `0x00000003` | module 3: `4413_02XX` |

The driver asks for `h4isp-setfile-<ID>-<module>.bin` first, then
`h4isp-setfile-<ID>.bin`; `./cascadia a5 firmware`
(`scripts/extract-h4isp-firmware.py --board p105`) writes all four, each
checked by SHA-1.

## The modes, and sizes through the scaler

CH_CAMERA_CONFIG_GET for every mode [M] (the size at +0x10, the rate in
fps * 256 in the low half of +0x1c -- the high half is not the rate):

| Rear `0x5690` | | Front `0x9760` | |
|---|---|---|---|
| 0: 2592x1944, 24 fps | 4: 640x360, 29.97 | 0: 1280x960, 29.97 | 3: 640x360, 29.97 |
| 1: 2592x1458, 29.97 | 5: 640x360, 29.97 | 1: 1472x828, 29.97 | 4: 1472x960, 29.97 |
| 2: 1296x972, 29.97 | 6: 1296x972, 24 | 2: 640x360, 29.97 | 5: 640x480, 29.97 |
| 3: 1296x728, 59.94 | | | |

The picture pool is 2 on the rear, `0xa` on the front.

On the iPad 2 every size is a centred cut of a mode at the size itself.  On
the mini's 5 MP sensor that is a 4x zoom (640x480 out of 2592x1944).  **The
output scaler shrinks** [M]: CH_CROP_SET to the whole 2592x1944 while
OUTPUT_CONFIG_SET stays 640x480 gives the whole field of view at 640x480,
sharp.  So the mini's sizes are "fit": the crop is the largest centred part
of the mode at the size's aspect, and the firmware scales it.

| `/dev/video0` (rear) | from mode | `/dev/video1` (front) | from mode |
|---|---|---|---|
| 2592x1944, 24 fps | 0 | 1280x960, 29.97 | 0 |
| 1920x1080, 29.97 | 1 | 1280x720, 29.97 | 1 |
| 1280x960, 29.97 | 2 | 640x480, 29.97 | 0 |
| 1280x720, 59.94 | 3 | 640x360, 29.97 | 1 |
| 800x600, 640x480, 320x240, 29.97 | 2 | 320x240, 29.97 | 0 |
| 640x360, 29.97 | 4 | | |

In a dim room at night the rates were 11-18 fps: the firmware's exposure
lowers the rate, as on the iPad 2 (where `exposure_auto_priority` 0 holds
it; not tried on the mini).  Checked on frames by eye (2026-11-30): 640x480
and 1280x960 from both cameras, the whole field of view, the colours right,
the rear picture sharp; the firmware's log showed no focus failure.

## The cost of a webcam: YUYV to JPEG on the iPad

For an MJPEG stream (a webcam over the network) the frames have to become
JPEGs on the CPU: Alpine has neither ustreamer nor mjpg-streamer, and the A5's
JPEG block (`arm-io/jpeg`, behind `dart-nrt`) has no driver.  Measured with
Python 3.14 on the iPad at 640x480, quality 75, frames read with `read()`
[M].

**Pillow 12.2** (libjpeg-turbo 3.1, NEON underneath):

| Step, one 640x480 frame | CPU |
|---|---|
| the planes out of YUYV by bytes slicing (`buf[0::2]`, `[1::4]`, `[3::4]`) | 8 ms |
| the chroma stretched to full width (`Image.resize`, nearest) | 6 ms |
| JPEG, 4:2:2 (Pillow's `save`) | 25 ms (28 at 4:2:0) |
| all of it | 52-59 ms |

**TurboJPEG's planar input** (Alpine's `libturbojpeg`, through ctypes:
`tj3CompressFromYUVPlanes8` with the three sliced planes, 4:2:2 -- no
stretch, no colour conversion): **28 ms** a frame, the slicing included (26
with `TJPARAM_FASTDCT`), the same JPEG size.

| Rate, one viewer | Pillow: the process (one core = 100 %) | TurboJPEG | The system (two cores), TurboJPEG |
|---|---|---|---|
| 5 fps | 34 % | -- | -- |
| 10 fps | 59 % | 30 % | 19 % |
| 15 fps | -- | 44 % | 26 % |
| 20 fps (exposure_auto_priority 0) | -- | 63 % | 41 % |
| 30 fps (exposure_auto_priority 0) | -- | 91 % | 51 % |

JPEGs are about 30 KB at quality 75.  The process numbers include reading
every frame the camera makes (about 600 KB each): read() on a vb2 queue hands
back the oldest frame, so a streamer that wants fresh frames reads them all
and encodes only some.  In a dim room the camera itself gave about 16 fps
with the firmware's exposure free to lower the rate; `exposure_auto_priority`
0 keeps 30, the picture darker and noisier.  Not tried: mmap streaming
instead of read(), the JPEG block.

**Over Wi-Fi** (the iPad at -67 dBm on 5 GHz) a 15 fps stream that leaves
the iPad evenly (65-79 ms between frames, measured on the iPad) arrives in
bursts: 10 % of the gaps over 100 ms, some up to 270 ms.  A browser shows an
MJPEG frame as soon as it arrives, so the picture stutters; a player that
keeps a second or two of frames and shows them at the times they were taken
(the stream's `X-Timestamp`) evens it out: with 1.5 s of delay, 67-85 ms between frames shown (the
player's logic run against the same live stream).

## The plan

1. ~~The sensors, the wiring, the set-files~~ ✓ (2026-11-30, from the IPSW).
2. ~~Both cameras streaming, the modes listed, frames checked by eye~~ ✓
   (2026-11-30).
3. ~~The JPEG cost at 640x480, 5-30 fps~~ ✓ (above).
4. Open: whether the firmware focuses the rear lens by itself (the frames
   were sharp and the log quiet, but the focus commands were not tried); the
   picture's orientation against the iPad's own (the iPad 2's held with the
   desktop's landscape scanout); an MJPEG server in the image.
