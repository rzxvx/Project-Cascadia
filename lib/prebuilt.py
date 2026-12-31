#!/usr/bin/env python3
"""prebuilt.py -- prebuilt images by manifest: fetch them, or write the manifest.

    prebuilt.py get MANIFEST DEST       the files MANIFEST names, into DEST/<version>/
                                        (resumed, checked by sha256), and
                                        DEST/current pointing at that version
    prebuilt.py manifest DIR VERSION URLBASE COMMIT OUT
                                        a manifest for the files in DIR, each at
                                        URLBASE/<name> (a GitHub release's)
    prebuilt.py current DEST            the version DEST/current points at
    prebuilt.py file MANIFEST NAME OUT  one file MANIFEST names, to OUT (checked
                                        by sha256): the iOS tools a computer
                                        without Xcode cannot build

A manifest is prebuilt/<channel>/<soc>.json in the repository: the version,
the commit it was built from, and per file its URL, size and sha256.  The
files themselves live in GitHub Releases, not in git: they are tens to
hundreds of MB, and every version would stay in the history for good.
Standard library only.
"""
import hashlib
import http.client
import json
import os
import re
import sys
import tempfile
import time
import urllib.request

CHUNK = 1 << 20


def fail(msg):
    sys.exit('prebuilt: ' + msg)


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(CHUNK), b''):
            h.update(b)
    return h.hexdigest()


def tls_context():
    """the default checks, with the system's CA bundle added: Python from
    python.org on macOS has no CA certificates of its own until its "Install
    Certificates" is run, and GitHub then fails as CERTIFICATE_VERIFY_FAILED
    (macOS's /etc/ssl/cert.pem is there all along); certifi's too if it is
    installed"""
    import ssl
    ctx = ssl.create_default_context()
    found = []
    try:
        import certifi
        found.append(certifi.where())
    except ImportError:
        pass
    found += ['/etc/ssl/cert.pem',                      # macOS, Alpine
              '/etc/ssl/certs/ca-certificates.crt',     # Debian, Ubuntu, Arch
              '/etc/pki/tls/certs/ca-bundle.crt']       # Fedora
    for f in found:
        if os.path.isfile(f):
            try:
                ctx.load_verify_locations(cafile=f)
            except (OSError, ssl.SSLError):
                pass
    return ctx


TLS = None


def fetch(url, path, size):
    """into path.part, resumed from where an earlier try stopped"""
    part = path + '.part'
    have = os.path.getsize(part) if os.path.exists(part) else 0
    if have > size:
        os.remove(part); have = 0
    global TLS
    TLS = TLS or tls_context()
    tries = 0
    while have < size:
        req = urllib.request.Request(url, headers={'Range': 'bytes=%d-' % have} if have else {})
        try:
            with urllib.request.urlopen(req, timeout=60, context=TLS) as r, open(part, 'ab' if have else 'wb') as f:
                end = size
                if r.status == 206:
                    m = re.fullmatch(r'bytes (\d+)-(\d+)/(\d+|\*)', r.headers.get('Content-Range') or '')
                    if (not m or int(m[1]) != have or not have <= int(m[2]) < size
                            or m[3] not in ('*', str(size))):
                        raise OSError('unexpected Content-Range')
                    end = int(m[2]) + 1
                elif r.status != 200:
                    raise OSError('unexpected HTTP status %s' % r.status)
                restart = bool(have) and r.status == 200  # ignored Range
                t0, last = time.time(), 0
                while restart or have < end:
                    b = r.read(CHUNK)
                    if not b:
                        break
                    next_offset = (0 if restart else have) + len(b)
                    if next_offset > end or (next_offset == end and r.read(1)):
                        raise OSError('more bytes than expected')
                    if restart:                     # keep the prefix on an empty reply
                        f.truncate(0)
                        restart = False
                    f.write(b)
                    have = next_offset
                    if time.time() - last > 0.5 or have == size:
                        last = time.time()
                        rate = have / max(time.time() - t0, 0.1) / 1048576
                        sys.stderr.write('\r    %s  %5.1f%%  %6.1f MB  %5.1f MB/s ' % (
                            os.path.basename(path), 100.0 * have / size, have / 1048576, rate))
            # EOF can arrive without an error. A complete, capped 206 range
            # advances the offset normally and should not use a retry.
            if have < end:
                raise OSError('short download (%d of %d bytes)' % (have, size))
        except (OSError, http.client.HTTPException) as e:
            have = os.path.getsize(part) if os.path.exists(part) else 0
            if 'CERTIFICATE_VERIFY_FAILED' in str(e):  # (no try of it again helps)
                sys.stderr.write('\n')
                fail('%s: %s\n    This Python trusts no certificate authority.  On macOS, with Python '
                     'from python.org: open /Applications/Python 3.*/Install Certificates.command, '
                     'or: pip3 install certifi.  Then run it again.' % (url, e))
            tries += 1
            if tries > 5:
                sys.stderr.write('\n')
                fail('%s: %s -- run it again to resume' % (url, e))
            time.sleep(2 * tries)
    sys.stderr.write('\n')
    os.replace(part, path)


