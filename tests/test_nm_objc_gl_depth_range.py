#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for nm-objc-gl-depth-range.patch (drop double OpenGL depth remap)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WEATHER_PATCH = ROOT / "gpu/native/nm-objc-weather.patch"
GL_DEPTH_PATCH = ROOT / "gpu/native/nm-objc-gl-depth-range.patch"
PLUGIN_BUILDER = ROOT / "tools/_lib/build_nm_a690_plugin.py"
NM_UPSTREAM = ROOT / ".build/upstream/NativeMetal-latest"


class TestNmObjcGlDepthRange(unittest.TestCase):
    def test_patch_content_and_wiring(self):
        patch_txt = GL_DEPTH_PATCH.read_text(encoding="utf-8")
        self.assertIn("openGLModeEnabled is not a request to remap depth", patch_txt)
        self.assertIn("-    BOOL _passOpenGLModeEnabled;", patch_txt)
        builder = PLUGIN_BUILDER.read_text(encoding="utf-8")
        self.assertIn("nm-objc-gl-depth-range.patch", builder)

    def test_patch_applies_cleanly_and_removes_neg1_to_1_flags(self):
        src_mm = NM_UPSTREAM / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
        if not src_mm.is_file():
            self.skipTest("pinned NativeMetal-latest checkout not staged")
        with tempfile.TemporaryDirectory() as tmp:
            dst = Path(tmp) / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
            dst.parent.mkdir(parents=True)
            shutil.copyfile(src_mm, dst)
            subprocess.run(["patch", "-p1", "-N", "-i", str(WEATHER_PATCH)], cwd=tmp, check=True, capture_output=True)
            res = subprocess.run(
                ["git", "apply", "--no-index", str(GL_DEPTH_PATCH)],
                cwd=tmp,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            out = dst.read_text(encoding="utf-8")
            self.assertNotIn("_passOpenGLModeEnabled", out)
            self.assertNotIn("NM_V2_VIEWPORT_DEPTH_CLIP_NEG1_TO_1", out)
            self.assertNotIn("NM_V2_DEPTH_BIAS_DEPTH_CLIP_NEG1_TO_1", out)
            self.assertNotIn("NM_V2_RP_EXT2_DEPTH_CLIP_NEG1_TO_1", out)
            # Command-queue scheduling flag must stay intact for OpenGL queue inline commit.
            self.assertIn("_queue->_openGLModeEnabled", out)


if __name__ == "__main__":
    unittest.main()
