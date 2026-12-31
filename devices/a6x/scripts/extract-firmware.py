#!/usr/bin/env python3
"""Extract the pinned iPad3,6 / iOS 8.4.1 IPSW inputs used by the P103 port.

The IMG3 files are copied unchanged. The command-line firmware flow then runs
prepare-boot-chain.py, which guards and patches these exact P103 inputs. The
P103.mtprops blob is extracted from the encrypted root filesystem with the
repository's read-only rootfs extractor.
"""

from __future__ import annotations

import hashlib
import os
import plistlib
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path


BUILD = "12H321"
PRODUCT_VERSION = "8.4.1"
PRODUCT_TYPE = "iPad3,6"
ROOTFS_DMG = "058-24407-023.dmg"
# Public iOS 8.4.1 / iPad3,6 RootFS key (AES key followed by HMAC-SHA1 key).
ROOTFS_KEY = "13f3003d076f57704200577251dae21801be38ce070b08289e9b4c791fb968144b375ce5"
ROOTFS_EXTRACT = Path("devices/a5/scripts/rootfs-extract.py")
BT_EXTRACT = Path("devices/a5/scripts/extract-bt-firmware.py")
SGX_EXTRACT = Path("devices/a6x/scripts/extract-sgx554-firmware.py")
VXE_EXTRACT = Path("devices/a6x/scripts/extract-vxe380-firmware.py")
# Public 12H321 kernelcache key for iPad3,6; used only to extract SGX554 data.
KC_IV = "b325c546459c70277dc9aae74dd950cd"
KC_KEY = "29a61a3886ff3ae7df2a3e489f02e38e97a16365b3dae13430ffbb4b54eecee6"

ROOTFS_FILES = (
    ("/usr/share/firmware/multitouch/P103.mtprops", "P103.mtprops"),
    ("/usr/share/firmware/wifi/4334b1/centennial.trx", "wifi/centennial.trx"),
    ("/usr/share/firmware/wifi/4334b1/centennial.clmb", "wifi/centennial.clmb"),
    ("/usr/share/firmware/wifi/4334b1/centennial.map", "wifi/centennial.map"),
    ("/usr/share/firmware/wifi/4334b1/centennial-logstrs.bin", "wifi/centennial-logstrs.bin"),
    ("/usr/share/firmware/wifi/4334b1/randall.trx", "wifi/randall.trx"),
    ("/usr/share/firmware/wifi/4334b1/randall.clmb", "wifi/randall.clmb"),
    ("/usr/share/firmware/wifi/4334b1/randall.map", "wifi/randall.map"),
    ("/usr/share/firmware/wifi/4334b1/randall-logstrs.bin", "wifi/randall-logstrs.bin"),
    ("/usr/share/firmware/wifi/4334b1/heineken-m-mm.txt", "wifi/heineken-m-mm.txt"),
    ("/usr/share/firmware/wifi/4334b1/heineken-m-ms.txt", "wifi/heineken-m-ms.txt"),
    ("/usr/share/firmware/wifi/4334b1/heineken-t-st.txt", "wifi/heineken-t-st.txt"),
    ("/usr/share/firmware/wifi/4334b1/heineken-u-st.txt", "wifi/heineken-u-st.txt"),
    ("/usr/share/firmware/wifi/4334b1/randall-m-ms.txt", "wifi/randall-m-ms.txt"),
    ("/usr/share/firmware/wifi/4334b1/randall-u-st.txt", "wifi/randall-u-st.txt"),
    ("/usr/sbin/BlueTool", "bluetooth/BlueTool"),
)

FILES = (
    (
        "Firmware/dfu/iBSS.p103.RELEASE.dfu",
        "iBSS.p103.RELEASE.dfu",
        78220,
        "d5c845da6fa9ed5044e43887aa1f1c593d7094d19ea08f3bdbba9ed59407d470",
    ),
    (
        "Firmware/dfu/iBEC.p103.RELEASE.dfu",
        "iBEC.p103.RELEASE.dfu",
        295308,
        "6e3facb8954ae944120e280192521bf5012981910b19247859c626c102116294",
    ),
    (
        "Firmware/all_flash/all_flash.p103ap.production/DeviceTree.p103ap.img3",
        "DeviceTree.p103ap.img3",
        86732,
        "ef58c3eab6154eb2dfd1f3dfe62960142cb7da302063aa4a2ec7a805ec2feb81",
    ),
    (
        "kernelcache.release.p103",
        "kernelcache.release.p103",
        9406732,
        "fd0fb54c2ef44baf04d8aacf21036de03aa6c27192f9183e8d11028705922070",
    ),
)
MTPROPS_SIZE = 70336
MTPROPS_SHA256 = "2d3c60af96fe72f30b8be5ebe0400a9379fb9825eb2bfca4beaee1536aec2e1f"


def fail(message: str) -> "NoReturn":
    raise SystemExit(f"error: {message}")


def digest(path: Path) -> tuple[int, str]:
    h = hashlib.sha256()
    size = 0
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1024 * 1024), b""):
            size += len(block)
            h.update(block)
    return size, h.hexdigest()


def check(path: Path, expected_size: int, expected_sha: str) -> None:
    size, sha = digest(path)
    if size != expected_size:
        fail(f"{path.name}: got {size} bytes, expected {expected_size}")
    if sha != expected_sha:
        fail(f"{path.name}: SHA-256 {sha} does not match the P103 12H321 reference")


