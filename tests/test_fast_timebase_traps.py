#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for fast-timebase-traps.patch (5/4 scaling exactness, wiring, and clean patch apply)."""

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import release_apfs  # noqa: E402

PATCH = ROOT / "board/gaokun3/patches/xnu/fast-timebase-traps.patch"
DEVICE = ROOT / "tools/_lib/device.py"
XNU_WORK = ROOT / f".build/gaokun3/gaokun3/macos-27.3-{release_apfs.BUILD}/gaokun3_macos/tree/.cache/xnu-work"


class TestFastTimebaseTraps(unittest.TestCase):
    def test_patch_wired_and_has_opt_out_and_syndrome_check(self):
        self.assertTrue(PATCH.is_file())
        text = PATCH.read_text()
        self.assertIn("ESR_EC_SVC_64", text)
        self.assertIn("MACH_ARM_TRAP_ABSTIME", text)
        self.assertIn("MACH_ARM_TRAP_CONTTIME", text)
        self.assertIn("ml_timebase_fast_trap", text)
        self.assertIn("timebase-fast-trap", text)
        self.assertIn("CPU_BASE_TIMEBASE", text)
        self.assertIn("ERET_NO_STRAIGHT_LINE_SPECULATION", text)
        self.assertIn('"fast-timebase-traps.patch"', DEVICE.read_text())

    def test_five_quarters_shift_exactness(self):
        # Verify counter + (counter >> 2) == floor(counter * 5 / 4) across mod-4 residues and 62-bit counters.
        samples = list(range(0, 1024))
        for shift in (16, 24, 32, 40, 48, 56, 61):
            base = 1 << shift
            for delta in (-5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5):
                samples.append(base + delta)
        samples.append((1 << 62) - 1)
        for c in samples:
            self.assertEqual(c + (c >> 2), (c * 5) // 4, f"mismatch at counter={c}")

    def test_patch_applies_cleanly_to_xnu_work_if_present(self):
        if not (XNU_WORK / ".git").exists():
            self.skipTest("xnu-work checkout not staged")
        # The conversion patch builds on the timebase vector. Unwind any
        # already staged prefix in a scratch copy and replay both patches.
        stack = [PATCH, PATCH.with_name("fast-fjcvtzs.patch")]
        with tempfile.TemporaryDirectory() as scratch:
            files = {name for p in stack for name in
                     re.findall(r"^--- a/(.+)$", p.read_text(), re.M)}
            for name in files:
                target = Path(scratch) / name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(XNU_WORK / name, target)
            def apply(*args):
                return subprocess.run(["git", "apply", "--no-index", *args],
                                      cwd=scratch, capture_output=True, text=True)
            for patch in reversed(stack):
                if apply("--reverse", "--check", patch).returncode == 0:
                    result = apply("--reverse", patch)
                    self.assertEqual(result.returncode, 0, result.stderr)
            for patch in stack:
                result = apply(patch)
                self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
