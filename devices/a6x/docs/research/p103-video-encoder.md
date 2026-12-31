# The iPad 4's video encoder (VXE380)

The A6X encodes H.264 with a PowerVR **Topaz HP** of Imagination's (`topazhp_v2`, core revision
3.2.4, two pipes). iOS drives it from `com.apple.driver.AppleVXE380`; here it is
`drivers/media/platform/apple/apple-vxe380.c`, a V4L2 memory-to-memory encoder that ffmpeg uses as
it is:

    ffmpeg -i in.mkv -vf format=yuv420p -c:v h264_v4l2m2m -b:v 2000k -g 30 out.h264

## What it does

| | |
|---|---|
| Input | YUYV (what the camera ISP writes), NV12, planar YUV 4:2:0; lines in units of 64 bytes |
| Output | H.264 constrained baseline, IDR and P pictures, one slice, one reference |
| Size | 128x96 to 1920x1088, even; odd macroblock rows are cropped in the SPS |
| Time a P picture | 640x480 10.7 ms, 1280x720 30.6 ms, 1920x1080 69 ms, on one of the two pipes |
| CPU, YUYV frames of a camera to H.264, 720p at 15 / 30 fps | 15 % / 18 % of one core (libx264 superfast at 15 fps: 123 %) |

`v4l2-compliance -s` passes, 55 of 55.

## The hardware

| | |
|---|---|
| Registers | `0x38000000`: the core's own at 0, its DMA at 0x400, the MTX CPU at 0x800, the pipes at 0x1000 and 0x2000 |
| Interrupt | AIC 48 |
| Power | PMGR `0x3f10102c` (HPERF-NRT), then `0x3f101048` (VENC): the common clock gates |
| MMU | the core's own: 4 KB pages, a directory of 1024 tables, an entry is the address and bit 0. No DART |

Reading registers that do not exist hangs the bus, and the iPad with it. While the firmware runs
the driver reads only `0x04`, `0x1c`, `0x20`, `0x64` and `0x104`.

## The firmware

The MTX, a small CPU with 64 KB of RAM, runs Imagination's firmware as Apple built it. It is in the
kext's constants, one a core generation; the A6X takes the middle one. `extract-vxe380-firmware.py`
takes it out of the user's own kernelcache and checks it. The driver has the core's DMA write it into
the MTX's RAM, sets the program counter and waits for `0xed5` in register `0x104`; that takes 2 ms.

A command is four words in the FIFO at `0x60`: the command, its parameters' address, the address and
the value of a completion word. The answers are 64-byte messages in a ring in memory; the registers
`0x104` and `0x108` are its producer and consumer.

| Command | | Parameters |
|---|---|---|
| 4 | set the session | the encoder context, 0x504 bytes |
| 0x86 | picture management | 0: the type (3 IDR, 1 P); 4: the quantiser; 7: the bit rate |
| 0x87 | provide a buffer | 4: coded; 0: source; 3: reconstructed; 1: reference |
| 3 | encode | none |

Each command is acknowledged, and a coded buffer has a message of its own. The coded buffer starts
with a 64-byte header whose first word is the stream's size; the driver maps a page of its own ahead of
every capture buffer, so the header lands there and the stream at the buffer's start.

The firmware codes headers from templates: strings of bits between tokens for what it knows
(`frame_num`, the slice's quantiser, ...). The fourth word of a slice's template is the sequencer's
configuration, and two of its fields matter more than the context's own:

* bits 4-5, the source's format: 0 three planes, 1 semi-planar, 2 packed 4:2:2;
* bit 15, deblocking of the reconstructed picture. It has to agree with
  `disable_deblocking_filter_idc` in the header, or the encoder and the decoder drift apart. Checked by
  comparing the reconstructed picture with a decoder's, with and without its loop filter.

The basic unit of the rate control must stay under 256 macroblocks: the firmware keeps eight bits.

## Rate control

The driver chooses one quantiser a picture, from what the last pictures cost. Live, 2006 kbit/s came of
2000 asked for. A picture that takes more than half a second's bits and four times its plan is a new
scene: it is not sent, but coded again as an IDR.

## When it fails

A picture that fails is given back with the error flag, and the next one starts over with an IDR. After
three in a row the driver gives up and the program gets `EIO`; without the firmware, `STREAMON` fails.

ffmpeg waits for ever if it stops the encoder before the first picture, as when an RTSP server refuses the
stream; only the fourth SIGINT ends it.

## Not done

* The second pipe: two slices a picture, for 720p at more than 32 fps.
* CABAC, B pictures and the main and high profiles.
* More than one stream at a time (a second one gets `EBUSY`).

## Where it comes from

The register names are Imagination's, from the headers Intel (`psb_video`) and TI (the DRA7's VXE
driver) published. The bias tables are `psb_video`'s, under the MIT licence. The commands and the
context were read out of iOS 8.4.1's kext and checked by replaying them on the hardware.