def copy_member(archive: zipfile.ZipFile, member: str, dest: Path) -> None:
    part = dest.with_name(dest.name + ".part")
    try:
        with archive.open(member) as src, part.open("wb") as dst:
            shutil.copyfileobj(src, dst, 1024 * 1024)
        os.replace(part, dest)
    except Exception:
        part.unlink(missing_ok=True)
        raise


def main() -> None:
    if len(sys.argv) != 3:
        fail("usage: extract-firmware.py IPSW OUTPUT_DIR")

    ipsw = Path(sys.argv[1])
    out = Path(sys.argv[2])
    if not ipsw.is_file():
        fail(f"no IPSW at {ipsw}")
    out.mkdir(parents=True, exist_ok=True)

    try:
        z = zipfile.ZipFile(ipsw)
    except zipfile.BadZipFile:
        fail(f"{ipsw} is not a valid IPSW zip archive")

    with z:
        try:
            manifest = plistlib.loads(z.read("BuildManifest.plist"))
        except (KeyError, plistlib.InvalidFileException) as exc:
            fail(f"could not read BuildManifest.plist: {exc}")
        if manifest.get("ProductBuildVersion") != BUILD or manifest.get("ProductVersion") != PRODUCT_VERSION:
            fail(
                f"this command is pinned to iOS {PRODUCT_VERSION} ({BUILD}); "
                f"got iOS {manifest.get('ProductVersion')} ({manifest.get('ProductBuildVersion')})"
            )
        if PRODUCT_TYPE not in manifest.get("SupportedProductTypes", []):
            fail(f"this IPSW does not support {PRODUCT_TYPE} / P103")

        names = set(z.namelist())
        for member, filename, size, sha in FILES:
            if member not in names:
                fail(f"P103 IPSW member is missing: {member}")
            dest = out / filename
            print(f"==> {filename} from IPSW")
            copy_member(z, member, dest)
            check(dest, size, sha)
            print(f"    ok: {size} bytes, SHA-256 {sha}")

        if ROOTFS_DMG not in names:
            fail(f"P103 IPSW root filesystem is missing: {ROOTFS_DMG}")
        rootfs_tool = Path("/cascadia") / ROOTFS_EXTRACT
        rootfs_args = []
        for internal, relative in ROOTFS_FILES:
            dest = out / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            rootfs_args.extend((internal, str(dest) + ".part"))
        print("==> touch, Wi-Fi and Bluetooth inputs from encrypted IPSW root filesystem", flush=True)
        subprocess.run(
            [
                sys.executable,
                str(rootfs_tool),
                "/ipsw.ipsw",
                ROOTFS_DMG,
                ROOTFS_KEY,
                *rootfs_args,
            ],
            check=True,
        )
        for _, relative in ROOTFS_FILES:
            dest = out / relative
            os.replace(str(dest) + ".part", dest)
            if relative == "P103.mtprops":
                check(dest, MTPROPS_SIZE, MTPROPS_SHA256)
            size, sha = digest(dest)
            print(f"    ok: {relative}: {size} bytes, SHA-256 {sha}")

        print("==> BCM4334 Bluetooth patchram candidates from BlueTool", flush=True)
        for module in ("Centennial Murata", "Centennial TDK", "Centennial USI",
                       "Randall Murata", "Randall USI"):
            name = "BCM4334B0-" + module.replace(" ", "-") + ".hcd"
            dest = out / "bluetooth" / name
            part = dest.with_name(name + ".part")
            subprocess.run(
                [sys.executable, str(Path("/cascadia") / BT_EXTRACT),
                 str(out / "bluetooth" / "BlueTool"), module, str(part)],
                check=True,
            )
            os.replace(part, dest)

        apple = out / "apple"
        apple.mkdir(exist_ok=True)
        print("==> SGX554 microkernel from P103 kernelcache", flush=True)
        subprocess.run(
            [sys.executable, str(Path("/cascadia") / SGX_EXTRACT),
             str(out / "kernelcache.release.p103"), str(apple / "sgx554.fw.part")],
            env={**os.environ, "SGX_KC_IV": KC_IV, "SGX_KC_KEY": KC_KEY},
            check=True,
        )
        os.replace(apple / "sgx554.fw.part", apple / "sgx554.fw")

        print("==> video encoder firmware from P103 kernelcache", flush=True)
        subprocess.run(
            [sys.executable, str(Path("/cascadia") / VXE_EXTRACT),
             str(out / "kernelcache.release.p103"), str(apple / "vxe380-firmware.bin.part")],
            env={**os.environ, "SGX_KC_IV": KC_IV, "SGX_KC_KEY": KC_KEY},
            check=True,
        )
        os.replace(apple / "vxe380-firmware.bin.part", apple / "vxe380-firmware.bin")

        print("==> cellular modem package from IPSW")
        for filename in ("Mav5-8.02.00.Release.bbfw", "Mav5-8.02.00.Release.plist"):
            member = "Firmware/" + filename
            if member not in names:
                fail(f"P103 IPSW modem member is missing: {member}")
            dest = out / filename
            copy_member(z, member, dest)
            size, sha = digest(dest)
            print(f"    ok: {filename}: {size} bytes, SHA-256 {sha}")

    print(f"==> P103 firmware inputs are in {out}")
    print("    Wi-Fi and Bluetooth module candidates are kept separately until the hardware module is identified.")
    print("    iBSS/iBEC/DeviceTree are untouched IMG3 inputs; no boot patch was applied.")


if __name__ == "__main__":
    main()
