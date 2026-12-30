#!/usr/bin/env python3
"""sleep-conf.py -- suspend to RAM's settings for this iPad, out of its own ADT.
    python3 scripts/sleep-conf.py build/firmware/DeviceTree.dec > sleep.conf

The build runs this on the device tree it decrypts from the user's own IPSW
and puts the result in the boot image as /etc/cascadia/sleep.conf; p105-chassis
applies it at boot (each line a module parameter: /sys/module/<m>/parameters/
<p>) and from then on the power button suspends to RAM.  Nothing in it is
committed: it is computed, the way iOS computes the same things at run time.
logs/power/sleep-path.md has how each one was found.

  apple_pm.ps_off            iOS's last quiesce action (the PMGR's) sets
                             every device power state off but for the ones
                             the pmgr's device-clocks mark keep-on (flags
                             byte bit 1: the PMU's I2C and DWI, the debug
                             UARTs, CDIO/CDMA).  The power-state indices of
                             every other entry, the keep-on ones left out.
  apple_pmu_i2c.sleep_gpio_* the PMU's quiesce sets its GPIO configurations
                             from the pmu node's gpio-quiesce-defaults: one
                             (mask, value) byte pair per PMU GPIO, whose
                             configuration register is 0x61 + its index.
  the rest                   how this port sleeps (tested, not ADT values):
                             the PMU armed as iOS arms it, iOS's PMGR init,
                             no core stop, a 60 s spin before the watchdog
                             would call it a failed sleep, and LLB's sleep
                             token made once at boot.
"""
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PMU_GPIO_CFG = 0x61     # PMU GPIO 0's configuration register


def adt_map():
    spec = importlib.util.spec_from_file_location('adt_pmgr_map', os.path.join(HERE, 'adt-pmgr-map.py'))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    m = adt_map()
    nodes = m.adt_nodes(open(sys.argv[1], 'rb').read())

    dc = [pr['device-clocks'] for p, pr in nodes.items()
          if p.endswith('/pmgr') and 'device-clocks' in pr]
    if not dc:
        sys.exit('sleep-conf: no pmgr device-clocks in %s' % sys.argv[1])
    dc = dc[0]
    size = m.entry_size(dc)
    off, keep = set(), set()
    for k in range(len(dc) // size):
        e = dc[k * size:(k + 1) * size]
        for ps in e[0x0c:0x10]:
            if ps:
                (keep if e[2] & 2 else off).add(ps)
    ps_off = sorted(off - keep)

    q = [pr['gpio-quiesce-defaults'] for p, pr in nodes.items()
         if p.endswith('/pmu') and 'gpio-quiesce-defaults' in pr]
    gpio = []
    if q:
        b = q[0]
        gpio = [(PMU_GPIO_CFG + i // 2, b[i], b[i + 1]) for i in range(0, len(b) - 1, 2) if b[i]]
    if len(gpio) > 1:
        print('sleep-conf: %d PMU GPIO quiesce entries, the kernel takes one: the first' % len(gpio),
              file=sys.stderr)

    out = ['# suspend to RAM, made by scripts/sleep-conf.py from this iPad\'s own',
           '# device tree; p105-chassis applies it at boot.  Do not edit: rebuild.',
           'apple_pm.ps_off=' + ','.join('0x%02x' % i for i in ps_off),
           'apple_pm.ios_pmgr=1',
           'apple_pm.core_stop=0',
           'apple_pm.quiet_spin=1',
           'apple_pm.flush_first=0',
           'apple_pm.resume_park=0',
           'apple_pm.spin_ms=60000',
           'apple_pm.sleep_bite_s=120',
           'apple_pm.resume_bite_s=0',
           'apple_pmu_i2c.os_bit=1']
    if gpio:
        r, mask, val = gpio[0]
        out += ['apple_pmu_i2c.sleep_gpio_reg=%d' % r,
                'apple_pmu_i2c.sleep_gpio_mask=%d' % mask,
                'apple_pmu_i2c.sleep_gpio_val=%d' % val]
    out += ['apple_pmu_i2c.sleep_arm=1',
            'apple_token.run=2']
    print('\n'.join(out))


if __name__ == '__main__':
    main()
