"""Offline E2E tests for Unified L2 NPU Runtime (MIL -> Builder -> DualProbe -> FastRPC -> v68 Skel)."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DSP_DIR = ROOT / "tools/cdsp-npu/dsp"
HOST_DIR = ROOT / "tools/cdsp-npu/host"


class TestNpuL2RuntimeOffline(unittest.TestCase):
    def test_e2e_asan_ubsan_runtime_dualprobe_and_cache(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "npu_l2_runtime_host"
            subprocess.run(
                [
                    "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(DSP_DIR), "-I", str(HOST_DIR),
                    str(ROOT / "tests/npu_l2_runtime_host.c"),
                    str(HOST_DIR / "gaokun_npu_runtime.c"),
                    str(HOST_DIR / "gaokun_mil_frontend.c"),
                    str(HOST_DIR / "gaokun_fastrpc_runner.c"),
                    str(HOST_DIR / "gaokun_npu_builder.c"),
                    str(DSP_DIR / "npu_v68_skel.c"),
                    "-lm", "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_cpp17_header_compatibility(self):
        src = '#include "gaokun_npu_runtime.h"\nint main() { return 0; }\n'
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
