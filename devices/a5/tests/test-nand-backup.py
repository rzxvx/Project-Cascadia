#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the backup and the preflight only. No real mount, connection or format."""
import io
import lzma
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest


TOOLS = Path(__file__).resolve().parents[1] / 'tools/nand-volume'
SCRIPT = (TOOLS / 'nand-volume.sh').read_text()
BACKUP = SCRIPT[SCRIPT.index('cmd_backup()'):SCRIPT.index('cmd_fill()')]
FILL = SCRIPT[SCRIPT.index('cmd_fill()'):SCRIPT.index("    lx 'command -v mke2fs")]
COMMON = '''
set -uo pipefail
S=.
in_linux() { return 0; }
fail() { echo "$*" >&2; exit 1; }
say() { :; }
note() { :; }
date() { echo fixed; }
'''


def fixture(missing='', mode=0o755, link='/bin/busybox', prefix='./'):
    stream = io.BytesIO()
    with tarfile.open(fileobj=stream, mode='w') as tar:
        for name in ('etc/motd', 'sbin/p105-stage2', 'bin/busybox', 'bin/sh'):
            if name == missing:
                continue
            item = tarfile.TarInfo(prefix + name)
            item.mode = mode if name == 'sbin/p105-stage2' else 0o755
            if name == 'bin/sh':
                item.type = tarfile.SYMTYPE
                item.linkname = link
            else:
                item.size = 3
            tar.addfile(item, io.BytesIO(b'abc'))
        end = tar.offset
    return stream.getvalue()[:end+1024]


class Backups(unittest.TestCase):
    def run_shell(self, directory, script, fault=''):
        return subprocess.run(['bash', '-c', COMMON + script], cwd=directory,
                              env={'T': str(TOOLS), 'FAULT': fault, 'PATH': '/usr/bin:/bin'},
                              capture_output=True, timeout=10)

    def test_preflight(self):
        root = fixture()
        cases = [('plain', root, True), ('xz', lzma.compress(root), True),
                 ('old', fixture(prefix='', link='busybox'), True),
                 ('boundary', root[:-1024], False), ('short', root[:-1], False),
                 ('damaged', root[:512] + b'x' * 1024 + root[1536:], False),
                 ('bad.xz', lzma.compress(root)[:-4], False),
                 ('trailing', root + b'x'*512, False), ('empty', b'\0'*1024, False),
                 ('stage', fixture('sbin/p105-stage2'), False), ('motd', fixture('etc/motd'), False),
                 ('mode', fixture(mode=0o644), False), ('broken', fixture('bin/busybox'), False),
                 ('loop', fixture(link='sh'), False)]
        for name, data, ok in cases:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / ('root file.tar.xz' if name.endswith('xz') else 'root file.tar')
                path.write_bytes(data)
                result = self.run_shell(tmp, FILL + '    echo passed\n}\ncmd_fill "root file.tar' +
                                        ('.xz' if name.endswith('xz') else '') + '"\n')
                self.assertEqual(result.returncode == 0, ok, result.stderr)
                self.assertEqual(b'passed' in result.stdout, ok)

    def test_backup(self):
        # The remote shell gets stubs for all commands, including the older
        # mkdir. Only stream test data and log the bind and unbind sequence.
        mock = r"""
lx() {
    case "$1" in
        *'/proc/mounts'*) echo /dev/ftl0p2; return ;;
    esac
    /bin/sh -c '
        PATH=/no-commands
        mkdir() { :; }
        mktemp() { echo temporary; }
        mount() { printf M >> trace; [ "$FAULT" != mount ]; }
        umount() { printf U >> trace; [ "$FAULT" != busy ]; }
        rmdir() { :; }
        tar() { printf T >> trace; /bin/cat input; [ "$FAULT" != transfer ]; }
    '"$1"
}
"""
        for fault, trace in [('', 'MTU'), ('transfer', 'MTU'), ('busy', 'MTU'),
                             ('cut', 'MTU'), ('mount', 'M'), ('collision', ''), ('listing', '')]:
            with self.subTest(fault=fault), tempfile.TemporaryDirectory() as tmp:
                directory = Path(tmp)
                root = fixture('etc/motd')
                (directory / 'input').write_bytes(root[:-1024] if fault == 'cut' else root)
                (directory / 'trace').touch()
                out = directory / 'linux-root-fixed.tar'
                listing = out.with_suffix('.tar.list')
                old = {'collision': out, 'listing': listing}.get(fault)
                if old:
                    old.write_bytes(b'keep')
                result = self.run_shell(tmp, mock + BACKUP + '\ncmd_backup\n', fault)
                self.assertEqual(result.returncode == 0, not fault, result.stderr)
                self.assertEqual((directory / 'trace').read_text(), trace)
                self.assertFalse(list(directory.glob('.backup.*')))
                if fault:
                    for path in (out, listing):
                        if path == old:
                            self.assertEqual(path.read_bytes(), b'keep')
                        else:
                            self.assertFalse(path.exists())
                else:
                    self.assertEqual(out.read_bytes(), root)
                    self.assertIn('sbin/p105-stage2', listing.read_text())
                    for path in (out, listing):
                        self.assertEqual(path.stat().st_mode & 0o077, 0)


if __name__ == '__main__':
    unittest.main()
