# A6X devices

This directory holds the separate Apple A6X track. The current hardware target
is the iPad 4 Wi-Fi + Cellular (iPad3,6 / P103AP); the iPad 4 Wi-Fi (iPad3,5 /
P102AP) appears in comparative research notes. It now contains research notes
and initial P103 DeviceTree and kernel config inputs; the build and boot flow
is not ported yet.

The first confirmed result on the current P103 is Linux 6.12 booted from RAM
and reachable over USB Ethernet/SSH. The touchscreen did not start because
`P103.mtprops` and `mtcal.bin` were missing from the ramdisk. Both matching
files have since been captured from this iPad, added to a rebuilt P103 RAM
image, and used to start the Z2 controller. Linux registered the touchscreen
and reported multitouch events. Other peripherals have not yet been checked on
this unit, and the automated boot flow is not ready.

The research notes were carried over from **danrogit**'s
[`cascadia-ipad4-a6x` fork, `ipad4-p103` branch](https://github.com/danrogit/cascadia-ipad4-a6x/tree/ipad4-p103),
where substantial A6X/iPad 4 groundwork was done. They document that work and
the manual P103 boot; adapting build and boot-chain code for this directory
remains separate work.

The initial P103 board inputs are now present at [dts/p103ap.dts](dts/p103ap.dts)
and [config/p103ap.config](config/p103ap.config), carried over from that fork
with the original author and license headers. They have not yet been built
from this checkout or validated against its kernel source.

See the [roadmap](ROADMAP.md) for milestones and the recommended next step,
and [P103 status](docs/research/p103-status.md) for detailed boot evidence.
