# Quickstart

From a clean machine to a shell on the iPad, and on to its desktop.
`./cascadia mini1 install` has been walked end to end on macOS (Apple Silicon)
and on Arch Linux (x86_64) -- from the prebuilt release and from source:
the boot through kDFU, the NFS root, ssh, the desktop on the GPU, SuperTux.
The NAND install's steps have each been run on one iPad from macOS (the
volume, the app, the app's kernel update and roll back), and a whole run of it
once from Linux (Ubuntu 24.04 [on WSL2](#from-windows-wsl2)); from a clean
machine, not yet.
`setup` is checked on Debian, Ubuntu, Arch and Fedora. If something here
does not match what you see, that is a bug.

What is written to the iPad depends on one answer the installer asks for.
With **NFS**, nothing: the kernel is uploaded into RAM and run from there, the
root is on your computer, and iOS is untouched. With **NAND** (the
recommended one), iOS's Data partition gives up some space to a volume of
Linux's own, and the Cascadia app goes onto iOS: iOS and your data stay, but
the iPad's partition table is rewritten, so back it up first. Either way
Linux never writes to iOS's partitions, and holding **power + home** brings
the iPad back to iOS. That is worth knowing before you start rather than
after.

> **Stuck in a program that will not let go of the screen?** Press
> **Home three times**, quickly (each press within 0.8 s of the last). A
> window comes up over whatever is running and kills it for you, or
> everything but the basic system. No computer, no cable, no reboot:
> [A way out: task-killer](#a-way-out-task-killer).

## What you need

**The device.** An iPad mini 1, Wi-Fi: **iPad2,5 / A1432 / p105ap**. The
cellular models (iPad2,6 and iPad2,7) are the same SoC on a different board and
are not supported — the boot chain is pinned to p105ap on iOS 8.4.1 (12H321),
because the auto-go hook patches an address inside that exact iBEC.  The iPad 2
Wi-Fi (iPad2,1 / K93AP) is a board of the same tree with a path of its own
(`./cascadia ipad2 ...`, from a jailbroken iOS): [k93-bringup.md](k93-bringup.md).

**A way into pwned DFU**, one of:

- a **Raspberry Pi Pico** (RP2040; not the Pico 2) running the checkm8-a5
  firmware (below), or an Arduino with a USB host shield. checkm8 on A5 needs
  tighter USB timing than a general-purpose host manages, which is why the
  hardware is required; or
- a **jailbroken iOS 7–9.3.6** on the iPad itself, for `./cascadia mini1 flash
  --kdfu`. [EverPwnage](https://github.com/LukeZGD/EverPwnage) is untethered on
  A5, so this stays a one-command step. No extra hardware at all.
  Checked here on iOS 8.4.1 with EverPwnage; kDFU from 9.3.5 worked for a
  user (#29), while 9.3.6 jailbroken with Carbon stops after the iBEC upload
  (#41). The NAND install needs iOS 8.4.1 exactly ([below](#linux-on-the-ipad-itself-nand)).

**A Lightning cable.** A DCSD cable is optional: it carries the UART, and the
flash script captures it when it is there. The early boot log also goes to the
framebuffer, so its absence is a nuisance rather than a blocker.

**A computer.** macOS, or Linux (Debian / Ubuntu, Arch or Fedora), with
about 5 GB free (12 GB to build everything from source). `./cascadia mini1
setup` installs what it needs (it asks first): Docker -- still needed, for
the files made from your IPSW --, libusb and pyusb, an NFS server and
usbmuxd on Linux, a udev rule for the iPad's USB, and an ssh key without a
passphrase, `~/.ssh/cascadia`, which goes into the image. On macOS, the
Command Line Tools and [Homebrew](https://brew.sh) first.

## The short way

```bash
git clone https://github.com/rzxvx/Project-Cascadia.git
cd Project-Cascadia
./cascadia mini1 install
```

It goes through every step below in order, says what each does and how
long it takes, and skips what is done already: stopped anywhere (a reboot,
a failed download, Docker not running yet), run it again and it carries on.
The kernel, the desktop root and the iOS app come prebuilt (the release in
`prebuilt/stable/`, ~390 MB, from
[Releases](https://github.com/rzxvx/Project-Cascadia/releases)) instead of
being built -- minutes instead of hours --, and what is yours is added on this computer: the firmware and the
GPU's pack from your IPSW, your ssh key, the iPad's host key.

Each install selects its release again, including when resuming. To try the
experimental release, run `CHANNEL=experimental ./cascadia mini1 install`
each time. Setting `CHANNEL` only on `get` leaves a later plain `install`
on stable when available. Check the channel and version at step 2 and, for
NAND, the source of `ppn_lwvmw.ko` at step 7.

`INSTALL_FROM=source ./cascadia mini1 install` builds everything instead.
With a kernel tree already here (`build/linux`, from building before) it asks
whether to download (Enter) or build. `INSTALL_FROM=prebuilt` downloads
without asking.
It asks first where Linux should live: on the iPad's own flash (NAND, see
[below](#linux-on-the-ipad-itself-nand); recommended) or on this computer
(NFS). For NFS
it asks three more things: what to install on this computer, whether you want
the desktop (it then lives on this computer as the iPad's disk, over the
cable), and how the iPad gets into pwned DFU (a Pi Pico, or its jailbroken
iOS). At the end it boots the iPad; then

```bash
./cascadia mini1 ssh            # a shell on the iPad
```

and the iPad comes up to its desktop (labwc, on Wayland) by itself. Every later boot: with NAND, the
Cascadia app on the iPad; with NFS, `./cascadia mini1 flash` (`--kdfu` from
iOS). The rest of this page is the same road one
step at a time, and what to do on the iPad once it is there.

### From Windows (WSL2)

The NAND install has been run once from Ubuntu 24.04 on WSL2, on an iPad
mini 1 with iOS 8.4.1, through kDFU, with
[usbipd-win](https://github.com/dorssel/usbipd-win) 5.3 passing the iPad
through. usbipd carries neither a USB reset nor the zero-length packet that
ends an upload to the iPad, so tell `cascadia` which port it is on and it works
around both. Keep the iPad on that one port.

1. In Windows, `usbipd list` shows the iPad's BUSID, `6-6` below. The iPad
   changes its USB identity with every mode (iOS, DFU, Recovery, Linux) and
   Windows takes each for a new device, so allow the port once rather than
   binding them one by one, in a terminal run as administrator:
   `usbipd policy add --effect Allow --operation AutoBind --busid 6-6`
2. In a Windows terminal that stays open through the whole install:
   `usbipd attach --wsl --busid 6-6 --auto-attach`
3. In WSL2: `CASCADIA_USBIPD_BUSID=6-6 ./cascadia mini1 install`

Without `CASCADIA_USBIPD_BUSID`, the iBEC is sent and Recovery never comes up.
The variable has to be set on every `cascadia` command that flashes. The Pico
way into DFU has not been tried here.

### Linux on the iPad itself (NAND)

Answer `NAND` (the question says how to answer) and the installer puts Linux
on the iPad's flash, next to iOS: it shrinks iOS's Data partition (8 GiB by
default, 4 GiB at least, your choice -- asked on every run until the volume
is being made, the last answer the default; `NAND_SIZE=5 ./cascadia mini1
install` answers it), makes a volume called "Linux" in that
space, formats it ext4 and puts the desktop root on it. Then it installs the
**Cascadia** app on iOS: hold its button and the iPad restarts into Linux,
with no computer and no cable. Rebooting Linux brings iOS back.

> **iOS 8.4.1 only.** The NAND install and the Cascadia app are checked on
> iOS 8.4.1 (12H321) only. Other iOS versions have not been tried, and most
> likely do not work anyway, so both refuse them. Fortunately an iPad on a
> jailbroken iOS 9 can go back to 8.4.1 with
> [Legacy iOS Kit](https://github.com/LukeZGD/Legacy-iOS-Kit) through kDFU:
> no microcontroller needed (the restore wipes the iPad). What other
> versions would take: [research/p105-nand-other-ios.md](research/p105-nand-other-ios.md).

What it needs: the jailbroken iOS 8.4.1 with OpenSSH (as for `--kdfu`), a
Mac or a Linux computer (Debian / Ubuntu, Arch or Fedora), and about half an
hour with a few reboots. From a release (the usual way) everything comes
ready-made: the kernel, the desktop root, the app and the volume tools; only
Apple's files come from your IPSW, the GPU's pack among them. Built from
source (`INSTALL_FROM=source`), a Mac with Xcode, `ldid` and `dpkg` builds
the two small iOS programs (the app and the volume helper) itself and
fetches BearSSL for the app; Linux, or a Mac without them, takes those two
from the release. iOS and its data stay, but the
partition table and iOS's flash translation layer are rewritten: back the
iPad up first. Every step that writes to the iPad says what it does and asks
first; stopped anywhere, `./cascadia mini1 install` carries on.

```bash
./cascadia mini1 uninstall        # the volume's space back to iOS, the app off
./cascadia mini1 nand-volume status   # the partition table and Data, from iOS
./cascadia mini1 nand-volume backup   # the Linux root to this computer (Linux up)
```

**Updates.** The app checks for a newer release when it opens. **Update
kernel** downloads the new kernel (about 28 MB, checked by its SHA-256),
puts this iPad's own layer back on it and makes it the one Linux starts
with; the one before is kept, and **Roll back** returns to it. The desktop
root on the volume is yours: an update leaves it as it is. The app follows the stable releases; installed with
`CHANNEL=experimental`, it follows the newer ones.

Speed: about 8 MB/s read and 8-10 MB/s write (the controller is driven by
the CPU, no DMA yet). The NAND driver is our own, written from a
specification; the PPN and FTL findings it builds on are crystal-lized's.

## Step by step: the image

The boot image is two halves: a kernel with its base system, the same for
everyone, and a small layer of this computer's own -- the firmware from your
IPSW, your ssh key, the iPad's host key, the NFS root's address --, which
`build` puts next to it (`build/overlay`, `scripts/assemble.py`).

```bash
./cascadia mini1 setup         # this computer: what the rest needs
./cascadia mini1 get           # the prebuilt kernel and desktop root (~390 MB)
./cascadia mini1 firmware      # Apple's files, from the IPSW (next section)
./cascadia mini1 build         # the bundle: the kernel + your layer, in seconds
```

**From source** instead of `get`: the kernel tree is the switch -- with one
here, `build` builds the kernel too.

```bash
./cascadia mini1 kernel        # shallow clone of Linux, pinned to v6.12
./cascadia mini1 rootfs        # Alpine armhf + the boot scripts + dropbear + mount.nfs
./cascadia mini1 build         # dtb + kernel + the bundle
```

`kernel` downloads a few hundred MB. That `build` takes about fifteen minutes
on a 2012 Core i3 and a few on an M-series Mac, and ends by checking that the
base it just embedded really contains stage 1, stage 2, the USB console and
the pinned address — a build that skips any of them fails here rather than on
the device. `./cascadia mini1 doctor` says what this machine is missing, at any
point.

Noise you can ignore on a first run: git warns that the annotated `v6.12` tag
"is not a commit", and docker may say the legacy builder is deprecated
(`pacman -S docker-buildx` silences that one).

## The boot chain

No Apple firmware ships with this repository. `./cascadia mini1 firmware` derives
iBSS and iBEC from a stock IPSW, which Apple still serves:

```bash
./cascadia mini1 firmware         # no IPSW yet: "Download it now? [Y/n]" -- Enter downloads it
```

It goes into the repository's top (about 1.4 GB; an interrupted download
resumes when you run it again). One you already have is found there or in
`devices/a5/` under its own name, or `IPSW=/path/to/it`. Both images are checked against reference hashes; they reproduce byte for
byte on macOS/arm64 and on Linux/x86_64.

## Into pwned DFU

Flashing needs nothing beyond pyusb and libusb, which `setup` puts here
(pyusb in `build/pylib`, no pip): `lib/appleusb.py` does the USB side (what
irecovery and primepwn did), and `--kdfu` is our own (`tools/kdfu.sh`). On
Linux, `setup` also adds the udev rule that gives your user the iPad's USB
device.

**With a Pi Pico.** Once: the firmware is LukeZGD's build of checkm8-a5,
[checkm8-pico.zip](https://github.com/LukeZGD/Legacy-iOS-Kit-Keys/releases/download/a/checkm8-pico.zip)
(from the [Legacy iOS Kit wiki](https://github.com/LukeZGD/Legacy-iOS-Kit/wiki/checkm8-a5)).
Hold the Pico's BOOTSEL button while plugging it into the computer, and copy
the **8942** UF2 (the iPad mini 1's chip) onto the `RPI-RP2` drive that
appears; its LED then blinks once a second, waiting for a device. Every boot:
the iPad in DFU, into the Pico (wired as the wiki shows), wait for the LED to say it is
done, then the iPad into this computer and `./cascadia mini1 flash`.

**From a jailbroken iOS** (`--kdfu`): OpenSSH from Cydia on the iPad, the
iPad booted into iOS and unlocked, on the cable. `flash --kdfu` logs in as
root (the password is asked once: Enter is "alpine", iOS's default; a key is
used if one gets in), runs kloader with
our iBSS, and waits for the iPad to come back in DFU: as soon as the screen
goes dark, press Power or Home once. kloader has no licence, so it
is not in this repository: it is fetched once, from a pinned commit, and
checked by hash. Over Wi-Fi instead of the cable: `IOS_HOST=<the iPad's IP>`.

## Touch

Works out of the box. The digitizer's firmware is Apple's, so it does not ship
here: `./cascadia mini1 firmware` takes it out of the same IPSW, with the boot chain
(`build/firmware/P105.mtprops`, checked against the copy iOS itself has).

The other thing touch needs is the panel's calibration, and that one is
different on every iPad — iBoot copies it out of syscfg at boot. The image
carries a default, `initramfs/lib/firmware/mtcal.bin`, from the iPad this port
was brought up on. On any other iPad it has not been tried yet: expect touch to
work, possibly a little less precisely than it could.

**Optional:** your own panel's calibration. With the iPad booted into its
jailbroken iOS, OpenSSH installed, on the cable:

```bash
./cascadia mini1 mtcal            # iOS's root password once (Enter = "alpine")
./cascadia mini1 build            # lays it over the default
```

That is the same iOS `--kdfu` starts from, so it fits right before a flash. It
lands in `build/keep/lib/firmware/`, which no rebuild deletes. The helper that
runs on the iPad, `tools/mtdump/prebuilt/mtcal`, is kept built in the tree
because only a Mac can build it (`tools/mtdump/build.sh`, Xcode); its source is
`tools/mtdump/mtcal.c`.

## Flash, and the first shell

```bash
cd Project-Cascadia
./cascadia mini1 flash            # pwned by the Pi Pico, now on this computer
./cascadia mini1 flash --kdfu     # from a jailbroken iOS, no extra hardware
./cascadia mini1 ssh              # = ssh root@10.55.0.2, with ~/.ssh/cascadia
```

`sudo` is asked for once: for the address this host puts on its end of the
link. The USB side runs as you.

The order matters and is not decoration: our patched iBSS is started first
(on the Pico-pwned iPad, or by kloader), that iBSS accepts the unsigned iBEC,
and the iBEC's auto-go hook fires when the bundle upload ends and runs the
loader — which is why the loader goes last and why nothing here sends `go`.

`flash` finishes by giving this machine `10.55.0.1` on the gadget's network
interface and waiting for the device to answer. That has to happen on every
boot — the interface is created when the device enumerates and destroyed when
it goes away, twice per boot — and without it `ssh` does not fail, it hangs.
`./cascadia mini1 link` is the same step on its own.

There are two consoles besides ssh, and both are useful when ssh is not:

- **the glass**: a shell on the framebuffer, with an on-screen keyboard
  (`fbkeyboard`) under it from boot. While the soft keyboard lacks dedicated arrow
  key buttons, `fbkeyboard` maps the terminal area above the keyboard into a
  **3×3 touch navigation grid**:
  - **Top Center**: Up arrow (`↑`) — previous command in shell history
  - **Bottom Center** (just above keyboard): Down arrow (`↓`) — next command
  - **Middle Left**: Left arrow (`←`) — move cursor backward
  - **Middle Right**: Right arrow (`→`) — move cursor forward
  - **Exact Center**: Enter (`↵`)
  - **Corners**: Home (top-left), PageUp (top-right), End (bottom-left), PageDown (bottom-right)
  *(Standard terminal Readline shortcuts like `Ctrl+P`/`Ctrl+N` and `Ctrl+B`/`Ctrl+F` also work).*
- **the cable**: CDC ACM, no credentials at all —
  `screen /dev/cu.usbmodem* 115200` on macOS, `sudo picocom -b 115200
  /dev/ttyACM0` on Linux (picocom exits with `C-a C-x`), then Enter: the
  console stays silent until it gets one.  On a root from RAM
  or NFS.  A root installed on the NAND (ext4 or UBI) keeps it off, because
  whatever the iPad is plugged into would have root through it:
  `p105.acm_console=on` on the kernel command line turns it on for one boot,
  `touch /etc/cascadia/acm-console` for every boot of that root
  (`p105.acm_console=off` turns it off anywhere).

## What you get

Linux 6.12 booting to an interactive shell in about five seconds, with
interrupts, a working tick and correct wall-clock time; a framebuffer console;
CDC ACM and CDC ECM over the Lightning cable; ssh; `apk`, the whole Alpine
repository, over that link; `/bin/peek` for poking at MMIO; and multitouch,
brought up the way iOS brings it up, as an evdev device; both CPU cores and the
L2 cache; Wi-Fi (below); and iOS's own files, read-only (below).

The root filesystem is the initramfs, in RAM, so anything installed with `apk`
is gone on the next boot. `./cascadia mini1 nfs on` moves the root onto the host's
disk over the same cable, which fixes both that and the 512 MB ceiling (then
`./cascadia mini1 build` and a flash: the root's address goes in the image).
`./cascadia mini1 net on` shares the host's internet with the device. On macOS they
drive nfsd and pf; on Linux, nfs-utils and iptables (nftables without it), from
`tools/linux-*.sh`. The export is `~/cascadia-root` on the Mac and
`/srv/cascadia-root` on Linux; `DST=` moves it.

Or the root lives on the iPad's own NAND, beside iOS: that is the NAND
install ([above](#linux-on-the-ipad-itself-nand)), and the README's *Where
Linux keeps its files* says how it shares the flash with iOS.

## Wi-Fi

The Wi-Fi chip's firmware comes out of your IPSW with the boot chain
(`./cascadia mini1 firmware`); `./cascadia mini1 build` says `ok: Wi-Fi firmware from the
IPSW` when it found it. On the iPad:

```sh
wifi                          # where things stand, and what to type next
wifi scan
wifi connect "Home" secret    # leave the password out for an open network
wifi auto on                  # join the remembered networks at every boot
wifi forget "Home"
```

`iw` and `wpa_supplicant` are in the image, so Wi-Fi works from a RAM boot,
with no cable network at all. Networks are remembered in `/etc/wifi/networks/`, a WPA password only
as its PSK -- on the NAND or NFS root for good, in a RAM boot until the next reboot. Once Wi-Fi is up, ssh works over it too, at the
address `wifi` prints.

Linux starts with the image build date and tries to set the clock over
Wi-Fi or shared USB internet for about ten minutes. A Wi-Fi lease or renewal
can also set it later. A recent successful sync suppresses duplicate queries
for five minutes. These checks run in the background. If HTTPS certificates
appear invalid after an offline boot, check the date and internet access.

- WPA2 and open networks work on 2.4 and 5 GHz, DHCP and all.
- The MAC address is not the iPad's own (Linux cannot read it from iOS's
  syscfg): it is `02:10:5a:05:00:03` unless you build the firmware with
  another one — `WIFI_MAC=xx:xx:xx:xx:xx:xx ./cascadia mini1 firmware`, then
  `./cascadia mini1 build`.

## Bluetooth

The chip's Bluetooth firmware comes out of your IPSW too (`./cascadia
firmware`, `ok: Bluetooth firmware from the IPSW`). On the iPad:

```sh
bluetooth                     # where things stand, and what to type next
bluetooth scan
bluetooth pair "TH40"         # use a unique part of the name with the device in pairing mode
bluetooth auto on             # start at boot, so paired devices reconnect
bluetooth forget "TH40"
```

A name can match any part of the device name, ignoring case. Quote names
that contain spaces. If several devices match, use the full address shown
by `bluetooth scan` for pairing, connecting, disconnecting or forgetting.

A keyboard or a mouse pairs without a code, connects, and types into the
console (and into X). If a device insists on a code, `bluetooth pair NAME
code` prints one to type on it. After `bluetooth off` or a reboot, a paired
keyboard comes back when a key is pressed. Pairings are kept on the NAND or NFS root;
in a RAM boot they last until the next reboot. The address is
`02:10:5A:05:00:04`; `local-bd-address` in the dts sets another.

## iOS's files

```sh
ios mount     # iOS's System partition, read-only, on /mnt/ios
ios umount
```

With the root on the NAND, `ios mount` goes through the kernel's FTL driver
and takes a second. Over NFS or from RAM, `iosnand` reads the NAND itself
and follows iOS's FTL to its partitions,
without writing a byte. The very first `ios mount` reads every page once —
about 12 minutes — and keeps a map in `/var/lib/iosnand` (on the NFS root);
after that it takes a second, or twenty after iOS has been running. Only
System mounts: iOS's Data partition (apps, photos) is encrypted file by file.

## A desktop

The desktop is Wayland: **labwc**, a stacking compositor drawing with the GPU
straight onto KMS, with a panel (waybar: the apps, the open windows, the
keyboard, the rotation lock, Wi-Fi, Bluetooth, battery, clock), an
on-screen keyboard (wvkbd), the apps' list (fuzzel) and a field of stars
behind. It starts by itself at the end of every boot; when its session ends
the text console is back, with fbkeyboard. X programs still run in it
(Xwayland, started when the first one connects).

```sh
desktop                # the desktop (labwc), from the glass shell or ssh
desktop auto off       # the text console only at boot (desktop auto on: back)
```

It comes as a whole root -- labwc and its pieces, Mesa, SuperTux,
screenpad, task-killer, autorotate --, the
one `get` downloads; a new NFS export starts from it, and gets the GPU's
pack from your IPSW:

```bash
./cascadia mini1 nfs on           # a NEW root, from the desktop root
./cascadia mini1 build && ./cascadia mini1 flash --kdfu      # (or flash, with the Pico)
```

An existing `~/cascadia-root` is never overwritten: it is the iPad's live
disk (`FORCE_SYNC=1 ./cascadia mini1 nfs on` reseeds it, deleting what is
there). Onto a root from before the Wayland desktop, over ssh (the
iPad on the internet: `./cascadia mini1 net on`):

```bash
ssh root@10.55.0.2 sh -s < tools/desktop/labwc/labwc-setup.sh
sh tools/desktop/labwc/build.sh install
sh tools/desktop/install.sh
sh tools/task-killer/build.sh install
```

To build the desktop root yourself instead, `./cascadia mini1 desktop-root`
(into `build/desktop-root.tar`, which `nfs on` then prefers). It is long the
first time -- a few hundred packages under ARM emulation, and Mesa and
SuperTux build for the better part of an hour each on a Mac, hours on an
older PC -- and later runs reuse what is built (`FRESH=1` starts the root
again from the current image).

- **Touch.** The programs get touches as touches: GTK scrolls with a swipe and
  opens a menu on a long press. The title bars and the background take a tap
  as a click; a tap on the background opens the desktop's menu (Apps, Wi-Fi,
  Bluetooth, Terminal, Files, Log out). To turn off the iPad, tap **Shut Down…**
  in that menu, then **Shut Down** to confirm. **Cancel** keeps the desktop open.
- **Keyboard.** The panel's keyboard button shows and hides wvkbd; it comes up
  by itself for a Wi-Fi password.
- **Wi-Fi and Bluetooth.** Their panel icons open menus: the networks in range
  (a password asked only the first time), Bluetooth on and off, the paired
  devices, new ones looked for and paired.
- **Turning.** The screen turns with the iPad, the touch with it
  (`autorotate`); the panel's lock button, or Home held (0.8 s), keeps it
  as it is. `rotate [normal|left|inverted|right]` turns it by hand.
- **A way out.** Home pressed three times: the next section.
- **Speed.** ~6 s from the boot's end to the panel (8 s with nothing cached),
  76-106 MB of memory in use, SuperTux ~53 frames/s. The display shows the
  desktop's frames straight from the GPU's buffers, no copy, in step with
  its refresh: labwc takes ~4% of the CPU with an animation running.

## A way out: task-killer

A game in fullscreen that hangs, a program with no close button, a desktop
that stopped answering the glass -- **you do not need a computer or a
reboot to get out of it.** Press **Home three times**, each press within
0.8 s of the one before (a longer pause starts the count again; Home held
0.8 s is still the rotation lock). A window comes up over whatever is on the
screen -- the desktop, a game with screenpad's controls, a program alone on
the screen, hung or not -- turned the way the screen is, and takes the
touches while it is open:

- **Continue** (after a 5-second countdown) kills every process but the
  basic ones and leaves you at the text console with its on-screen keyboard.
  What stays: the console, ssh, Wi-Fi, Bluetooth, the buttons, touch. Type
  `desktop` there to get the desktop back. The tick **"Don't use the safety
  countdown next time"** drops the countdown for good (untick it to have it
  again).
- **Manual kill** lists the other processes, the largest first: tick the ones
  to kill (the list scrolls with a finger), then **Kill**; **Back** returns.
  The desktop keeps running if you leave it out.
- **Cancel** closes the window and changes nothing.

From ssh, `task-killer --list` shows what Continue would kill. It is
`/usr/local/bin/task-killer`, started at boot; its log is
`/tmp/task-killer.log` (`TK_DEBUG=1` logs every touch it sees); Home's
presses are counted by `p105-keys`, which has the buttons. screenpad's
controls step aside while the window is open and come back after Cancel.

## Touch controls for games

`screenpad` puts a game controller on the glass, over whatever runs (a
fullscreen game included): buttons, d-pads and sticks, semi-transparent,
from a preset you make on the iPad. It is in the desktop root (its GPU
driver blends the controls into each frame). On the iPad, held landscape: **SuperTux (on-screen controls)** in the
apps' list, or from a terminal:

```sh
screenpad supertux -- supertux2
```

SuperTux runs steadier with SDL drawing it: in SuperTux's own options,
choose SDL as the video system instead of OpenGL (it keeps the choice).

The d-pad moves, **Jump** is Space, **Run** is Ctrl and **Menu** is Esc. A
finger that lands anywhere else is an ordinary touch. `screenpad gamepad`
is an Xbox-style pad (a stick, a d-pad, ABXY, shoulders, Back and Start),
which games see as a real one. `screenpad -l` lists the presets.

**screenpad** in the apps' list (`screenpad-editor`) has two parts, a switch
at the top between them.

**Launch** -- an app with a preset's controls: choose the app (the apps'
list, as the desktop shows it) and the preset, then **▶ Launch**; the window
goes and the app starts with the controls, which go with it. **Add to apps**
leaves the pair in the apps' list as an entry of its own ("SuperTux 2
(gamepad controls)"), and the list below, **In the apps' list**, has every
such entry with **Remove** (the SuperTux one that came installed is hidden,
not deleted). The last pair chosen is kept for next time.

**Edit presets** -- your own controls: add buttons, d-pads and sticks, drag
them into place (the blue handle resizes), and choose each one's shape,
label, colour, opacity and what it does: a key or a gamepad button.
**▶ Try it** runs the preset over the screen with a Stop button above it;
**Save** keeps it as `screenpad NAME`. A landscape preset shows only while
the iPad is held landscape. Saved under the name **SuperTux**, your copy
(`~/.config/screenpad/supertux.json`) comes before the one that came with
screenpad, and the SuperTux entry uses it; delete that file to have the
original back.

From a terminal, any preset with any game: the preset's name, `--`, then
the game's command:

```sh
screenpad my-preset -- supertux2
```

While task-killer's window is open (Home three times) the controls step
aside, and come back after Cancel.

## The GPU demo

Tux going round on the screen, drawn by the GPU through OpenGL ES -- his
light baked in Blender, the logo over his head glowing -- at about 58 frames
a second, fullscreen. The model is teutekeune's. It is in the desktop root:
on the iPad's console (not under X),

```sh
tux-gpudemo
```

and the **EXIT** button in the top right corner ends it. The same Mesa is
every program's OpenGL there (the desktop, SuperTux). [GPU.md](GPU.md) has the
details, how it works, and how to rebuild Mesa or the GPU's pack onto a
running iPad while working on the driver (`./cascadia mini1 dev mesa`, `dev
gpu`).

## When it goes wrong

| What you see | What it is |
|---|---|
| A program fills the screen and will not go away (a game hung, no close button, the desktop not answering) | Press Home three times, quickly: [task-killer](#a-way-out-task-killer)'s window kills it, or everything but the basic system; then `desktop`. |
| `ssh` says `Permission denied (publickey)` | The image does not carry the key ssh offered — `ssh -v` shows which one that was, and `dmesg` on the ACM console shows dropbear's side. `./cascadia mini1 build` adds the building machine's key every time; from any other machine, `PUBKEY=that.pub ./cascadia mini1 build`, or append the key to `/root/.ssh/authorized_keys` on the ACM console for this boot (a RAM or NFS root; on a NAND root, from the shell on the glass). |
| `ssh` asks for a **passphrase** and then gives up | That is your own key on this host, not the device: ssh could not decrypt it, so it never offered it. `ssh-add ~/.ssh/id_ed25519` once, or keep a passphrase-less `~/.ssh/cascadia` (`./cascadia mini1 setup` makes one). Nothing is wrong with the image — rebuilding will not help. |
| `ssh` hangs, no error | This host has no address on the link. `./cascadia mini1 link`. |
| `ssh` hangs, but `ping 10.55.0.2` answers and the glass says `nfs: server ... not responding, still trying` | The NFS root lost its server, and a hard-mounted root blocks everything that touches it until the server returns — the kernel is fine, the cursor still blinks, and the console over the cable still works (it runs from RAM). This is the host's side, not the iPad's: seen with macOS's nfsd and on an Ubuntu host, never on the Arch one. On a NetworkManager host it was NM taking 10.55.0.1 off the link; `./cascadia mini1 link` (and so `flash`) now gives NM a profile that keeps it. Otherwise only a reboot gets out of it today; `./cascadia mini1 nfs off` and a rebuild boot from RAM instead. |
| `ssh` hangs, `ping` does not answer, the console over the cable says nothing, but the glass's cursor blinks and it shows `task ... blocked for more than ... seconds` in `nfs_...` | The gadget stopped sending to the host; the kernel is fine and the NFS root waits for it. Seen after the link was down for minutes (the Mac asleep, or `ip link set usb0 down` and the serial console reopened meanwhile) on any kernel, and on its own after boot with the fast DMA bursts of 2026-10-24 (reverted). Only a reboot gets out of it today; before rebooting, a photo of the glass is what tells it apart. |
| `REMOTE HOST IDENTIFICATION HAS CHANGED` | The device's host key changed (a new `build/keep`, another computer). `./cascadia mini1 build` makes it once and prints its fingerprint; `./cascadia mini1 ssh` keeps its own known_hosts in `build/` and accepts a new one. For plain ssh: `ssh-keygen -R 10.55.0.2`, then compare the fingerprint ssh shows with the build's. |
| `flash`: "the device is in DFU but not pwned" | The Pico's checkm8 did not land (or the iPad went into DFU again afterwards). DFU again, through the Pico, back to this computer. |
| `flash`: "no permission for the device" | Linux without a udev rule for Apple's devices; the message has the rule to add. |
| kDFU: "no ssh to iOS" | The iPad is not in iOS, is locked, or has no OpenSSH (Cydia). Over Wi-Fi: `IOS_HOST=<its IP> ./cascadia mini1 flash --kdfu`. |
| kDFU: the iPad goes dark but never comes back | Unplug and replug the cable, or press Home; it waits 90 s. Then `./cascadia mini1 flash --skip-pwn --ibec build/firmware/iBEC.patched.autogo.plain.dfu`. |
| kDFU: the iBEC uploads to 100%, then the device looks switched off | An encrypted iBEC. After iOS has booted the AES GID key is gone, so the KBAG decrypts to nothing. `--kdfu` picks the plaintext image by itself unless `--ibec` or `--known-good` pinned one. |
| `no iBoot32Patcher ... rebuild the image` | The build image predates a change to the Dockerfile. `./cascadia mini1 image` (and `./cascadia mini1 firmware` now does this itself). |
| `mount.nfs` reports `Failed to find 'tcp' protocol` (or `Protocol not supported`) and `/etc/netconfig` is missing | Rebuild with the current base-package list, which includes `libtirpc-conf`. To repair a running image with package access, use `apk add libtirpc-conf`. The binary and its shared libraries alone are insufficient. |
| The device boots, but from RAM when you expected NFS (`mount ... failed: Host is unreachable`) | This computer's address on the link arrived after stage 1 had given up (~30 s). `flash` asks for sudo before the boot now, so the address is set in time; check `./cascadia mini1 nfs status`, then flash again. |
| The UART log stops mid-boot | Normal. It truncates late in boot; the framebuffer and `dmesg` over ssh have the rest. |

`docs/CASCADIA-CHEATSHEET.md` is the full reference: every address, every
driver, and the log of what was tried and what it did.
