# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline checks for the sleh_irq NULL interrupt_handler guard patch."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "board/gaokun3/patches/xnu/sleh-irq-null-guard.patch"
DEVICE = ROOT / "tools/_lib/device.py"


class SlehIrqNullGuardTest(unittest.TestCase):
    def test_patch_checks_null_pfr0_sre_and_masks_igrpen1(self):
        text = PATCH.read_text()
        self.assertIn("--- a/osfmk/arm64/sleh.c", text)
        self.assertIn("cdp->interrupt_handler != NULL", text)
        self.assertIn("id_aa64pfr0_el1", text)
        self.assertIn("S3_0_C12_C12_5", text)
        self.assertIn("msr S3_0_C12_C12_7, xzr", text)

    def test_wired_after_native_isa_in_xnu_base_patches(self):
        dev = DEVICE.read_text()
        self.assertIn('"sleh-irq-null-guard.patch"', dev)
        self.assertLess(
            dev.index('"native-isa.patch"'),
            dev.index('"sleh-irq-null-guard.patch"'),
        )


if __name__ == "__main__":
    unittest.main()
