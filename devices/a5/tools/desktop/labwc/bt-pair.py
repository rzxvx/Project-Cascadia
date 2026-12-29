#!/usr/bin/python3 -I
"""Touch pairing for one device. --discover prints its address on success only."""
import re
import signal
import subprocess
import sys

from gi.repository import Gio, GLib

PATH = "/org/cascadia/Pair"
ADAPTER = "/org/bluez/hci0"
ADDRESS = re.compile(r"([0-9A-F]{2}:){5}[0-9A-F]{2}")
DEVICE = "org.bluez.Device1"
MANAGER = "org.bluez.AgentManager1"
AGENT = Gio.DBusNodeInfo.new_for_xml("""
<node><interface name="org.bluez.Agent1">
  <method name="Release"/>
  <method name="Cancel"/>
  <method name="DisplayPinCode"><arg type="o"/><arg type="s"/></method>
  <method name="DisplayPasskey"><arg type="o"/><arg type="u"/><arg type="q"/></method>
  <method name="RequestPinCode"><arg type="o"/><arg type="s" direction="out"/></method>
  <method name="RequestPasskey"><arg type="o"/><arg type="u" direction="out"/></method>
  <method name="RequestConfirmation"><arg type="o"/><arg type="u"/></method>
  <method name="RequestAuthorization"><arg type="o"/></method>
  <method name="AuthorizeService"><arg type="o"/><arg type="s"/></method>
</interface></node>
""")
NONE = Gio.DBusCallFlags.NONE


def bluez_owner(bus):
    return bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                         "org.freedesktop.DBus", "GetNameOwner",
                         GLib.Variant("(s)", ("org.bluez",)), None,
                         NONE, 3000, None).unpack()[0]


def device_path(address):
    return ADAPTER + "/dev_" + address.replace(":", "_")


def candidates(bus, owner):
    objects, = bus.call_sync(owner, "/", "org.freedesktop.DBus.ObjectManager",
                             "GetManagedObjects", None, None, NONE, 5000, None).unpack()
    if not objects.get(ADAPTER, {}).get("org.bluez.Adapter1", {}).get("Discovering"):
        return None
    devices = {}
    for path, interfaces in objects.items():
        props = interfaces.get(DEVICE, {})
        address = props.get("Address", "")
        if (props.get("Adapter") != ADAPTER or not ADDRESS.fullmatch(address)
                or path != device_path(address) or props.get("Paired") is not False
                or props.get("Blocked") or props.get("Bonded")):
            continue
        # One row per address, even if a nearby device advertises line breaks.
        name = props.get("Alias") or props.get("Name", "")
        name = "".join(c if c.isprintable() else " " for c in name).strip()
        if name in (address, address.replace(":", "-")):
            name = ""
        # Put recognizable accessories above anonymous advertisements on the
        # small display. Icon is a hint from BlueZ, never a pairing decision.
        accessory = props.get("Icon", "").startswith(("input-", "audio-"))
        rank = 0 if accessory else 1 if name else 2
        devices[address] = (rank, name or "(no name)")
    return devices


def menu(prompt, rows, seconds):
    return subprocess.run(["fuzzel", "--dmenu", "--only-match", "--minimal-lines", "--lines", "10",
                           "--width", "36", "--prompt", prompt + "  "], input=rows,
                          encoding="utf-8", stdout=subprocess.PIPE, timeout=seconds)


def discover(bus):
    owner = bluez_owner(bus)

    def control(method):
        bus.call_sync(owner, ADAPTER, "org.bluez.Adapter1", method, None, None, NONE, 5000, None)

    control("StartDiscovery")
    try:
        # On P105, ~6 s of LE can precede a 5.12 s Classic inquiry (#161).
        # Start timing after BlueZ accepts the request. A tap cancels early.
        try:
            menu("Looking for devices (14 s)…", "Cancel\n", 14)
            return 2
        except subprocess.TimeoutExpired:
            pass
        devices = candidates(bus, owner)
        if devices is None:
            return 6
        if not devices:
            return 5
        addresses = sorted(devices, key=lambda a: (devices[a][0], devices[a][1].casefold(), a))
        # Fuzzel can skip a row it can't decode. Match the exact returned
        # line, never a display position, a typed prefix or an alias alone.
        rows = {f"{a}  {devices[a][1]}\n": a for a in addresses}
        try:
            choice = menu("Bluetooth", "".join(rows), 30)
        except subprocess.TimeoutExpired:
            return 2
        address = rows.get(choice.stdout)
        if choice.returncode or not address:
            return 2
        # Keep this client's session across selection and confirmation. BlueZ
        # suspends discovery for Classic bonding. Don't stop other clients.
        status = pair(address, bus, owner, devices[address][1])
        if status == 0:
            print(address)
        return status
    finally:
        try:
            control("StopDiscovery")
        except GLib.Error:
            pass  # Disconnecting also releases this client's session.


