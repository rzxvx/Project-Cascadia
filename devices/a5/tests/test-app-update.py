#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise Update and Roll Back on temporary files without an iOS SDK."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

HELPER = Path(__file__).resolve().parents[1] / 'app/helper.c'
MODES = ('first', 'update', 'untracked', 'rollback')

# Fail numbered rename calls or individual manifest operations. All names are
# relative to a private directory. Only ownership needs a stand-in for root.
HARNESS = r'''
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define KC "current"
#define KC_NEW "candidate"
#define KC_PREV "previous"
#define MANIFEST "manifest"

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

static void say(const char *kind, const char *msg)
{
    fprintf(stderr, "%s %s\n", kind, msg);
}

static int finish(FILE *f)
{
    int rc = fclose(f);
    return strchr(failures, 'c') ? EOF : rc;
}

#define rename move_file
#define fopen(...) (strchr(failures, 'o') ? NULL : fopen(__VA_ARGS__))
#define fprintf(...) (strchr(failures, 'w') ? -1 : fprintf(__VA_ARGS__))
#define fflush(f) (strchr(failures, 'f') ? EOF : fflush(f))
#define fchown(fd, uid, gid) (strchr(failures, 'u') ? -1 : 0)
#define fchmod(fd, mode) (strchr(failures, 'm') ? -1 : fchmod(fd, mode))
#define fsync(fd) (strchr(failures, 's') ? -1 : fsync(fd))
#define fclose finish

/* SWITCH */

int main(int argc, char **argv)
{
    int rc, i;
    char extra[32];
    if (argc != 3)
        return 2;
    failures = argv[2];
    set_want(KC, "working");
    set_want("other", "unchanged");
    if (!strcmp(argv[1], "full")) {
        for (i = nfiles; i < MAX_FILES; i++) {
            snprintf(extra, sizeof(extra), "extra%d", i);
            set_want(extra, "unchanged");
        }
    } else if (strcmp(argv[1], "first") && strcmp(argv[1], "untracked"))
        set_want(KC_PREV, "older");
    rc = switch_kernel(!strcmp(argv[1], "rollback") ? NULL : "new");
    printf("%d\n", calls);
    return rc != 0;
}
'''


class Switch(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = os.environ.get('CC', 'cc')
        if not shutil.which(cc):
            raise unittest.SkipTest('a C compiler is required')
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / 'switch'
        source = HELPER.read_text()

        def section(start, end):
            return source[source.index(start):source.index(end, source.index(start))]

        limit = section('#define MAX_FILES', '\n')
        cls.max_files = int(limit.split()[-1])
        block = (section('#define KC_HOLD', '\n') + '\n' + limit + '\n' +
                 section('struct file {', 'static int sha1_file(') +
                 section('static int has_file(', 'static int check_files(') +
                 section('static const char *want_of(', 'static int write_tag('))
        code = HARNESS.replace('/* SWITCH */', block)
        subprocess.run([cc, '-std=c99', '-Wall', '-Wextra', '-Werror', '-x', 'c',
                        '-', '-o', str(cls.exe)], input=code, text=True, check=True)

    def check_switch(self, mode, failures='', held=False):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            before = {'current': 'working', 'other': 'unchanged'}
            if mode == 'full':
                before.update((f'extra{i}', 'unchanged') for i in range(2, self.max_files))
            elif mode not in ('first', 'untracked'):
                before['previous'] = 'older'
            record = ''.join(f'{v} {k}\n' for k, v in before.items())
            (root / 'manifest').write_text(record)
            if mode == 'missing':
                del before['previous']
            if mode == 'untracked':
                before['previous'] = 'older'
            if mode != 'rollback':
                before['candidate'] = 'new'
            if held:
                before['previous.hold'] = 'keep'
            for name, data in before.items():
                (root / name).write_text(data)

            def run(faults):
                return subprocess.run([str(self.exe), mode, faults], cwd=root,
                                      capture_output=True, text=True, timeout=5)

            def files():
                return {f.name: f.read_text() for f in root.iterdir()
                        if f.name not in ('manifest', 'manifest.new')}

            blocked = held or mode in ('full', 'missing')
            if failures or blocked:
                p = run(failures)
                self.assertEqual(p.returncode, 1, p.stderr)
                self.assertEqual((root / 'manifest').read_text(), record)
                if len(failures) == 2:
                    # No further rename after a failed undo. Each copy must survive.
                    self.assertEqual(int(p.stdout), int(failures[-1]))
                    self.assertIn('restore', p.stderr)
                    self.assertCountEqual(files().values(), before.values())
                    return
                self.assertEqual(files(), before)
                if blocked:
                    self.assertEqual(int(p.stdout), int(mode == 'missing'))
                    return

            # Retry in the same directory, including any leftover manifest.new.
            p = run('')
            self.assertEqual(p.returncode, 0, p.stderr)
            current = 'older' if mode == 'rollback' else 'new'
            self.assertEqual(files(), {'current': current, 'previous': 'working',
                                       'other': 'unchanged'})
            self.assertEqual((root / 'manifest').read_text(),
                             f'{current} current\nunchanged other\nworking previous\n')
            self.assertFalse((root / 'manifest.new').exists())

    def test_success(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.check_switch(mode)

    def test_each_rename_failure(self):
        for mode in MODES:
            for failure in '1234':
                with self.subTest(mode=mode, failure=failure):
                    self.check_switch(mode, failure)

    def test_manifest_failures(self):
        for mode in MODES:
            for failure in 'owfumsc':
                with self.subTest(mode=mode, failure=failure):
                    self.check_switch(mode, failure)

    def test_failed_recovery_stops_before_overwriting_a_copy(self):
        for mode in MODES:
            for failures in ('23', '34', '35', '45', '46', '47'):
                if mode == 'first' and failures in ('23', '35', '47'):
                    continue  # No older backup to move back.
                with self.subTest(mode=mode, failures=failures):
                    self.check_switch(mode, failures)

    def test_earlier_recovery_file_is_untouched(self):
        for mode in MODES:
            with self.subTest(mode=mode):
                self.check_switch(mode, held=True)

    def test_cannot_record_or_find_the_backup(self):
        for mode in ('full', 'missing'):
            with self.subTest(mode=mode):
                self.check_switch(mode)


if __name__ == '__main__':
    unittest.main()
