#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline checks for batched-refmod-tlbi.patch (BCM2837 ARMv8.2-A TLBI safety & patch apply)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "board/gaokun3/patches/xnu/batched-refmod-tlbi.patch"
DEVICE = ROOT / "tools/_lib/device.py"
XNU_WORK = ROOT / ".build/gaokun3/gaokun3/macos-27.3-26C62/gaokun3_macos/tree/.cache/xnu-work"


class TestBatchedRefmodTlbi(unittest.TestCase):
    def test_patch_guards_non_refmod_range_tlbi_and_probes_isar0(self):
        self.assertTrue(PATCH.is_file())
        text = PATCH.read_text()
        self.assertIn("#define __ARM_RANGE_TLBI__", text)
        self.assertIn('ID_AA64ISAR0_EL1', text)
        self.assertIn("pmap-batch-refmod", text)
        self.assertIn("pmap-range-tlbi", text)
        # All 3 unguarded XNU range-TLBI sites (pmap_switch + threshold + flush_mmu_tlb_region_asid_async)
        # must stay excluded for BCM2837 so ARMv8.2-A CPUs never execute TLBI RVAE1IS unguarded.
        self.assertEqual(text.count("+#if __ARM_RANGE_TLBI__ && !defined(BCM2837)"), 3)
        # BCM2837 compiles with -arch arm64e (no +tlb-rmi), so range-TLBI inline asm must scope .arch_extension.
        self.assertIn(".arch_extension tlb-rmi", text)
        self.assertIn(".arch_extension notlb-rmi", text)
        dev = DEVICE.read_text()
        self.assertIn('"batched-refmod-tlbi.patch"', dev)
        self.assertLess(dev.index('"edge-scheduler.patch"'), dev.index('"batched-refmod-tlbi.patch"'))

    def test_patch_applies_cleanly_to_xnu_work_if_present(self):
        if not (XNU_WORK / ".git").exists():
            self.skipTest("xnu-work checkout not staged")
        # The later accounting patch extends the same BCM2837.h hunk.
        # Undo it only on an isolated copy before checking the full TLBI patch.
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            for line in PATCH.read_text().splitlines():
                if line.startswith("--- a/"):
                    rel = line.removeprefix("--- a/")
                    (work / rel).parent.mkdir(exist_ok=True, parents=True)
                    shutil.copyfile(XNU_WORK / rel, work / rel)
            header = work / "pexpert/pexpert/arm64/BCM2837.h"
            if "#define HAS_FAST_CNTVCT" in header.read_text():
                later = PATCH.with_name("precise-user-kernel-time.patch")
                subprocess.run(["git", "apply", "--reverse", str(later)], cwd=work, check=True)
            rev = subprocess.run(["git", "apply", "--reverse", "--check", str(PATCH)],
                                 cwd=work, capture_output=True)
            if rev.returncode:
                subprocess.run(["git", "apply", "--check", str(PATCH)], cwd=work, check=True)


if __name__ == "__main__":
    unittest.main()
