# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Static & wiring invariants for shared SC8280XP GaokunIpcc demux + TCSR mutex 3."""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
NATIVE = ROOT / "board/gaokun3/native"


class IpccSharedTest(unittest.TestCase):
    def test_single_tu_header_has_no_static_mutable_state(self):
        hdr = (NATIVE / "GaokunIpcc.h").read_text()
        # Strip block and line comments before scanning.
        clean = re.sub(r"/\*.*?\*/", "", hdr, flags=re.S)
        clean = re.sub(r"//.*", "", clean)
        # Allow static_assert / static_cast only; forbid any `static` storage variable or function.
        self.assertIsNone(
            re.search(r"\bstatic\b(?!_assert\b|_cast\b)", clean),
            "GaokunIpcc.h must not declare static state or static helpers",
        )
        # Hardware single source of truth constants.
        self.assertIn("kIpccBase        = 0x00408000ULL", hdr)
        self.assertIn("kTcsrMutex3Base  = 0x01F43000ULL", hdr)
        self.assertIn("kClientLpass     = 3U", hdr)
        self.assertIn("kClientSlpi      = 4U", hdr)

    def test_kernel_tu_uses_single_instruction_mmio_and_iolock(self):
        raw = (NATIVE / "GaokunIpcc.cpp").read_text()
        src = re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", raw, flags=re.S))
        self.assertIn('__asm__ volatile("ldr %w0, [%1]"', src)
        self.assertIn('__asm__ volatile("str %w0, [%1]"', src)
        self.assertIn('__asm__ volatile("dsb sy"', src)
        self.assertNotIn("reinterpret_cast<volatile", src)
        self.assertEqual(src.count("armcpu_spi_attach("), 2)  # extern decl + single attach call
        self.assertIn("IOLockAlloc()", src)
        self.assertIn("IOLockLock(", src)
        self.assertIn("IOLockUnlock(", src)

    def test_adsp_rewired_to_shared_ipcc_and_stage1_readonly(self):
        adsp = (NATIVE / "GaokunAdsp.cpp").read_text()
        self.assertIn('#include "GaokunIpcc.h"', adsp)
        self.assertIn("gaokun::ipcc::registerClient(", adsp)
        self.assertIn("gaokun::ipcc::enableSignal(", adsp)
        self.assertIn("gaokun::ipcc::send(", adsp)
        self.assertIn("gaokun::ipcc::ScopedSmemMutex", adsp)
        self.assertIn("gaokun::ipcc::ensureSmemMutex()", adsp)
        for forbidden in (
            "armcpu_spi_attach",
            "gIpccW",
            "gMutexW",
            "lockTcsrMutex",
            "unlockTcsrMutex",
            "ipccIrqHandler",
            "rd32(",
            "wr32(",
        ):
            self.assertNotIn(forbidden, adsp, f"GaokunAdsp.cpp must not retain {forbidden}")

        # Stage 1 survey must remain strictly read-only (no GaokunIpcc calls).
        s1 = adsp[adsp.index("int runStage1Survey()"):adsp.index("void kickSmp2p()")]
        self.assertNotIn("gaokun::ipcc::", s1)

    def test_no_duplicate_ipcc_or_tcsr3_base_in_native_tree(self):
        for path in sorted(NATIVE.glob("*.[ch]*")):
            if path.name == "GaokunIpcc.h":
                continue
            raw = path.read_text()
            text = re.sub(r"//.*", "", re.sub(r"/\*.*?\*/", "", raw, flags=re.S))
            self.assertIsNone(
                re.search(r"0x0*408000\b", text, re.I),
                f"duplicate IPCC base 0x00408000 in {path.name}",
            )
            self.assertIsNone(
                re.search(r"0x0*1f43000\b", text, re.I),
                f"duplicate TCSR mutex 3 base 0x01F43000 in {path.name}",
            )
        board_hdr = (NATIVE / "GaokunAdspBoard.h").read_text()
        self.assertIn('#include "GaokunIpcc.h"', board_hdr)
        self.assertIn("using gaokun::ipcc::kIpccBase;", board_hdr)
        self.assertIn("using gaokun::ipcc::kTcsrMutex3Base;", board_hdr)

    def test_device_build_compiles_single_tu(self):
        dev = (ROOT / "tools/_lib/device.py").read_text()
        self.assertIn('compile_obj(SOURCE / "GaokunIpcc.cpp")', dev)


if __name__ == "__main__":
    unittest.main()
