#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline contract tests for PMK8280 SPMI RTC driver staging and profile defaults."""

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import board_drivers


class TestBoardRtc(unittest.TestCase):
    def test_rtc_patch_applies_cleanly_to_pinned_r35_source(self):
        if not (board_drivers.R35 / ".git").exists():
            self.skipTest("pinned Gaokun3-UniXNU checkout not fetched in this offline tree")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            board_drivers.prepare(out)
            src = (out / "GaokunRtc.cpp").read_text()
            self.assertIn('#include "GaokunBootArgs.h"', src)
            self.assertIn('GK_BOOT_ARG("gaokun-rtc"', src)
            self.assertIn("gaokun_rtc_stats(char *s, size_t n)", src)
            self.assertIn("armdt_platform_clock_register(gaokunClockRead, gaokunClockSet)", src)
            self.assertIn("findApid(kSdam6Ppid, &sdamOwner)", src)
            self.assertNotIn("gaokun_rtc_diag_print", src)

    def test_profile_enables_gaokun_rtc_under_gk3(self):
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertIn('GK3_DEFAULT("gaokun-rtc", 1)', profile)


if __name__ == "__main__":
    unittest.main()
