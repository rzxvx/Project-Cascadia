#!/usr/bin/env python3
"""Run the generated menu in isolation with simulated taps and Wi-Fi."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1] / "tools/desktop/labwc/labwc-setup.sh"
MENU = SOURCE.read_text().split("cat > /usr/local/bin/wifi-menu <<'END'\n", 1)[1].split("\nEND", 1)[0]
NAME = 'Test & * $(false)'
SECRET = " -demo * $value \\ ' \" %s $(false)  "
MOCK = r'''#!/bin/sh
case "${0##*/}" in
    iw) [ ! -s menus ] || CURRENT=${AFTER_PICK-"$CURRENT"}
        [ -z "$CURRENT" ] || printf ' SSID: %s\n' "$CURRENT" ;;
    pkill) echo "$1" >>signals; exit 1 ;;
    fuzzel)
        case "$*" in
            *--password*)
                printf '%s\n' "$SECRET"
                printf '%s\n' "$SECRET" >&2
                [ -z "$CANCEL" ] ;;
            *--prompt-only*) exit 0 ;;
            *--index*)
                cat >>menus
                sed -n 1p taps
                sed -i 1d taps ;;
            *) echo "$*" >>menus ;;
        esac ;;
    wifi)
        [ -z "${pass+x}" ] || echo "exported password" >>calls
        case "$1" in
            scan) cat scan; exit 0 ;;
            supports-connect-secure) [ -z "$OLD" ] && [ "$#" = 1 ] ;;
            connect|connect-secure)
                if [ "$1" = connect-secure ]; then
                    IFS= read -r line && [ "$line" = "$SECRET" ] || exit 2
                fi
                printf '%s %s %s\n' "$1" "$2" "$#" >>calls
                [ -z "$ERROR" ] || { echo "$ERROR" >&2; exit 1; } ;;
            forget) printf '%s %s\n' "$1" "$2" >>calls; rm -f "$PROFILE" ;;
            down) echo "$1" >>calls; [ -z "$ERROR" ] ;;
        esac ;;
esac
'''


class Menu(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.profile = self.root / (NAME.encode().hex() + ".conf")
        self.profile.write_text("# ssid: " + NAME + "\npsk=private\n")
        (self.root / "scan").touch()
        for tool in ("sed", "od", "tr", "cut", "rm", "cat", "python3"):
            (self.root / tool).symlink_to(shutil.which(tool))
        for command in ("iw", "pkill", "wifi", "fuzzel"):
            path = self.root / command
            path.write_text(MOCK)
            path.chmod(0o700)

    def run_menu(self, taps, **options):
        for name in ("signals", "menus", "calls"):
            (self.root / name).write_text("")
        (self.root / "taps").write_text("\n".join(taps) + "\n")
        source = MENU.replace("NETS=/etc/wifi/networks", "NETS=.")
        source = source.replace("export PATH=", "# export PATH=")
        # Some shells have built-in applets. Always use the fake clients.
        source = "".join(f'{name}() {{ ./{name} "$@"; }}\n'
                         for name in ("pkill", "wifi", "iw", "fuzzel")) + source
        p = subprocess.run(["/bin/sh", "-c", source], text=True, timeout=5,
                           capture_output=True, cwd=self.root,
                           env=dict(PATH=str(self.root), PROFILE=str(self.profile),
                                    SECRET=SECRET, **options))
        self.assertEqual(p.returncode, 0, p.stderr)
        self.menu = (self.root / "menus").read_text()
        self.assertNotIn("psk=private", self.menu)
        self.assertNotIn(SECRET, p.stdout + p.stderr + self.menu)
        return (self.root / "calls").read_text().splitlines()

    def test_changed_password_with_spaces(self):
        (self.root / "scan").write_text(f" -48 dBm  2412 MHz  WPA2  {NAME}\n" * 2)
        self.assertEqual(self.run_menu("01", **{"pass": "inherited"}), [f"connect-secure {NAME} 2"])
        self.assertEqual(self.menu.count(NAME), 1)
        self.assertIn("Change Password", self.menu)
        self.assertEqual((self.root / "signals").read_text().splitlines()[-2:], ["-USR2", "-USR1"])

    def test_cancel_password_or_forget(self):
        self.assertEqual(self.run_menu("01", CANCEL="yes"), [])
        self.assertEqual(self.run_menu("020"), [])
        self.assertTrue(self.profile.exists())

    def test_older_helper(self):
        self.assertEqual(self.run_menu("01", OLD="yes"), [])
        self.assertIn("Update the Wi-Fi helper", self.menu)
        self.assertNotIn("-USR2", (self.root / "signals").read_text())
        self.assertEqual(self.run_menu("00", OLD="yes"), [f"connect {NAME} 2"])
        (self.root / "scan").write_text(" -50 dBm  2412 MHz  WPA2  New\n")
        self.assertEqual(self.run_menu("0", OLD="yes"), [])
        self.assertIn("Update the Wi-Fi helper", self.menu)

    def test_no_fallback_after_secure_error(self):
        self.assertEqual(self.run_menu("01", ERROR="cannot derive WPA key"),
                         [f"connect-secure {NAME} 2"])
        self.assertIn("Could not prepare", self.menu)

    def test_out_of_range_without_scan(self):
        self.assertEqual(self.run_menu("021"), [f"forget {NAME}"])
        self.assertFalse(self.profile.exists())

    def test_repeated_blocks_in_full_length_name(self):
        name = 'abcd' * 8
        self.profile.unlink()
        self.profile = self.root / (name.encode().hex() + ".conf")
        self.profile.write_text("# ssid: " + name + "\n")
        self.assertEqual(self.run_menu("021"), [f"forget {name}"])

    def test_forget_current_network(self):
        self.assertEqual(self.run_menu("00", CURRENT=NAME), ["down"])
        self.assertEqual(self.run_menu("021", CURRENT=NAME), [f"forget {NAME}", "down"])

    def test_open_and_new_secure(self):
        (self.root / "scan").write_text(" -50 dBm  2412 MHz  open  Open\n -55 dBm  2442 MHz  WPA2  New\n")
        self.assertEqual(self.run_menu("0"), ["connect Open 2"])
        self.assertEqual(self.run_menu("1"), ["connect-secure New 2"])

    def test_utf8_scan_and_saved_link_use_the_same_name(self):
        name = "کافه"
        escaped = "".join(f"\\x{b:02x}" for b in name.encode())
        (self.root / "scan").write_text(f" -48 dBm  2412 MHz  WPA2  {escaped}\n" * 2)
        self.assertEqual(self.run_menu("0"), [f"connect-secure {name} 2"])
        self.assertNotIn(escaped, self.menu)
        self.profile.unlink()
        self.profile = self.root / (name.encode().hex() + ".conf")
        self.profile.write_text("# ssid: " + name + "\n")
        self.assertEqual(self.run_menu("00"), [f"connect {name} 2"])
        self.assertEqual(self.menu.count(name), 1)
        self.assertEqual(self.run_menu("00", CURRENT=escaped), ["down"])
        self.assertIn("connected", self.menu)
        self.assertEqual(self.run_menu("021", CURRENT=escaped), [f"forget {name}", "down"])

    def test_iw_escapes_are_decoded_once(self):
        name = " Café\\x41 "
        escaped = r"\x20Caf\xc3\xa9\x5cx41\x20"
        (self.root / "scan").write_text(f" -48 dBm  2412 MHz  open  {escaped}\n")
        self.assertEqual(self.run_menu("0"), [f"connect {name} 2"])
        self.assertIn(name, self.menu)
        self.profile.unlink()
        self.profile = self.root / (name.encode().hex() + ".conf")
        self.profile.write_text("# ssid: " + name + "\n")
        (self.root / "scan").write_text("")
        self.assertEqual(self.run_menu("00"), [f"connect {name} 2"])

    def test_unusable_scan_names_do_not_shift_menu_rows(self):
        bad = [r"one\x0atwo", r"tab\x09", r"nul\x00", r"\xff", r"\xc3", r"\xzz",
               r"\xc2\x85", "(hidden)", "", "x" * 33]
        rows = "".join(f" -48 dBm  2412 MHz  open  {name}\n" for name in bad)
        (self.root / "scan").write_text(rows + " -49 dBm  2412 MHz  open  Good\n")
        self.assertEqual(self.run_menu("0"), ["connect Good 2"])
        self.assertEqual(len(self.menu.splitlines()), 2)  # Good and the saved profile

    def test_bad_saved_profiles_do_not_shift_menu_rows(self):
        bad = ["a\tb", "a\x1bb", "a\x85b", "a\u2028b", "X" * 33]
        for name in bad:
            path = self.root / (name.encode().hex() + ".conf")
            path.write_text("# ssid: " + name + "\npsk=private\n")
        (self.root / "ff.conf").write_bytes(b"# ssid: \xff\n")
        (self.root / "ffff.conf").write_text("# ssid: Wrong\npsk=private\n")
        self.assertEqual(self.run_menu("1"), [])
        self.assertEqual(len(self.menu.splitlines()), 1)
        self.assertIn(NAME, self.menu)

    def test_disconnect_without_scan_or_saved_profile(self):
        self.profile.unlink()
        current = r"Caf\xc3\xa9"
        self.assertEqual(self.run_menu("0", CURRENT=current), ["down"])
        self.assertEqual(self.menu, "Disconnect from Café\n")
        self.assertEqual(self.run_menu("1", CURRENT=current), [])
        self.assertEqual(self.run_menu("", CURRENT=current), [])
        self.assertEqual(self.run_menu("0"), [])
        self.assertIn("No networks in range", self.menu)

    def test_disconnect_rechecks_the_selected_name(self):
        for taps in ("1", "00"):
            self.assertEqual(self.run_menu(taps, CURRENT=NAME, AFTER_PICK="Other"), [])
            self.assertIn("Connection changed", self.menu)
        self.assertEqual(self.run_menu("021", CURRENT=NAME, AFTER_PICK="Other"),
                         [f"forget {NAME}"])

    def test_disconnect_error_is_visible(self):
        self.assertEqual(self.run_menu("1", CURRENT=NAME, ERROR="busy"), ["down"])
        self.assertIn("· connected", self.menu)
        self.assertIn("Could not disconnect", self.menu)

    def test_timeout_messages(self):
        for error, text in (("joined, but no address from DHCP", "Waiting for an IP"),
                            ("not connected after 20 s (wpa_state 4WAY_HANDSHAKE)", "password"),
                            ("Still trying in the background", "Still trying")):
            self.assertEqual(self.run_menu("00", ERROR=error), [f"connect {NAME} 2"])
            self.assertIn(text, self.menu)


if __name__ == "__main__":
    unittest.main()
