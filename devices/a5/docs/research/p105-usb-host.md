# P105 USB host mode — the Lightning port as a host, and what it costs in power

The iPad mini's Lightning port has been the gadget since the first boot: the
ACM console and the ECM network over the cable.  With the root on the NAND and
the network on Wi-Fi the cable is no longer needed once Linux is up, and the
same port can be the host instead: a USB-serial adapter, a keyboard, a disk.

## The host is EHCI, not dwc2

The obvious route did not work.  The gadget's controller is dwc2 (GHWCFG2 says
a full HNP/SRP OTG core with 14 host channels), and a kernel built dual-role
with dwc2 bound as the host (dr_mode host, 2026-11-29) registers its root hub,
but the core refuses the host side: every access to a host register raises
*Mode Mismatch* (some 870 in a second), HPRT0 and HCFG read back 0 and keep
nothing written, and port power never comes on.  GINTSTS says host mode all
the while.

iOS never uses dwc2 as a host either.  Its only dwc2 class is
`AppleSynopsysOTGDevice`; the host on the Lightning port is EHCI's port 1,
which the ADT lists next to the Wi-Fi chip's HSIC port 3:

| ADT node | port | port-type | port-current-limit | clock-mask |
|---|---|---|---|---|
| usb-ehci-port1 | 1 | 2 | 0x32 | 0x30002 |
| usb-ehci/wlan | 3 | 3 (HSIC) | 0xfa | 0x30012 |
| usb-ohci0-port1 | 1 | 2 | 0x32 | 0x30006 |

(OHCI0 is EHCI's companion: full- and low-speed devices, USB-serial chips
among them, are handed to it.  dwc2 is `usb-device`, clock-mask 0x30011.)

### USB_CTL bit 0

`AppleS5L8930XUSBArbitrator` (com.apple.driver.AppleS5L8930XUSB, 12H321, loaded
at 0x80b38000) maps usb-complex's first register, USB_CTL (0x3f108000), and
switches the OTG PHY between the two.  `handleUSBCableTypeChange`
(0x80b3a0d0) takes a mask for the new cable type (a virtual call), compares its
bit 2 with USB_CTL bit 0, and when they differ powers the clients down, writes

    USB_CTL = (USB_CTL & ~1) | host       ; 0x80b3a238..0x80b3a24c

and powers them up again.  `enableDeviceClock` (0x80b3a334) uses the other
bits: 0x40, 0x20 and 0x10 are cleared while a client of the matching group
(clock-mask bits 0x10000, 0x20000, 0x40000) is active and set again when the
last one goes (automatic PLL shutdown, primary and secondary clock gating; the
log strings say so), and 0x80 is set or cleared by a separate method (the OTG
PHY's own bit, as phy-apple-s5l-usb.c already noted).

Under Linux USB_CTL reads 0x80000084: bit 2 (HSIC, set by the PHY driver),
bit 7, and bit 31.  Setting bit 0 with dwc2 unbound, from a test module, goes
through cleanly (0x80000085), Wi-Fi on EHCI port 3 carries on, and clearing it
and binding dwc2 again gives the gadget back.

### In the kernel

- `phy-apple-s5l-usb`: `otg_role` on the PHY device
  (`/sys/bus/platform/devices/36000000.phy/otg_role`), `host` or `device`.
  It writes USB_CTL bit 0, the role's PHY tuning (`apple,tune-host` /
  `apple,tune-device` in the device tree: the ADT's uotgtune1/2, 0x54f/0x6df3
  for the host, 0x549/0x2ff3 for the device, which iBoot leaves) and pulses the
  PHY reset.
- OHCI0 (`usb@6500000`) is enabled on a PHY output of its own (`<&otgphy 2>`),
  which only switches the controllers' PMGR states on.  On the host PHY with
  EHCI it kept that PHY powered: `wifi reset` powers the Wi-Fi chip off by
  unbinding EHCI, and with OHCI0 still holding the PHY the chip's REG_ON never
  dropped -- a boot from the app whose chip did not come up stayed without
  Wi-Fi.
- dwc2 stays peripheral-only, exactly as before.
- Kernel config: CDC ACM, the common USB-serial drivers (CH341,
  FTDI, CP210x, PL2303), USB mass storage with SCSI and sd, OHCI's platform
  driver.

