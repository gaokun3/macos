#!/usr/bin/env python3
"""Offline ASan+UBSan+TSan full-stack Layers 1-4 E2E verification for gaokun_ane_npu_bridge."""
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

INCLUDES = [
    "-I", str(ROOT / "tools/cdsp-npu/ane"),
    "-I", str(ROOT / "tools/cdsp-npu/dsp"),
    "-I", str(ROOT / "tools/cdsp-npu/host"),
    "-I", str(ROOT / "tools/cdsp-npu/rpc"),
]

COMMON_SOURCES = [
    str(ROOT / "tools/cdsp-npu/ane/gaokun_ane_npu_bridge.c"),
    str(ROOT / "tools/cdsp-npu/ane/gaokun_aned_core.c"),
    str(ROOT / "tools/cdsp-npu/host/gaokun_npu_runtime.c"),
    str(ROOT / "tools/cdsp-npu/host/gaokun_mil_frontend.c"),
    str(ROOT / "tools/cdsp-npu/host/gaokun_fastrpc_runner.c"),
    str(ROOT / "tools/cdsp-npu/host/gaokun_npu_builder.c"),
    str(ROOT / "tools/cdsp-npu/rpc/libgaokun_cdsprpc.c"),
    str(ROOT / "tools/cdsp-npu/rpc/gaokun_apps_std_vfs.c"),
    str(ROOT / "tools/cdsp-npu/dsp/npu_v68_skel.c"),
]

SOURCES = [str(ROOT / "tests/npu_m2_e2e_bridge_host.c"), *COMMON_SOURCES]
LIVE_BENCH_SOURCES = [str(ROOT / "tools/cdsp-npu/ane/gaokun_npu_live_bench.c"), *COMMON_SOURCES]