class Pairing:
    def __init__(self, bus, address, show, done, owner=None):
        self.bus, self.show, self.done = bus, show, done
        self.path = device_path(address)
        self.owner = owner or bluez_owner(bus)
        self.pending = None
        self.finished = False

    def call(self, path, interface, method, args=None):
        self.bus.call_sync(self.owner, path, interface, method, args, None, NONE, 3000, None)

    def run(self):
        obj = self.bus.register_object(PATH, AGENT.interfaces[0], self.request)
        try:
            self.call("/org/bluez", MANAGER, "RegisterAgent",
                      GLib.Variant("(os)", (PATH, "KeyboardDisplay")))
            self.show("Pairing…")
            self.bus.call(self.owner, self.path, DEVICE, "Pair", None, None, NONE,
                          60000, None, self.paired)
            self.loop = GLib.MainLoop()
            self.loop.run()
        finally:
            self.bus.unregister_object(obj)
            # Leaving the bus also removes this per-process registration.
            try:
                self.call("/org/bluez", MANAGER, "UnregisterAgent", GLib.Variant("(o)", (PATH,)))
            except GLib.Error:
                pass
        return self.status

    def clear(self):
        if self.pending:
            self.pending[1].return_dbus_error("org.bluez.Error.Canceled", "Cancelled")
            self.pending = None
        self.show("Pairing…")

    def finish(self, status):
        if self.finished:
            return
        self.finished = True
        self.clear()
        self.done()
        # Don't cancel a separate operation if Pair reports InProgress.
        # User cancellation (2) and a local timeout waiting for Pair (3)
        # can leave a pending request. A later trust error (4) cannot.
        if status in (2, 3):
            try:
                self.call(self.path, DEVICE, "CancelPairing")
            except GLib.Error:
                pass
        self.status = status
        self.loop.quit()

    def paired(self, bus, result):
        if self.finished:
            return
        try:
            bus.call_finish(result)
        except GLib.Error as error:
            timed_out = error.matches(Gio.io_error_quark(), Gio.IOErrorEnum.TIMED_OUT)
            self.finish(3 if timed_out else 1)
            return
        try:
            self.call(self.path, "org.freedesktop.DBus.Properties", "Set",
                      GLib.Variant("(ssv)", (DEVICE, "Trusted", GLib.Variant("b", True))))
        except GLib.Error:
            self.finish(4)
            return
        self.finish(0)

    def request(self, bus, sender, path, iface, method, params, reply):
        args = params.unpack()
        if self.finished or sender != self.owner or (args and args[0] != self.path):
            reply.return_dbus_error("org.bluez.Error.Rejected", "Unexpected device")
            return
        if method == "Cancel":
            # BlueZ can clear the displayed code before Pair completes.
            self.clear()
        elif method == "Release":
            reply.return_value(None)
            self.finish(1)
            return
        elif self.pending:
            reply.return_dbus_error("org.bluez.Error.Rejected", "Request in progress")
            return
        elif method in ("DisplayPasskey", "DisplayPinCode"):
            code = f"{args[1]:06d}" if method == "DisplayPasskey" else args[1]
            self.show("Type on the keyboard, then press Enter", code)
        else:
            self.pending = (method, reply)
            if method == "RequestConfirmation":
                self.show("Do both codes match?", f"{args[1]:06d}", "Codes Match")
            elif method == "RequestAuthorization":
                self.show("Allow pairing with this device?", "", "Pair")
            elif method == "AuthorizeService":
                self.show("Allow this service?", args[1], "Allow")
            elif method in ("RequestPasskey", "RequestPinCode"):
                self.show("Enter the device's code", "", "Submit", True)
            else:
                self.clear()
            return
        reply.return_value(None)

    def accept(self, text):
        if not self.pending:
            return
        method, reply = self.pending
        value = None
        if method == "RequestPasskey":
            if not re.fullmatch("[0-9]{1,6}", text):
                self.show("Enter 1 to 6 digits", "", "Submit", True)
                return
            value = GLib.Variant("(u)", (int(text),))
        elif method == "RequestPinCode":
            if not re.fullmatch("[a-zA-Z0-9]{1,16}", text):
                self.show("Enter 1 to 16 letters or digits", "", "Submit", True)
                return
            value = GLib.Variant("(s)", (text,))
        self.pending = None
        reply.return_value(value)
        self.clear()


