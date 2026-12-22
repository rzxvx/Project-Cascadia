#!/usr/bin/env python3
"""Cache hash-checked macOS ipwnder and gaster from Legacy iOS Kit."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import platform
import sys
import tempfile
import urllib.error
import urllib.request


ROOT = Path(__file__).resolve().parents[1]
CACHE = ROOT / "build/tools"
SOURCE = "https://raw.githubusercontent.com/LukeZGD/Legacy-iOS-Kit/63179c3b4fe9d070bb0026f76feff8e763d1f37d/bin/macos"
BINARIES = {
    "ipwnder": "ba73e6633aa431a62c1e79156feff47fec37bb754fb831efe969b7c5c265c37f",
    "gaster": "1a208ff60ce42626da6574b8a6bcd8306e6220cf95c40b46c2ef1f4dee9b95f0",
}


def fail(message: str) -> None:
    raise SystemExit(f"error: {message}")


def valid(name: str) -> bool:
    path = CACHE / name
    if not path.is_file() or not os.access(path, os.X_OK):
        return False
    return hashlib.sha256(path.read_bytes()).hexdigest() == BINARIES[name]


def install(name: str) -> None:
    url = f"{SOURCE}/{name}"
    print(f"==> downloading pinned {name} from Legacy iOS Kit", file=sys.stderr)
    CACHE.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(prefix=f"{name}-", dir=CACHE, delete=False) as temp:
        staged = Path(temp.name)
        try:
            digest = hashlib.sha256()
            with urllib.request.urlopen(url, timeout=60) as response:
                while block := response.read(1024 * 1024):
                    digest.update(block)
                    temp.write(block)
                    if temp.tell() > 8 * 1024 * 1024:
                        fail(f"{name} download exceeds 8 MiB")
            if digest.hexdigest() != BINARIES[name]:
                fail(f"{name} SHA-256 mismatch (got {digest.hexdigest()})")
            temp.flush()
            staged.chmod(0o755)
            os.replace(staged, CACHE / name)
        except (OSError, urllib.error.URLError) as exc:
            fail(f"could not download {name}: {exc}; pass --pwner PATH")
        finally:
            staged.unlink(missing_ok=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--status", action="store_true", help="check the cache without downloading")
    parser.add_argument("--gaster", action="store_true", help="print the cached USB reset tool instead")
    args = parser.parse_args()
    if platform.system() != "Darwin":
        fail("automatic ipwnder setup is supported on macOS; install ipwnder and pass --pwner PATH")
    names = ("gaster",) if args.gaster else ("ipwnder", "gaster")
    missing = [name for name in names if not valid(name)]
    if missing and args.status:
        fail(f"{', '.join(missing)} not cached; run ./cascadia ipad4 pwner")
    for name in missing:
        install(name)
    print(CACHE / ("gaster" if args.gaster else "ipwnder"))


if __name__ == "__main__":
    main()
