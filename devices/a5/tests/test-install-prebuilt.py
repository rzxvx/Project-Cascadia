#!/usr/bin/env python3
"""Exercise a resumed NAND install with a synthetic release and no device."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TAR = "desktop-root.tar.xz"


class InstallPrebuilt(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        repo = Path(tmp.name)
        self.root = repo / "devices/a5"
        self.cache = self.root / "build/prebuilt/v1"
        self.cache.mkdir(parents=True)
        (self.cache.parent / "current").symlink_to("v1")
        self.release = repo / "prebuilt/stable"
        self.release.mkdir(parents=True)
        files = []
        for name in (TAR, "cascadia.deb", "cascadia-hfs", "ppn_lwvmw.ko", "nand-zImage-dtb"):
            data = name.encode()
            (self.cache / name).write_bytes(data)
            (self.release / name).write_bytes(data)
            files.append(dict(name=name, url=str(self.release / name), size=len(data),
                              sha256=hashlib.sha256(data).hexdigest()))
        (self.release / "a5.json").write_text(json.dumps(dict(version="v1", files=files)))

        # Run the real installer and get subcommand, stubbing out the other
        # subcommands and stopping at the first device interaction.
        shutil.copyfile(ROOT / "cascadia", self.root / "installer")
        (self.root / "cascadia").write_text("""
case "$1" in
    get) exec bash ./installer get ;;
    setup|firmware|build) echo "$1" >> steps ;;
    *) exit 1 ;;
esac
""")
        tools = self.root / "tools/nand-volume"
        tools.mkdir(parents=True)
        (tools / "install-steps.sh").write_text("""
install_ask_disk() { echo nand; }
nv_filled() { return 1; }
ask() { return 0; }
lx_up() { echo device >> steps; exit 0; }
""")
        lib = repo / "lib"
        lib.mkdir()
        (lib / "host.sh").touch()
        shutil.copyfile(ROOT.parents[1] / "lib/prebuilt.py", lib / "release.py")
        # Only replace the transport. Keep the actual size and digest checks.
        (lib / "prebuilt.py").write_text("""
import release, shutil, sys
from pathlib import Path
def fetch(url, path, size):
    with open("steps", "a") as log:
        print("fetch", Path(path).name, file=log)
    shutil.copyfile(url, path)
release.fetch = fetch
sys.exit(release.main(sys.argv[1:]))
""")

    def install(self, *steps, success=True, **env):
        result = subprocess.run(["bash", "installer", "install"], cwd=self.root,
                                env={"PATH": os.environ["PATH"], **env}, stdin=subprocess.DEVNULL,
                                capture_output=True, text=True)
        self.assertEqual(result.returncode == 0, success, result.stderr)
        self.assertEqual((self.root / "steps").read_text().splitlines(), ["setup", *steps])
        return result.stdout

    def experimental(self):
        other = self.release.parent / "experimental"
        shutil.copytree(self.release, other)
        cache = self.cache.parent / "v2"
        shutil.copytree(self.cache, cache)
        manifest = json.loads((other / "a5.json").read_text())
        manifest["version"] = "v2"
        for f in manifest["files"]:
            f["url"] = str(other / f["name"])
            if f["name"] == "ppn_lwvmw.ko":
                data = b"experimental module"
                (other / f["name"]).write_bytes(data)
                (cache / f["name"]).write_bytes(data)
                f.update(size=len(data), sha256=hashlib.sha256(data).hexdigest())
        (other / "a5.json").write_text(json.dumps(manifest))

    def test_verified_cache_needs_no_download(self):
        out = self.install("firmware", "build", "device")
        self.assertIn("selected prebuilt: stable v1", out)
        self.assertNotIn("previous selection:", out)

    def test_first_install_without_current(self):
        (self.cache.parent / "current").unlink()
        out = self.install("firmware", "build", "device")
        self.assertIn("selected prebuilt: stable v1", out)
        self.assertNotIn("previous selection:", out)

    def test_plain_install_after_experimental_get(self):
        self.experimental()
        current = self.cache.parent / "current"
        current.unlink()
        current.symlink_to("v2")
        out = self.install("firmware", "build", "device")
        self.assertIn("previous selection: v2", out)
        self.assertIn("CHANNEL=experimental ./cascadia mini1 install", out)
        self.assertIn("ppn_lwvmw.ko from stable v1", out)
        self.assertEqual(os.readlink(current), "v1")
        module = self.root / "build/nand-volume/mods/ppn_lwvmw.ko"
        self.assertEqual(module.read_bytes(), b"ppn_lwvmw.ko")

    def test_explicit_experimental_install(self):
        self.experimental()
        out = self.install("firmware", "build", "device", CHANNEL="experimental")
        self.assertIn("selected prebuilt: experimental v2", out)
        self.assertIn("ppn_lwvmw.ko from experimental v2", out)
        module = self.root / "build/nand-volume/mods/ppn_lwvmw.ko"
        self.assertEqual(module.read_bytes(), b"experimental module")
        self.assertNotIn("For experimental builds", out)

    def test_no_stable_manifest(self):
        self.experimental()
        (self.release / "a5.json").unlink()
        out = self.install("firmware", "build", "device")
        self.assertIn("selected prebuilt: experimental v2", out)
        self.assertNotIn("For experimental builds", out)

    def test_missing_and_truncated_files_only(self):
        (self.cache / TAR).unlink()
        (self.cache / "nand-zImage-dtb").write_bytes(b"short")
        self.install("fetch " + TAR, "fetch nand-zImage-dtb", "firmware", "build", "device")

    def test_same_size_corruption(self):
        (self.cache / TAR).write_bytes(b"X" * len(TAR))
        self.install("fetch " + TAR, "firmware", "build", "device")
        self.assertEqual((self.cache / TAR).read_bytes(), TAR.encode())

    def test_bad_replacement_stops_before_device(self):
        (self.cache / TAR).write_bytes(b"short")
        (self.release / TAR).write_bytes(b"X" * len(TAR))
        self.install("fetch " + TAR, success=False)
        self.assertFalse((self.cache / TAR).exists())


if __name__ == "__main__":
    unittest.main()
