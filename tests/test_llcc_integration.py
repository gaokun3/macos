# SPDX-License-Identifier: BSD-2-Clause-Patent
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import device_package as pkg  # noqa: E402

UBWC = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()


def _strip_line_comments(text):
    return "\n".join(line.split("//", 1)[0] for line in text.splitlines())


class TestLlccIntegration(unittest.TestCase):
    def test_daily_args_unchanged_and_staged_options(self):
        self.assertNotIn("gk-llcc", UBWC)
        self.assertNotIn("gk-llcc", pkg.effective(UBWC))
        for val in ("0", "1", "2", "3"):
            self.assertEqual(pkg.effective(f"{UBWC} gk-llcc={val}")["gk-llcc"], val)
        for bad in ("gk-llcc=4", "gk-llcc=01", "gk-llcc=yes", "gk-llcc=1 gk-llcc=2"):
            with self.assertRaises(ValueError):
                pkg.options(bad)

    def test_kernel_marker_gates_and_build_wiring(self):
        kernel = mock.Mock()
        kernel.read_bytes.return_value = b"gk-llcc\0"
        with self.assertRaises(ValueError):
            pkg.validate_gpu_options(pkg.effective("gk-llcc=1"), kernel)
        kernel.read_bytes.return_value = b"gaokun_llcc\0"
        with self.assertRaises(ValueError):
            pkg.validate_gpu_options(pkg.effective("gk-llcc=2"), kernel)
        kernel.read_bytes.return_value = b"gk-llcc\0gaokun_llcc\0"
        for mode in ("0", "1", "2", "3"):
            pkg.validate_gpu_options(pkg.effective(f"gk-llcc={mode}"), kernel)

        install_src = (ROOT / "tools/_lib/device_install.py").read_text()
        self.assertIn("if LLCC in effective(flags):", install_src)
        self.assertIn('b"gk-llcc\\0"', install_src)
        self.assertIn('b"gaokun_llcc\\0"', install_src)

        kb_src = (ROOT / "tools/_lib/kernel_board.py").read_text()
        self.assertIn('"GaokunLlccSysctl.c"', kb_src)

        dev_src = (ROOT / "tools/_lib/device.py").read_text()
        self.assertIn('compile_obj(SOURCE / "GaokunLlcc.cpp")', dev_src)
        self.assertIn('compile_obj(SOURCE / "GaokunLlccSysctl.c")', dev_src)

    def test_safety_invariants_no_edac_no_act_clear_ro_sysctl(self):
        hdr = (ROOT / "board/gaokun3/native/GaokunLlcc.h").read_text()
        cpp = (ROOT / "board/gaokun3/native/GaokunLlcc.cpp").read_text()
        sys_c = (ROOT / "board/gaokun3/native/GaokunLlccSysctl.c").read_text()
        launch = (ROOT / "gpu/native/GaokunLaunch.cpp").read_text()
        session = (ROOT / "board/gaokun3/native/GaokunSession.cpp").read_text()

        # Zero EDAC register offsets, zero v4.1+ ACT_CLEAR, zero sleep/slumber hooks.
        for name, text in (("GaokunLlcc.h", hdr), ("GaokunLlcc.cpp", cpp)):
            code = _strip_line_comments(text)
            for forbidden in ("0x22000", "0x42000", "ACT_CLEAR", "act_clear", "PREPARE_SLUMBER"):
                self.assertNotIn(forbidden, code, f"{name} unexpectedly references {forbidden}")

        # Exact Linux A690 GBIF CX values and [29:25] preservation.
        self.assertIn("0x00007d00u", hdr)
        self.assertIn("0x00003100u", hdr)
        self.assertIn("0x01ffffffu", hdr)
        self.assertIn("0x00c6318cu", hdr)
        self.assertIn("0x09200000u", hdr)
        self.assertIn("0x09600000u", hdr)
        self.assertIn("0x3000cu", hdr)
        self.assertIn("0x30000u", hdr)

        # Kernel RW bus uses non-cached device memory, checks whitelists, and unmaps RAII.
        self.assertIn("gaokun::ReadBus", cpp)
        self.assertIn("isAllowedLlccRoPage", cpp)
        self.assertIn("isAllowedLlccRwPage", cpp)
        self.assertIn("isAllowedLlccRwWriteOffset", cpp)
        self.assertIn("window->release()", cpp)
        self.assertIn("isSliceVerifiedActive(gLlccData, kScidGpu)", cpp)
        self.assertIn("FailStep::PostVerify", hdr)
        self.assertIn("FailStep::PreStatus", hdr)
        self.assertIn("post=unknown", hdr)

        # Sysctl is strictly read-only.
        self.assertIn("CTLFLAG_RD | CTLFLAG_LOCKED", sys_c)
        self.assertNotIn("CTLFLAG_WR", sys_c)
        self.assertIn("if (req->newptr) return EPERM;", sys_c)
        self.assertIn("gaokun_llcc", sys_c)

        # GPU write hook restricts writes to 0x3c01 / 0x3c02 only and hooks cold + IFPC.
        self.assertIn("(reg != 0x3c01u && reg != 0x3c02u)", launch)
        self.assertIn("gaokun_llcc_gpu_cold(readRegRaw, writeRegRaw, &p);", launch)
        self.assertIn("gaokun_llcc_gpu_ifpc(readRegRaw, &p, gxOff);", launch)
        self.assertIn("gaokun_llcc_start();", session)

    def test_host_asan_ubsan_suite(self):
        with tempfile.TemporaryDirectory() as td:
            exe = os.path.join(td, "gaokun_llcc_host")
            subprocess.run(
                [
                    "clang++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined",
                    str(ROOT / "tests/gaokun_llcc_host.cpp"), "-o", exe,
                ],
                check=True,
            )
            res = subprocess.run([exe], check=True, capture_output=True, text=True)
            self.assertIn("PASS gaokun_llcc_host", res.stdout)


if __name__ == "__main__":
    unittest.main()