def pair(address, bus=None, owner=None, name=None):
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk, Pango

    dialog = Gtk.Dialog(title="Bluetooth")
    dialog.set_border_width(16)
    body = dialog.get_content_area()
    body.set_spacing(12)
    if name:
        # Keep the selected name as plain text. Give the full address its
        # own line so even a long name cannot hide it on the small panel.
        label = Gtk.Label(label=name)
        label.set_max_width_chars(28)
        label.set_ellipsize(Pango.EllipsizeMode.END)
        body.add(label)
    body.add(Gtk.Label(label=address))
    message, code, entry = Gtk.Label(), Gtk.Label(), Gtk.Entry()
    entry.set_visibility(False)
    entry.set_max_length(16)
    for widget in (message, code, entry):
        body.add(widget)
    cancel = dialog.add_button("Cancel", Gtk.ResponseType.CANCEL)
    accept = dialog.add_button("Pair", Gtk.ResponseType.ACCEPT)
    for button in (cancel, accept):
        button.set_size_request(150, 56)
    message.set_text("Pair with this device?")
    dialog.show_all()
    entry.hide()
    # Dismiss stale requests even if the tablet is left unattended.
    expiry = GLib.timeout_add_seconds(30, dialog.response, Gtk.ResponseType.CANCEL)
    answer = dialog.run()
    if answer != Gtk.ResponseType.ACCEPT:
        return 2
    GLib.source_remove(expiry)

    def show(prompt, detail="", button="", typing=False):
        message.set_text(prompt)
        size = "xx-large" if len(detail) <= 16 else "medium"
        code.set_markup(f'<span size="{size}">' + GLib.markup_escape_text(detail) + '</span>')
        accept.set_label(button)
        accept.set_visible(bool(button))
        entry.set_text("")
        if typing != entry.get_visible():
            entry.set_visible(typing)
            subprocess.run(["pkill", "-USR2" if typing else "-USR1", "-x", "wvkbd-mobintl"])
        if typing:
            entry.grab_focus()
        else:
            cancel.grab_focus()

    if bus is None:
        bus = Gio.bus_get_sync(Gio.BusType.SYSTEM, None)
    else:
        # Check the same address on the same daemon after the tap on Pair.
        devices = candidates(bus, owner)
        if devices is None:
            return 6
        if address not in devices:
            return 7
    pairing = Pairing(bus, address, show, dialog.destroy, owner)

    def response(dialog, result):
        if result == Gtk.ResponseType.ACCEPT:
            pairing.accept(entry.get_text())
        else:
            pairing.finish(2)

    dialog.connect("response", response)
    for sig in (signal.SIGTERM, signal.SIGINT):
        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, sig, pairing.finish, 2)
    try:
        return pairing.run()
    except GLib.Error:
        return 1


if __name__ == "__main__":
    if sys.argv[1:] == ["--discover"]:
        try:
            sys.exit(discover(Gio.bus_get_sync(Gio.BusType.SYSTEM, None)))
        except (GLib.Error, OSError):
            sys.exit(6)
    if len(sys.argv) != 2 or not ADDRESS.fullmatch(sys.argv[1]):
        sys.exit(1)
    try:
        sys.exit(pair(sys.argv[1]))
    except GLib.Error:
        sys.exit(1)
