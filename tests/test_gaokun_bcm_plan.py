"""Exercise the Gaokun3 boot vote comparison without an RSC or GPU."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class BootVotes(unittest.TestCase):
    def test_mirror(self):
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "bcm"
            subprocess.run([
                os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall",
                "-Wextra", "-Werror", "-I", root / "gpu/native",
                root / "tests/gaokun_bcm_plan_host.cpp", "-o", binary,
            ], check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()
