#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host check of PR #94 s2idle patch apply/reverse and config fragment hygiene.

Verifies 0014-cpuidle-apple-s5l-s2idle.patch applies cleanly, reverses cleanly
with byte-identical round-trip against Linux v6.12 drivers/cpuidle/{Kconfig.arm,
Makefile}, and checks config/p105ap.config has no self-contradicting symbols.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "patches/tree/0014-cpuidle-apple-s5l-s2idle.patch"
CONFIG = ROOT / "config/p105ap.config"
CHECK_AWK = ROOT / "scripts/check-config-fragment.awk"

# Exact tail of Linux v6.12 drivers/cpuidle/Kconfig.arm (lines 125-132) and
# drivers/cpuidle/Makefile (lines 25-33) so this test works without build/linux.
V612_KCONFIG_ARM = (
    "\n" * 124
    + "\tselect DT_IDLE_STATES\n"
    + "\tselect QCOM_SCM\n"
    + "\tselect QCOM_SPM\n"
    + "\thelp\n"
    + "\t  Select this to enable cpuidle for Qualcomm processors.\n"
    + "\t  The Subsystem Power Manager (SPM) controls low power modes for the\n"
    + "\t  CPU and L2 cores. It interface with various system drivers to put\n"
    + "\t  the cores in low power modes.\n"
)

V612_MAKEFILE = (
    "\n" * 24
    + "obj-$(CONFIG_ARM_PSCI_CPUIDLE)\t\t+= cpuidle-psci.o\n"
    + "obj-$(CONFIG_ARM_PSCI_CPUIDLE_DOMAIN)\t+= cpuidle-psci-domain.o\n"
    + "obj-$(CONFIG_ARM_TEGRA_CPUIDLE)\t\t+= cpuidle-tegra.o\n"
    + "obj-$(CONFIG_ARM_QCOM_SPM_CPUIDLE)\t+= cpuidle-qcom-spm.o\n"
    + "\n"
    + "###############################################################################\n"
    + "# MIPS drivers\n"
)


def populate_sources(dst: Path) -> str:
    """Copy clean v6.12 files from build/linux if present, else use embedded v6.12 fixture."""
    linux_tree = ROOT / "build/linux"
    if (linux_tree / ".git").exists():
        try:
            for rel in ("drivers/cpuidle/Kconfig.arm", "drivers/cpuidle/Makefile"):
                data = subprocess.check_output(
                    ["git", "-C", str(linux_tree), "show", f"HEAD:{rel}"],
                    stderr=subprocess.DEVNULL,
                )
                target = dst / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data)
            return "build/linux HEAD"
        except subprocess.CalledProcessError:
            pass

    (dst / "drivers/cpuidle").mkdir(parents=True, exist_ok=True)
    (dst / "drivers/cpuidle/Kconfig.arm").write_text(V612_KCONFIG_ARM)
    (dst / "drivers/cpuidle/Makefile").write_text(V612_MAKEFILE)
    return "embedded Linux v6.12 fixture"


def main() -> None:
    with tempfile.TemporaryDirectory(prefix="s2idle-patch-test-") as tmp:
        td = Path(tmp)
        source_desc = populate_sources(td)
        orig_kconfig = (td / "drivers/cpuidle/Kconfig.arm").read_bytes()
        orig_makefile = (td / "drivers/cpuidle/Makefile").read_bytes()

        for args in (
            ["git", "apply", "--check", str(PATCH)],
            ["git", "apply", str(PATCH)],
            ["git", "apply", "-R", "--check", str(PATCH)],
            ["git", "apply", "-R", str(PATCH)],
        ):
            subprocess.run(args, cwd=td, check=True)

        assert (td / "drivers/cpuidle/Kconfig.arm").read_bytes() == orig_kconfig
        assert (td / "drivers/cpuidle/Makefile").read_bytes() == orig_makefile

        # Re-apply once more to verify expected symbol insertion
        subprocess.run(["git", "apply", str(PATCH)], cwd=td, check=True)
        assert "config ARM_APPLE_S5L_CPUIDLE" in (td / "drivers/cpuidle/Kconfig.arm").read_text()
        assert "cpuidle-apple-s5l.o" in (td / "drivers/cpuidle/Makefile").read_text()

    # Check config fragment has no self-contradictions (e.g. stale CONFIG_SUSPEND=n)
    if shutil.which("awk") and CHECK_AWK.exists():
        subprocess.run(["awk", "-f", str(CHECK_AWK), str(CONFIG)], check=True)
    cfg = CONFIG.read_text().splitlines()
    assert "CONFIG_SUSPEND=y" in cfg
    assert "# CONFIG_SUSPEND is not set" not in cfg
    assert "CONFIG_ARM_APPLE_S5L_CPUIDLE=y" in cfg

    print(f"s2idle 0014 patch ({source_desc}) and p105ap.config checks passed")


if __name__ == "__main__":
    main()
