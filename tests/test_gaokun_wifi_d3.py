"""Exercise the Gaokun3 WCN6855 D3hot trial without MMIO."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class WifiD3(unittest.TestCase):
    def test_d3(self):
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "link"
            subprocess.run([
                os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall",
                "-Wextra", "-Werror", "-I", root / "board/gaokun3/native",
                root / "tests/gaokun_wifi_d3_host.cpp", "-o", binary,
            ], check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()
