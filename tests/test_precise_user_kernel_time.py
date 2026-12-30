#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for precise-user-kernel-time.patch (HAS_FAST_CNTVCT -> PRECISE_USER_KERNEL_TIME=1)."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "board/gaokun3/patches/xnu/precise-user-kernel-time.patch"
DEVICE = ROOT / "tools/_lib/device.py"
XNU_WORK_CANDIDATES = (
    ROOT / ".build/gaokun3/gaokun3/macos-27.3-26C62/gaokun3_macos/tree/.cache/xnu-work",
    ROOT.parents[1] / "gaokun3-macos/.build/gaokun3/gaokun3/macos-27.3-26C62/gaokun3_macos/tree/.cache/xnu-work",
)


class TestPreciseUserKernelTime(unittest.TestCase):
    def test_patch_wired_in_both_assertion_modes_after_batched_tlbi(self):
        self.assertTrue(PATCH.is_file())
        text = PATCH.read_text()
        self.assertIn("#define HAS_FAST_CNTVCT", text)
        self.assertIn("pexpert/pexpert/arm64/BCM2837.h", text)
        self.assertNotIn("CONFIG_CPU_COUNTERS", text)
        self.assertNotIn("CONFIG_PERVASIVE_CPI", text)

        dev_text = DEVICE.read_text()
        self.assertIn('"precise-user-kernel-time.patch"', dev_text)
        self.assertLess(
            dev_text.index('"batched-refmod-tlbi.patch"'),
            dev_text.index('"precise-user-kernel-time.patch"'),
        )

        env = dict(os.environ)
        if not (ROOT / ".build/26C62/layout.json").is_file():
            env.setdefault("GK3_OS", "26C5035r")
        subprocess.run(
            [
                sys.executable, "-c",
                f"import sys; sys.path.insert(0, {str(ROOT / 'tools/_lib')!r}); "
                "import device\n"
                "for assertions in (False, True):\n"
                "    patches = device.xnu_base_patches(assertions=assertions)\n"
                "    assert 'precise-user-kernel-time.patch' in patches\n"
                "    assert patches.index('batched-refmod-tlbi.patch') < patches.index('precise-user-kernel-time.patch')\n",
            ],
            env=env,
            check=True,
        )

    def test_patch_applies_and_enables_precise_user_kernel_time_macro(self):
        xnu_work = next((p for p in XNU_WORK_CANDIDATES if (p / "pexpert/pexpert/arm64/BCM2837.h").is_file()), None)
        if xnu_work is None:
            self.skipTest("xnu-work checkout not staged")

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            rel = Path("pexpert/pexpert/arm64/BCM2837.h")
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text((xnu_work / rel).read_text())
            # A pre-existing XNU work tree may predate the required range-TLBI
            # patch. Replay just its board-header hunk on the temporary copy.
            if "#define __ARM_RANGE_TLBI__" not in dst.read_text():
                predecessor = PATCH.with_name("batched-refmod-tlbi.patch")
                subprocess.run(["git", "apply", f"--include={rel.as_posix()}", str(predecessor)],
                               cwd=work, check=True, capture_output=True, text=True)

            # Verify patch is either already applied or applies cleanly with zero fuzz.
            rev = subprocess.run(
                ["git", "apply", "--reverse", "--check", str(PATCH)],
                cwd=work, capture_output=True, text=True,
            )
            if rev.returncode != 0:
                subprocess.run(
                    ["git", "apply", "--check", str(PATCH)],
                    cwd=work, check=True, capture_output=True, text=True,
                )
                subprocess.run(["git", "apply", str(PATCH)], cwd=work, check=True)

            # Evaluate pexpert/pexpert/arm64/board_config.h logic under BCM2837 + CONFIG_SKIP_PRECISE_USER_KERNEL_TIME.
            probe = work / "probe.c"
            probe.write_text(
                '#include "pexpert/arm64/BCM2837.h"\n'
                "#if CONFIG_SKIP_PRECISE_USER_KERNEL_TIME\n"
                "#define PRECISE_USER_KERNEL_TIME HAS_FAST_CNTVCT\n"
                "#else\n"
                "#define PRECISE_USER_KERNEL_TIME 1\n"
                "#endif\n"
                "_Static_assert(HAS_FAST_CNTVCT == 1, \"HAS_FAST_CNTVCT must be 1\");\n"
                "_Static_assert(PRECISE_USER_KERNEL_TIME == 1, \"PRECISE_USER_KERNEL_TIME must be 1\");\n"
                "#if defined(CONFIG_CPU_COUNTERS) || defined(CONFIG_PERVASIVE_CPI)\n"
                "#error \"Apple PMC counters must remain disabled on BCM2837\"\n"
                "#endif\n"
                "int main(void) { return 0; }\n"
            )
            subprocess.run(
                [
                    "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-DCONFIG_SKIP_PRECISE_USER_KERNEL_TIME=1",
                    "-I", work / "pexpert",
                    "-fsyntax-only", probe,
                ],
                check=True,
            )


if __name__ == "__main__":
    unittest.main()
