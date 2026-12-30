"""Exercise the Gaokun3 root port sampler without MMIO."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class RootPortStates(unittest.TestCase):
    def test_link_samples(self):
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "link"
            subprocess.run([
                os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall",
                "-Wextra", "-Werror", "-I", root / "board/gaokun3/native",
                root / "tests/gaokun_link_sample_host.cpp", "-o", binary,
            ], check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()