class TestNpuM2E2eBridgeOffline(unittest.TestCase):
    def test_c11_and_cpp17_four_layer_header_coexistence(self):
        orders = [
            ('#include "gaokun_ane_npu_bridge.h"\n', "bridge_first"),
            ('#include "libgaokun_cdsprpc.h"\n#include "gaokun_npu_runtime.h"\n#include "gaokun_ane_npu_bridge.h"\n',
             "rpc_rt_bridge"),
            ('#include "gaokun_npu_runtime.h"\n#include "gaokun_aned_core.h"\n#include "libgaokun_cdsprpc.h"\n#include "gaokun_ane_npu_bridge.h"\n',
             "rt_ane_rpc_bridge"),
        ]
        with tempfile.TemporaryDirectory() as td:
            for hdrs, tag in orders:
                c_src = Path(td) / f"coex_{tag}.c"
                cpp_src = Path(td) / f"coex_{tag}.cpp"
                body = hdrs + (
                    "int main(void) {\n"
                    "    gaokun_ane_npu_bridge_t b;\n"
                    "    gaokun_ane_cdsprpc_ctx_t c;\n"
                    "    return (int)(sizeof(b) == 0 || sizeof(c) == 0);\n"
                    "}\n"
                )
                c_src.write_text(body, encoding="utf-8")
                cpp_src.write_text(body, encoding="utf-8")
                subprocess.run(
                    ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsyntax-only",
                     *INCLUDES, str(c_src)],
                    check=True,
                )
                subprocess.run(
                    ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsyntax-only",
                     *INCLUDES, str(cpp_src)],
                    check=True,
                )

    def test_full_stack_asan_ubsan_e2e(self):
        with tempfile.TemporaryDirectory() as td:
            bin_path = Path(td) / "npu_m2_e2e_bridge_asan"
            subprocess.run(
                ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 "-DGK_CDSPRPC_NO_IOKIT=1", *INCLUDES, *SOURCES,
                 "-pthread", "-lm", "-o", str(bin_path)],
                check=True,
            )
            res = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
            self.assertIn("PASS npu_m2_e2e_bridge_host", res.stdout)

    def test_combined_abi_header_macro_fallback_e2e(self):
        with tempfile.TemporaryDirectory() as td:
            tp = Path(td)
            syn_dir = tp / "syn_abi"
            syn_dir.mkdir()
            (syn_dir / "GaokunCdspAbi.h").write_text(
                "#ifndef GAOKUN_CDSP_ABI_H\n"
                "#define GAOKUN_CDSP_ABI_H\n"
                "#include <stddef.h>\n"
                "#include <stdint.h>\n"
                "#define GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED 1\n"
                "enum { GaokunCdspMethodReqMmap = 13u, GaokunCdspMethodReqMunmap = 14u };\n"
                "typedef struct __attribute__((packed, aligned(8))) {\n"
                "    uint32_t flags; uint32_t reserved; uint64_t vaddrin; uint64_t size;\n"
                "} gaokun_cdsp_req_mmap_req_t;\n"
                "typedef struct __attribute__((packed, aligned(8))) {\n"
                "    uint64_t vaddrout; uint64_t mapped_size; int32_t dsp_retval; uint32_t reserved;\n"
                "} gaokun_cdsp_req_mmap_resp_t;\n"
                "typedef struct __attribute__((packed, aligned(8))) {\n"
                "    uint64_t vaddrout; uint64_t size; uint64_t reserved;\n"
                "} gaokun_cdsp_req_munmap_req_t;\n"
                "typedef struct __attribute__((packed, aligned(8))) {\n"
                "    int32_t dsp_retval; uint32_t reserved;\n"
                "} gaokun_cdsp_req_munmap_resp_t;\n"
                "#undef GAOKUN_CDSP_ABI_H\n"
                "#endif\n",
                encoding="utf-8",
            )
            bin_syn = tp / "npu_m2_e2e_bridge_syn_abi"
            subprocess.run(
                ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 "-DGK_CDSPRPC_NO_IOKIT=1", "-I", str(syn_dir), *INCLUDES, *SOURCES,
                 "-pthread", "-lm", "-o", str(bin_syn)],
                check=True,
            )
            res_syn = subprocess.run([str(bin_syn)], capture_output=True, text=True, check=True)
            self.assertIn("PASS npu_m2_e2e_bridge_host", res_syn.stdout)

            abi_hdr = ROOT / "board/gaokun3/native/GaokunCdspAbi.h"
            if abi_hdr.is_file():
                bin_real = tp / "npu_m2_e2e_bridge_real_abi"
                subprocess.run(
                    ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                     "-DGK_CDSPRPC_NO_IOKIT=1", "-I", str(abi_hdr.parent), *INCLUDES, *SOURCES,
                     "-pthread", "-lm", "-o", str(bin_real)],
                    check=True,
                )
                res_real = subprocess.run([str(bin_real)], capture_output=True, text=True, check=True)
                self.assertIn("PASS npu_m2_e2e_bridge_host", res_real.stdout)

    def test_full_stack_tsan_e2e(self):
        with tempfile.TemporaryDirectory() as td:
            bin_path = Path(td) / "npu_m2_e2e_bridge_tsan"
            subprocess.run(
                ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=thread", "-fno-omit-frame-pointer",
                 "-DGK_CDSPRPC_NO_IOKIT=1", *INCLUDES, *SOURCES,
                 "-pthread", "-lm", "-o", str(bin_path)],
                check=True,
            )
            res = subprocess.run([str(bin_path)], capture_output=True, text=True, check=True)
            self.assertIn("PASS npu_m2_e2e_bridge_host", res.stdout)

    def test_macos_live_bench_build_and_selftest(self):
        with tempfile.TemporaryDirectory() as td:
            rel_bin = Path(td) / "gaokun-npu-live-bench"
            asan_bin = Path(td) / "gaokun-npu-live-bench-asan"
            fw_flags = [
                "-framework", "IOKit",
                "-framework", "CoreFoundation",
                "-framework", "IOSurface",
                "-pthread", "-lm",
            ]
            # 1. Production -O2 build with live macOS IOKit + CoreFoundation + IOSurface frameworks
            subprocess.run(
                ["clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                 *INCLUDES, *LIVE_BENCH_SOURCES, *fw_flags, "-o", str(rel_bin)],
                check=True,
            )
            help_res = subprocess.run([str(rel_bin), "--help"], capture_output=True, text=True, check=True)
            self.assertIn("--self-test", help_res.stderr)

            # 2. ASan+UBSan build executing real macOS IOSurfaceCreate/Lock/ID + MIL FFN -> PROMOTED_NPU
            subprocess.run(
                ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 *INCLUDES, *LIVE_BENCH_SOURCES, *fw_flags, "-o", str(asan_bin)],
                check=True,
            )
            small_res = subprocess.run(
                [str(asan_bin), "--self-test", "--preset", "small", "--iters", "4"],
                capture_output=True, text=True, check=True,
            )
            self.assertIn("NPU_BENCH PASS", small_res.stdout)

            ffn_res = subprocess.run(
                [str(asan_bin), "--self-test", "--preset", "ffn", "--iters", "5", "--json"],
                capture_output=True, text=True, check=True,
            )
            data = json.loads(ffn_res.stdout)
            self.assertTrue(data["ok"])
            self.assertEqual(data["mode"], "self-test")
            self.assertEqual(data["preset"], "ffn")
            self.assertEqual(data["shape"], [1, 256, 1024])
            self.assertEqual(data["probe_state"], 2)  # GK_PROBE_PROMOTED_NPU
            self.assertEqual(data["ref_calls"], 3)
            self.assertEqual(data["npu_fast_calls"], 5)
            self.assertGreater(data["cosine"], 0.999)

    def test_zero_daily_boot_args_change(self):
        res = subprocess.run(
            ["git", "-C", str(ROOT), "diff", "origin/rework", "--",
             "board/gaokun3/configs/rework-daily.args"],
            capture_output=True, text=True, check=True,
        )
        self.assertEqual(res.stdout, "")


if __name__ == "__main__":
    unittest.main()
