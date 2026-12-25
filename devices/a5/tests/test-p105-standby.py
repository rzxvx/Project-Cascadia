#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise repeated P105 standby events with a fake EHCI device and CPU."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
import unittest

HELPER = Path(__file__).resolve().parents[1] / 'initramfs/usr/bin/p105-standby'
STUBS = r'''
pkill() { echo "$*" >> "$ROOT/events"; }
pidof() { return 1; }
iw() { echo "Not connected."; }
sleep() {
    case "$1:$HOOK" in
        0.5:lock) mkdir "$LOCK"; echo 0 > "$BL/bl_power" ;;
        0.5:reenter|0.4:wake) echo "owner=another" > "$STATE" ;;
    esac
}
'''


class Standby(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = self.root = Path(tmp.name)
        (root / 'run').mkdir()
        self.state = root / 'run/p105-standby'
        self.lock = root / 'run/p105-standby.lock'
        self.events = root / 'events'
        self.cpu = root / 'sys/devices/system/cpu/cpu1/online'
        self.bl = root / 'sys/class/backlight/apple-pmu-wled/bl_power'
        self.power = root / 'sys/power/state'
        self.wakeup = root / 'sys/devices/platform/gpio-keys/power/wakeup'
        ehci = root / 'sys/bus/platform/drivers/ehci-platform'
        self.bound = ehci / '36400000.usb'
        self.bind = ehci / 'bind'
        self.unbind = ehci / 'unbind'
        for f, value in [(self.cpu, '1'), (self.bl, '4'), (self.power, 'freeze mem'),
                         (self.wakeup, 'enabled'), (self.bound, ''), (self.bind, ''), (self.unbind, ''),
                         (root / 'sys/class/power_supply/apple-pmu-usb/online', '0'),
                         (root / 'proc/uptime', '10.00 1.00')]:
            f.parent.mkdir(parents=True, exist_ok=True)
            f.write_text(value + '\n')

        # Rewrite all system paths, even in branches the test doesn't take.
        script = re.sub(r'/(sys|proc|run|etc)/', r'$ROOT/\1/', HELPER.read_text())
        self.assertNotRegex(script, r'(?<!\$ROOT)/(sys|proc|run|etc)/')
        self.helper = root / 'helper'
        self.helper.write_text(STUBS + script)

    def invoke(self, action, hook='', expected=0):
        result = subprocess.run(['/bin/sh', self.helper, action], cwd=self.root,
                                env={'ROOT': str(self.root), 'HOOK': hook, 'LC_ALL': 'C',
                                     'PATH': os.defpath},
                                capture_output=True, text=True, timeout=5)
        self.assertEqual(result.returncode, expected, result.stderr)

    def test_duplicate_enter(self):
        self.cpu.write_text('0\n')
        self.invoke('enter')
        self.assertEqual(self.unbind.read_text().strip(), self.bound.name)
        self.bound.unlink()  # model the completed unbind
        record = self.state.read_bytes()
        self.invoke('enter')
        self.assertEqual(self.state.read_bytes(), record)
        self.invoke('enter-auto')
        self.assertEqual(self.power.read_text(), 'freeze mem\n')
        self.invoke('exit')
        # The bind write may be scheduled in a background subshell.
        for _ in range(100):
            if self.bind.read_text().strip():
                break
            time.sleep(0.01)
        self.assertEqual(self.bind.read_text().strip(), self.bound.name)
        self.bind.write_text('')
        self.invoke('exit')
        self.assertEqual(self.bind.read_text(), '')
        self.assertEqual(self.cpu.read_text(), '0\n')
        self.assertFalse(self.state.exists())

    def test_cpu_already_offline(self):
        self.cpu.write_text('0\n')
        self.invoke('enter')
        self.invoke('exit')
        self.assertEqual(self.cpu.read_text(), '0\n')

    def test_normal_freeze_and_wake(self):
        self.invoke('enter-auto')
        self.assertEqual(self.power.read_text(), 'freeze\n')
        self.assertIn('-USR2', self.events.read_text())
        self.assertEqual(self.cpu.read_text(), '1\n')
        self.assertFalse(self.state.exists())

    def test_plugged_in(self):
        (self.root / 'sys/class/power_supply/apple-pmu-usb/online').write_text('1\n')
        self.invoke('enter-auto')
        self.assertTrue(self.state.is_file())
        self.assertEqual(self.power.read_text(), 'freeze mem\n')
        self.invoke('exit')
        self.assertEqual(self.cpu.read_text(), '1\n')

    def test_no_button_can_wake(self):
        # An iPad 2: gpio-keys without a wakeup-source has no such file.
        self.wakeup.unlink()
        self.invoke('enter-auto')
        self.assertTrue(self.state.is_file())
        self.assertEqual(self.power.read_text(), 'freeze mem\n')
        self.invoke('exit')
        self.assertEqual(self.cpu.read_text(), '1\n')
        self.invoke('suspend', expected=1)
        self.assertEqual(self.power.read_text(), 'freeze mem\n')
        self.assertFalse(self.state.exists())

    def test_wakeup_switched_off(self):
        self.wakeup.write_text('disabled\n')
        self.invoke('enter-auto')
        self.assertEqual(self.power.read_text(), 'freeze mem\n')

    def test_manual_suspend(self):
        self.invoke('suspend')
        self.assertEqual(self.power.read_text(), 'freeze\n')
        self.assertFalse(self.state.exists())

    def test_busy_lock(self):
        self.lock.mkdir()
        self.invoke('enter', expected=1)
        self.assertTrue(self.lock.exists())
        self.assertFalse(self.state.exists())

    def test_lock_after_release(self):
        self.invoke('enter-auto', hook='lock')
        self.assertTrue(self.lock.exists())
        self.lock.rmdir()
        self.invoke('exit')
        self.assertEqual(self.cpu.read_text(), '1\n')

    def test_already_awake(self):
        self.bl.write_text('0\n')
        self.invoke('enter-auto')
        self.assertFalse(self.events.exists())
        self.assertFalse(self.state.exists())

    def test_reentered_during_delay(self):
        self.invoke('enter-auto', hook='reenter')
        self.assertTrue(self.state.is_file())
        self.assertEqual(self.state.read_text(), 'owner=another\n')
        self.assertEqual(self.power.read_text(), 'freeze mem\n')

    def test_reentered_after_wake(self):
        self.invoke('enter-auto', hook='wake')
        self.assertTrue(self.state.is_file())
        self.assertEqual(self.state.read_text(), 'owner=another\n')
        self.assertNotIn('-USR2', self.events.read_text())


if __name__ == '__main__':
    unittest.main()
