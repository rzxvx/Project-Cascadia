#!/usr/bin/env python3
"""Exercise the panel's Agent1 against a private bus and simulated BlueZ.

Run with python3 -I devices/a5/tests/test-bt-pair.py. Needs PyGObject and
dbus-daemon. No system bus, display, radio, package install or root needed.
"""
from pathlib import Path
import runpy
import subprocess
import sys
import unittest
from unittest.mock import Mock

from gi.repository import Gio, GLib

HELPER = Path(__file__).resolve().parents[1] / "tools/desktop/labwc/bt-pair.py"
Pairing = runpy.run_path(str(HELPER))["Pairing"]
ADDRESS = "02:00:00:00:00:01"
DEVICE = "/org/bluez/hci0/dev_02_00_00_00_00_01"


def connect(address):
    flags = Gio.DBusConnectionFlags
    return Gio.DBusConnection.new_for_address_sync(
        address, flags.AUTHENTICATION_CLIENT | flags.MESSAGE_BUS_CONNECTION, None, None)


def service(address, mode):
    """Respond to RegisterAgent and Pair on a private daemon in another process."""
    bus = connect(address)
    service_info = Gio.DBusNodeInfo.new_for_xml("""
    <node>
      <interface name="org.bluez.AgentManager1">
        <method name="RegisterAgent"><arg type="o"/><arg type="s"/></method>
        <method name="UnregisterAgent"><arg type="o"/></method>
      </interface>
      <interface name="org.bluez.Device1">
        <method name="Pair"/><method name="CancelPairing"/>
      </interface>
      <interface name="org.freedesktop.DBus.Properties">
        <method name="Set"><arg type="s"/><arg type="s"/><arg type="v"/></method>
      </interface>
    </node>
    """)
    loop = GLib.MainLoop()

    def command(conn, sender, path, interface, method, params, reply):
        def agent(name, sig="", *args):
            value = GLib.Variant("(" + sig + ")", args)
            return bus.call_sync(sender, "/org/cascadia/Pair", "org.bluez.Agent1", name,
                                 value, None, Gio.DBusCallFlags.NONE, 2000, None).unpack()

        print(method, params.unpack(), flush=True)
        if method == "Pair":
            try:
                if mode == "display":
                    agent("DisplayPasskey", "ouq", DEVICE, 42, 0)
                    agent("DisplayPasskey", "ouq", DEVICE, 42, 1)
                    agent("Cancel")
                elif mode == "pin":
                    agent("DisplayPinCode", "os", DEVICE, "001234")
                elif mode == "other":
                    agent("RequestConfirmation", "ou", DEVICE + "2", 42)
                elif mode == "service":
                    agent("RequestAuthorization", "o", DEVICE)
                    agent("AuthorizeService", "os", DEVICE, "service-id")
                elif mode == "enter":
                    if agent("RequestPasskey", "o", DEVICE) != (42,):
                        raise ValueError("wrong code")
                else:
                    agent("RequestConfirmation", "ou", DEVICE, 42)
            except GLib.Error as error:
                print(Gio.DBusError.get_remote_error(error), flush=True)
                reply.return_dbus_error("org.bluez.Error.AuthenticationRejected", "Rejected")
                return
        if method == "UnregisterAgent":
            loop.quit()
        reply.return_value(None)

    for info in service_info.interfaces:
        bus.register_object("/org/bluez" if info.name.endswith("Manager1") else DEVICE, info, command)
    bus.call_sync("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                  "RequestName", GLib.Variant("(su)", ("org.bluez", 0)), None,
                  Gio.DBusCallFlags.NONE, 2000, None)
    print("ready", flush=True)
    loop.run()
    bus.flush_sync(None)


class Completion(unittest.TestCase):
    def setUp(self):
        self.bus = Mock()
        self.bus.call_sync.return_value.unpack.return_value = (":1.5",)
        self.pair = Pairing(self.bus, ADDRESS, Mock(), Mock())
        self.pair.loop = Mock()
        self.pair.call = Mock()
        self.timeout = GLib.Error.new_literal(Gio.io_error_quark(), "timeout", Gio.IOErrorEnum.TIMED_OUT)

    def test_pair_timeout_cancels_pending_pair(self):
        self.bus.call_finish.side_effect = self.timeout
        self.pair.paired(self.bus, None)
        self.assertEqual(self.pair.status, 3)
        self.pair.call.assert_called_once_with(DEVICE, "org.bluez.Device1", "CancelPairing")

    def test_trust_timeout_does_not_cancel_completed_pair(self):
        self.pair.call.side_effect = self.timeout
        self.pair.paired(self.bus, None)
        self.assertEqual(self.pair.status, 4)
        self.pair.call.assert_called_once()
        self.assertEqual(self.pair.call.call_args[0][2], "Set")


class Agent(unittest.TestCase):
    def check_pair(self, mode, expected=0):
        def start(*argv):
            p = subprocess.Popen(argv, stdout=subprocess.PIPE, text=True)
            self.addCleanup(p.stdout.close)
            self.addCleanup(p.wait, timeout=3)
            self.addCleanup(p.terminate)
            return p

        daemon = start("dbus-daemon", "--session", "--nofork", "--print-address=1")
        address = daemon.stdout.readline().strip()
        self.assertTrue(address)
        server = start(sys.executable, "-I", __file__, "service", address, mode)
        self.assertEqual(server.stdout.readline().strip(), "ready")
        bus = connect(address)
        self.addCleanup(bus.close_sync, None)
        prompts = []

        def show(prompt, code="", button="", typing=False):
            prompts.append((prompt, code))
            if button:
                if mode == "cancel":
                    GLib.idle_add(pair.finish, 2)
                else:
                    GLib.idle_add(pair.accept, "000042" if typing else "")

        pair = Pairing(bus, ADDRESS, show, lambda: None)
        self.assertEqual(pair.run(), expected)
        log, _ = server.communicate(timeout=4)
        self.assertIn("KeyboardDisplay", log)
        self.assertIn("UnregisterAgent", log)
        self.assertEqual("Set ('org.bluez.Device1', 'Trusted', True)" in log, expected == 0)
        self.assertNotIn("000042", log)
        self.assertEqual(prompts[-1][1], "")
        return [code for _, code in prompts if code], log

    def test_keyboard(self):
        self.assertEqual(self.check_pair("display")[0], ["000042", "000042"])
        self.assertEqual(self.check_pair("pin")[0], ["001234"])

    def test_confirmation(self):
        self.assertEqual(self.check_pair("confirm")[0], ["000042"])

    def test_cancel(self):
        codes, log = self.check_pair("cancel", 2)
        self.assertIn("org.bluez.Error.Canceled", log)
        self.assertIn("CancelPairing", log)

    def test_wrong_device(self):
        codes, log = self.check_pair("other", 1)
        self.assertFalse(codes)
        self.assertIn("org.bluez.Error.Rejected", log)
        self.assertNotIn("CancelPairing", log)

    def test_authorize_service(self):
        self.assertEqual(self.check_pair("service")[0], ["service-id"])

    def test_input(self):
        self.check_pair("enter")


if __name__ == "__main__":
    if sys.argv[1:2] == ["service"]:
        service(*sys.argv[2:])
    else:
        unittest.main()
