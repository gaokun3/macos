#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for selectable XNU DEVELOPMENT assertion mode and cache regeneration."""

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import device
import rebuild


def _populate_obj_dir(xnu_build: Path, *, assertions: bool, with_stamp: bool = True):
    val = 1 if assertions else 0
    ios_obj = xnu_build / "ios-obj/DEVELOPMENT_ARM64_BCM2837"
    host_obj = xnu_build / "obj/DEVELOPMENT_ARM64_BCM2837"
    for rel in rebuild.XNU_MACH_ASSERT_HEADERS:
        p = ios_obj / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(f"#define MACH_ASSERT {val}\n")
    iokit_cf = ios_obj / rebuild.XNU_IOKIT_CFLAGS
    iokit_cf.parent.mkdir(parents=True, exist_ok=True)
    iokit_cf.write_text(f"clang -O2 -DDEVELOPMENT -DIOASSERT={val} -mkernel\n")
    bsd_cf = ios_obj / rebuild.XNU_BSD_CFLAGS
    bsd_cf.parent.mkdir(parents=True, exist_ok=True)
    proc_flag = " -DPROC_REF_DEBUG" if assertions else ""
    bsd_cf.write_text(f"clang -O2 -DDEVELOPMENT{proc_flag} -mkernel\n")
    (ios_obj / "osfmk/DEVELOPMENT/ipc_port.o").write_bytes(b"obj")
    host_obj.mkdir(parents=True, exist_ok=True)
    (host_obj / "dummy.o").write_bytes(b"host")
    (xnu_build / "ios-obj/.mach_kernel.timestamp").write_bytes(b"")
    (xnu_build / "ios-obj/.symbolset.timestamp").write_bytes(b"")
    if with_stamp:
        (ios_obj / rebuild.XNU_ASSERTION_STAMP).write_text(f"{val}\n")
    return ios_obj, host_obj


class TestXnuAssertionsMode(unittest.TestCase):
    def test_patch_selection_default_fast_vs_assertions(self):
        fast = device.xnu_base_patches(assertions=False)
        diag = device.xnu_base_patches(assertions=True)
        self.assertIn("dev-no-assertions.patch", fast)
        self.assertNotIn("dev-no-assertions.patch", diag)
        self.assertEqual(tuple(p for p in fast if p != "dev-no-assertions.patch"), diag)

    def test_series_detection(self):
        with tempfile.TemporaryDirectory() as tmp:
            s = Path(tmp) / "series"
            s.write_text("# comment\nuser-va47.patch\nedge-scheduler.patch\n")
            self.assertTrue(rebuild.assertions_enabled_for_series(s))
            s.write_text("user-va47.patch\ndev-no-assertions.patch\n")
            self.assertFalse(rebuild.assertions_enabled_for_series(s))

    def test_sync_preserves_matching_and_purges_on_mode_switch_or_drift(self):
        with tempfile.TemporaryDirectory() as tmp:
            xnu_build = Path(tmp) / "build/xnu"
            ios_obj, host_obj = _populate_obj_dir(xnu_build, assertions=False, with_stamp=True)

            # Same mode -> keeps cached objects for incremental rebuilds.
            self.assertEqual(rebuild.detected_xnu_assertion_mode(ios_obj), "0")
            self.assertFalse(rebuild.sync_xnu_assertion_mode(xnu_build, assertions=False))
            self.assertTrue((ios_obj / "osfmk/DEVELOPMENT/ipc_port.o").is_file())

            # Switching fast (0) -> diagnostic assertions (1) -> purges cached objects/headers.
            self.assertTrue(rebuild.sync_xnu_assertion_mode(xnu_build, assertions=True))
            self.assertFalse(ios_obj.exists())
            self.assertFalse(host_obj.exists())
            self.assertFalse((xnu_build / "ios-obj/.mach_kernel.timestamp").exists())

            # Populate assertions-enabled build, confirm incremental reuse, then switch back 1 -> 0.
            ios_obj, host_obj = _populate_obj_dir(xnu_build, assertions=True, with_stamp=True)
            self.assertEqual(rebuild.detected_xnu_assertion_mode(ios_obj), "1")
            self.assertFalse(rebuild.sync_xnu_assertion_mode(xnu_build, assertions=True))
            self.assertTrue(rebuild.sync_xnu_assertion_mode(xnu_build, assertions=False))
            self.assertFalse(ios_obj.exists())

            # Unstamped legacy cache is purged so headers/objects cannot mix across modes.
            ios_obj, _ = _populate_obj_dir(xnu_build, assertions=False, with_stamp=False)
            self.assertIsNone(rebuild.detected_xnu_assertion_mode(ios_obj))
            self.assertTrue(rebuild.sync_xnu_assertion_mode(xnu_build, assertions=False))
            self.assertFalse(ios_obj.exists())

            # Mixed cache (stamp=0 but stale iokit -DIOASSERT=1) is detected and purged.
            ios_obj, _ = _populate_obj_dir(xnu_build, assertions=False, with_stamp=True)
            (ios_obj / rebuild.XNU_IOKIT_CFLAGS).write_text("clang -DIOASSERT=1\n")
            self.assertIsNone(rebuild.detected_xnu_assertion_mode(ios_obj))
            self.assertTrue(rebuild.sync_xnu_assertion_mode(xnu_build, assertions=False))
            self.assertFalse(ios_obj.exists())

    def test_verify_artifacts_checks_all_headers_and_flags(self):
        with tempfile.TemporaryDirectory() as tmp:
            xnu_build = Path(tmp) / "build/xnu"
            ios_obj, _ = _populate_obj_dir(xnu_build, assertions=True, with_stamp=False)
            meta = rebuild.verify_xnu_assertion_artifacts(ios_obj, assertions=True)
            self.assertEqual(meta["xnu_assertions"], True)
            self.assertEqual(
                meta["xnu_assertion_flags"],
                {"mach_assert": 1, "ioassert": 1, "proc_ref_debug": True},
            )
            self.assertEqual((ios_obj / rebuild.XNU_ASSERTION_STAMP).read_text().strip(), "1")

            # Any stale header or flag must fail verification.
            with self.assertRaises(Exception):
                rebuild.verify_xnu_assertion_artifacts(ios_obj, assertions=False)
            (ios_obj / "iokit/DEVELOPMENT/mach_assert.h").write_text("#define MACH_ASSERT 0\n")
            with self.assertRaises(Exception):
                rebuild.verify_xnu_assertion_artifacts(ios_obj, assertions=True)
            (ios_obj / "iokit/DEVELOPMENT/mach_assert.h").write_text("#define MACH_ASSERT 1\n")
            (ios_obj / rebuild.XNU_BSD_CFLAGS).write_text("clang -O2 -DDEVELOPMENT\n")
            with self.assertRaises(Exception):
                rebuild.verify_xnu_assertion_artifacts(ios_obj, assertions=True)


if __name__ == "__main__":
    unittest.main()
