#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression tests for POSIX C-locale XNU version strings in tools/_lib/rebuild.py."""

import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import rebuild


class TestXnuBuildLocale(unittest.TestCase):
    def test_xnu_build_env_forces_c_locale(self):
        env = rebuild.xnu_build_env({"LANG": "zh_CN.UTF-8", "LC_ALL": "zh_CN.UTF-8", "PATH": "/usr/bin"})
        self.assertEqual(env["LC_ALL"], "C")
        self.assertEqual(env["LANG"], "C")
        self.assertEqual(env["PATH"], "/usr/bin")

    def test_posix_version_date_accepts_english_and_rejects_localized(self):
        good_c = (
            b'const char version[] = OSTYPE " Kernel Version 25.5.0: '
            b'Mon Dec 28 09:30:00 CST 2026; user:ios-obj/DEVELOPMENT_ARM64_BCM2837";'
        )
        good_single_digit_day = (
            b'const char version[] = OSTYPE " Kernel Version 25.5.0: '
            b'Fri Oct  2 02:01:13 PDT 2026; user:ios-obj/DEVELOPMENT_ARM64_BCM2837";'
        )
        bad_zh = (
            'const char version[] = OSTYPE " Kernel Version 25.5.0: '
            '2026年12月26日 星期六 16时08分46秒 CST; user:ios-obj/DEVELOPMENT_ARM64_BCM2837";'
        ).encode("utf-8")
        bad_year = (
            b'const char version[] = OSTYPE " Kernel Version 25.5.0: '
            b'Thu Jan  1 00:00:00 UTC 1970; user:ios-obj/DEVELOPMENT_ARM64_BCM2837";'
        )
        self.assertTrue(rebuild.has_posix_version_date(good_c))
        self.assertTrue(rebuild.has_posix_version_date(good_single_digit_day))
        self.assertFalse(rebuild.has_posix_version_date(bad_zh))
        self.assertFalse(rebuild.has_posix_version_date(bad_year))

    def test_dev_kernel_version_ignores_prelinked_apple_kext_string(self):
        apple_kext = (
            b"Darwin Kernel Version 27.3.0: Sat Nov 14 16:59:30 PST 2026; "
            b"root:xnu-13432.61.2~6/RELEASE_ARM64_T6050\x00"
        )
        bad_dev = (
            "Darwin Kernel Version 25.5.0: 2026年12月26日 星期六 16时08分46秒 CST; "
            "user:ios-obj/DEVELOPMENT_ARM64_BCM2837\x00"
        ).encode("utf-8")
        good_dev = (
            b"Darwin Kernel Version 25.5.0: Mon Dec 28 09:30:00 CST 2026; "
            b"user:ios-obj/DEVELOPMENT_ARM64_BCM2837\x00"
        )
        self.assertFalse(rebuild.has_posix_dev_kernel_version(apple_kext + bad_dev))
        self.assertTrue(rebuild.has_posix_dev_kernel_version(apple_kext + good_dev))
        self.assertFalse(rebuild.has_posix_dev_kernel_version(apple_kext))

    def test_purge_non_posix_xnu_version_only_clears_localized_cache(self):
        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp)
            for name in ("version.c", "version.o", "version.o.json", "version.d", "keep.o"):
                (obj / name).write_bytes(b"placeholder")
            (obj / "version.c").write_bytes(
                "Kernel Version 25.5.0: 2026年12月26日 星期六 16时08分46秒 CST;".encode("utf-8")
            )
            rebuild.purge_non_posix_xnu_version(obj)
            for name in ("version.c", "version.o", "version.o.json", "version.d"):
                self.assertFalse((obj / name).exists())
            self.assertTrue((obj / "keep.o").exists())

            (obj / "version.c").write_bytes(
                b"Kernel Version 25.5.0: Mon Dec 28 09:30:00 CST 2026;"
            )
            (obj / "version.o").write_bytes(b"obj")
            rebuild.purge_non_posix_xnu_version(obj)
            self.assertTrue((obj / "version.c").exists())
            self.assertTrue((obj / "version.o").exists())


if __name__ == "__main__":
    unittest.main()
