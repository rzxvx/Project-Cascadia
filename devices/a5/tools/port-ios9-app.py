#!/usr/bin/env python3
"""Prepare the pinned prebuilt Cascadia app for iPad2,5 iOS 9.3.5.

After `prepare`, sign pkg/usr/libexec/cascadia-helper and
pkg/Applications/Cascadia.app/Cascadia on the iPad with `ldid -S`, copy
both back, then run `package`. Neither command installs anything on the iPad.
"""
import argparse
import hashlib
from pathlib import Path
import plistlib
import re
import shutil
import subprocess

HERE = Path(__file__).resolve().parent.parent
PREBUILT_SHA256 = "603b33034ac043b54f56ef70e0d4e0db9d443040091645d2c4e374a76c59eb27"
OLD_BUILD = b"12H321"
NEW_BUILD = b"13G36"
PATCH_BUILD = NEW_BUILD + b"\0"  # preserve every Mach-O file offset
TARGET_LINE = "var TARGET_BUILD = '12H321', TARGET_VERSION = '8.4.1';"
PORT_LINE = "var TARGET_BUILD = '13G36', TARGET_VERSION = '9.3.5';"


def prepare(source: Path, work: Path) -> None:
    data = source.read_bytes()
    if hashlib.sha256(data).hexdigest() != PREBUILT_SHA256:
        raise SystemExit("prebuilt app hash differs; inspect this release before patching")
    if work.exists():
        raise SystemExit(f"work directory already exists: {work}")
    pkg = work / "pkg"
    pkg.mkdir(parents=True)
    subprocess.run(["dpkg-deb", "-x", str(source), str(pkg)], check=True)
    subprocess.run(["dpkg-deb", "-e", str(source), str(pkg / "DEBIAN")], check=True)

    helper = pkg / "usr/libexec/cascadia-helper"
    h = helper.read_bytes()
    if h.count(OLD_BUILD) != 2 or NEW_BUILD in h:
        raise SystemExit("helper version strings differ from the inspected build")
    assert len(PATCH_BUILD) == len(OLD_BUILD)
    patched = h.replace(OLD_BUILD, PATCH_BUILD)
    if len(patched) != len(h):
        raise SystemExit("version patch changed the Mach-O length")
    helper.write_bytes(patched)
    helper.chmod(0o4755)

    html = (HERE / "app/www/index.html").read_text()
    if html.count(TARGET_LINE) != 1 or html.count("s.build === '12H321'") != 2:
        raise SystemExit("source app UI differs from the inspected build")
    html = html.replace(TARGET_LINE, PORT_LINE)
    (pkg / "Applications/Cascadia.app/www/index.html").write_text(html)

    info = pkg / "Applications/Cascadia.app/Info.plist"
    with info.open("rb") as f:
        props = plistlib.load(f)
    if props.get("CFBundleIdentifier") != "org.cascadia.boot" or "CFBundleURLTypes" in props:
        raise SystemExit("app metadata differs from the inspected build")
    props["CFBundleURLTypes"] = [{"CFBundleURLName": "org.cascadia.boot",
                                   "CFBundleURLSchemes": ["cascadia-boot"]}]
    with info.open("wb") as f:
        plistlib.dump(props, f)

    control = pkg / "DEBIAN/control"
    c = control.read_text()
    c, n = re.subn(r"(?m)^Version: 0\.7$", "Version: 0.7+ios9.5", c)
    if n != 1:
        raise SystemExit("package version differs from the inspected build")
    control.write_text(c)
    postinst = pkg / "DEBIAN/postinst"
    p = postinst.read_text()
    old = "su -c uicache mobile"
    if p.count(old) != 1:
        raise SystemExit("package registration script differs from the inspected build")
    postinst.write_text(p.replace(old, "uicache -p /Applications/Cascadia.app"))
    print(f"prepared {helper}; sign it on the iPad before packaging")


def package(work: Path, signed: Path, signed_app: Path, out: Path) -> None:
    pkg = work / "pkg"
    if not pkg.is_dir():
        raise SystemExit(f"no prepared package: {pkg}")
    h = signed.read_bytes()
    if h.count(NEW_BUILD) != 2 or OLD_BUILD in h:
        raise SystemExit("signed helper does not have the iOS 9 build strings")
    helper = pkg / "usr/libexec/cascadia-helper"
    shutil.copyfile(signed, helper)
    helper.chmod(0o4755)
    app = pkg / "Applications/Cascadia.app/Cascadia"
    if signed_app.read_bytes()[:4] != app.read_bytes()[:4]:
        raise SystemExit("signed app is not the expected ARM Mach-O")
    shutil.copyfile(signed_app, app)
    app.chmod(0o755)
    out.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(["dpkg-deb", "--root-owner-group", "-Zgzip", "-b",
                    str(pkg), str(out)], check=True)
    print(f"packaged {out} ({hashlib.sha256(out.read_bytes()).hexdigest()})")


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="command", required=True)
    prep = sub.add_parser("prepare")
    prep.add_argument("source", type=Path)
    prep.add_argument("work", type=Path)
    pack = sub.add_parser("package")
    pack.add_argument("work", type=Path)
    pack.add_argument("signed_helper", type=Path)
    pack.add_argument("signed_app", type=Path)
    pack.add_argument("out", type=Path)
    a = ap.parse_args()
    if a.command == "prepare":
        prepare(a.source, a.work)
    else:
        package(a.work, a.signed_helper, a.signed_app, a.out)
