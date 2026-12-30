# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Structural and safety integration checks for SC8280XP CDSP0 (M0 Step 2)."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
NATIVE = ROOT / "board/gaokun3/native"


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//.*", "", text)
    return text


class CdspIntegrationTests(unittest.TestCase):
    def test_attach_only_zero_pas_scm_and_zero_reset(self):
        for rel in ("GaokunCdsp.cpp", "GaokunCdsp.h", "GaokunCdspService.cpp", "GaokunCdspSmmu.h"):
            src = strip_comments((NATIVE / rel).read_text())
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
                "0x21300000",  # nsp1 is disabled on gaokun3!
            ):
                self.assertNotIn(forbidden, src, f"forbidden token {forbidden!r} in {rel}")

    def test_boot_arg_auto_gate_and_zero_daily_growth(self):
        src = (NATIVE / "GaokunCdsp.cpp").read_text()
        self.assertIn('"gk-nsp0-pre"', src)
        self.assertIn('"gk-cdsp"', src)
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text()
        self.assertNotIn("gk-cdsp", daily)
        self.assertNotIn("gk-nsp0", daily)
        self.assertNotIn("gk-npu", daily)
        profile = (NATIVE / "GaokunProfile.def").read_text()
        self.assertNotIn("gk-cdsp", profile)
        self.assertNotIn("gk-nsp0", profile)
        pkg = (ROOT / "tools/_lib/device_package.py").read_text()
        self.assertIn('CDSP_OPT = "gk-cdsp"', pkg)
        self.assertIn('CDSP_NOCOH = "gk-npu-nocoh"', pkg)
        # Never allow manual gk-nsp0-pre= spoofing in boot-arg allowlist!
        self.assertNotIn("gk-nsp0-pre", pkg)

    def test_shared_ipcc_and_tcsr_mutex_usage(self):
        src = strip_comments((NATIVE / "GaokunCdsp.cpp").read_text())
        dma = strip_comments((NATIVE / "GaokunCdspDma.h").read_text())
        self.assertIn("gaokun::ipcc::kClientCdsp", dma)
        self.assertIn("gaokun::ipcc::kSignalGlinkQmp", dma)
        self.assertIn("gaokun::ipcc::kSignalSmp2p", dma)
        self.assertIn("gaokun::ipcc::registerClient(kIpccClient", src)
        self.assertIn("gaokun::ipcc::ScopedSmemMutex", src)
        self.assertIn("gaokun::ipcc::send(gaokun::ipcc::kProtoMproc", src)
        # CDSP must never bypass GaokunIpcc to touch IPCC or TCSR MMIO directly.
        for raw_pa in ("0x00408000", "0x408000", "0x01F43000", "0x1F43000", "0x01f43000"):
            self.assertNotIn(raw_pa, src)

    def test_smmu_partition_cb104_excluded_and_pr135_quarantine(self):
        dma_hdr = strip_comments((NATIVE / "GaokunCdspDma.h").read_text())
        smmu_hdr = strip_comments((NATIVE / "GaokunCdspSmmu.h").read_text())
        cdsp_src = strip_comments((NATIVE / "GaokunCdsp.cpp").read_text())
        cdsp_hdr = strip_comments((NATIVE / "GaokunCdsp.h").read_text())
        vdma_src = strip_comments((NATIVE / "GaokunVideoDma.cpp").read_text())

        self.assertIn("kReservedSlpiBank   = 104U", dma_hdr)
        self.assertIn("kCdspBankFirst      = 105U", dma_hdr)
        self.assertIn("kCdspBankLast       = 112U", dma_hdr)
        self.assertIn("kFirmwareHighFirst  = 120U", dma_hdr)
        self.assertIn("numSmrg > kSmmuGroups", dma_hdr)
        self.assertIn("ArmSmmu4KLiveUpdateContextBatch", smmu_hdr)
        self.assertIn("ArmSmmu4KProgramDisabledContext", smmu_hdr)
        self.assertIn("ArmSmmu4KDisableOwnedContext", smmu_hdr)
        self.assertIn("ArmSmmu4KExecute", smmu_hdr)
        self.assertIn("allowsSmrWrite", vdma_src)
        self.assertIn("ownsCdspTlbival", vdma_src)
        self.assertIn("claimPersistent(1U)", vdma_src)
        self.assertIn("readComputeBankFault", vdma_src)
        self.assertIn("snapshotAnyCdspFault", vdma_src)
        self.assertIn("quarantineComputeBank", cdsp_src)
        self.assertIn("packInitRelease", cdsp_src)
        self.assertIn("canReleaseDma()", cdsp_src)
        self.assertIn("isHealthy()", cdsp_src)
        self.assertIn("listenerTid()", cdsp_src)
        # Never gate active attached sessions on canReleaseDma() (which requires !attached || released)!
        self.assertNotIn("guard.attached &&\n        !sess->guard.canReleaseDma()", cdsp_src)
        self.assertNotIn("guard.attached ||\n        !sess->guard.canReleaseDma()", cdsp_src)
        self.assertIn("sess->lastTeardownSafe", cdsp_src)
        self.assertIn("wakeParkedListener()", cdsp_src)
        self.assertIn("releaseInFlight", cdsp_src)
        self.assertIn("releaseAttempted", cdsp_src)
        self.assertIn("kSurfaceRelease   = 1U", cdsp_src)
        self.assertIn("releaseSurfaceForTask", cdsp_src)
        self.assertIn("c == skipClient", cdsp_src)
        self.assertIn("importRefs", cdsp_src)
        self.assertIn("computeUserPdInitMemAlign", cdsp_src)
        self.assertIn("computeMmapAlign", cdsp_src)
        self.assertIn("gaokun_cdsp_session_req_mmap", cdsp_src)
        self.assertIn("gaokun_cdsp_session_req_munmap", cdsp_src)
        self.assertIn("kFrpcRmidMmap", cdsp_src)
        self.assertIn("kFrpcRmidMunmap", cdsp_src)
        self.assertIn("mmaps[i]", cdsp_src)
        self.assertIn("snapshotAnyCdspFault", cdsp_src)
        self.assertIn("IOSleep(25U)", cdsp_src)
        self.assertIn("kFrpcRelOff", cdsp_hdr)
        self.assertIn("kFrpcRelBytes", cdsp_hdr)
        self.assertIn("kSmemItemCrash   = 601U", dma_hdr)

    def test_build_sysctl_and_userclient_wiring(self):
        dev = (ROOT / "tools/_lib/device.py").read_text()
        cdsp_py = (ROOT / "tools/_lib/cdsp.py").read_text()
        sysctl = (NATIVE / "GaokunBacklightSysctl.c").read_text()
        sess = (NATIVE / "GaokunSession.cpp").read_text()
        svc = (NATIVE / "GaokunCdspService.cpp").read_text()

        self.assertIn("import cdsp as cdsp_build", dev)
        self.assertIn("GaokunCdsp.cpp", cdsp_py)
        self.assertIn("GaokunCdspService.cpp", cdsp_py)
        self.assertIn("gaokun_cdsp_info", sysctl)
        self.assertIn("gaokun_cdsp_probe", sysctl)
        self.assertIn("gaokun_cdsp_start()", sess)
        self.assertIn("GaokunCdspUserClient", svc)
        self.assertIn("GaokunCdspMethodImportIOSurface", svc)
        self.assertIn("GaokunCdspMethodListenerNext", svc)
        self.assertIn("GaokunCdspMethodReqMmap", svc)
        self.assertIn("GaokunCdspMethodReqMunmap", svc)
        self.assertIn("closeSessionSync()", svc)

    def test_full_userclient_abi_compiles_as_pure_c11(self):
        c_test = r"""
#include "GaokunCdspAbi.h"
#include <assert.h>
int main(void) {
    gaokun_cdsp_info_t info = {0};
    gaokun_cdsp_session_init_req_t sreq = {0};
    gaokun_cdsp_session_init_resp_t sresp = {0};
    gaokun_cdsp_alloc_dma_req_t areq = {0};
    gaokun_cdsp_import_iosurface_req_t ireq = {0};
    gaokun_cdsp_buf_resp_t bresp = {0};
    gaokun_cdsp_invoke_req_t vreq = {0};
    gaokun_cdsp_invoke_resp_t vresp = {0};
    gaokun_cdsp_listener_req_t lreq = {0};
    gaokun_cdsp_listener_resp_t lresp = {0};
    gaokun_cdsp_req_mmap_req_t mreq = {0};
    gaokun_cdsp_req_mmap_resp_t mresp = {0};
    gaokun_cdsp_req_munmap_req_t ureq = {0};
    gaokun_cdsp_req_munmap_resp_t uresp = {0};
    assert(sizeof(info) == 64u);
    assert(sizeof(sreq) == 32u && sizeof(sresp) == 32u);
    assert(sizeof(areq) == 16u && sizeof(ireq) == 24u && sizeof(bresp) == 32u);
    assert(sizeof(vreq) == 400u && sizeof(vresp) == 16u);
    assert(sizeof(lreq) == 32u && sizeof(lresp) == 24u);
    assert(sizeof(mreq) == 24u && sizeof(mresp) == 24u);
    assert(sizeof(ureq) == 24u && sizeof(uresp) == 8u);
    assert(GaokunCdspMethodReqMmap == 13u && GaokunCdspMethodReqMunmap == 14u);
    assert(GAOKUN_CDSP_USERCLIENT_ABI_DEFINED == 1);
    assert(GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED == 1);
    assert(GAOKUN_CDSP_MMAP_ADD_PAGES == 0x1000u);
    assert(GAOKUN_CDSP_REQ_MMAP_MAX_BYTES == 32u * 1024u * 1024u);
    (void)info; (void)sreq; (void)sresp; (void)areq; (void)ireq;
    (void)bresp; (void)vreq; (void)vresp; (void)lreq; (void)lresp;
    (void)mreq; (void)mresp; (void)ureq; (void)uresp;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "cdsp_uc_c11.c"
            exe = Path(tmp) / "cdsp_uc_c11"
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


if __name__ == "__main__":
    unittest.main()