On the iPad, `usb-host on` / `off` / `status` (`/usr/bin/usb-host`, copied
onto every root at boot).  `on` lets go of `/dev/ttyGS0` (dwc2 cannot unbind
while the ACM console's getty holds it: `gserial_free_port` waits forever),
unbinds dwc2 and writes `host`.  `off` writes `device`, binds dwc2, puts
10.55.0.2 on the new `usb0` and restarts the ACM console's respawn loop if it
gave up.  `touch /etc/usb-host/auto` makes stage 2 run `usb-host on` at boot.

## Power

### The iPad does not power the port

Lightning's power pin is an input.  What a Lightning host gives an accessory
is accessory power on an ACC pin, which the ADT describes under `dock`:
`function-acc_pwr` = PMU (`pmuL`) output 5, `function-acc_sw_en` = SoC GPIO
(bank 0x10, pin 4), `function-acc_sleep_pwr` = PMU output 0x16.  Tristar
(`tristar,ths7383` / `cbtl1608`, i2c-0 0x1a) routes it; iOS's
`AppleTriStarBuiltIn` (class `AppleTHS7383`) reads the plug's digital ID
(`readIDResponse`, "timeout waiting for digital ID") and knows
`acc_pwr-current-limit`, `downstream-vbus`, `ignore-vbus`.  Apple's camera
adapters run the USB device's 5 V off that.  The same holds for every
Lightning iPad, the iPad 7 included.

With a plain Lightning–USB-A cable the device on the far end therefore has to
be powered by something else.

### OTG adapters need Tristar

A Lightning-male to USB-A-female adapter is a camera-adapter type accessory:
under iOS the host reads its ID, switches accessory power on, and the adapter
makes the 5 V for its USB-A socket itself (an iPhone put 5 V on the socket at
once).  5 V put on that socket from outside lands on the adapter's own boost
output and never reaches the iPad's power pin.  Under Linux, with no Tristar
driver, nothing reads the adapter's ID: no accessory power, and no device
shows up on the port either.  Such adapters wait for a Tristar driver.

A plain Lightning–USB-A cable (male A, a charging cable) needs none: put in
under Linux with its USB end in a charger, the PMU saw VBUS at once (0x0a
0x6f) and the battery charged at +557 mA with the port the host.  Its VBUS
wire is the iPad's charger input, its data pair the port's.

### 5 V on VBUS charges the iPad, as a host too

VBUS of the cable goes to the PMU's charger input whatever the port's role.
With the port the host and the USB end in a Mac, the battery went on charging
(+192..+241 mA, input limit 0x3d = 0x48, 1000 mA).  So a 5 V supply spliced
into the USB cable's VBUS (and GND) powers the device's USB side and charges
the iPad at the same time.  `apple-pmu-charger` takes 1000 mA from it by
default; more by hand (`max_input_ma`, `input_current_limit`, up to 2100).

How much gets through such a splice is a question of its wires: the input
takes what it can while holding its voltage up, and a thin, crimped splice
let some 300-500 mA through where an intact cable from the same supply gave
about 1080 mA (PMU status 0x0a without its VBUS-valid bit 0x40, and
`apple-pmu-charger` logging a sag).  Solder it, GND as much as VBUS, with short
thick wires, at 5.1-5.2 V if the supply can be set.  The role switch itself
costs nothing: from a Mac the input was about 760 mA with the port the gadget
and about 770 mA with it the host.

### Drain

Measured on the battery gauge (`tools/usbhost/drain-log.sh`, 31 samples over
5 minutes each), NAND root, Wi-Fi joined, labwc running, nothing on VBUS
(gadget or host makes no difference: −527 / −542 mA at backlight 1626); full
charge 3633 mAh (this battery's `charge_full`):

| backlight | mean | a full battery lasts |
|---|---|---|
| 1626 of 2047 | −527 mA | 6 h 53 min |
| off | −396 mA | 9 h 07 min |

A USB-serial link busy at 142 lines a second costs 5-7 mA on top.

### What limits it

- A device on the port needs its 5 V from outside: its own supply, or 5 V on
  the cable's VBUS, which charges the iPad as well -- with it the iPad runs
  indefinitely, how fast it charges being the splice's resistance.
- A plain Lightning–USB-A cable may be put in under Linux.  An OTG adapter, a
  camera adapter and anything else that identifies itself to Tristar wait for
  a Tristar driver: reading the plug's ID, accessory power (`dock`
  `function-acc_pwr`, PMU output 5, and `function-acc_sw_en`), the ACC switch
  and the data routing -- `AppleTHS7383` in iOS's AppleTriStar kext is the
  reference.
