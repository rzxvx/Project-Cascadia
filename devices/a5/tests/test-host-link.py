#!/usr/bin/env python3
"""Run the USB link script with a fake clock, sysfs and host commands."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "tools/host-link.sh"
MAC = "02:00:00:00:aa:01"
UUID = "11111111-1111-1111-1111-111111111111"
MOCK = r"""#!/bin/sh
cmd=${0##*/}
echo "$cmd $*" >> calls
case "$cmd" in
    uname) echo "${OS:-Linux}" ;;
    date) cat clock ;;
    sleep) echo "$(( $(cat clock) + 1 ))" > clock ;;
    sudo) tool="$1"; shift; exec "./bin/$tool" "$@" ;;
    nmcli)
        case "$*" in
            "-t -f RUNNING general") echo "${NM:-running}" ;;
            "-t -f NAME,UUID connection show")
                [ "$PROFILE" != unreadable ] || exit 1
                [ "$PROFILE" != invisible ] || exit 0
                if [ "$PROFILE" != new ] || [ -f added ]; then
                    echo "cascadia-usb:$UUID"
                    if [ "$PROFILE" = duplicate ]; then echo "cascadia-usb:$UUID"; fi
                fi ;;
            "-e no -g "*"connection show uuid $UUID")
                echo "${PROFILE_MAC:-02:00:00:00:AA:01}"
                echo manual
                echo "${PROFILE_IP:-10.55.0.1/24}"
                echo "${NEVER_DEFAULT:-yes}"
                echo ignore ;;
            "connection add "*)
                if [ "$FAIL_FIRST_ADD" ] && [ "$(cat clock)" = 0 ]; then exit 1; fi
                : > added ;;
            "device set "*) : ;;
            "--wait 5 connection up uuid $UUID ifname "*)
                if [ "$REUSED" ]; then echo 00:11:22:33:44:55 > net/gadget0/address; exit 1; fi
                [ "$NO_NM_IP" ] || echo 10.55.0.1/24 > assigned ;;
            *) exit 2 ;;
        esac ;;
    ip)
        case "$*" in
            "-4 addr show dev "*)
                [ ! -s assigned ] || echo "    inet $(cat assigned) scope global" ;;
            "addr replace "*)
                [ ! "$DENIED" ] || exit 1
                [ "$NO_IP" ] || echo "$3" > assigned ;;
            "link set "*) : ;;
            *) exit 2 ;;
        esac ;;
    ping)
        if [ "$REMOVE" = recreate ]; then
            # The first ping got a reply, then the device reappeared with
            # its previous name, MAC and address before the helper resumed.
            if [ "$(cat net/gadget0/ifindex)" = 7 ]; then
                echo 8 > net/gadget0/ifindex
                exit 0
            fi
        elif [ "$REMOVE" ] && [ -d net/gadget0 ]; then
            mv net/gadget0 gone
            : > assigned
            if [ "$REMOVE" = rename ]; then mv gone net/gadget1; fi
        fi
        [ -z "$SILENT" ] ;;
    ifconfig)
        if [ "$1" = -a ]; then printf 'en3: flags\n    ether %s\n' "$MAC"
        elif [ "$#" = 1 ]; then [ ! -s assigned ] || echo "inet $(cat assigned) netmask 0xffffff00"
        else echo "$2" > assigned; fi ;;
    *) exit 2 ;;
