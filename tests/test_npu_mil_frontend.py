"""Offline unit & E2E tests for CoreML MIL + BLOBFILE Frontend -> GKGR -> v68 VM."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DSP_DIR = ROOT / "tools/cdsp-npu/dsp"
HOST_DIR = ROOT / "tools/cdsp-npu/host"


class TestNpuMilFrontendOffline(unittest.TestCase):
    def test_e2e_asan_ubsan_mil_blobfile_and_fuzz(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "npu_mil_frontend_host"
            subprocess.run(
                [
                    "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(DSP_DIR), "-I", str(HOST_DIR),
                    str(ROOT / "tests/npu_mil_frontend_host.c"),
                    str(HOST_DIR / "gaokun_mil_frontend.c"),
                    str(HOST_DIR / "gaokun_npu_builder.c"),
                    str(DSP_DIR / "npu_v68_skel.c"),
                    "-lm", "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_cpp17_header_compatibility(self):
        src = '#include "gaokun_mil_frontend.h"\nint main() { return 0; }\n'
        subprocess.run(
            [
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-fsyntax-only", "-x", "c++",
                "-I", str(DSP_DIR), "-I", str(HOST_DIR), "-",
            ],
            input=src,
            text=True,
            check=True,
        )

    def test_zero_daily_boot_args_change(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        assert "gk-npu" not in daily and "gk-nsp0-pre" not in daily


if __name__ == "__main__":
    unittest.main()
