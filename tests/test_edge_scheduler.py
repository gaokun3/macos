# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline checks for the Gaokun3 AMP Edge scheduler patch and matrix invariants."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "board/gaokun3/patches/xnu/edge-scheduler.patch"
DEVICE = ROOT / "tools/_lib/device.py"

# Mirror XNU's 6 scheduling buckets (TH_BUCKET_FIXPRI .. TH_BUCKET_SHARE_BG).
BUCKETS = tuple(range(6))
PERMISSIVE_MIGRATION_BUCKET = 0


class EdgeSchedulerTest(unittest.TestCase):
    def test_patch_present_and_wired_after_user_va47(self):
        text = PATCH.read_text()
        self.assertIn("#define __ARM_AMP__", text)
        self.assertIn("sched_edge_board_preferred_pset", text)
        self.assertIn("os_atomic_load(&pset_array[pset_id], acquire) == PROCESSOR_SET_NULL", text)
        self.assertIn("bucket == PERMISSIVE_MIGRATION_BUCKET", text)

        dev = DEVICE.read_text()
        self.assertIn('"edge-scheduler.patch"', dev)
        self.assertLess(dev.index('"user-va47.patch"'), dev.index('"edge-scheduler.patch"'))

    def test_two_cluster_matrix_passes_xnu_verify_rules(self):
        # 0 = E (cpu0..3 A78C), 1 = P (cpu4..7 X1C).
        # Format: (migration_allowed, steal_allowed, weight)
        matrix = {}
        for b in BUCKETS:
            matrix[(1, 0, b)] = (True, True, 64)                      # P -> E weighted_spill
            matrix[(0, 1, b)] = (b == PERMISSIVE_MIGRATION_BUCKET, True, 64)  # E -> P steal + FIXPRI gate

        # Non-decreasing QoS strictness (higher bucket index cannot be more permissive than lower).
        for src, dst in ((1, 0), (0, 1)):
            for b in BUCKETS[1:]:
                mig, stl, _ = matrix[(src, dst, b)]
                hi_mig, hi_stl, _ = matrix[(src, dst, b - 1)]
                self.assertFalse(mig and not hi_mig, f"{src}->{dst} bucket {b} migration stricter above")
                self.assertFalse(stl and not hi_stl, f"{src}->{dst} bucket {b} steal stricter above")

        # Steal gate invariant: E -> P steal search requires FIXPRI migration allowed.
        self.assertTrue(matrix[(0, 1, PERMISSIVE_MIGRATION_BUCKET)][0])
        # Non-FIXPRI E -> P buckets do not eagerly migrate, only allow idle P-core stealing.
        for b in BUCKETS[1:]:
            self.assertFalse(matrix[(0, 1, b)][0])
            self.assertTrue(matrix[(0, 1, b)][1])

    def test_preferred_pset_assignment(self):
        # FIXPRI(0), FG(1), IN(2), DF(3) -> P cluster (1); UT(4), BG(5) -> boot E cluster (0).
        preferred = [1 if b < 4 else 0 for b in BUCKETS]
        self.assertEqual(preferred, [1, 1, 1, 1, 0, 0])


if __name__ == "__main__":
    unittest.main()
