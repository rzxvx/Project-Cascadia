#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read a Linux root tar to EOF before a destructive fill. Never extract it."""
import argparse
import lzma
import posixpath
import sys
import tarfile


class Reader:
    """Include tarfile's read-ahead when checking the end of the stream."""
    def __init__(self, stream):
        self.stream = stream
        self.count = self.nonzero = 0

    def read(self, size):
        block = self.stream.read(size)
        used = len(block.rstrip(b'\0'))
        if used:
            self.nonzero = self.count + used
        self.count += len(block)
        return block


def check(path, backup=False):
    entries = {}
    with (lzma.open if path.endswith('.xz') else open)(path, 'rb') as src:
        reader = Reader(src)
        with tarfile.open(fileobj=reader, mode='r|', bufsize=1 << 20) as archive:
            for item in archive:
                # Both tar -C ROOT ... . and archives without the ./ prefix.
                name = posixpath.normpath(item.name)
                if item.issym():
                    entries[name] = posixpath.normpath(posixpath.join(
                        '/', posixpath.dirname(name), item.linkname)).lstrip('/')
                elif item.islnk():
                    entries[name] = posixpath.normpath(item.linkname)
                else:
                    entries[name] = item
            end = archive.offset
        # Listing alone can accept EOF at a member boundary or miss a bad
        # xz trailer. Require two zero records, followed only by padding.
        while reader.read(1 << 20):
            pass
    if not entries or reader.count % 512 or reader.count < end + 1024 or reader.nonzero > end:
        raise ValueError('empty, truncated or malformed tar')
    if backup:
        return  # A partial installation can still be worth saving.
    for required in ('sbin/p105-stage2', 'bin/sh', 'etc/motd'):
        item = entries.get(required)
        seen = set()
        while isinstance(item, str) and item not in seen:
            seen.add(item)
            item = entries.get(item)
        if not isinstance(item, tarfile.TarInfo) or not item.isfile():
            raise ValueError('missing or invalid ' + required)
        if required != 'etc/motd' and not (item.size and item.mode & 0o111):
            raise ValueError('empty or non-executable ' + required)


if __name__ == '__main__':
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument('--backup', action='store_true')
    args.add_argument('path')
    options = args.parse_args()
    try:
        check(options.path, options.backup)
    except (EOFError, OSError, ValueError, tarfile.TarError, lzma.LZMAError) as error:
        sys.exit('root archive: %s' % error)
