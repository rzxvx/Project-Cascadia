#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host check of PR #94 s2idle patch apply/reverse and config fragment hygiene.

Verifies 0014-cpuidle-apple-s5l-s2idle.patch applies cleanly, reverses cleanly
with byte-identical round-trip against Linux v6.12 drivers/cpuidle/{Kconfig.arm,
Makefile}, and checks the shared p105ap.config and P105-only p105-suspend.config
fragments have no self-contradictions and stay scoped to P105.
"""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "patches/tree/0014-cpuidle-apple-s5l-s2idle.patch"
COMMON_CONFIG = ROOT / "config/p105ap.config"
SUSPEND_CONFIG = ROOT / "config/p105-suspend.config"
K93_CONFIG = ROOT / "config/k93ap.config"
CASCADIA = ROOT / "cascadia"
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

    # Check config fragments have no self-contradictions and stay scoped to P105.
    if shutil.which("awk") and CHECK_AWK.exists():
        for cfg_path in (COMMON_CONFIG, SUSPEND_CONFIG, K93_CONFIG):
            subprocess.run(["awk", "-f", str(CHECK_AWK), str(cfg_path)], check=True)

    common = COMMON_CONFIG.read_text().splitlines()
    assert "# CONFIG_SUSPEND is not set" in common
    for sym in ("CONFIG_SUSPEND=y", "CONFIG_PM_DEBUG=y", "CONFIG_CPU_IDLE=y",
                "CONFIG_ARM_APPLE_S5L_CPUIDLE=y"):
        assert sym not in common, f"{sym} should not be in shared p105ap.config"

    suspend = SUSPEND_CONFIG.read_text().splitlines()
    for sym in ("CONFIG_SUSPEND=y", "CONFIG_PM_DEBUG=y", "CONFIG_CPU_IDLE=y",
                "CONFIG_ARM_APPLE_S5L_CPUIDLE=y"):
        assert sym in suspend, f"{sym} missing from p105-suspend.config"
    assert "# CONFIG_SUSPEND is not set" not in suspend

    k93 = K93_CONFIG.read_text().splitlines()
    for sym in ("CONFIG_SUSPEND=y", "CONFIG_ARM_APPLE_S5L_CPUIDLE=y"):
        assert sym not in k93, f"{sym} should not be in k93ap.config"

    # Verify board config selection wires p105-suspend.config only to p105.
    cascadia_text = CASCADIA.read_text()
    p105_match = re.search(r'^\s*p105\).*?;;', cascadia_text, re.MULTILINE | re.DOTALL)
    k93_match = re.search(r'^\s*k93\).*?;;', cascadia_text, re.MULTILINE | re.DOTALL)
    assert p105_match and "config/p105-suspend.config" in p105_match.group(0)
    assert p105_match and "config/p105-scheduling.config" in p105_match.group(0)
    assert k93_match and "config/p105-suspend.config" not in k93_match.group(0)

    print(
        f"s2idle 0014 patch ({source_desc}), p105ap.config, and p105-suspend.config checks passed"
    )


if __name__ == "__main__":
    main()
