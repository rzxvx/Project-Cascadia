#!/usr/bin/python3 -I
"""Touch pairing for one selected device. No default agent or passkey log."""
import re
import signal
import subprocess
import sys

from gi.repository import Gio, GLib

PATH = "/org/cascadia/Pair"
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


class Pairing:
    def __init__(self, bus, address, show, done):
        self.bus, self.show, self.done = bus, show, done
        self.path = "/org/bluez/hci0/dev_" + address.replace(":", "_")
        self.owner, = bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                    "org.freedesktop.DBus", "GetNameOwner",
                                    GLib.Variant("(s)", ("org.bluez",)), None,
                                    NONE, 3000, None).unpack()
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


def main(address):
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk

    dialog = Gtk.Dialog(title="Bluetooth")
    dialog.set_border_width(16)
    body = dialog.get_content_area()
    body.set_spacing(12)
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

    pairing = Pairing(Gio.bus_get_sync(Gio.BusType.SYSTEM, None), address, show, dialog.destroy)

    def response(dialog, result):
        if result == Gtk.ResponseType.ACCEPT:
            pairing.accept(entry.get_text())
        else:
            pairing.finish(2)

    dialog.connect("response", response)
    for sig in (signal.SIGTERM, signal.SIGINT):
        GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, sig, pairing.finish, 2)
    return pairing.run()


if __name__ == "__main__":
    if len(sys.argv) != 2 or not re.fullmatch(r"([0-9A-F]{2}:){5}[0-9A-F]{2}", sys.argv[1]):
        sys.exit(1)
    try:
        sys.exit(main(sys.argv[1]))
    except GLib.Error:
        sys.exit(1)
