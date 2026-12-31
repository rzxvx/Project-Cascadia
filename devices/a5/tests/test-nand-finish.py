#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test detach status and the final fill check with fake devices and commands."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / 'patches/files/drivers/mtd/nand/apple/apple_ftl_main.c'
SCRIPT = ROOT / 'tools/nand-volume/nand-volume.sh'


def fixture():
    source = DRIVER.read_text()
    funcs = []
    for name in ('final_checkpoint', 'ftl_do_unmount', 'mount_param_set'):
        match = re.search(r'^static (?:int|void) ' + name + r'\([^\n]*\)\n\{.*?^\}',
                          source, re.M | re.S)
        funcs.append(match.group())
    return r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
struct kernel_param;
struct ftl_instance { bool writing, going; int lock, fs, tag_set; };
static struct ftl_instance device, *ftl_mounted;
static int ftl_global_lock, result, commits, removed, freed, tags;
static bool skip_checkpoint;
#define pr_warn(...) ((void)0)
#define pr_err(...) ((void)0)
static void mutex_lock(int *p) { assert(!*p); *p = 1; }
static void mutex_unlock(int *p) { assert(*p); *p = 0; }
static int kstrtobool(const char *s, bool *b) { *b = *s == '1'; return 0; }
static int ftl_do_mount(void) { return -EBUSY; }
static void remove_disks(struct ftl_instance *p) { assert(p->going); removed++; }
static void blk_mq_free_tag_set(int *p) { assert(removed == 1); tags++; }
static int sftl_checkpoint(int *p) {
    assert(ftl_global_lock && device.lock && !ftl_mounted && tags == 1 && !freed);
    commits++;
    return result;
}
static void instance_free(struct ftl_instance *p) { assert(!p->lock); freed++; }
""" + '\n'.join(funcs) + r"""
static void detach(bool writable, bool skip, int error) {
    int commit = writable && !skip;
    ftl_mounted = &device;
    device.writing = writable;
    skip_checkpoint = skip;
    result = error;
    commits = removed = freed = tags = 0;
    assert(mount_param_set("0", NULL) == (commit ? error : 0));
    assert(!ftl_mounted && !ftl_global_lock && !device.lock);
    assert(mount_param_set("0", NULL) == 0);
    assert(commits == commit && freed == 1 && removed == 1 && tags == 1);
}
int main(void) {
    assert(mount_param_set("1", NULL) == -EBUSY);
    detach(false, false, -EIO);
    detach(true, true, -EIO);
    detach(true, false, 0);
    detach(true, false, -EIO);
    detach(true, false, -ENOSPC);
    return 0;
}
"""


def fill_check():
    # Only the plan check, marker before mkfs and final check after unpacking.
    src = SCRIPT.read_text().split('cmd_fill() {', 1)[1].split('\n}', 1)[0]
    before = src.split("    lx 'mke2fs ", 1)[0]
    preflight = ''
    if '    local plan=' in before:
        preflight = before[before.index('    local plan='):before.index('    # built before')]
    clear = [line for line in before.splitlines() if line.startswith('    st_set filled ')]
    finish = src[src.index("    lx 'sync"):]
    finish = finish.replace('/sys/module/apple_ftl/parameters/mount', './control')
    if '/sys/' in finish or '/dev/ftl' not in finish:
        raise ValueError('unexpected fill check')
    return r"""
set -uo pipefail
S=.
say() { :; }
fail() { exit 1; }
st_get() { [ "$FAULT" = standalone ] || echo done-create; }
sha1() { [ "$FAULT" != hash ] && [ "$FAULT" != standalone ] && echo plan; }
st_set() {
    [ "$1" = filled ] || exit 2
    [ "$FAULT" != marker ] || return 1
    [ "$FAULT" != record ] || [ -z "$2" ] || return 1
    printf '%s\n' "$2" > marker
}
lx() {
    # Only these shell functions can run inside the simulated remote shell.
    /bin/sh -c '
        PATH=/no-commands
        sync() { printf "S" >> trace; [ "$FAULT" != sync ]; }
        umount() { printf "U" >> trace; [ "$FAULT" != busy ]; }
        e2fsck() { printf "C" >> trace; [ "$FAULT" != check ]; }
        echo() { printf "D" >> trace; [ "$1" = 0 ] && [ "$FAULT" != detach ]; }
    '"$1"
}
fill() {
""" + preflight + '\n'.join(clear + [finish]) + '\n}\nfill\n'


class Finish(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "a C compiler is required")
    def test_detach(self):
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(['cc', '-std=c11', '-x', 'c', '-', '-o', 'detach'],
                           cwd=tmp, input=fixture(), text=True, check=True)
            subprocess.run(['./detach'], cwd=tmp, check=True, timeout=5)

    def test_state_update(self):
        src = SCRIPT.read_text()
        writer = src[src.index('st_set()'):src.index('\nlx()')]
        for fault in ('none', 'copy', 'append'):
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as tmp:
                state = Path(tmp) / 'state'
                state.write_text('flow=done-create\nfilled=old\n')
                script = 'S=.\n' + writer + """
if [ "$FAULT" = copy ]; then sed() { return 2; }; grep() { return 2; }; fi
if [ "$FAULT" = append ]; then printf() { return 1; }; echo() { return 1; }; fi
st_set filled new
"""
                result = subprocess.run(['bash', '-c', script], cwd=tmp, timeout=5,
                                        env={'PATH': '/usr/bin:/bin', 'FAULT': fault})
                self.assertEqual(result.returncode == 0, fault == 'none')
                value = 'new' if fault == 'none' else 'old'
                self.assertEqual(state.read_text(), 'flow=done-create\nfilled=' + value + '\n')

    def test_fill(self):
        for fault, trace in [('none', 'SUCD'), ('standalone', 'SUCD'), ('hash', ''),
                             ('marker', ''), ('sync', 'S'), ('busy', 'SU'),
                             ('check', 'SUCD'), ('detach', 'SUCD'), ('record', 'SUCD')]:
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as tmp:
                marker = Path(tmp) / 'marker'
                marker.write_text('old-plan\n')
                (Path(tmp) / 'trace').touch()
                result = subprocess.run(['bash', '-c', fill_check()], cwd=tmp, timeout=5,
                                        env={'PATH': '/usr/bin:/bin', 'FAULT': fault})
                self.assertEqual(result.returncode == 0, fault in ('none', 'standalone'))
                self.assertEqual((Path(tmp) / 'trace').read_text(), trace)
                expected = {'none': 'plan', 'marker': 'old-plan', 'hash': 'old-plan'}.get(fault, '')
                self.assertEqual(marker.read_text().strip(), expected)


if __name__ == '__main__':
    unittest.main()
