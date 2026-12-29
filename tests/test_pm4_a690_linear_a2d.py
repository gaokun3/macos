#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for A690 unaligned linear buffer<->texture interleaved A2D blits."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PM4_BUILDER = ROOT / "tools/_lib/build_pm4_a690.py"
PM4_TEST = ROOT / "tests/test_a690_pm4.cpp"
NM_UPSTREAM = ROOT / ".build/upstream/NativeMetal-latest"


class TestPm4A690LinearA2d(unittest.TestCase):
    def test_builder_wires_interleaved_a690_a2d_and_opt_out(self):
        src = PM4_BUILDER.read_text(encoding="utf-8")
        self.assertIn("emit_a690_linear_rows_a2d", src)
        self.assertIn("NATIVE_METAL_DISABLE_A690_LINEAR_A2D", src)
        self.assertIn("emitter.cpp exclude A690 linear A2D rows from is_cp_memcpy_blit_rec", src)
        self.assertNotIn("TPL1_A2D_BLT_CNTL(A6XX", src)
        self.assertIn("test_unaligned_linear_rows_a2d()", PM4_TEST.read_text(encoding="utf-8"))

    def test_build_pm4_a690_and_validate_emitted_packets(self):
        if not (NM_UPSTREAM / "cpp/pm4-a740/src/emitter.cpp").is_file():
            self.skipTest("pinned NativeMetal-latest checkout not staged")
        res = subprocess.run(
            [sys.executable, "-B", str(PM4_BUILDER)],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, res.stdout + "\n" + res.stderr)
        self.assertIn("PASS unaligned_linear_rows_a2d", res.stdout)
        self.assertIn("ALL A690 PM4 TESTS PASSED!", res.stdout)


if __name__ == "__main__":
    unittest.main()
