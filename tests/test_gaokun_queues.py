"""Exercise the Gaokun3 NVMe queue diagnostics without MMIO."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class QueueSample(unittest.TestCase):
    def test_queues(self):
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "link"
            (Path(tmp) / "GaokunImages.h").write_text(
                "#pragma once\nnamespace GkImages { constexpr uint64_t storeSectors = (36ULL << 30) / 512;\n"
                "constexpr uint8_t storeGuid[16]={1}, storeId[16]={2}; }\n"
            )
            subprocess.run([
                os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall",
                "-Wextra", "-Werror", "-I", tmp, "-I", root / "board/gaokun3/native",
                root / "tests/gaokun_queues_host.cpp", "-o", binary,
            ], check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()
