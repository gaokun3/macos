# SPDX-License-Identifier: BSD-2-Clause-Patent
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools/_lib"))
import device_package as dp

BASE = "gaokun-nm=6 gpu-ttbr=2"


class TestGpuWave4Options(unittest.TestCase):
    def test_preempt_requires_explicit_ifpc_off(self):
        with mock.patch.object(dp.release_os, "ACTIVE", True):
            # Omitted gk-ifpc -> rejected (default IFPC is 1)
            with self.assertRaises(ValueError):
                dp.options(f"{BASE} gk-preempt=1")
            # gk-ifpc=1 -> rejected
            with self.assertRaises(ValueError):
                dp.options(f"{BASE} gk-ifpc=1 gk-preempt=1")
            # gk-ifpc=0 -> accepted
            vals = dp.options(f"{BASE} gk-ifpc=0 gk-preempt=1")
            self.assertEqual(vals["gk-preempt"], "1")
            self.assertEqual(vals["gk-ifpc"], "0")

    def test_reset_and_pm_options_and_mutual_exclusion(self):
        with mock.patch.object(dp.release_os, "ACTIVE", True):
            for opt in ("gk-rst=1", "gk-rst=2", "gk-pm=1", "gk-pm=2"):
                with self.assertRaises(ValueError):
                    dp.options(f"{BASE} {opt}")
                with self.assertRaises(ValueError):
                    dp.options(f"{BASE} gk-ifpc=1 {opt}")
                with self.assertRaises(ValueError):
                    dp.options(f"{BASE} gk-ifpc=0 gk-preempt=1 {opt}")
                vals = dp.options(f"{BASE} gk-ifpc=0 {opt}")
                k, v = opt.split("=")
                self.assertEqual(vals[k], v)
            # Combined gk-rst + gk-pm with gk-ifpc=0 allowed
            vals = dp.options(f"{BASE} gk-ifpc=0 gk-rst=2 gk-pm=2")
            self.assertEqual((vals["gk-rst"], vals["gk-pm"]), ("2", "2"))


if __name__ == "__main__":
    unittest.main()
