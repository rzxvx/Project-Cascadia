# A6X devices

This directory holds the separate Apple A6X track. The current hardware target
is the iPad 4 Wi-Fi + Cellular (iPad3,6 / P103AP); the iPad 4 Wi-Fi (iPad3,5 /
P102AP) appears in comparative research notes. It contains P103 DeviceTree,
kernel config, firmware extraction, an Alpine rootfs builder and host commands.
The kernel and boot-chain build flow is available as an experimental source
build. Its new image booted on the P103 and answered over USB/SSH.

The current P103 boots Linux 6.12 from RAM and answers over USB Ethernet/SSH.
With its panel calibration in the image, touch and the on-screen keyboard work;
stereo audio was heard, Wi-Fi scanned nearby networks, and Bluetooth answered
HCI commands. Both clean-DFU and kDFU boot paths have reached Linux. An NFS
root boots over USB and `apk` installs packages there. Wi-Fi association and
Bluetooth pairing still need device tests. See the [roadmap](ROADMAP.md) for
individual checks.

The research notes were carried over from **danrogit**'s
[`cascadia-ipad4-a6x` fork, `ipad4-p103` branch](https://github.com/danrogit/cascadia-ipad4-a6x/tree/ipad4-p103),
where substantial A6X/iPad 4 groundwork was done. They document that work and
the manual P103 boot; adapting build and boot-chain code for this directory
remains separate work.

## Quick start: RAM boot over USB

This path targets **iPad3,6 / P103AP** and iOS 8.4.1 (12H321) firmware. It
builds an Alpine RAM image with USB networking and SSH; it does not install to
NAND. The clean-DFU handoff has been exercised on an Apple Silicon Mac with
ipwnder. Linux builds also need Docker, Python 3, several gigabytes of free
space and an SSH public key at `~/.ssh/cascadia.pub` or
`~/.ssh/id_ed25519.pub` (or set `PUBKEY=/path/to/key.pub`).

From the repository root:

```sh
./cascadia ipad4 firmware   # choose or download the exact P103 IPSW
./cascadia ipad4 kernel     # fetch Linux 6.12 source
./cascadia ipad4 mtcal      # optional: from this iPad's jailbroken iOS, for touch
./cascadia ipad4 rootfs     # assemble Alpine and embed your SSH key
./cascadia ipad4 build      # produce the RAM bundle
./cascadia ipad4 doctor
./cascadia ipad4 boot --dry-run
# Enter clean DFU on the iPad, then:
./cascadia ipad4 boot
```

On macOS, `boot` prepares ipwnder and gaster automatically. If the USB link
does not come up, run `./cascadia ipad4 link` in a terminal; it may ask for the
Mac's administrator password to set `10.55.0.1/24`. Then connect with
`ssh -i ~/.ssh/cascadia root@10.55.0.2` (use the private key matching the
public key embedded by `rootfs`). Both the clean-DFU `boot` command and the
`boot --kdfu` path from jailbroken iOS have reached Linux on the P103.

**Touch is optional for this first boot.** With this iPad running jailbroken
iOS and OpenSSH, run `./cascadia ipad4 mtcal` over USB or set
`IOS_HOST=<iPad Wi-Fi address>` to use Wi-Fi. It captures the 1,024-byte
calibration from this panel into ignored `devices/a6x/build/touch/mtcal.bin`,
following the A5 `mtcal` workflow. Then rerun `rootfs` and `build`. Without
calibration, stage 2 deliberately leaves touch off; USB/SSH remains available.
See [touch bring-up](docs/touch-bringup.md) for the capture and verification
details. From a jailbroken iOS, `boot --kdfu` is an alternative to clean DFU.
On Linux, build steps are available but the clean-DFU route needs locally
installed ipwnder and gaster, supplied as `PWN_TOOL` and `PWN_RESET_TOOL`.

The P103 board inputs at [dts/p103ap.dts](dts/p103ap.dts) and
[config/p103ap.config](config/p103ap.config) were carried over from that fork
with the original author and license headers. They built in this checkout and
the resulting image booted on the P103.

The first main-tree command is `./cascadia ipad4 firmware`. It first looks for
`iPad3,6_8.4.1_12H321_Restore.ipsw` in this directory. If it is missing, the
interactive command offers to download it from Apple's server or choose a
folder containing the IPSW. A path can also be passed directly. It copies the
stock P103 iBSS, iBEC, DeviceTree and kernelcache inputs, then extracts
touch firmware, both Wi-Fi module firmware families and their NVRAM files,
Bluetooth patchram candidates, the SGX554 microkernel and the cellular modem
package. Outputs stay under the ignored `devices/a6x/build/firmware/`.
The matching local IPSW completed this extraction successfully. Match Wi-Fi
and Bluetooth candidates to each unit's module before building an image; the
per-panel `mtcal.bin` comes from that iPad's iOS. The pair tested on this P103
is described below.
The SGX554 extractor is adapted from danrogit's fork and retains its credit.
Camera ISP files still need P103-specific sensor identification and extraction.

After extraction, `firmware` derives `iBSS.patched` and both encrypted DFU and
plaintext kDFU `iBEC.patched.autogo` images. The patch offsets and source IMG3
hashes are pinned to P103 12H321; the DFU outputs match the previously booted
manual P103 images byte for byte. For an IPSW already extracted by an earlier
run, use `./cascadia ipad4 bootchain` without repeating the large extraction.

`./cascadia ipad4 doctor` checks host tools and the local inputs for the next
build. `./cascadia ipad4 rootfs` assembles an armhf Alpine RAM tree with USB
console scripts, SSH, the A6X Z2 touch helper and P103 firmware under ignored
`devices/a6x/build/initramfs-root/`. It embeds this panel's calibration when
`./cascadia ipad4 mtcal` has captured it. The boot scripts
and Z2 helper were adapted from danrogit's P103 work; their source lives here
under `initramfs/` and `tools/`. The RAM image also includes `iw`,
`wpa_supplicant`, `fbkeyboard` with its font, `touchd` (three-finger keyboard
toggle and idle dimming), BlueZ/D-Bus, ALSA tools, I2C tools and udev. On the
console, hold three fingers on the touchscreen to show or hide the keyboard.
The keyboard needs this panel's `mtcal.bin` and working touch events.

Wi-Fi needs the **matching** firmware and NVRAM for this unit's BCM4334 module.
The P103 IPSW contains Centennial and Randall variants. Once the hardware
variant is known, build the RAM image with, for example:

```sh
P103_WIFI_MODULE=centennial P103_WIFI_NVRAM=heineken-m-ms.txt \
  ./cascadia ipad4 rootfs
./cascadia ipad4 build
```

On the current P103, the USB chip reported `M=HEIN m=6.9 V=m`. This
Centennial/`heineken-m-ms.txt` pair brought up `wlan0` and scanned five networks
across 2.4 and 5 GHz in a RAM boot. Association and throughput still need a
test. Choose the actual NVRAM filename under
`devices/a6x/build/firmware/wifi/` for any other unit; this pair is **not** a
P103-wide default. The builder appends that NVRAM to
the matching TRX as required by USB brcmfmac. It uses a locally administered
MAC address by default; set `P103_WIFI_MAC=xx:xx:xx:xx:xx:xx` to use this
iPad's Wi-Fi address. In Linux, use `wifi scan`, `wifi connect SSID PASSWORD`
and `wifi auto on`; remembered networks in a RAM boot disappear at reboot.
Without a selected variant, Wi-Fi tools are present but no chip firmware is
installed and `wlan0` is not expected.

For Bluetooth, `P103_BT_MODULE=Centennial-Murata` (or the matching candidate
listed in `build/firmware/bluetooth/`) embeds its patchram. This P103 answered
HCI commands and BlueZ powered the controller without patchram. A five-second
scan found no nearby discoverable devices. The Centennial-Murata patchram
loaded and identified itself, but BlueZ lost the controller when it fell back
to the chip's default address. The cause of the BlueZ failure is not yet
isolated; keep patchram out of the image until the address and controller
state are understood. Pairing remains unverified.

Run `./cascadia ipad4 kernel` to fetch a separate Linux 6.12 source tree into
`devices/a6x/build/linux`. Set `KERNEL_SRC=/path/to/linux` to use an existing
Linux 6.12.0 tree. `./cascadia ipad4 build` applies the shared S5L patches and
the P103 sources in `patches/`, embeds the A6X rootfs, then compiles the kernel,
DeviceTree and loader into `devices/a6x/output/`. This source build completed
on the current Mac; its bundle reached Linux 6.12 on the P103 through a manual
ipwnder/iBEC handoff, and SSH identified `Apple iPad 4 (iPad3,6)`.
The first source fetch used Linux commit
`adc218676eef25575469234709c2d87185ca223a`. On a case-insensitive macOS
volume, Git reported colliding Linux filenames during cloning; the successful
build does not establish that every unrelated file in that tree is intact.

The P103 kernel files and early framebuffer console sequence were selected
from danrogit's fork and kept separate from A5 sources; see
[`patches/README.md`](patches/README.md) for provenance.

## Host and boot commands

`firmware` can use an existing IPSW path; `bootchain` repeats just its small
iBSS/iBEC patching step. From a jailbroken iOS, use `boot --kdfu` with the
plaintext iBEC selected automatically. `doctor` reports missing local inputs.
Clean DFU boot uses `ipwnder -pv` followed by `gaster reset` by default on
macOS. On its first run, `boot` downloads pinned, SHA-256-checked copies from
Legacy iOS Kit and caches them under ignored `devices/a6x/build/tools/`. Run
`./cascadia ipad4 pwner` to prepare them in advance. Pass `--pwner PATH` or
set `PWN_TOOL` to use another ipwnder executable. On Linux, provide ipwnder and
gaster paths explicitly. The `--kdfu` route does not use either tool.
The macOS binaries come from [Legacy iOS Kit](https://github.com/LukeZGD/Legacy-iOS-Kit),
whose [binary source list](https://github.com/LukeZGD/Legacy-iOS-Kit/blob/main/bin/README.md)
credits LukeZGD's macOS ipwnder_lite fork and gaster.

`./cascadia ipad4 link` configures the host's USB gadget interface at
`10.55.0.1/24` and waits for the iPad at `10.55.0.2`. Run it while Linux is
booting if the interface needs reconfiguration. `net on|off|status` controls
host internet sharing over that link. `nfs on|off|status` exports a separate
iPad 4 root (`~/cascadia-ipad4-root` on macOS, `/srv/cascadia-ipad4-root` on
Linux) and stores the mount target in `build/keep/etc/nfsroot`. After changing
NFS state, run `./cascadia ipad4 rootfs` and rebuild the kernel so the setting
is embedded in the next image with `./cascadia ipad4 build`.

`./cascadia ipad4 flash` (also `boot`) is the DFU handoff: host-side
`ipwnder -pv`, USB reset, its loaded iBSS, encrypted patched iBEC, then the P103
staging bundle. iBEC's autogo hook starts the bundle; the loader is already its
prefix and is not sent again.
`./cascadia ipad4 flash --kdfu` starts in jailbroken iOS through kloader and
uses a plaintext iBEC without a KBAG. Both routes require the P103 staging
bundle and loader produced by `./cascadia ipad4 build`. `flash`
checks those inputs before touching USB and accepts `--ibss`, `--ibec`,
`--bundle` and `--loader` for manual bring-up.
The clean-DFU and kDFU wrappers have both booted Linux on the P103. The NFS
root also mounts at boot; the current iPad's `/` is served from the Mac over
USB, and `apk` has installed `fastfetch` into that root.

See the [roadmap](ROADMAP.md) for the remaining device checks,
and [P103 status](docs/research/p103-status.md) for detailed boot evidence.
