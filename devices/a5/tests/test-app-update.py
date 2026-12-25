#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the app helper's update renames on temporary files, without an iOS SDK."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HELPER = Path(__file__).resolve().parents[1] / 'app/helper.c'

# Fail selected rename calls, e.g. "23" fails both installation and restoration.
HARNESS = r'''
#include <errno.h>
#include <stdio.h>
#include <string.h>
#define KC "current"
#define KC_NEW "candidate"
#define KC_PREV "previous"

static const char *failures;
static int calls;

static int move_file(const char *from, const char *to)
{
    if (strchr(failures, '0' + ++calls)) {
        errno = EIO;
        return -1;
    }
    return rename(from, to);
}

#define rename move_file
static void say(const char *kind, const char *msg)
{
    fprintf(stderr, "%s %s\n", kind, msg);
}

int main(int argc, char **argv)
{
    int rc = 1;
    if (argc != 2)
        return 2;
    failures = argv[1];
    /* UPDATE_SWITCH */
    rc = 0;
out:
    printf("%d\n", calls);
    return rc;
}
'''


class Update(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = os.environ.get('CC', 'cc')
        if not shutil.which(cc):
            raise unittest.SkipTest('a C compiler is required')
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / 'switch'
        source = HELPER.read_text()
        start = source.index('if (rename(KC, KC_PREV)', source.index('static int update('))
        end = source.index('set_want(KC_PREV,', start)
        code = HARNESS.replace('/* UPDATE_SWITCH */', source[start:end])
        subprocess.run([cc, '-std=c99', '-Wall', '-Wextra', '-Werror', '-x', 'c',
                        '-', '-o', str(cls.exe)], input=code, text=True, check=True)

    def check_switch(self, failures, calls, expected, backup=True):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'current').write_bytes(b'working')
            (root / 'candidate').write_bytes(b'new')
            if backup:
                (root / 'previous').write_bytes(b'older')
            p = subprocess.run([str(self.exe), failures], cwd=root, capture_output=True,
                               text=True, timeout=5)
            self.assertEqual(p.returncode, 1 if failures else 0, p.stderr)
            self.assertEqual({f.name: f.read_bytes() for f in root.iterdir()}, expected)
            self.assertEqual(int(p.stdout), calls)
            return p.stderr

    def test_success(self):
        self.check_switch('', 2, {'current': b'new', 'previous': b'working'})

    def test_backup_failed(self):
        self.check_switch('1', 1, {'current': b'working', 'candidate': b'new',
                                  'previous': b'older'})

    def test_backup_failed_without_previous(self):
        self.check_switch('1', 1, {'current': b'working', 'candidate': b'new'}, backup=False)

    def test_install_failed(self):
        self.check_switch('2', 3, {'current': b'working', 'candidate': b'new'})

    def test_restore_failed(self):
        error = self.check_switch('23', 3, {'previous': b'working', 'candidate': b'new'})
        self.assertIn('restore', error)


if __name__ == '__main__':
    unittest.main()
