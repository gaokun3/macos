"""Offline tests for Hexagon v68 FastRPC Skeleton ABI, Host Runner & Real v68 ELF Build."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DSP_DIR = ROOT / "tools/cdsp-npu/dsp"
HOST_DIR = ROOT / "tools/cdsp-npu/host"
BUILD_SCRIPT = ROOT / "tools/cdsp-npu/build_v68_skel.py"
LLVM_BIN = Path("/opt/homebrew/opt/llvm/bin")
LD_LLD = Path("/opt/homebrew/bin/ld.lld")


class TestNpuFastRpcSkelOffline(unittest.TestCase):
    def test_host_asan_ubsan_fastrpc_skel_and_runner(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "npu_fastrpc_skel_host"
            subprocess.run(
                [
                    "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(DSP_DIR), "-I", str(HOST_DIR),
                    str(ROOT / "tests/npu_fastrpc_skel_host.c"),
                    str(HOST_DIR / "gaokun_fastrpc_runner.c"),
                    str(HOST_DIR / "gaokun_npu_builder.c"),
                    str(DSP_DIR / "npu_v68_skel.c"),
                    "-lm", "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_build_real_sc8280xp_hexagon_v68_fastrpc_so(self):
        lld = LD_LLD if LD_LLD.is_file() else Path(shutil.which("ld.lld") or "")
        readelf = LLVM_BIN / "llvm-readelf"
        nm = LLVM_BIN / "llvm-nm"
        objdump = LLVM_BIN / "llvm-objdump"
        if not ((LLVM_BIN / "clang").is_file() and lld.is_file()):
            self.skipTest("Homebrew LLVM Hexagon toolchain not installed")
        with tempfile.TemporaryDirectory() as tmp:
            so = Path(tmp) / "libgaokun_htp_v68_skel.so"
            out = subprocess.check_output(
                [sys.executable, "-B", str(BUILD_SCRIPT), "-o", str(so)],
                text=True,
            )
            assert "0 undefs" in out, out
            assert so.is_file() and so.stat().st_size > 4096

            # Verify 4 KiB-aligned PT_LOAD layout required by fastrpc_shell_unsigned_3 _rtld_map_object_ex.
            phdr = subprocess.check_output([str(readelf), "-lW", str(so)], text=True)
            assert "GNU_RELRO" not in phdr, phdr
            loads = [ln.split() for ln in phdr.splitlines() if ln.split() and ln.split()[0] == "LOAD"]
            assert len(loads) == 2, phdr
            for seg in loads:
                off = int(seg[1], 16)
                vaddr = int(seg[2], 16)
                align = int(seg[-1], 16)
                assert off % 0x1000 == 0 and vaddr % 0x1000 == 0 and off == vaddr and align == 0x1000, seg

            # Verify dynamic symbol table & 3-arg (_modver=1.0) r2 scalar dispatch for _open/_close.
            dynsym = subprocess.check_output([str(nm), "-D", "--defined-only", str(so)], text=True)
            for sym in (
                "gaokun_htp_v68_skel_invoke",
                "gaokun_htp_v68_skel_invoke_qaic_version",
                "gaokun_htp_v68_skel_handle_invoke",
                "gaokun_htp_v68_skel_handle_invoke_qaic_version",
                "skel_handle_invoke",
                "skel_handle_invoke_qaic_version",
            ):
                assert sym in dynsym, dynsym

            dis = subprocess.check_output(
                [
                    str(objdump), "-d", "--mcpu=hexagonv68",
                    "--disassemble-symbols=gaokun_htp_v68_skel_handle_invoke",
                    str(so),
                ],
                text=True,
            )
            assert "cmp.eq(r2,##0x20001)" in dis, dis
            assert "cmp.eq(r2,##0x1000010)" in dis, dis

    def test_cpp17_header_compatibility(self):
        src = '#include "gaokun_fastrpc_skel.h"\n#include "gaokun_fastrpc_runner.h"\nint main() { return 0; }\n'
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
