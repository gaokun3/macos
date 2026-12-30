# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify the ath11k timer change never mutates the shared Linux checkout."""
import hashlib
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/_lib"))
from wifi import ath11k


class ShadowTimer(unittest.TestCase):
    def test_pm_build_identity(self):
        with patch.dict(os.environ, {"GAOKUN_WLFW_RELOAD": "0"}):
            default = ath11k.adapt_digest()
            os.environ["GAOKUN_WLFW_RELOAD"] = "1"
            self.assertNotEqual(default, ath11k.adapt_digest())
            del os.environ["GAOKUN_WLFW_RELOAD"]
            self.assertEqual(default, ath11k.adapt_digest())

    def test_refuse_shared_directory(self):
        with tempfile.TemporaryDirectory() as temp:
            mod = Path(temp)
            (mod / "out").mkdir()
            shared = mod / "linux"
            shared.mkdir()
            (mod / "out/ath11k-src").symlink_to(shared, target_is_directory=True)
            with self.assertRaisesRegex(SystemExit, "private ath11k"):
                ath11k.prepare_shadow_timer(mod)

    def test_detach_source(self):
        stop = b"\ttimer_delete_sync(&update_timer->timer);\n"
        with tempfile.TemporaryDirectory() as temp:
            mod = Path(temp)
            source = mod / "linux-dp.c"
            source.write_bytes(stop)
            staged = mod / "out/ath11k-src/dp.c"
            staged.parent.mkdir(parents=True)
            staged.symlink_to(source)
            with self.assertRaises(SystemExit):
                ath11k.prepare_shadow_timer(mod)
            self.assertTrue(staged.is_symlink())
            with patch.object(ath11k, "DP_SHA256", hashlib.sha256(stop).hexdigest()):
                ath11k.prepare_shadow_timer(mod)
                with self.assertRaises(SystemExit):
                    ath11k.prepare_shadow_timer(mod)
            self.assertFalse(staged.is_symlink())
            self.assertEqual(source.read_bytes(), stop)
            self.assertEqual(staged.read_bytes(), stop + b"\tupdate_timer->started = false;\n")


if __name__ == "__main__":
    unittest.main()
