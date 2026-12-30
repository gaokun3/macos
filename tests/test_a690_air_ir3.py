# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Portable staging checks. The packet and Foundation tests exercise the built code."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import build_nm_a690_plugin as plugin
import nm_air_a690 as air


class CompilerPolicy(unittest.TestCase):
    def test_sanitize_environment_and_reject_drift(self):
        with patch.dict(os.environ, NM_AIR_W128_MAX_REG="48", NM_AIR_UNKNOWN="1",
                        NATIVE_METAL_CACHE_DIR="unwanted"):
            env = air.compiler_env()
        self.assertEqual({k: v for k, v in env.items() if k.startswith("NM_AIR_")}, air.IR3_POLICY)
        self.assertFalse(any(k.startswith("NATIVE_METAL_") for k in env))
        with self.assertRaises(ValueError):
            air.stage_compiler_policy("", "")


@unittest.skipUnless((air.NM / "cpp/air-to-nir/src").is_dir(), "fetch pinned NativeMetal sources")
class StagedSources(unittest.TestCase):
    def stage_files(self, paths, patches):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        for rel in paths:
            dst = root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes((air.NM / rel).read_text(encoding="utf-8").encode())
        for name in patches:
            diff = (ROOT / "gpu/native" / (name + ".patch")).read_text(encoding="utf-8")
            subprocess.run(["git", "apply", "--no-index", "-"], cwd=root, input=diff.encode(), check=True)
        return [(root / rel).read_text(encoding="utf-8") for rel in paths]

    def test_air_policy_after_weather_patch(self):
        _, cabi, pipeline = self.stage_files(
            ["cpp/air-to-nir/src/" + name + ".cpp" for name in
             ("air_to_nir", "air_to_nir_cabi", "ir3_pipeline")], ["nm-air-weather"])
        for direct in (False, True):
            c, p = air.stage_compiler_policy(cabi, pipeline, direct_constants=direct)
            for k in air.IR3_POLICY:
                self.assertNotIn(f'"{k}"', c + p)
            self.assertIn('const std::string revision = "gk3-ir3-a690-' +
                          ('cp-' if direct else '') + '" + sRev;', c)
            self.assertIn('if (true) tag += "-nolowocc";', c)
            self.assertIn('const char *w128_env = "0";', c)
            self.assertIn('const char *no_w8occ_env = "1";', c)
            with self.assertRaises(ValueError):
                air.stage_compiler_policy(c, p)



if __name__ == "__main__":
    unittest.main()
