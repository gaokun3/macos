#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for nm-objc-bicubic-linear.patch (SPI bicubic sampler -> LINEAR)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WEATHER_PATCH = ROOT / "gpu/native/nm-objc-weather.patch"
BICUBIC_PATCH = ROOT / "gpu/native/nm-objc-bicubic-linear.patch"
PLUGIN_BUILDER = ROOT / "tools/_lib/build_nm_a690_plugin.py"
NM_UPSTREAM = ROOT / ".build/upstream/NativeMetal-latest"


class TestNmObjcBicubicLinear(unittest.TestCase):
    def test_patch_content_and_wiring(self):
        patch_txt = BICUBIC_PATCH.read_text(encoding="utf-8")
        self.assertIn('cubic filtering approximated by linear', patch_txt)
        self.assertIn('descriptor.minFilter != MTLSamplerMinMagFilterNearest', patch_txt)
        self.assertIn('descriptor.magFilter != MTLSamplerMinMagFilterNearest', patch_txt)
        builder = PLUGIN_BUILDER.read_text(encoding="utf-8")
        self.assertIn("nm-objc-bicubic-linear.patch", builder)

    def test_patch_applies_cleanly_after_weather_patch(self):
        src_mm = NM_UPSTREAM / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
        if not src_mm.is_file():
            self.skipTest("pinned NativeMetal-latest checkout not staged")
        with tempfile.TemporaryDirectory() as tmp:
            dst = Path(tmp) / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
            dst.parent.mkdir(parents=True)
            shutil.copyfile(src_mm, dst)
            subprocess.run(["patch", "-p1", "-N", "-i", str(WEATHER_PATCH)], cwd=tmp, check=True, capture_output=True)
            res = subprocess.run(
                ["git", "apply", "--no-index", str(BICUBIC_PATCH)],
                cwd=tmp,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            out = dst.read_text(encoding="utf-8")
            self.assertNotIn("cubic filtering approximated by nearest", out)
            self.assertIn("cubic filtering approximated by linear", out)
            self.assertNotIn("descriptor.minFilter == MTLSamplerMinMagFilterLinear", out)
            self.assertNotIn("descriptor.magFilter == MTLSamplerMinMagFilterLinear", out)
            self.assertIn("descriptor.minFilter != MTLSamplerMinMagFilterNearest", out)
            self.assertIn("descriptor.magFilter != MTLSamplerMinMagFilterNearest", out)


if __name__ == "__main__":
    unittest.main()
