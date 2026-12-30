#!/usr/bin/env python3
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import build_nm_a690_plugin as plugin


class TestMemorylessAndPlannerLayout(unittest.TestCase):
    def test_planner_uses_fd690_limits(self):
        nm = ROOT / ".build/upstream/NativeMetal-latest"
        layout = (nm / "rust/metal-plan/src/layout.rs").read_text(encoding="utf-8")
        result = plugin.stage_gmem_layout(layout)
        self.assertIn("0x003e_0000", result)
        self.assertIn("(64u32, 1024u32, 1024u32)", result)

    def test_stage_memoryless_attaches_gmem_request(self):
        nm = ROOT / ".build/upstream/NativeMetal-latest"
        mm = (nm / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text(encoding="utf-8")
        result = plugin.stage_memoryless(mm)
        self.assertEqual(result.count("MTLStorageModeMemoryless"), mm.count("MTLStorageModeMemoryless") + 3)


if __name__ == "__main__":
    unittest.main()
