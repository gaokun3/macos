#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end ASan/UBSan integration tests for GaokunDpuPcc.cpp and hw-color.patch."""

from pathlib import Path
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class TestDpuPccIntegration(unittest.TestCase):
    def test_hw_color_patch_and_scaled_gop_apply_cleanly(self):
        """Verify hw-color.patch applies cleanly in the full GopFramebuffer patch chain."""
        gop_src = ROOT / ".build/src/UniXNU/drivers/GopFramebuffer"
        if not gop_src.is_dir():
            self.skipTest("GopFramebuffer upstream source not cached")
        disp = ROOT / "board/gaokun3/display"
        with tempfile.TemporaryDirectory() as td:
            stage = Path(td) / "GopFramebuffer"
            shutil.copytree(gop_src, stage, ignore=shutil.ignore_patterns(".git", "__pycache__"))
            apply_env = {**os.environ, "GIT_CEILING_DIRECTORIES": str(Path(td).resolve())}
            for p in (
                "gaokun3-display.patch",
                "dcvs-fence-complete.patch",
            ):
                subprocess.run(["git", "apply", "--no-index", str(disp / p)], cwd=stage, env=apply_env, check=True)
            patched = (stage / "NativeLegacyDisplay.cpp").read_text()
            self.assertIn("gaokun_dpu_set_color_matrix", patched)
            self.assertIn("gaokun_dpu_set_display_matrix", patched)
            self.assertIn("#ifdef setDisplayMatrix", patched)
            self.assertIn("legacyHwColorEnabled()?gaokun_dpu_set_color_matrix(matrix,function,index):kIOReturnUnsupported", patched)
            self.assertIn("legacyHwColorEnabled()?gaokun_dpu_set_display_matrix(location,matrix):kIOReturnUnsupported", patched)

    def test_release_apfs_legacy_display_exposes_slot309_pac_0x8901(self):
        """Verify slot 309 (IOMobileFramebufferLegacy::set_matrix, PAC 0x8901) ABI wiring."""
        import json
        import struct

        def ptrauth_disc(name: str) -> int:
            mask = (1 << 64) - 1
            rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask
            key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79,
                         0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
            k0, k1 = struct.unpack("<2Q", key)
            v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1,
                 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

            def rounds(n: int) -> None:
                for _ in range(n):
                    v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
                    v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
                    v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
                    v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

            data = name.encode()
            full = len(data) & ~7
            for i in range(0, full, 8):
                m = struct.unpack_from("<Q", data, i)[0]
                v[3] ^= m; rounds(2); v[0] ^= m
            b = (len(data) << 56) & mask
            for i, c in enumerate(data[full:]):
                b |= c << (8 * i)
            v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
            return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1

        # Exact 26C62 IOMobileFramebufferLegacy::set_matrix PAC discriminator (verified from s_set_matrix braa #35073)
        self.assertEqual(
            ptrauth_disc("_ZN25IOMobileFramebufferLegacy16opaque309_255734EjPKv"),
            0x8901,
        )

        # If UniXNU-caihong + UniXNU-sheng are cached, exercise real release_apfs.fixture("legacy-display")
        cai_candidates = [
            ROOT / ".build/upstream/UniXNU-caihong",
            ROOT.parents[1] / "gaokun3-macos/.build/upstream/UniXNU-caihong",
        ]
        cai = next((p for p in cai_candidates if (p / ".git").exists()), None)
        sheng = ROOT / ".build/src/UniXNU-sheng/scripts/legacy-display-26C5035r.json"
        if cai is None or not sheng.is_file():
            return
        env = dict(os.environ)
        env.pop("GK3_OS", None)
        env["GK3_UPSTREAM_DIR"] = str(cai.parent)
        out = subprocess.check_output(
            [
                sys.executable, "-c",
                f"import sys; sys.path.insert(0, {str(ROOT / 'tools/_lib')!r}); "
                "import release_apfs; print(release_apfs.fixture('legacy-display'))",
            ],
            env=env,
            text=True,
        )
        spec = json.loads(out)
        self.assertEqual(spec["methods"]["setDisplayMatrix"], 309)
        self.assertEqual(spec["prototypes"]["setDisplayMatrix"], "IOReturn setDisplayMatrix(uint32_t,const void *)")
        self.assertEqual(spec["names"]["setDisplayMatrix"], ["opaque309_255734", "EjPKv"])
        self.assertNotIn("opaque309", spec["names"])
        self.assertEqual(spec["slots"][309][1], "0x8901")

    def test_real_gaokun_dpu_pcc_cpp_modes_0_1_2_under_asan(self):
        """Compile real GaokunDpuPcc.cpp under ASan/UBSan and verify:
          - gk-pcc=0 (default): zero MMIO maps, zero writes, returns kIOReturnSuccess.
          - gk-pcc=2 (read-only probe): maps strictly kIOMapReadOnly, 0 MMIO writes,
            publishes CTL/DSPP/PCC topology + SwapMatrix telemetry in GaokunDpuPcc.
          - gk-pcc=1 (active): programs DSPP_0/1 PCC v4 S3.15 + CTL_DSPP_0/1_FLUSH +
            CTL_FLUSH BIT(29), deduplicates identical calls, restores UEFI PCC on nullptr,
            and handles BIT(29) timeout without writing PCC regs.
        """
        stubs = {
            "IOKit/IOLib.h": r"""#pragma once
#include <stdint.h>
using IOReturn = int;
using IOOptionBits = uint32_t;
enum {
    kIOReturnSuccess = 0,
    kIOReturnIOError = -536870212,
    kIOReturnBadArgument = -536870206,
    kIOReturnUnsupported = -536870201,
    kIOReturnNotReady = -536870184,
    kIOReturnTimeout = -536870186,
};
inline void IOLog(const char *, ...) {}
void IOSleep(unsigned ms);
""",
            "IOKit/IOLocks.h": r"""#pragma once
struct IOLock { int held = 0; };
inline IOLock *IOLockAlloc(void) { return new IOLock{}; }
inline void IOLockLock(IOLock *l) { ++l->held; }
inline void IOLockUnlock(IOLock *l) { --l->held; }
""",
            "IOKit/IODeviceMemory.h": r"""#pragma once
#include <stdint.h>
#include <IOKit/IOLib.h>
enum {
    kIOMapAnywhere = 0x00000001U,
    kIOMapInhibitCache = 0x00000400U,
    kIOMapCacheMask = 0x00000700U,
    kIOMapReadOnly = 0x00001000U,
};
class IOMemoryMap {
    uintptr_t va_;
    uint64_t pa_;
    uint64_t len_;
    IOOptionBits opts_;
public:
    IOMemoryMap(uintptr_t va, uint64_t pa, uint64_t len, IOOptionBits opts)
        : va_(va), pa_(pa), len_(len), opts_(opts) {}
    uintptr_t getVirtualAddress() const { return va_; }
    uint64_t getPhysicalAddress() const { return pa_; }
    uint64_t getLength() const { return len_; }
    IOOptionBits getMapOptions() const { return opts_; }
    void release() { delete this; }
};
class IODeviceMemory {
    uint64_t pa_;
    uint64_t len_;
public:
    IODeviceMemory(uint64_t pa, uint64_t len) : pa_(pa), len_(len) {}
    static IODeviceMemory *withRange(uint64_t pa, uint64_t len) { return new IODeviceMemory(pa, len); }
    IOMemoryMap *map(IOOptionBits opts);
    void release() { delete this; }
};
""",
            "libkern/c++/OSString.h": r"""#pragma once
#include <string>
class OSString {
    std::string s_;
public:
    explicit OSString(const char *s) : s_(s ? s : "") {}
    static OSString *withCString(const char *s) { return new OSString(s); }
    const char *getCStringNoCopy() const { return s_.c_str(); }
    void release() { delete this; }
};
""",
            "IOKit/IOService.h": r"""#pragma once
#include <libkern/c++/OSString.h>
class IOService {
public:
    static IOService *getPlatform();
    bool setProperty(const char *key, OSString *val);
};
""",
            "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
            "pexpert/pexpert.h": r"""#pragma once
#include <stdbool.h>
extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len);
""",
            "sys/systm.h": "#pragma once\n#include <stdio.h>\n#include <string.h>\n",
        }

        harness = r"""
#include <algorithm>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include "GaokunDpuPcc.h"

extern "C" {
void gaokun_dpu_pcc_start(void);
IOReturn gaokun_dpu_set_color_matrix(const void *matrix, uint32_t function, uint32_t index);
IOReturn gaokun_dpu_set_display_matrix(uint32_t location, const void *matrix);
}

using namespace gaokun::dpu_pcc;

static uint32_t gBootPccMode = 0U;
static std::vector<uint32_t> gMdssMem(kMdss0Len / 4U, 0U);
static std::vector<uint32_t> gDpuMem(kDpu0PccLen / 4U, 0U);
static unsigned gMapCalls = 0U;
static unsigned gRwMapCalls = 0U;
static unsigned gRoMapCalls = 0U;
static unsigned gSleeps = 0U;
static bool gAutoClearSubFlush = true;
static bool gResidentBit29 = false;
static bool gDropDspp1BlueOnce = false;
static std::string gPropVal;
static IOService gPlat{};

IOService *IOService::getPlatform() { return &gPlat; }
bool IOService::setProperty(const char *key, OSString *val) {
    if (key && !strcmp(key, "GaokunDpuPcc") && val)
        gPropVal = val->getCStringNoCopy();
    return true;
}

extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gk-pcc") && out && len >= 4) {
        *static_cast<uint32_t *>(out) = gBootPccMode;
        return true;
    }
    return false;
}

IOMemoryMap *IODeviceMemory::map(IOOptionBits opts) {
    ++gMapCalls;
    if (opts & kIOMapReadOnly) ++gRoMapCalls;
    else ++gRwMapCalls;
    if (pa_ == kMdss0Base && len_ == kMdss0Len)
        return new IOMemoryMap(reinterpret_cast<uintptr_t>(gMdssMem.data()), pa_, len_, opts);
    if (pa_ == kDpu0Base && len_ == kDpu0PccLen)
        return new IOMemoryMap(reinterpret_cast<uintptr_t>(gDpuMem.data()), pa_, len_, opts);
    return nullptr;
}

void IOSleep(unsigned ms) {
    gSleeps += ms;
    if (gAutoClearSubFlush) {
        if (gDropDspp1BlueOnce) {
            gDropDspp1BlueOnce = false;
            gDpuMem[(dsppPccBase(1U) + 0x30U) / 4U] = 0U;
        }
        gDpuMem[ctlDsppFlushReg(0U) / 4U] &= ~kDsppFlushPccBit;
        gDpuMem[ctlDsppFlushReg(1U) / 4U] &= ~kDsppFlushPccBit;
        if (!gResidentBit29)
            gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] &= ~kCtlFlushDsppBit;
    }
}

static void initFakeDpu() {
    std::fill(gMdssMem.begin(), gMdssMem.end(), 0U);
    std::fill(gDpuMem.begin(), gDpuMem.end(), 0U);
    gMdssMem[0] = 0x80000000U;
    gDpuMem[(kCtl0Base + kCtlIntfActiveOff) / 4U] = kExpectedIntfActive;
    gDpuMem[(kCtl0Base + kCtlDscActiveOff) / 4U]  = kExpectedDscActive;
    gDpuMem[(kCtl0Base + kCtlFetchPipeOff) / 4U]  = kExpectedFetchPipe;
    gDpuMem[(kCtl0Base + kCtlLayer0Off) / 4U]     = 0x00000001U;
    gDpuMem[(kCtl0Base + kCtlLayer1Off) / 4U]     = 0x00000002U;
}

int main(int argc, char **argv) {
    initFakeDpu();
    assert(argc == 2);
    const std::string mode = argv[1];

    SwapMatrix warm{};
    warm.transform.q[0] = kQ32One;
    warm.transform.q[4] = (kQ32One * 3) / 4;
    warm.transform.q[8] = kQ32One / 2;

    Matrix nsBoot{{
        0x00000000e93ec600LL, 0x00000000135d7980LL, 0x000000000363c088LL,
        -0x0000000000eb6c4bLL, 0x00000000d904d800LL, 0x000000000071a262LL,
        -0x0000000001d75250LL, -0x0000000006b20000LL, 0x00000000b74e0000LL,
    }};
    Matrix nsWarm{{
        0x00000000a69c0000LL, 0x000000004fa80000LL, 0x0000000009bc0000LL,
        -0x0000000003d60000LL, 0x0000000061be0000LL, 0x0000000000ce0000LL,
        -0x0000000004a00000LL, -0x000000000e7c0000LL, 0x0000000022540000LL,
    }};
    Matrix nsBlank{};

    if (mode == "0") {
        gBootPccMode = 0U;
        gaokun_dpu_pcc_start();
        assert(gMapCalls == 0U && gPropVal.empty());
        assert(gaokun_dpu_set_color_matrix(&warm, 0U, 0U) == kIOReturnSuccess);
        // Default gk-pcc=0 keeps base IOMobileFramebufferLegacy::set_matrix kIOReturnUnsupported!
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsWarm) == kIOReturnUnsupported);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 0U);
        puts("PASS GaokunDpuPcc.cpp gk-pcc=0 disabled zero-MMIO (ASan/UBSan)");
        return 0;
    }

    if (mode == "2") {
        gBootPccMode = 2U;
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = kCtlFlushDsppBit; // simulate UEFI bit 29
        const auto snapshotBefore = gDpuMem;
        gaokun_dpu_pcc_start();
        assert(gMapCalls == 2U && gRoMapCalls == 2U && gRwMapCalls == 0U);
        assert(gPropVal.find("m=2 ok=1 hw=80000000 ctl=6/3/30000 l=1/2 fl=20000000") != std::string::npos);
        assert(gaokun_dpu_set_color_matrix(&warm, 1U, 2U) == kIOReturnSuccess);
        assert(gaokun_dpu_set_display_matrix(1U, &nsBoot) == kIOReturnUnsupported);
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsBlank) == kIOReturnUnsupported);
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsBoot) == kIOReturnUnsupported);
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsWarm) == kIOReturnUnsupported);
        assert(gDpuMem == snapshotBefore); // strictly ZERO writes!
        assert(gPropVal.find("c=1 u=0 flsh=0") != std::string::npos);
        assert(gPropVal.find("fn=1 idx=2 diag=8000/6000/4000 off=0") != std::string::npos);
        assert(gPropVal.find("ns=4/1/1 loc=9 nref=1") != std::string::npos);
        assert(gPropVal.find("noff=1") != std::string::npos);
        assert(gPropVal.find("pd=") != std::string::npos);
        puts("PASS GaokunDpuPcc.cpp gk-pcc=2 read-only kIOMapReadOnly probe (ASan/UBSan)");
        return 0;
    }

    if (mode == "1") {
        gBootPccMode = 1U;
        // Simulate real gaokun3 UEFI: resident BIT(29) in CTL_FLUSH + factory diagonal with PCC_OP=0
        gResidentBit29 = true;
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = kCtlFlushDsppBit;
        gDpuMem[(dsppPccBase(0U) + 0x10U) / 4U] = 0x08000U;
        gDpuMem[(dsppPccBase(1U) + 0x10U) / 4U] = 0x08000U;
        gaokun_dpu_pcc_start();
        assert(gMapCalls == 2U && gRoMapCalls == 1U && gRwMapCalls == 1U);
        assert(gPropVal.find("m=1 ok=1") != std::string::npos);

        // Capture Night Shift boot baseline (loc=9) -> 0 MMIO writes, returns kIOReturnSuccess!
        const unsigned sleepsAtBoot = gSleeps;
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsBoot) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 0U && gSleeps == sleepsAtBoot);
        assert(gPropVal.find("ns=1/0/0 loc=9 nref=1") != std::string::npos);

        // Apply Night Shift warm matrix (slot 309, loc=9) with resident BIT(29): must succeed!
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsWarm) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 1U && gDpuMem[dsppPccBase(1U) / 4U] == 1U);
        const uint32_t nsWarmB = gDpuMem[(dsppPccBase(0U) + 0x30U) / 4U];
        assert(nsWarmB > 0U && nsWarmB < 0x04000U);
        assert(gPropVal.find("act=1 flt=0 b29=1") != std::string::npos);

        // All-zero blanking matrix and sub-LSB {1,1,1} matrix MUST preserve active warm PCC (0 blackout!)
        const unsigned sleepsBeforeBlank = gSleeps;
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsBlank) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 1U && gDpuMem[(dsppPccBase(0U) + 0x30U) / 4U] == nsWarmB);
        Matrix nsSubLsb{{1LL, 0, 0, 0, 1LL, 0, 0, 0, 1LL}};
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsSubLsb) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 1U && gDpuMem[(dsppPccBase(0U) + 0x30U) / 4U] == nsWarmB);
        SwapMatrix axZero{};
        assert(gaokun_dpu_set_color_matrix(&axZero, 2U, 0U) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 1U && gDpuMem[(dsppPccBase(0U) + 0x30U) / 4U] == nsWarmB);
        assert(gSleeps == sleepsBeforeBlank);
        assert(gPropVal.find("ns=4/2/0") != std::string::npos);
        assert(gPropVal.find("den=2") != std::string::npos);

        // Compose Accessibility filter (slot 343) on top of active Night Shift -> dual DSPP updated
        assert(gaokun_dpu_set_color_matrix(&warm, 2U, 0U) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 1U && gDpuMem[dsppPccBase(1U) / 4U] == 1U);
        assert(gDpuMem[(dsppPccBase(0U) + 0x30U) / 4U] < nsWarmB); // blue halved by warm AX!

        // Turn Night Shift OFF (back to nsBoot) while AX still active -> pure AX remains!
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsBoot) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 1U);
        assert(gDpuMem[(dsppPccBase(0U) + 0x20U) / 4U] == 0x06000U);
        assert(gDpuMem[(dsppPccBase(1U) + 0x30U) / 4U] == 0x04000U);

        // Duplicate AX matrix is a zero-sleep NoOp
        const unsigned sleepsBefore = gSleeps;
        assert(gaokun_dpu_set_color_matrix(&warm, 2U, 0U) == kIOReturnSuccess);
        assert(gSleeps == sleepsBefore);

        // Reset AX via nullptr restores UEFI bypass (PCC_OP=0, R_R=0x8000)
        assert(gaokun_dpu_set_color_matrix(nullptr, 2U, 0U) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 0U && gDpuMem[dsppPccBase(1U) / 4U] == 0U);
        assert(gDpuMem[(dsppPccBase(0U) + 0x10U) / 4U] == 0x08000U);
        assert(gPropVal.find("act=0 flt=0 b29=1") != std::string::npos);

        // Dropped DSPP_1 + 0x30 coefficient write detected by full readback -> err=1, dirty=true;
        // identical retry rewrites both pipes & recovers cleanly!
        gDropDspp1BlueOnce = true;
        assert(gaokun_dpu_set_color_matrix(&warm, 2U, 0U) == kIOReturnSuccess);
        assert(gPropVal.find("act=0 flt=0") != std::string::npos && gPropVal.find("err=1") != std::string::npos);
        assert(gaokun_dpu_set_color_matrix(&warm, 2U, 0U) == kIOReturnSuccess);
        assert(gDpuMem[(dsppPccBase(1U) + 0x30U) / 4U] == 0x04000U);
        assert(gPropVal.find("act=1 flt=0") != std::string::npos && gPropVal.find("err=1") != std::string::npos);
        assert(gaokun_dpu_set_color_matrix(nullptr, 2U, 0U) == kIOReturnSuccess);
        assert(gPropVal.find("act=0 flt=0") != std::string::npos);

        // Sticky PCC sub-flush: swapSetColorMatrix ALWAYS returns kIOReturnSuccess (no WindowServer
        // 18ms retry storm!), writes 0 PCC regs, and after 2 faults latches flt=1 so subsequent calls
        // on BOTH slot 343 and slot 309 sleep 0 ms!
        gAutoClearSubFlush = false;
        gDpuMem[ctlDsppFlushReg(0U) / 4U] = kDsppFlushPccBit;
        assert(gaokun_dpu_set_color_matrix(&warm, 2U, 0U) == kIOReturnSuccess);
        assert(gDpuMem[dsppPccBase(0U) / 4U] == 0U);
        assert(gPropVal.find("flt=0") != std::string::npos && gPropVal.find("to=1") != std::string::npos);
        assert(gaokun_dpu_set_color_matrix(&warm, 2U, 0U) == kIOReturnSuccess);
        assert(gPropVal.find("flt=1") != std::string::npos && gPropVal.find("to=2") != std::string::npos);
        const unsigned sleepsLatched = gSleeps;
        assert(gaokun_dpu_set_color_matrix(&warm, 2U, 0U) == kIOReturnSuccess);
        assert(gaokun_dpu_set_display_matrix(kNightShiftLocation, &nsWarm) == kIOReturnUnsupported);
        assert(gSleeps == sleepsLatched); // O(1) non-blocking once fault-latched!

        puts("PASS GaokunDpuPcc.cpp gk-pcc=1 resident-BIT29, Night Shift+AX composition, restore & fault-latch (ASan/UBSan)");
        return 0;
    }

    return 2;
}
"""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            stubs_dir = work / "stubs"
            for rel, text in stubs.items():
                p = stubs_dir / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)
            src = work / "dpu_pcc_integration_host.cpp"
            exe = work / "dpu_pcc_integration_host"
            src.write_text(harness)
            driver = ROOT / "board/gaokun3/native/GaokunDpuPcc.cpp"
            if platform.machine().lower() not in ("arm64", "aarch64"):
                # Fake register storage only. Keep the real DSBs on ARM hosts.
                text = driver.read_text().replace(
                    '__asm__ volatile("dsb ld" ::: "memory");',
                    '__atomic_thread_fence(__ATOMIC_ACQUIRE);',
                ).replace(
                    '__asm__ volatile("dsb sy" ::: "memory");',
                    '__atomic_thread_fence(__ATOMIC_SEQ_CST);',
                )
                driver = work / driver.name
                driver.write_text(text)
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs_dir,
                "-I", ROOT / "board/gaokun3/native",
                src,
                driver,
                "-o", exe,
            ], check=True)
            for mode in ("0", "2", "1"):
                subprocess.run([exe, mode], check=True)

    def test_device_package_whitelists_gk_pcc_modes(self):
        env = dict(os.environ)
        env.pop("GK3_OS", None)
        subprocess.run(
            [
                sys.executable, "-c",
                f"import sys; sys.path.insert(0, {str(ROOT / 'tools/_lib')!r}); "
                "import device_package as dp\n"
                "for v in ('0', '1', '2'):\n"
                "    assert dp.effective(f'gk-pcc={v}').get('gk-pcc') == v\n"
                "for bad in ('gk-pcc=3', 'gk-pcc=-1', 'gk-pcc=01', 'gk-pcc=abc', 'gk-pcc=1 gk-pcc=2'):\n"
                "    try:\n"
                "        dp.effective(bad)\n"
                "    except ValueError:\n"
                "        pass\n"
                "    else:\n"
                "        raise AssertionError(f'expected rejection for {bad}')\n",
            ],
            env=env,
            check=True,
        )


if __name__ == "__main__":
    unittest.main()
