# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Structural and safety integration checks for SC8280XP SLPI Step 3."""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
NATIVE = ROOT / "board/gaokun3/native"


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//.*", "", text)
    return text


class SlpiIntegrationTests(unittest.TestCase):
    def test_attach_only_zero_pas_scm_and_zero_spi_attach(self):
        src = strip_comments((NATIVE / "GaokunSlpi.cpp").read_text())
        hdr = strip_comments((NATIVE / "GaokunSlpi.h").read_text())
        for forbidden in (
            "QcomScm",
            "QcomMdt",
            "PAS_INIT_IMAGE",
            "PAS_AUTH_AND_RESET",
            "PAS_MEM_SETUP",
            "PAS_SHUTDOWN",
            "smc #0",
            "armcpu_spi_attach",
            "kS2Bypass",
        ):
            self.assertNotIn(forbidden, src, f"forbidden token {forbidden!r} in GaokunSlpi.cpp")
            self.assertNotIn(forbidden, hdr, f"forbidden token {forbidden!r} in GaokunSlpi.h")

    def test_boot_arg_auto_gate_and_zero_daily_growth(self):
        src = (NATIVE / "GaokunSlpi.cpp").read_text()
        self.assertIn('"gk-slpi-pre"', src)
        self.assertIn('"gk-slpi"', src)
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text()
        self.assertNotIn("gk-slpi", daily)
        profile = (NATIVE / "GaokunProfile.def").read_text()
        self.assertNotIn("gk-slpi", profile)
        pkg = (ROOT / "tools/_lib/device_package.py").read_text()
        self.assertIn('SLPI_OPT = "gk-slpi"', pkg)

    def test_shared_ipcc_and_tcsr_mutex_usage(self):
        src = strip_comments((NATIVE / "GaokunSlpi.cpp").read_text())
        self.assertIn("gaokun::ipcc::registerClient(gaokun::ipcc::kClientSlpi", src)
        self.assertIn("gaokun::ipcc::ScopedSmemMutex", src)
        self.assertIn("gaokun::ipcc::send(gaokun::ipcc::kProtoMproc", src)
        # SLPI must never bypass GaokunIpcc to touch IPCC or TCSR MMIO directly.
        for raw_pa in ("0x00408000", "0x408000", "0x01F43000", "0x1F43000", "0x01f43000"):
            self.assertNotIn(raw_pa, src)

    def test_cb104_isolated_stage1_and_fastrpc_release_guard(self):
        dma_hdr = (NATIVE / "GaokunSlpiDma.h").read_text()
        usb_hdr = (NATIVE / "GaokunUsbStoreCore.h").read_text()
        self.assertIn("sid = 0x0521U", dma_hdr)
        self.assertIn("bank = 104U", dma_hdr)
        self.assertIn("kUsbStoreCbFirst = 105", usb_hdr)
        self.assertIn("ArmSmmu4KBuild", dma_hdr)
        self.assertIn("ArmSmmu4KProgramDisabledContext", dma_hdr)

        slpi_src_raw = (NATIVE / "GaokunSlpi.cpp").read_text()
        slpi_hdr_raw = (NATIVE / "GaokunSlpi.h").read_text()
        self.assertNotIn("CB119", slpi_src_raw)
        self.assertNotIn("CB119", slpi_hdr_raw)

        slpi_src = strip_comments(slpi_src_raw)
        slpi_hdr = strip_comments(slpi_hdr_raw)
        self.assertIn("acquireSlpiDma", slpi_src)
        self.assertIn("releaseSlpiDma", slpi_src)
        self.assertIn("canReleaseDma()", slpi_src)
        self.assertIn("abortWithRelease(", slpi_src)
        self.assertIn("smemW.close()", slpi_src)
        self.assertIn("gaokun::FirmwareFile", slpi_src)
        self.assertIn("native_owner_data_stage", slpi_src)
        self.assertIn("kFrpcReleaseDmaBytes", slpi_hdr)
        self.assertIn("kFrpcInvokeDmaBytes", slpi_hdr)
        self.assertIn("frpcRelRv", slpi_hdr)

    def test_build_and_sysctl_wiring(self):
        dev = (ROOT / "tools/_lib/device.py").read_text()
        slpi_hdr = strip_comments((NATIVE / "GaokunSlpi.h").read_text())
        sysctl = (NATIVE / "GaokunBacklightSysctl.c").read_text()
        sess = (NATIVE / "GaokunSession.cpp").read_text()
        self.assertIn("GaokunSlpi.cpp", dev)
        self.assertIn("struct QrtrRouter", slpi_hdr)
        self.assertIn("kQrtrTypeResumeTx", slpi_hdr)
        self.assertNotIn("QcomQrtr.h", slpi_hdr)
        self.assertIn("gaokun_slpi_info", sysctl)
        self.assertIn("gaokun_slpi_start()", sess)


if __name__ == "__main__":
    unittest.main()
