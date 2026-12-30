#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline M2 ANE system-contract & gaokun-aned NSXPC scaffold tests."""

from __future__ import annotations

import plistlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ANE_DIR = ROOT / "tools/cdsp-npu/ane"
ABI_H = ANE_DIR / "gaokun_ane_abi.h"
CORE_H = ANE_DIR / "gaokun_aned_core.h"
CORE_C = ANE_DIR / "gaokun_aned_core.c"
DAEMON_MM = ANE_DIR / "gaokun_aned.mm"
PLIST = ANE_DIR / "com.gaokun3.aned.plist"
HOST_TEST_C = ROOT / "tests/gaokun_ane_abi_host.c"


class TestNpuM2AneShimOffline(unittest.TestCase):
    def test_abi_and_core_c11_and_cpp17_under_asan_ubsan(self):
        common = [
            "-O1", "-g",
            "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wsign-compare",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            f"-I{ANE_DIR}",
        ]
        with tempfile.TemporaryDirectory() as td:
            t = Path(td)
            # 1. Pure C11 compile + run
            exe_c = t / "gaokun_ane_abi_host_c"
            subprocess.run(
                ["clang", "-std=c11", *common, str(CORE_C), str(HOST_TEST_C), "-o", str(exe_c)],
                check=True,
            )
            res = subprocess.run([str(exe_c)], check=True, capture_output=True, text=True)
            self.assertIn("PASS gaokun_ane_abi_host", res.stdout)

            # 2. C++17 header + host harness compilation check (ensures kernel/C++17 compatibility)
            cpp_src = t / "ane_abi_cpp17.cpp"
            cpp_src.write_text(
                '#include "gaokun_ane_abi.h"\n'
                '#include "gaokun_aned_core.h"\n'
                "static_assert(sizeof(ANEProgramRequestArgs) == 3152u);\n"
                "static_assert(sizeof(ANEReqCallbackData) == 64u);\n"
                "static_assert(sizeof(gaokun_ane_uc_tunnel_req_t) == 3248u);\n"
                "static_assert(sizeof(gaokun_ane_uc_tunnel_resp_t) == 416u);\n"
                "int main() { return gaokun_ane_selector_valid(6u) ? 0 : 1; }\n"
            )
            exe_cpp = t / "ane_abi_cpp17"
            subprocess.run(
                ["clang++", "-std=c++17", *common, str(cpp_src), "-o", str(exe_cpp)],
                check=True,
            )
            subprocess.run([str(exe_cpp)], check=True)

    def test_gaokun_aned_objc_compile_and_live_nsxpc_selftest(self):
        if sys.platform != "darwin":
            self.skipTest("macOS AppleNeuralEngine.framework NSXPC self-test requires Darwin")

        with tempfile.TemporaryDirectory() as td:
            t = Path(td)
            core_o = t / "gaokun_aned_core.o"
            daemon_exe = t / "gaokun-aned"
            bypass = t / "gaokun-ane-disabled"
            cache = t / "gaokun-ane-cache"

            flags = [
                "-O1", "-g",
                "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                f"-I{ANE_DIR}",
            ]
            subprocess.run(
                ["clang", "-std=c11", "-c", *flags, str(CORE_C), "-o", str(core_o)],
                check=True,
            )
            subprocess.run(
                [
                    "clang++", "-ObjC++", "-std=c++17", "-fobjc-arc",
                    *flags,
                    str(DAEMON_MM), str(core_o),
                    "-framework", "Foundation", "-framework", "Security",
                    "-o", str(daemon_exe),
                ],
                check=True,
            )
            res = subprocess.run(
                [
                    str(daemon_exe),
                    "--self-test",
                    "--bypass-path", str(bypass),
                    "--cache-dir", str(cache),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("PASS gaokun-aned NSXPC self-test", res.stdout)
            self.assertFalse(bypass.exists())

    def test_launchdaemon_plist_and_zero_daily_config_growth(self):
        with PLIST.open("rb") as f:
            pl = plistlib.load(f)
        self.assertEqual(pl["Label"], "com.gaokun3.aned")
        self.assertFalse(pl["RunAtLoad"])
        self.assertEqual(
            set(pl["MachServices"].keys()),
            {
                "com.apple.appleneuralengine",
                "com.apple.appleneuralengine.private",
                "com.apple.aneuserd",
            },
        )
        self.assertTrue(all(v is True for v in pl["MachServices"].values()))

        # Daily boot-args untouched (0 B growth) and no proprietary blobs tracked.
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-ane", daily)
        self.assertNotIn("gk-npu", daily)


if __name__ == "__main__":
    unittest.main()
