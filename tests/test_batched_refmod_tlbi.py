#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline checks for batched-refmod-tlbi.patch (BCM2837 ARMv8.2-A TLBI safety & patch apply)."""

import subprocess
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
        rev = subprocess.run(["git", "-C", XNU_WORK, "apply", "--reverse", "--check", str(PATCH)], capture_output=True)
        if rev.returncode == 0:
            return
        fwd = subprocess.run(["git", "-C", XNU_WORK, "apply", "--check", str(PATCH)], capture_output=True, text=True)
        self.assertEqual(fwd.returncode, 0, fwd.stderr)


if __name__ == "__main__":
    unittest.main()
