"""Offline unit tests for Hexagon v68 Graph VM ('GKGR'), FWHT+W8A8, and real Hexagon v68 ELF build."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
DSP_DIR = ROOT / "tools/cdsp-npu/dsp"
LLVM_BIN = Path("/opt/homebrew/opt/llvm/bin")
LD_LLD = Path("/opt/homebrew/bin/ld.lld")


class TestNpuV68VmOffline(unittest.TestCase):
    def test_host_asan_ubsan_graph_vm_and_dual_probe(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "npu_v68_vm_host"
            subprocess.run(
                [
                    "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(DSP_DIR),
                    str(ROOT / "tests/npu_v68_vm_host.c"),
                    str(DSP_DIR / "npu_v68_skel.c"),
                    "-lm", "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_cross_compile_real_hexagon_v68_hvx_128b_shared_object(self):
        clang = LLVM_BIN / "clang"
        readelf = LLVM_BIN / "llvm-readelf"
        objdump = LLVM_BIN / "llvm-objdump"
        nm = LLVM_BIN / "llvm-nm"
        lld = LD_LLD if LD_LLD.is_file() else Path(shutil.which("ld.lld") or "")
        if not (clang.is_file() and readelf.is_file() and objdump.is_file() and nm.is_file() and lld.is_file()):
            self.skipTest("Homebrew LLVM Hexagon toolchain (clang/lld) not installed")

        with tempfile.TemporaryDirectory() as tmp:
            obj = Path(tmp) / "npu_v68_skel.o"
            so = Path(tmp) / "libgaokun_htp_v68_skel.so"
            subprocess.run(
                [
                    str(clang),
                    "--target=hexagon-unknown-elf",
                    "-mv68", "-mhvx", "-mhvx-length=128b",
                    "-O2", "-fPIC", "-ffreestanding", "-fno-builtin",
                    "-Wall", "-Wextra", "-Werror", "-Wframe-larger-than=5120",
                    "-I", str(DSP_DIR),
                    "-c", str(DSP_DIR / "npu_v68_skel.c"),
                    "-o", str(obj),
                ],
                check=True,
            )
            subprocess.run(
                [
                    str(lld), "-shared", "-Bsymbolic", "--no-undefined",
                    "--hash-style=sysv",
                    "-z", "max-page-size=0x1000",
                    "-z", "common-page-size=0x1000",
                    "--no-rosegment",
                    "-z", "norelro",
                    "-z", "separate-loadable-segments",
                    "-soname=libgaokun_htp_v68_skel.so",
                    str(obj), "-o", str(so),
                ],
                check=True,
            )

            hdr = subprocess.check_output([str(readelf), "-h", str(so)], text=True)
            assert "DYN (Shared object file)" in hdr, hdr
            assert "Qualcomm Hexagon" in hdr, hdr
            assert "0x68" in hdr, hdr

            undefs = subprocess.check_output([str(nm), "-u", str(so)], text=True).strip()
            assert undefs == "", f"unexpected undefined symbols in v68 skel: {undefs}"

            defined = subprocess.check_output([str(nm), "--defined-only", str(so)], text=True)
            assert "gk_npu_v68_exec_graph" in defined
            assert "gk_npu_v68_abi_version" in defined

            dis = subprocess.check_output(
                [str(objdump), "-d", "--mcpu=hexagonv68", "--mattr=+hvxv68,+hvx-length128b", str(so)],
                text=True,
            )
            assert "vrmpy" in dis, "expected Hexagon v68 HVX vrmpy instruction"
            assert ".qf32" in dis, "expected Hexagon v68 HVX Vqf32 instruction"
            assert "vmemu" in dis, "expected Hexagon v68 HVX vmemu instruction"
            assert "c31:30" in dis, "expected Hexagon v68 UPCYCLE (c31:30) profiling read"

    def test_zero_daily_boot_args_change(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        assert "gk-npu" not in daily and "gk-nsp0-pre" not in daily


if __name__ == "__main__":
    unittest.main()
