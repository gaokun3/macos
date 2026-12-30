# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the production SMART worker against a delayed Admin SQ0 completion."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class SmartDrainTest(unittest.TestCase):
    def test_worker(self):
        board = Path(__file__).resolve().parents[1] / "board/gaokun3/native"
        cpp = (board / "GaokunNvme.cpp").read_text()
        start = cpp.index("struct NvmeSmartPoller {")
        end = cpp.index("\n};", start) + 3
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            (work / "poller.inc").write_text(cpp[start:end])
            exe = work / "poller"
            subprocess.run([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", board, "-I", work, Path(__file__).with_name("gaokun_smart_drain_host.cpp"),
                "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
