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
from unittest.mock import Mock, patch

from gi.repository import Gio, GLib

HELPER = Path(__file__).resolve().parents[1] / "tools/desktop/labwc/bt-pair.py"
helper = runpy.run_path(str(HELPER))
Pairing = helper["Pairing"]
discover = helper["discover"]
ADDRESS = "02:00:00:00:00:01"
DEVICE = "/org/bluez/hci0/dev_02_00_00_00_00_01"
ADAPTER = "/org/bluez/hci0"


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


class Discovery(unittest.TestCase):
    def setUp(self):
        self.bus = Mock()
        self.calls = []
        self.bus.call_sync.side_effect = self.call
        self.objects = {ADAPTER: {"org.bluez.Adapter1": {"Discovering": True}}}
        self.expired = subprocess.TimeoutExpired("fuzzel", 14)
        self.choice = Mock(returncode=0, stdout=f"{ADDRESS}  Keys\n")
        self.menu = Mock(side_effect=[self.expired, self.choice])
        self.pair = Mock(return_value=0)
        self.output = Mock()
        runner = patch.object(subprocess, "run", self.menu)
        runner.start()
        self.addCleanup(runner.stop)
        mocks = patch.dict(discover.__globals__, pair=self.pair, print=self.output)
        mocks.start()
        self.addCleanup(mocks.stop)

    def call(self, owner, path, iface, method, *args):
        self.calls.append(method)
        if method == "GetNameOwner":
            return GLib.Variant("(s)", (":1.5",))
        self.assertEqual(owner, ":1.5")
        if method == "GetManagedObjects":
            self.assertEqual((path, iface), ("/", "org.freedesktop.DBus.ObjectManager"))
            self.assertIn(self.calls[-2], ("StartDiscovery", "GetManagedObjects"))
            self.assertGreaterEqual(self.menu.call_args_list[0].kwargs["timeout"], 12)
            result = Mock()
            result.unpack.return_value = (self.objects,)
            return result
        self.assertEqual((path, iface), (ADAPTER, "org.bluez.Adapter1"))

    def device(self, n, **props):
        address = f"02:00:00:00:00:{n:02X}"
        data = dict(Address=address, Adapter=ADAPTER, Alias="Keys", Paired=False, Blocked=False)
        data.update(props)
        self.objects[ADAPTER + "/dev_" + address.replace(":", "_")] = {"org.bluez.Device1": data}
        return address

    def test_late_devices_and_duplicate_names(self):
        other = self.device(2)
        self.device(1)
        self.device(3, Paired=True)
        self.device(4, Blocked=True)
        self.device(5, Adapter="/org/bluez/hci1")
        self.device(6, Address="Keyboard")
        self.device(7, Address=ADDRESS, Alias="Wrong row")
        self.device(8, Bonded=True)
        self.choice.stdout = f"{other}  Keys\n"

        def pair(*args):
            self.assertNotIn("StopDiscovery", self.calls)
            return 0

        self.pair.side_effect = pair
        self.assertEqual(discover(self.bus), 0)
        self.assertEqual(self.menu.call_args.kwargs["input"], f"{ADDRESS}  Keys\n{other}  Keys\n")
        self.assertIn("--only-match", self.menu.call_args.args[0])
        self.assertNotIn("--index", self.menu.call_args.args[0])
        self.pair.assert_called_once_with(other, self.bus, ":1.5", "Keys")
        self.output.assert_called_once_with(other)
        self.assertEqual(self.calls, ["GetNameOwner", "StartDiscovery", "GetManagedObjects", "StopDiscovery"])

    def test_accessories_precede_names_and_anonymous_devices(self):
        self.device(1, Alias=ADDRESS.replace(":", "-"))
        named = self.device(2, Alias="Alpha")
        keys = self.device(3, Alias="Keys", Icon="input-keyboard")
        audio = self.device(4, Alias="Headset", Icon="audio-headset")
        self.choice.stdout = f"{audio}  Headset\n"
        self.assertEqual(discover(self.bus), 0)
        self.assertEqual(self.menu.call_args.kwargs["input"],
                         f"{audio}  Headset\n{keys}  Keys\n{named}  Alpha\n{ADDRESS}  (no name)\n")
        self.pair.assert_called_once_with(audio, self.bus, ":1.5", "Headset")

    def test_alias_cannot_insert_a_row(self):
        self.device(1, Alias="Keys\nOther\t\u202e✓")
        self.choice.stdout = f"{ADDRESS}  Keys Other  ✓\n"
        self.pair.return_value = 4
        self.assertEqual(discover(self.bus), 4)
        self.assertEqual(self.menu.call_args.kwargs["input"], self.choice.stdout)
        self.pair.assert_called_once_with(ADDRESS, self.bus, ":1.5", "Keys Other  ✓")
        self.output.assert_not_called()
        self.assertEqual(self.calls[-1], "StopDiscovery")

    def test_cancel_search(self):
        self.menu.side_effect = [self.choice]
        self.assertEqual(discover(self.bus), 2)
        self.assertEqual(self.calls, ["GetNameOwner", "StartDiscovery", "StopDiscovery"])
        self.pair.assert_not_called()

    def test_device_disappears_while_confirming(self):
        self.device(1)
        gtk = Mock()

        def accept():
            # Another keyboard with the same name takes the first row.
            del self.objects[DEVICE]
            self.device(2)
            return gtk.ResponseType.ACCEPT

        gtk.Dialog.return_value.run.side_effect = accept
        self.pair.side_effect = helper["pair"]
        with patch.dict(sys.modules, {"gi": Mock(), "gi.repository": Mock(Gtk=gtk)}):
            self.assertEqual(discover(self.bus), 7)
        self.assertEqual(gtk.Label.call_args_list[0].kwargs, {"label": "Keys"})
        self.assertEqual(gtk.Label.call_args_list[1].kwargs, {"label": ADDRESS})
        self.assertEqual(self.calls.count("GetManagedObjects"), 2)
        self.assertEqual(self.calls[-1], "StopDiscovery")
        self.bus.register_object.assert_not_called()
        self.output.assert_not_called()

    def test_failed_start_does_not_stop_discovery(self):
        error = GLib.Error.new_literal(Gio.io_error_quark(), "busy", Gio.IOErrorEnum.FAILED)
        self.bus.call_sync.side_effect = [GLib.Variant("(s)", (":1.5",)), error]
        with self.assertRaises(GLib.Error):
            discover(self.bus)
        self.assertEqual([c.args[3] for c in self.bus.call_sync.call_args_list],
                         ["GetNameOwner", "StartDiscovery"])
        self.menu.assert_not_called()

    def test_empty_search_and_stopped_adapter(self):
        self.assertEqual(discover(self.bus), 5)
        self.objects.clear()
        self.menu.reset_mock()
        self.menu.side_effect = [self.expired]
        self.assertEqual(discover(self.bus), 6)
        self.assertEqual(self.calls.count("StopDiscovery"), 2)
        self.pair.assert_not_called()

    def test_invalid_tap_or_timeout(self):
        self.device(1)
        invalid = ("", "0\n", "Keys\n", ADDRESS, f"{ADDRESS}  Other\n", self.choice.stdout * 2)
        for choice in (self.expired, Mock(returncode=1, stdout=self.choice.stdout),
                       *(Mock(returncode=0, stdout=s) for s in invalid)):
            with self.subTest(choice=choice):
                self.menu.reset_mock()
                self.menu.side_effect = [self.expired, choice]
                self.assertEqual(discover(self.bus), 2)
                self.assertEqual(self.calls[-1], "StopDiscovery")
                self.pair.assert_not_called()
                self.output.assert_not_called()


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
