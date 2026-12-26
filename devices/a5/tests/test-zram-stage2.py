#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host check of p105-stage2 zram0 setup and failure-recovery paths.

Extracts the zram setup block from initramfs/sbin/p105-stage2 and runs it
under /bin/sh against private stub files and stubbed mkswap/swapon binaries.
"""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
STAGE2 = ROOT / "initramfs/sbin/p105-stage2"


def extract_zram_block() -> str:
    text = STAGE2.read_text()
    m = re.search(r"(# -+ zram swap -+.*?)(?=\n# -+ udev -+)", text, re.S)
    assert m, "zram swap block not found in p105-stage2"
    return m.group(1)


def run_case(
    block: str,
    *,
    init_disksize: str = "0",
    init_swaps: str = "Filename\tType\tSize\tUsed\tPriority\n",
    disksize_ro: bool = False,
    mkswap_rc: int = 0,
    swapon_rc: int = 0,
    swaps_unreadable_cleanup: bool = False,
    swaps_active_on_swapon_fail: bool = False,
    awk_fail_on_call: int = 0,
) -> dict:
    d = tempfile.mkdtemp(prefix="zram-stage2-test-")
    try:
        sysz = os.path.join(d, "syszram0")
        vm = os.path.join(d, "vm")
        bins = os.path.join(d, "bin")
        os.makedirs(sysz)
        os.makedirs(vm)
        os.makedirs(bins)
        dev_zram = os.path.join(d, "dev_zram0")
        swaps = os.path.join(d, "swaps")
        kmsg = os.path.join(d, "kmsg")
        reset_log = os.path.join(d, "reset_log")
        ds_path = os.path.join(sysz, "disksize")

        Path(dev_zram).write_text("")
        Path(kmsg).write_text("")
        Path(os.path.join(sysz, "comp_algorithm")).write_text("lzo lzo-rle [lz4] zstd\n")
        Path(ds_path).write_text(init_disksize + "\n")
        if disksize_ro:
            os.chmod(ds_path, 0o444)
        Path(swaps).write_text(init_swaps)
        Path(os.path.join(vm, "swappiness")).write_text("60\n")
        Path(os.path.join(vm, "page-cluster")).write_text("3\n")

        def mkbin(name: str, body: str) -> None:
            p = os.path.join(bins, name)
            Path(p).write_text("#!/bin/sh\n" + body + "\n")
            os.chmod(p, 0o755)

        mkswap_body = f"echo mkswap >> '{d}/calls'\n"
        if mkswap_rc != 0 and swaps_unreadable_cleanup:
            mkswap_body += f"chmod 000 '{swaps}'\n"
        mkswap_body += f"exit {mkswap_rc}"
        mkbin("mkswap", mkswap_body)

        swapon_body = f"echo swapon >> '{d}/calls'\n"
        if swaps_active_on_swapon_fail:
            swapon_body += f"printf '/dev/zram0 partition 262144 0 100\\n' >> '{swaps}'\n"
        if swapon_rc != 0 and swaps_unreadable_cleanup:
            swapon_body += f"chmod 000 '{swaps}'\n"
        swapon_body += f"exit {swapon_rc}"
        mkbin("swapon", swapon_body)

        if awk_fail_on_call > 0:
            real_awk = shutil.which("awk")
            assert real_awk, "awk not found"
            awk_cnt = os.path.join(d, "awk_cnt")
            Path(awk_cnt).write_text("0\n")
            mkbin(
                "awk",
                f'n=$(($(cat "{awk_cnt}") + 1)); echo "$n" > "{awk_cnt}"\n'
                f'if [ "$n" -eq {awk_fail_on_call} ]; then exit 2; fi\n'
                f'exec "{real_awk}" "$@"',
            )

        t = block
        t = t.replace("[ -b /dev/zram0 ]", f"[ -e '{dev_zram}' ]")
        t = t.replace("/sys/block/zram0/reset", reset_log)
        t = t.replace("/sys/block/zram0", sysz)
        t = t.replace("/proc/swaps", swaps)
        t = t.replace("/proc/sys/vm", vm)
        t = t.replace("mkswap /dev/zram0", f"mkswap '{dev_zram}'")
        t = t.replace("swapon -p 100 /dev/zram0", f"swapon -p 100 '{dev_zram}'")

        sp = os.path.join(d, "run.sh")
        Path(sp).write_text(
            f'#!/bin/sh\nexport PATH="{bins}:/usr/bin:/bin"\n'
            f'msg() {{ echo "$*" >> \'{kmsg}\'; }}\n'
            f"{t}\n"
            f'echo "CONTINUED" >> \'{kmsg}\'\n'
        )
        res = subprocess.run(["/bin/sh", sp], capture_output=True, text=True)
        assert res.returncode == 0, f"sh exited {res.returncode}: {res.stderr}"

        if os.path.exists(swaps):
            os.chmod(swaps, 0o644)
        if disksize_ro:
            os.chmod(ds_path, 0o644)
        return {
            "kmsg": Path(kmsg).read_text().splitlines(),
            "reset": Path(reset_log).read_text().strip() if os.path.exists(reset_log) else None,
            "disksize": Path(ds_path).read_text().strip(),
            "calls": Path(f"{d}/calls").read_text().splitlines() if os.path.exists(f"{d}/calls") else [],
            "swappiness": Path(os.path.join(vm, "swappiness")).read_text().strip(),
            "page_cluster": Path(os.path.join(vm, "page-cluster")).read_text().strip(),
        }
    finally:
        for root, _, files in os.walk(d):
            for f in files:
                try:
                    os.chmod(os.path.join(root, f), 0o644)
                except OSError:
                    pass
        shutil.rmtree(d)


def main() -> None:
    subprocess.run(["/bin/sh", "-n", str(STAGE2)], check=True)
    block = extract_zram_block()

    # 1. Happy path
    r = run_case(block)
    assert r["kmsg"] == ["P105: zram0 swap active (256M)", "CONTINUED"]
    assert r["reset"] is None and r["calls"] == ["mkswap", "swapon"]
    assert r["swappiness"] == "80" and r["page_cluster"] == "0"

    # 2. mkswap fails -> logs failure, resets idle device once, continues startup
    r = run_case(block, mkswap_rc=1)
    assert r["kmsg"] == ["P105: zram0 mkswap failed", "CONTINUED"]
    assert r["reset"] == "1" and r["calls"] == ["mkswap"]

    # 3. swapon fails -> logs failure, resets idle device once, continues startup
    r = run_case(block, swapon_rc=1)
    assert r["kmsg"] == ["P105: zram0 swapon failed", "CONTINUED"]
    assert r["reset"] == "1" and r["calls"] == ["mkswap", "swapon"]

    # 4. Already active in /proc/swaps -> leave alone
    r = run_case(
        block,
        init_swaps="Filename\tType\tSize\tUsed\tPriority\n/dev/zram0\tpartition\t262144\t0\t100\n",
    )
    assert r["kmsg"] == ["CONTINUED"] and r["reset"] is None and r["calls"] == []

    # 5. Already initialized (disksize != 0) -> leave alone
    r = run_case(block, init_disksize="268435456")
    assert r["kmsg"] == ["CONTINUED"] and r["reset"] is None and r["calls"] == []
    assert r["disksize"] == "268435456"

    # 6. disksize write fails -> logs failure, does NOT reset
    r = run_case(block, disksize_ro=True)
    assert r["kmsg"] == ["P105: zram0 disksize failed", "CONTINUED"]
    assert r["reset"] is None and r["calls"] == []

    # 7. /proc/swaps unreadable during cleanup -> logs failure, skips reset
    r = run_case(block, swapon_rc=1, swaps_unreadable_cleanup=True)
    assert r["kmsg"] == ["P105: zram0 swapon failed", "CONTINUED"]
    assert r["reset"] is None

    # 8. swapon fails but /dev/zram0 became active -> logs failure, skips reset
    r = run_case(block, swapon_rc=1, swaps_active_on_swapon_fail=True)
    assert r["kmsg"] == ["P105: zram0 swapon failed", "CONTINUED"]
    assert r["reset"] is None

    # 9. awk parser error (exit 2) on initial check -> skips setup cleanly
    r = run_case(block, awk_fail_on_call=1)
    assert r["kmsg"] == ["CONTINUED"] and r["reset"] is None and r["calls"] == []

    # 10. swapon adds active entry + returns error, then awk fails (exit 2) on cleanup -> skips reset
    r = run_case(block, swapon_rc=1, swaps_active_on_swapon_fail=True, awk_fail_on_call=2)
    assert r["kmsg"] == ["P105: zram0 swapon failed", "CONTINUED"]
    assert r["reset"] is None

    print("p105-stage2 zram setup and 10 failure-recovery cases passed")


if __name__ == "__main__":
    main()