esac
"""


class HostLink(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = root = Path(tmp.name)
        for folder in ("dts", "tools", "bin", "net/gadget0"):
            (root / folder).mkdir(parents=True)
        (root / "clock").write_text("0\n")
        (root / "net/gadget0/address").write_text(MAC + "\n")
        (root / "net/gadget0/ifindex").write_text("7\n")
        (root / "dts/p105ap.dts").write_text("g_cdc.host_addr=" + MAC + "\n")
        (root / "tools/link").write_text(SCRIPT.read_text().replace("/sys/class/net", "./net"))
        # PATH contains no real sudo, ping, NetworkManager or network tools.
        for name in "cat mv dirname basename cut head awk grep tr".split():
            (root / "bin" / name).symlink_to(shutil.which(name))
        for name in "uname date sleep sudo ip nmcli ping ifconfig".split():
            path = root / "bin" / name
            path.write_text(MOCK)
            path.chmod(0o700)

    def link(self, ok=True, **params):
        (self.root / "calls").write_text("")
        (self.root / "assigned").write_text(params.pop("initial", ""))
        env = dict(PATH=str(self.root / "bin"), MAC=MAC, UUID=UUID, LINK_WAIT="2", **params)
        result = subprocess.run(["/bin/bash", "tools/link"], cwd=self.root, env=env,
                                text=True, capture_output=True, timeout=5)
        self.calls = (self.root / "calls").read_text()
        self.assertEqual(result.returncode, 0 if ok else 1, result.stderr + self.calls)
        return result.stdout + result.stderr

    def test_existing_address(self):
        self.link(initial="10.55.0.1/24")
        self.assertNotIn("sudo ", self.calls)
        self.assertIn("ping -I gadget0 -c 1 -W 1 10.55.0.2", self.calls)

    def test_new_and_existing_profile(self):
        self.link(PROFILE="new")
        self.assertIn("connection add type ethernet con-name cascadia-usb", self.calls)
        self.assertIn("ipv4.never-default yes", self.calls)
        self.assertIn("connection up uuid " + UUID + " ifname gadget0", self.calls)
        self.link(initial="10.55.0.1/32")
        self.assertNotIn("connection add", self.calls)
        self.assertIn("connection up uuid " + UUID, self.calls)
        self.assertNotIn("sudo ip ", self.calls)

    def test_stale_profile_left_alone(self):
        for arg in [dict(PROFILE="duplicate"), dict(PROFILE_MAC="02:00:00:00:bb:01"),
                    dict(PROFILE_IP="192.0.2.1/24"), dict(NEVER_DEFAULT="no")]:
            with self.subTest(**arg):
                self.assertIn("temporary address", self.link(**arg))
                self.assertNotIn("sudo nmcli", self.calls)
                self.assertIn("sudo ip addr replace 10.55.0.1/24 dev gadget0", self.calls)

    def test_unreadable_profile_is_not_absent(self):
        self.link(PROFILE="unreadable")
        self.assertNotIn("sudo nmcli", self.calls)

    def test_rename_after_profile_creation(self):
        self.link(PROFILE="new", REMOVE="rename")
        self.assertEqual(self.calls.count("sudo nmcli connection add "), 1)
        for iface in ("gadget0", "gadget1"):
            self.assertIn("connection up uuid " + UUID + " ifname " + iface, self.calls)
        self.assertNotIn("sudo ip ", self.calls)

    def test_rename_after_invisible_profile_creation(self):
        # The privileged add succeeded but the caller still sees an empty list.
        self.link(PROFILE="invisible", REMOVE="rename")
        self.assertEqual(self.calls.count("sudo nmcli connection add "), 1)
        self.assertNotIn("connection up uuid", self.calls)
        self.assertIn("sudo ip addr replace 10.55.0.1/24 dev gadget1", self.calls)

    def test_rename_after_failed_creation_can_retry(self):
        self.link(PROFILE="new", FAIL_FIRST_ADD="1", REMOVE="rename")
        self.assertEqual(self.calls.count("sudo nmcli connection add "), 2)
        self.assertIn("connection up uuid " + UUID + " ifname gadget1", self.calls)

    def test_activation_without_address(self):
        self.link(NO_NM_IP="1")
        self.assertIn("connection up uuid", self.calls)
        self.assertIn("sudo ip addr replace", self.calls)

    def test_address_failure_does_not_ping(self):
        for arg in [dict(DENIED="1"), dict(NO_IP="1")]:
            with self.subTest(**arg):
                out = self.link(False, NM="not running", **arg)
                self.assertIn("could not confirm", out)
                self.assertNotIn("ping ", self.calls)
                self.assertNotIn("sudo nmcli", self.calls)
                self.assertNotIn(" = 10.55.0.1/24", out)

    def test_interface_name_reused(self):
        out = self.link(False, REUSED="1")
        self.assertIn("disappeared", out)
        self.assertNotIn("sudo ip ", self.calls)
        self.assertNotIn("ping ", self.calls)

    def test_disappears_during_ping(self):
        self.assertIn("disappeared", self.link(False, REMOVE="gone"))
        self.assertIn("never enumerated", self.link(False))

    def test_renamed_during_ping(self):
        self.link(NM="off", IP_HOST="192.0.2.1", IP_DEV="192.0.2.2", REMOVE="rename")
        for iface in ("gadget0", "gadget1"):
            self.assertIn("addr replace 192.0.2.1/24 dev " + iface, self.calls)
            self.assertIn("ping -I " + iface + " -c 1 -W 1 192.0.2.2", self.calls)

    def test_same_name_reconnect_needs_fresh_reply(self):
        out = self.link(False, initial="10.55.0.1/24", REMOVE="recreate", SILENT="1")
        self.assertIn("never answered", out)
        self.assertEqual(self.calls.count("ping -I gadget0 "), 2)

    def test_same_name_reconnect_recovers(self):
        self.link(initial="10.55.0.1/24", REMOVE="recreate")
        self.assertEqual(self.calls.count("ping -I gadget0 "), 2)
        self.assertNotIn("sudo ", self.calls)

    def test_device_does_not_answer(self):
        self.assertIn("never answered", self.link(False, SILENT="1"))

    def test_darwin(self):
        self.link(OS="Darwin")
        self.assertIn("sudo ifconfig en3 10.55.0.1 netmask 255.255.255.0 up", self.calls)
        self.assertIn("ping -c 1 -t 1 10.55.0.2", self.calls)
        self.assertNotIn("nmcli", self.calls)


if __name__ == "__main__":
    unittest.main()