def get_file(f, p):
    if os.path.exists(p) and os.path.getsize(p) == f['size'] and sha256(p) == f['sha256']:
        print('    ok: %s (have it)' % f['name'])
        return
    fetch(f['url'], p, f['size'])
    if sha256(p) != f['sha256']:
        os.remove(p)
        fail('%s does not match its sha256 -- removed; run it again' % f['name'])
    print('    ok: %s' % f['name'])


def get(manifest, dest):
    with open(manifest) as source:
        m = json.load(source)
    vdir = os.path.join(dest, m['version'])
    os.makedirs(vdir, exist_ok=True)
    for f in m['files']:
        get_file(f, os.path.join(vdir, f['name']))
    # Prepare the link without removing the last working selection. A close
    # error on the buffered manifest must also abort before publishing it.
    with tempfile.TemporaryDirectory(dir=dest) as staging:
        link = os.path.join(staging, 'current')
        os.symlink(m['version'], link)
        with tempfile.TemporaryDirectory(dir=vdir) as tmp:
            meta = os.path.join(tmp, 'manifest.json')
            with open(meta, 'w') as out:
                json.dump(m, out, indent=1)
            os.replace(meta, os.path.join(vdir, 'manifest.json'))
        os.replace(link, os.path.join(dest, 'current'))
    print('    prebuilt %s (commit %s)' % (m['version'], m.get('commit', '?')))


def manifest(d, version, urlbase, commit, out):
    files = []
    for n in sorted(os.listdir(d)):
        p = os.path.join(d, n)
        if not os.path.isfile(p) or n == 'manifest.json' or n.endswith('.part'):
            continue
        files.append({'name': n, 'url': urlbase.rstrip('/') + '/' + n,
                      'size': os.path.getsize(p), 'sha256': sha256(p)})
    m = {'version': version, 'commit': commit, 'files': files}
    os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
    with open(out, 'w') as f:
        json.dump(m, f, indent=1)
        f.write('\n')
    print('manifest: %s, %d files' % (out, len(files)))


def main(a):
    if a[:1] == ['get'] and len(a) == 3:
        get(a[1], a[2])
    elif a[:1] == ['manifest'] and len(a) == 6:
        manifest(*a[1:])
    elif a[:1] == ['file'] and len(a) == 4:
        m = json.load(open(a[1]))
        f = [f for f in m['files'] if f['name'] == a[2]]
        if not f:
            fail('%s names no %s (an older release?)' % (a[1], a[2]))
        os.makedirs(os.path.dirname(os.path.abspath(a[3])), exist_ok=True)
        get_file(f[0], a[3])
    elif a[:1] == ['current'] and len(a) == 2:
        cur = os.path.join(a[1], 'current')
        if not os.path.islink(cur):
            return 1
        print(os.readlink(cur))
    else:
        sys.stderr.write(__doc__)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
