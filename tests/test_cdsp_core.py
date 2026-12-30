"""Offline unit tests for SC8280XP CDSP0 (remoteproc_nsp0) ABI, IOVA & SMMU policy."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
NATIVE = ROOT / "board/gaokun3/native"


class TestCdspCoreOffline(unittest.TestCase):
    def test_cdsp_abi_compiles_as_pure_c11(self):
        c_test = r"""
#include "GaokunCdspAbi.h"
#include <assert.h>
int main(void) {
    uint64_t addr = 0;
    assert(gaokun_cdsp_valid_cb_reg(1u) == 1);
    assert(gaokun_cdsp_valid_cb_reg(8u) == 1);
    assert(gaokun_cdsp_valid_cb_reg(9u) == 0);
    assert(gaokun_cdsp_valid_cb_reg(10u) == 0);
    assert(gaokun_cdsp_valid_cb_reg(11u) == 1);
    assert(gaokun_cdsp_valid_cb_reg(15u) == 1);
    assert(gaokun_cdsp_encode_checked(1u, 0x10000000u, 0x4000u, &addr) == 1);
    assert(addr == 0x0000000110000000ULL);
    assert(gaokun_cdsp_encode_checked(1u, 0xf0000000u, 0x4000u, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(9u, 0x10000000u, 0x4000u, &addr) == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "cdsp_abi_c11.c"
            exe = Path(tmp) / "cdsp_abi_c11"
            src.write_text(c_test)
            subprocess.run(
                [
                    "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(NATIVE), str(src), "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_cdsp_iova_and_dma_host_under_asan_ubsan(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "cdsp_iova_host"
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(NATIVE),
                    str(ROOT / "tests/cdsp_iova_host.cpp"),
                    "-o", str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_no_daily_boot_args_change_and_ipcc_truth(self):
        dma_src = (NATIVE / "GaokunCdspDma.h").read_text()
        assert "gaokun::ipcc::kClientCdsp" in dma_src
        assert "gaokun::ipcc::kSignalGlinkQmp" in dma_src
        assert "gaokun::ipcc::kSignalSmp2p" in dma_src
        assert "kReservedSlpiBank   = 104U" in dma_src
        assert "kCdspBankFirst      = 105U" in dma_src
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        assert "gk-npu" not in daily and "gk-nsp0-pre" not in daily


if __name__ == "__main__":
    unittest.main()
