// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan verification for SC8280XP Phase L1 staged LLCC + A690 GBIF CX activation.
#include "../board/gaokun3/native/GaokunLlcc.h"
#include <assert.h>
#include <map>
#include <stdio.h>
#include <string.h>
#include <vector>

namespace {
using namespace gaokun::llcc;

struct WriteRec {
    uint32_t pagePa;
    uint32_t off;
    uint32_t val;
};

struct MockLlccHw {
    uint32_t hwInfo = kVersion2_1;
    uint32_t status0 = 0x804004c1u; // Live gaokun3 silicon: 8 banks
    uint32_t disCapAlloc = 0u;
    uint32_t pcbAct = 0xffffffffu;  // Live gaokun3 silicon initial value
    uint32_t wrscEn = 0u;
    uint32_t wrscCacheableEn = 0u;
    uint32_t attr0[32]{};
    uint32_t attr1[32]{};
    uint32_t status[32]{};
    uint32_t actCtrl[32]{};
    uint32_t actPollsLeft[32]{};
    bool     actTriggered[32]{};
    bool     dropAttr1Write[32]{};
    bool     hangActivate[32]{};
    // Fault-injection hooks for PR #158 review regression coverage:
    uint32_t statusReadCount[32]{};
    uint32_t dropToDeactAfterReads[32]{}; // After N status reads, report kStatusDeactivate
    uint32_t preSettlePolls[32]{};        // Countdown before transient preStatus settles
    uint32_t preSettleValue[32]{};
    uint32_t activeStatusVal[32]{};       // Custom ACTIVE status word (e.g. 0x3f0001 live bits)

    uint32_t readCount = 0u;
    uint32_t writeCount = 0u;
    uint32_t delayTotalUs = 0u;
    std::vector<WriteRec> writes;

    MockLlccHw() {
        for (unsigned i = 0; i < 32u; ++i) {
            status[i] = kStatusDeactivate; // Live gaokun3 silicon: all slices start 0x2
            activeStatusVal[i] = kStatusActivate;
        }
    }

    static bool readRo(void *cookie, uint32_t pagePa, uint32_t off, uint32_t *val) {
        auto &hw = *static_cast<MockLlccHw *>(cookie);
        assert(isAllowedLlccRoPage(pagePa));
        assert(isAllowedLlccRoOffset(pagePa, off));
        ++hw.readCount;
        if (pagePa == kPageHwInfo) {
            *val = hw.hwInfo;
            return true;
        }
        if (pagePa == kPageStatus0) {
            *val = hw.status0;
            return true;
        }
        if (pagePa == kPageAttrs) {
            if (off == (kOffDisCapAlloc & (kPageBytes - 1u))) { *val = hw.disCapAlloc; return true; }
            if (off == (kOffPcbAct & (kPageBytes - 1u))) { *val = hw.pcbAct; return true; }
            if (off == (kOffWrscEn & (kPageBytes - 1u))) { *val = hw.wrscEn; return true; }
            if (off == (kOffWrscCacheableEn & (kPageBytes - 1u))) { *val = hw.wrscCacheableEn; return true; }
            const uint32_t sid = off / 8u;
            assert(sid < 32u);
            *val = ((off & 4u) == 0u) ? hw.attr0[sid] : hw.attr1[sid];
            return true;
        }
        assert(pagePa >= kLlccBcastBasePa && off == kOffInPageStatus);
        const uint32_t sid = (pagePa - kLlccBcastBasePa) / kPageBytes;
        assert(sid < 32u);
        ++hw.statusReadCount[sid];
        if (!hw.actTriggered[sid] && hw.preSettlePolls[sid] > 0u) {
            if (hw.statusReadCount[sid] > hw.preSettlePolls[sid])
                hw.status[sid] = hw.preSettleValue[sid];
        }
        if (hw.actTriggered[sid] && !hw.hangActivate[sid] && hw.actPollsLeft[sid] > 0u) {
            --hw.actPollsLeft[sid];
            if (hw.actPollsLeft[sid] == 0u)
                hw.status[sid] = hw.activeStatusVal[sid];
        }
        if (hw.dropToDeactAfterReads[sid] > 0u &&
            hw.statusReadCount[sid] > hw.dropToDeactAfterReads[sid]) {
            hw.status[sid] = kStatusDeactivate;
        }
        *val = hw.status[sid];
        return true;
    }

    static bool writeRw(void *cookie, uint8_t mode, uint32_t pagePa, uint32_t off, uint32_t val) {
        auto &hw = *static_cast<MockLlccHw *>(cookie);
        assert(isAllowedLlccRwPage(mode, pagePa));
        assert(isAllowedLlccRwWriteOffset(mode, pagePa, off));
        ++hw.writeCount;
        hw.writes.push_back({pagePa, off, val});
        if (pagePa == kPageAttrs) {
            if (off == (kOffDisCapAlloc & (kPageBytes - 1u))) { hw.disCapAlloc = val; return true; }
            if (off == (kOffPcbAct & (kPageBytes - 1u))) { hw.pcbAct = val; return true; }
            if (off == (kOffWrscEn & (kPageBytes - 1u))) { hw.wrscEn = val; return true; }
            if (off == (kOffWrscCacheableEn & (kPageBytes - 1u))) { hw.wrscCacheableEn = val; return true; }
            const uint32_t sid = off / 8u;
            assert(sid < 32u);
            if ((off & 4u) == 0u) {
                hw.attr0[sid] = val;
            } else if (!hw.dropAttr1Write[sid]) {
                hw.attr1[sid] = val;
            }
            return true;
        }
        assert(pagePa >= kLlccBcastBasePa && off == kOffInPageActCtrl);
        const uint32_t sid = (pagePa - kLlccBcastBasePa) / kPageBytes;
        assert(sid < 32u);
        const uint32_t prev = hw.actCtrl[sid];
        hw.actCtrl[sid] = val;
        // Require falling edge of ACT_TRIG with OPCODE_ACTIVATE (0x3 -> 0x2) to activate!
        if (prev == (kActCtrlOpcodeActivate | kActCtrlTrig) && val == kActCtrlOpcodeActivate) {
            hw.actTriggered[sid] = true;
            if (!hw.hangActivate[sid] && hw.actPollsLeft[sid] == 0u)
                hw.status[sid] = hw.activeStatusVal[sid];
        }
        return true;
    }

    static void delayUs(void *cookie, uint32_t us) {
        static_cast<MockLlccHw *>(cookie)->delayTotalUs += us;
    }

    LlccIo io() { return {this, readRo, writeRw, delayUs}; }
};

struct MockGpuHw {
    std::map<uint32_t, uint32_t> regs = {
        {kRegGbifScacheCntl0, 0x0u},
        {kRegGbifScacheCntl1, 0x0u},
        {kRegUcheGbifGxConfig, 0x010200e1u},
    };
    uint32_t readCount = 0u;
    uint32_t writeCount = 0u;
    bool failRead = false;
    bool failWrite = false;
    uint32_t failReadAfter = 0u;  // If >0, reads strictly after N return -1
    uint32_t failWriteOn = 0u;    // If >0, the Nth write returns -1
    uint32_t failWriteAfter = 0u; // If >0, writes strictly after N return -1
    bool failCntl1Write = false;
    bool dropCntl1Write = false; // Returns 0 on CNTL1 write without updating register

    static int read32(void *cookie, uint32_t reg, uint32_t *val) {
        auto &hw = *static_cast<MockGpuHw *>(cookie);
        ++hw.readCount;
        if (hw.failRead || (hw.failReadAfter > 0u && hw.readCount > hw.failReadAfter))
            return -1;
        auto it = hw.regs.find(reg);
        if (it == hw.regs.end()) return -1;
        *val = it->second;
        return 0;
    }

    static int write32(void *cookie, uint32_t reg, uint32_t val) {
        auto &hw = *static_cast<MockGpuHw *>(cookie);
        assert(isAllowedGpuWriteReg(reg));
        const uint32_t attempt = hw.writeCount + 1u;
        if (hw.failWrite || (hw.failCntl1Write && reg == kRegGbifScacheCntl1) ||
            (hw.failWriteOn > 0u && attempt == hw.failWriteOn) ||
            (hw.failWriteAfter > 0u && attempt > hw.failWriteAfter))
            return -1;
        hw.writeCount = attempt;
        if (hw.dropCntl1Write && reg == kRegGbifScacheCntl1)
            return 0;
        hw.regs[reg] = val;
        return 0;
    }

    GpuIo io() { return {this, read32, write32}; }
};

void testLinuxBitEncodingsAndWhitelists() {
    // Exact sc8280xp_data[] bit encodings (llcc-qcom.c:2051-2201, num_banks=8).
    struct Expect {
        uint8_t  sid;
        uint8_t  stage;
        uint16_t capKiB;
        uint32_t attr0;
        uint32_t attr1;
        bool     retain;
        bool     wrsc;
    };
    const Expect want[kSliceCount] = {
        {1u,  1u, 6144u, 0x0fff0000u, 0x30000018u, true,  false}, // CPUSS
        {5u,  1u,  512u, 0x0fff0000u, 0x04000018u, false, false}, // CPUHWT
        {10u, 3u, 6144u, 0x0fff0000u, 0x30000018u, false, false}, // CMPT
        {11u, 2u, 1024u, 0x0fff0000u, 0x08000018u, true,  false}, // GPUHTW
        {12u, 2u, 4096u, 0x0fff0000u, 0x20000018u, true,  true},  // GPU
        {13u, 1u, 1024u, 0x0fff0000u, 0x08000018u, false, false}, // MMUHWT
        {16u, 3u, 6144u, 0x0fff0000u, 0x30000018u, true,  false}, // DISP
        {31u, 1u, 1024u, 0x0fff0000u, 0x08000018u, false, false}, // WRCACHE
    };
    for (size_t i = 0; i < kSliceCount; ++i) {
        const auto &c = kSliceConfigs[i];
        assert(c.sid == want[i].sid);
        assert(c.minStage == want[i].stage);
        assert(c.maxCapKiB == want[i].capKiB);
        assert(c.retainOnPc == want[i].retain);
        assert(c.writeScidEn == want[i].wrsc);
        assert(!c.writeScidCache);
        assert(!c.disCapAlloc);
        assert(encodeAttr0(c) == want[i].attr0);
        assert(encodeAttr1(c, 8u) == want[i].attr1);
        assert(sliceCapKiB(encodeAttr1(c, 8u), 8u) == want[i].capKiB);
    }

    // Mode sanitizer.
    assert(sanitizeMode(0u) == kModeOff);
    assert(sanitizeMode(1u) == kModeCpuMmu);
    assert(sanitizeMode(2u) == kModeGpuGbif);
    assert(sanitizeMode(3u) == kModeDispCmpt);
    assert(sanitizeMode(4u) == kModeOff);
    assert(sanitizeMode(0xffffffffu) == kModeOff);

    // Zero writes at mode=0; HW_INFO/STATUS0/EDAC/ACT_CLEAR never writable in any mode.
    for (uint8_t m = 0u; m <= 3u; ++m) {
        assert(!isAllowedLlccRwPage(m, kPageHwInfo));
        assert(!isAllowedLlccRwPage(m, kPageStatus0));
        assert(!isAllowedLlccRwPage(m, 0x09622000u)); // EDAC range
        assert(!isAllowedLlccRwPage(m, 0x09642000u)); // EDAC range
        assert(!isAllowedLlccRoPage(0x09622000u));
        assert(!isAllowedLlccRoPage(0x09642000u));
        assert(!isAllowedLlccRoPage(slicePagePa(2u)));  // VIDSC0 untracked
        assert(!isAllowedLlccRoPage(slicePagePa(30u))); // APTCM untracked
        assert(!isAllowedLlccRwWriteOffset(m, slicePagePa(kScidCpuss), 0x008u)); // ACT_CLEAR
        assert(!isAllowedLlccRwWriteOffset(m, slicePagePa(kScidCpuss), kOffInPageStatus));
        assert(!isAllowedLlccRoOffset(slicePagePa(kScidCpuss), kOffInPageActCtrl));
        assert(!isAllowedLlccRoOffset(slicePagePa(kScidCpuss), 0x008u));
    }
    assert(!isAllowedLlccRwPage(kModeOff, kPageAttrs));
    assert(!isAllowedLlccRwPage(kModeOff, slicePagePa(kScidCpuss)));

    // Strict stage isolation in RW whitelist.
    assert(isAllowedLlccRwPage(kModeCpuMmu, slicePagePa(kScidCpuss)));
    assert(isAllowedLlccRwPage(kModeCpuMmu, slicePagePa(kScidCpuHtw)));
    assert(isAllowedLlccRwPage(kModeCpuMmu, slicePagePa(kScidMmuHwt)));
    assert(isAllowedLlccRwPage(kModeCpuMmu, slicePagePa(kScidWrCache)));
    assert(!isAllowedLlccRwPage(kModeCpuMmu, slicePagePa(kScidGpuHtw)));
    assert(!isAllowedLlccRwPage(kModeCpuMmu, slicePagePa(kScidGpu)));
    assert(!isAllowedLlccRwPage(kModeCpuMmu, slicePagePa(kScidDisp)));
    assert(!isAllowedLlccRwPage(kModeCpuMmu, slicePagePa(kScidCmpt)));
    assert(!isAllowedLlccRwWriteOffset(kModeCpuMmu, kPageAttrs, sliceAttr0PageOff(kScidGpu)));
    assert(!isAllowedLlccRwWriteOffset(kModeCpuMmu, kPageAttrs, sliceAttr1PageOff(kScidDisp)));
    assert(isAllowedLlccRwPage(kModeGpuGbif, slicePagePa(kScidGpu)));
    assert(isAllowedLlccRwPage(kModeGpuGbif, slicePagePa(kScidGpuHtw)));
    assert(!isAllowedLlccRwPage(kModeGpuGbif, slicePagePa(kScidDisp)));
    assert(!isAllowedLlccRwPage(kModeGpuGbif, slicePagePa(kScidCmpt)));
    assert(isAllowedLlccRwPage(kModeDispCmpt, slicePagePa(kScidDisp)));
    assert(isAllowedLlccRwPage(kModeDispCmpt, slicePagePa(kScidCmpt)));

    // GPU write whitelist permits 0x3c01 & 0x3c02 only (never 0x0e3a UCHE GX).
    assert(isAllowedGpuWriteReg(kRegGbifScacheCntl0));
    assert(isAllowedGpuWriteReg(kRegGbifScacheCntl1));
    assert(!isAllowedGpuWriteReg(kRegUcheGbifGxConfig));
    assert(!isAllowedGpuWriteReg(0x3c00u));
    assert(!isAllowedGpuWriteReg(0x3c03u));
}

void testMode0ZeroTouch() {
    MockLlccHw llccHw;
    MockGpuHw gpuHw;
    Snapshot snap{};
    snap.mode = kModeOff;
    assert(activateLlcc(kModeOff, llccHw.io(), snap.llcc));
    assert(configureGpuGbif(kModeOff, false, gpuHw.io(), snap.gpu));
    assert(llccHw.readCount == 0u && llccHw.writeCount == 0u);
    assert(gpuHw.writeCount == 0u);

    char buf[kFormatBufBytes]{};
    assert(formatStatus(buf, sizeof(buf), snap) > 0);
    assert(strstr(buf, "mode=0 (off;") != nullptr);
}

void testStage1CpuMmuOnly() {
    MockLlccHw hw;
    // Unrelated bits (e.g. slice 6 AUDIO, slice 22 AUDHW) must never be modified.
    hw.disCapAlloc = (1u << 6);
    hw.wrscEn = (1u << 22);
    hw.actPollsLeft[kScidCpuss] = 3u; // Exercise multi-us activation poll!

    MockGpuHw gpuHw;
    Snapshot snap{};
    snap.mode = kModeCpuMmu;
    assert(activateLlcc(kModeCpuMmu, hw.io(), snap.llcc));
    assert(snap.llcc.accessible && snap.llcc.errCount == 0u);
    assert(hw.delayTotalUs >= 2u);

    const uint32_t expectAct = (1u << 1) | (1u << 5) | (1u << 13) | (1u << 31);
    assert(snap.llcc.activeMask == expectAct);
    assert(snap.llcc.postGlobals.pcbAct == (0xffffffffu & ~((1u << 5) | (1u << 13) | (1u << 31))));
    assert(snap.llcc.postGlobals.disCapAlloc == (1u << 6));
    assert(snap.llcc.postGlobals.wrscEn == (1u << 22));
    assert(snap.llcc.postGlobals.wrscCacheableEn == 0u);
    // Stage 2/3 slices remain untouched (deactivated, 0K).
    for (uint8_t s : {kScidCmpt, kScidGpuHtw, kScidGpu, kScidDisp}) {
        assert(hw.status[s] == kStatusDeactivate);
        assert(hw.attr0[s] == 0u && hw.attr1[s] == 0u);
    }

    // Stage 1 GPU GBIF is strictly read-only.
    assert(configureGpuGbif(kModeCpuMmu, false, gpuHw.io(), snap.gpu));
    assert(gpuHw.writeCount == 0u && !snap.gpu.written && snap.gpu.verifyOk);
    assert(sampleGpuPostIfpc(MockGpuHw::read32, &gpuHw, 2u, snap.ifpc));

    char buf[kFormatBufBytes]{};
    assert(formatStatus(buf, sizeof(buf), snap) > 0);
    assert(strstr(buf, "mode=1 llcc=ok(hw=0x2010000 st0=0x804004c1 banks=8") != nullptr);
    assert(strstr(buf, "act=0x80002022 err=0)") != nullptr);
    assert(strstr(buf, "s1=2->1:fff0000:30000018(6144K)") != nullptr);
    assert(strstr(buf, "s5=2->1:fff0000:4000018(512K)") != nullptr);
    assert(strstr(buf, "s12=2->2:0:0(0K)") != nullptr);
    assert(strstr(buf, "gpu=ro(pre=0x0/0x0 post=0x0/0x0 ok=0/0 uche=0x10200e1)") != nullptr);
    assert(strstr(buf, "ifpc=ok(gxOff=2 same=1 cntl0=0x0 cntl1=0x0 uche=0x10200e1)") != nullptr);
}

void testStage2GpuGbifAndBitPreservation() {
    MockLlccHw hw;
    MockGpuHw gpuHw;
    // Seed non-zero bits outside the A690 masks to prove RMW preserves [31:25] and reserved bits!
    gpuHw.regs[kRegGbifScacheCntl0] = 0x00010005u;
    gpuHw.regs[kRegGbifScacheCntl1] = 0x56000000u; // [29:25] = 0xb (GPUHTW), [31:30] = 1

    Snapshot snap{};
    snap.mode = kModeGpuGbif;
    assert(activateLlcc(kModeGpuGbif, hw.io(), snap.llcc));
    assert(snap.llcc.accessible && snap.llcc.errCount == 0u);
    const uint32_t expectAct = (1u << 1) | (1u << 5) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 31);
    assert(snap.llcc.activeMask == expectAct);
    assert(snap.llcc.postGlobals.wrscEn == (1u << 12));
    assert(snap.llcc.postGlobals.wrscCacheableEn == 0u);
    assert(hw.status[kScidDisp] == kStatusDeactivate && hw.status[kScidCmpt] == kStatusDeactivate);

    assert(configureGpuGbif(kModeGpuGbif, true, gpuHw.io(), snap.gpu));
    assert(gpuHw.writeCount == 2u && snap.gpu.written && snap.gpu.verifyOk);
    assert(gpuHw.regs[kRegGbifScacheCntl0] == 0x00013105u);
    assert(gpuHw.regs[kRegGbifScacheCntl1] == 0x56c6318cu); // [31:25] preserved bit-for-bit!
    assert(decodeCntl0(snap.gpu.postCntl0).matchesA690);
    assert(decodeCntl1(snap.gpu.postCntl1).allClientsMatchA690);
    assert(decodeCntl1(snap.gpu.postCntl1).htwBits == 11u);

    // Post-IFPC retention check (same=1).
    assert(sampleGpuPostIfpc(MockGpuHw::read32, &gpuHw, 5u, snap.ifpc));
    char buf[kFormatBufBytes]{};
    assert(formatStatus(buf, sizeof(buf), snap) > 0);
    assert(strstr(buf, "post:dis=0x0,pcb=0x7fffdfdf,wrsc=0x1000,wrscc=0x0 act=0x80003822 err=0)") != nullptr);
    assert(strstr(buf, "s11=2->1:fff0000:8000018(1024K)") != nullptr);
    assert(strstr(buf, "s12=2->1:fff0000:20000018(4096K)") != nullptr);
    assert(strstr(buf, "gpu=ok(pre=0x10005/0x56000000 post=0x13105/0x56c6318c ok=1/1 uche=0x10200e1)") != nullptr);
    assert(strstr(buf, "ifpc=ok(gxOff=5 same=1 cntl0=0x13105 cntl1=0x56c6318c uche=0x10200e1)") != nullptr);

    // Also prove post-IFPC loss detection (same=0 if GX collapse ever wiped CNTL0).
    gpuHw.regs[kRegGbifScacheCntl0] = 0u;
    assert(sampleGpuPostIfpc(MockGpuHw::read32, &gpuHw, 6u, snap.ifpc));
    assert(formatStatus(buf, sizeof(buf), snap) > 0);
    assert(strstr(buf, "ifpc=ok(gxOff=6 same=0 cntl0=0x0 ") != nullptr);
}

void testStage3DispAndCmpt() {
    MockLlccHw hw;
    MockGpuHw gpuHw;
    Snapshot snap{};
    snap.mode = kModeDispCmpt;
    assert(activateLlcc(kModeDispCmpt, hw.io(), snap.llcc));
    assert(snap.llcc.accessible && snap.llcc.errCount == 0u);
    const uint32_t expectAct =
        (1u << 1) | (1u << 5) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13) | (1u << 16) | (1u << 31);
    assert(snap.llcc.activeMask == expectAct);
    assert(snap.llcc.postGlobals.pcbAct == (0xffffffffu & ~((1u << 5) | (1u << 10) | (1u << 13) | (1u << 31))));
    assert(snap.llcc.postGlobals.wrscEn == (1u << 12));
    assert(configureGpuGbif(kModeDispCmpt, true, gpuHw.io(), snap.gpu));
    assert(sampleGpuPostIfpc(MockGpuHw::read32, &gpuHw, 1u, snap.ifpc));

    char buf[kFormatBufBytes]{};
    const int n = formatStatus(buf, sizeof(buf), snap);
    assert(n > 0 && size_t(n) < kFormatBufBytes);
    assert(strstr(buf, "act=0x80013c22 err=0)") != nullptr);
    assert(strstr(buf, "s10=2->1:fff0000:30000018(6144K)") != nullptr);
    assert(strstr(buf, "s16=2->1:fff0000:30000018(6144K)") != nullptr);
    assert(strstr(buf, "gpu=ok(pre=0x0/0x0 post=0x3100/0xc6318c ok=1/1 uche=0x10200e1)") != nullptr);
}

void testAlreadyActiveSliceUntouched() {
    MockLlccHw hw;
    // Simulate future firmware leaving CPUSS (1) active with custom 4096K config.
    hw.status[kScidCpuss] = kStatusActivate;
    hw.attr0[kScidCpuss] = 0x0fff0000u;
    hw.attr1[kScidCpuss] = 0x20000018u;

    LlccState st{};
    assert(activateLlcc(kModeCpuMmu, hw.io(), st));
    assert(st.errCount == 0u);
    assert((st.keptMask & (1u << kScidCpuss)) != 0u);
    assert((st.activeMask & (1u << kScidCpuss)) != 0u);
    // Firmware's custom ATTR1 must remain untouched and zero ACT_CTRL writes issued to slice 1!
    assert(hw.attr1[kScidCpuss] == 0x20000018u);
    for (const auto &w : hw.writes) {
        assert(w.pagePa != slicePagePa(kScidCpuss));
        if (w.pagePa == kPageAttrs) {
            assert(w.off != sliceAttr0PageOff(kScidCpuss));
            assert(w.off != sliceAttr1PageOff(kScidCpuss));
        }
    }
}

void testFailClosedPaths() {
    // 1. Bad HW_INFO -> zero writes.
    for (uint32_t badHw : {0u, 0xffffffffu, 0x01000000u, kVersion4_1}) {
        MockLlccHw hw;
        hw.hwInfo = badHw;
        LlccState st{};
        assert(!activateLlcc(kModeGpuGbif, hw.io(), st));
        assert(!st.accessible && st.failStep == FailStep::HwInfo && hw.writeCount == 0u);
    }

    // 2. Unexpected bank count -> zero writes.
    {
        MockLlccHw hw;
        hw.status0 = 0x404004c1u; // 4 banks != 8
        LlccState st{};
        assert(!activateLlcc(kModeGpuGbif, hw.io(), st));
        assert(!st.accessible && st.failStep == FailStep::Status0 && hw.writeCount == 0u);
    }

    // 3. XPU drops ATTR1 write -> fails fast before ACT_CTRL, blocks GPU GBIF writes.
    {
        MockLlccHw hw;
        hw.dropAttr1Write[kScidCpuss] = true;
        LlccState st{};
        assert(!activateLlcc(kModeGpuGbif, hw.io(), st));
        assert(st.accessible && st.errCount == 1u);
        assert(st.failStep == FailStep::Attr1Verify && st.failSid == kScidCpuss);
        assert(st.activeMask == 0u);
        assert(hw.writeCount == 1u); // Stopped immediately after first failed ATTR1 write!

        MockGpuHw gpuHw;
        GpuGbifState gs{};
        assert(!configureGpuGbif(kModeGpuGbif, false, gpuHw.io(), gs));
        assert(gs.skippedNoSlice && gpuHw.writeCount == 0u);
    }

    // 4. Activation poll timeout on GPU slice (12) -> GPU slice inactive, blocks GPU GBIF writes.
    {
        MockLlccHw hw;
        hw.hangActivate[kScidGpu] = true;
        Snapshot snap{};
        snap.mode = kModeGpuGbif;
        assert(!activateLlcc(kModeGpuGbif, hw.io(), snap.llcc));
        assert(snap.llcc.errCount == 1u);
        assert(snap.llcc.failStep == FailStep::ActTimeout && snap.llcc.failSid == kScidGpu);
        assert((snap.llcc.activeMask & (1u << kScidGpu)) == 0u);
        assert(hw.delayTotalUs == kPollMaxUs);

        MockGpuHw gpuHw;
        assert(!configureGpuGbif(kModeGpuGbif, false, gpuHw.io(), snap.gpu));
        assert(snap.gpu.skippedNoSlice && gpuHw.writeCount == 0u);

        char buf[kFormatBufBytes]{};
        assert(formatStatus(buf, sizeof(buf), snap) > 0);
        assert(strstr(buf, "llcc=err(") != nullptr);
        assert(strstr(buf, "fail(step=11 sid=12 ") != nullptr);
        assert(strstr(buf, "gpu=skip(") != nullptr);
    }
}

void testPostVerifyFinalReadbackDrop() {
    // 1. Newly activated SCID 12 confirms 0x1 during activation poll, then drops to 0x2
    //    on final Step 4 snapshot -> clear activeMask bit 12, fail PostVerify, 0 GBIF writes!
    {
        MockLlccHw hw;
        // Reads on SCID 12: #1 pre-read (0x2), #2 activation poll (0x1), #3 final post-read (0x2).
        hw.dropToDeactAfterReads[kScidGpu] = 2u;
        Snapshot snap{};
        snap.mode = kModeGpuGbif;
        assert(!activateLlcc(kModeGpuGbif, hw.io(), snap.llcc));
        assert(snap.llcc.errCount == 1u);
        assert(snap.llcc.failStep == FailStep::PostVerify && snap.llcc.failSid == kScidGpu);
        assert((snap.llcc.activeMask & (1u << kScidGpu)) == 0u);
        assert(!isSliceVerifiedActive(snap.llcc, kScidGpu));

        MockGpuHw gpuHw;
        assert(!configureGpuGbif(kModeGpuGbif, isSliceVerifiedActive(snap.llcc, kScidGpu),
                                 gpuHw.io(), snap.gpu));
        assert(snap.gpu.skippedNoSlice && gpuHw.writeCount == 0u);

        char buf[kFormatBufBytes]{};
        assert(formatStatus(buf, sizeof(buf), snap) > 0);
        assert(strstr(buf, "fail(step=13 sid=12 ") != nullptr);
        assert(strstr(buf, "gpu=skip(") != nullptr);
    }

    // 2. Firmware pre-activated SCID 12 (preStatus=0x1) drops to 0x2 at final snapshot ->
    //    same: clear activeMask bit 12, fail PostVerify, 0 GBIF writes!
    {
        MockLlccHw hw;
        hw.status[kScidGpu] = kStatusActivate;
        hw.attr0[kScidGpu] = 0x0fff0000u;
        hw.attr1[kScidGpu] = 0x20000018u;
        // Reads on pre-active SCID 12: #1 pre-read (0x1), #2 final post-read (0x2).
        hw.dropToDeactAfterReads[kScidGpu] = 1u;
        LlccState st{};
        assert(!activateLlcc(kModeGpuGbif, hw.io(), st));
        assert(st.errCount == 1u);
        assert(st.failStep == FailStep::PostVerify && st.failSid == kScidGpu);
        assert((st.activeMask & (1u << kScidGpu)) == 0u);
        assert(!isSliceVerifiedActive(st, kScidGpu));

        MockGpuHw gpuHw;
        GpuGbifState gs{};
        assert(!configureGpuGbif(kModeGpuGbif, isSliceVerifiedActive(st, kScidGpu), gpuHw.io(), gs));
        assert(gs.skippedNoSlice && gpuHw.writeCount == 0u);
    }

    // 3. Live silicon upper occupancy bits (s1=0x3f0001) remain valid ACTIVE.
    {
        MockLlccHw hw;
        hw.activeStatusVal[kScidCpuss] = 0x003f0001u;
        LlccState st{};
        assert(activateLlcc(kModeGpuGbif, hw.io(), st));
        assert(st.errCount == 0u);
        assert(isSliceVerifiedActive(st, kScidCpuss));
        assert(isSliceVerifiedActive(st, kScidGpu));
        assert(st.slices[0].postStatus == 0x003f0001u);
    }
}

void testPreStatusAmbiguousFailClosed() {
    // 1. Ambiguous preStatus (0, 3, 0xffffffff) on SCID 12 -> ZERO LLCC writes to ANY slice,
    //    ZERO GBIF writes, FailStep::PreStatus.
    for (uint32_t badPre : {0u, 3u, 0xffffffffu}) {
        MockLlccHw hw;
        hw.status[kScidGpu] = badPre;
        Snapshot snap{};
        snap.mode = kModeGpuGbif;
        assert(!activateLlcc(kModeGpuGbif, hw.io(), snap.llcc));
        assert(snap.llcc.accessible && snap.llcc.errCount == 1u);
        assert(snap.llcc.failStep == FailStep::PreStatus && snap.llcc.failSid == kScidGpu);
        assert(snap.llcc.activeMask == 0u);
        assert(hw.writeCount == 0u); // ZERO LLCC writes even to Stage 1 slices!
        if (badPre == 0xffffffffu)
            assert(hw.delayTotalUs == 0u); // Immediate fail-closed on bus fault
        else
            assert(hw.delayTotalUs == kPollMaxUs); // Bounded poll before aborting

        MockGpuHw gpuHw;
        assert(!configureGpuGbif(kModeGpuGbif, isSliceVerifiedActive(snap.llcc, kScidGpu),
                                 gpuHw.io(), snap.gpu));
        assert(snap.gpu.skippedNoSlice && gpuHw.writeCount == 0u);

        char buf[kFormatBufBytes]{};
        assert(formatStatus(buf, sizeof(buf), snap) > 0);
        assert(strstr(buf, "fail(step=14 sid=12 ") != nullptr);
    }

    // 2. Transient 0x0 and 0x3 settling to DEACTIVATED (0x2) within kPollMaxUs succeed cleanly,
    //    and PCB_ACT == 0xffffffffu (real gaokun3 hardware value) stays unaffected.
    for (uint32_t transient : {0u, 3u}) {
        MockLlccHw hw;
        hw.pcbAct = 0xffffffffu;
        hw.status[kScidGpu] = transient;
        hw.preSettlePolls[kScidGpu] = 3u;
        hw.preSettleValue[kScidGpu] = kStatusDeactivate;
        LlccState st{};
        assert(activateLlcc(kModeGpuGbif, hw.io(), st));
        assert(st.errCount == 0u && isSliceVerifiedActive(st, kScidGpu));
        assert(hw.delayTotalUs >= 2u && hw.delayTotalUs < kPollMaxUs);
    }

    // 3. Transient 0x0 settling to pre-ACTIVE (0x1) preserves the slice without writing ATTR0/1.
    {
        MockLlccHw hw;
        hw.status[kScidGpu] = 0u;
        hw.attr0[kScidGpu] = 0x12345678u;
        hw.attr1[kScidGpu] = 0x87654321u;
        hw.preSettlePolls[kScidGpu] = 2u;
        hw.preSettleValue[kScidGpu] = 0x003f0001u;
        LlccState st{};
        assert(activateLlcc(kModeGpuGbif, hw.io(), st));
        assert(st.errCount == 0u && isSliceVerifiedActive(st, kScidGpu));
        assert((st.keptMask & (1u << kScidGpu)) != 0u);
        for (const auto &w : hw.writes) {
            assert(w.pagePa != slicePagePa(kScidGpu));
            assert(!(w.pagePa == kPageAttrs &&
                     (w.off == sliceAttr0PageOff(kScidGpu) || w.off == sliceAttr1PageOff(kScidGpu))));
        }
        assert(hw.attr0[kScidGpu] == 0x12345678u && hw.attr1[kScidGpu] == 0x87654321u);
    }
}

void testGbifPartialWriteRollbackAndUnknownPost() {
    // (a) CNTL0 succeeds, CNTL1 write fails -> masked CNTL0 rollback succeeds & verified!
    {
        MockGpuHw gpuHw;
        gpuHw.regs[kRegGbifScacheCntl0] = 0x00010005u;
        gpuHw.regs[kRegGbifScacheCntl1] = 0x56000000u;
        gpuHw.failCntl1Write = true;

        Snapshot snap{};
        snap.mode = kModeGpuGbif;
        assert(!configureGpuGbif(kModeGpuGbif, true, gpuHw.io(), snap.gpu));
        assert(snap.gpu.valid && snap.gpu.ioErr && snap.gpu.written);
        assert(snap.gpu.partialWrite && snap.gpu.rollbackAttempted && snap.gpu.rollbackOk);
        assert(snap.gpu.postKnown && !snap.gpu.verifyOk);
        // Hardware CNTL0 was cleanly restored to preCntl0 (preserving reserved bits)!
        assert(gpuHw.regs[kRegGbifScacheCntl0] == 0x00010005u);
        assert(gpuHw.regs[kRegGbifScacheCntl1] == 0x56000000u);
        assert(snap.gpu.postCntl0 == 0x00010005u && snap.gpu.postCntl1 == 0x56000000u);

        char buf[kFormatBufBytes]{};
        assert(formatStatus(buf, sizeof(buf), snap) > 0);
        assert(strstr(buf, "gpu=err(pre=0x10005/0x56000000 post=0x10005/0x56000000 ok=0/0 partial=1 rb=1 uche=0x10200e1)") != nullptr);
    }

    // (b) CNTL0 succeeds, CNTL1 fails, rollback write ALSO fails, fresh readback succeeds ->
    //     truthfully reports postCntl0=0x13105, partial=1, rb=0!
    {
        MockGpuHw gpuHw;
        gpuHw.regs[kRegGbifScacheCntl0] = 0x00010005u;
        gpuHw.regs[kRegGbifScacheCntl1] = 0x56000000u;
        gpuHw.failWriteAfter = 1u; // Write #1 (CNTL0) succeeds; CNTL1 & rollback writes fail!

        Snapshot snap{};
        snap.mode = kModeGpuGbif;
        assert(!configureGpuGbif(kModeGpuGbif, true, gpuHw.io(), snap.gpu));
        assert(snap.gpu.valid && snap.gpu.ioErr && snap.gpu.written);
        assert(snap.gpu.partialWrite && snap.gpu.rollbackAttempted && !snap.gpu.rollbackOk);
        assert(snap.gpu.postKnown && !snap.gpu.verifyOk);
        assert(snap.gpu.postCntl0 == 0x00013105u && snap.gpu.postCntl1 == 0x56000000u);

        char buf[kFormatBufBytes]{};
        assert(formatStatus(buf, sizeof(buf), snap) > 0);
        assert(strstr(buf, "gpu=err(pre=0x10005/0x56000000 post=0x13105/0x56000000 ok=1/0 partial=1 rb=0 uche=0x10200e1)") != nullptr);
    }

    // (c) CNTL0 succeeds, CNTL1 fails, rollback readback fails -> post=unknown, partial=1, rb=0,
    //     and post-IFPC same=0 (never compares against stale pre)!
    {
        MockGpuHw gpuHw;
        gpuHw.failCntl1Write = true;
        gpuHw.failReadAfter = 3u; // Initial 3 pre-reads succeed; rollback reads fail!

        Snapshot snap{};
        snap.mode = kModeGpuGbif;
        assert(!configureGpuGbif(kModeGpuGbif, true, gpuHw.io(), snap.gpu));
        assert(snap.gpu.valid && snap.gpu.ioErr && snap.gpu.written);
        assert(snap.gpu.partialWrite && snap.gpu.rollbackAttempted && !snap.gpu.rollbackOk);
        assert(!snap.gpu.postKnown && !snap.gpu.verifyOk);

        gpuHw.failReadAfter = 0u;
        assert(sampleGpuPostIfpc(MockGpuHw::read32, &gpuHw, 1u, snap.ifpc));
        char buf[kFormatBufBytes]{};
        assert(formatStatus(buf, sizeof(buf), snap) > 0);
        assert(strstr(buf, "gpu=err(pre=0x0/0x0 post=unknown partial=1 rb=0 uche=0x10200e1)") != nullptr);
        assert(strstr(buf, "ifpc=ok(gxOff=1 same=0 ") != nullptr);
    }

    // (d) Both CNTL0 & CNTL1 writes succeed, post-write readback fails -> post=unknown, same=0.
    {
        MockGpuHw gpuHw;
        gpuHw.failReadAfter = 3u; // Initial 3 pre-reads succeed; post-write readback fails!

        Snapshot snap{};
        snap.mode = kModeGpuGbif;
        assert(!configureGpuGbif(kModeGpuGbif, true, gpuHw.io(), snap.gpu));
        assert(snap.gpu.valid && snap.gpu.ioErr && snap.gpu.written);
        assert(!snap.gpu.partialWrite && !snap.gpu.postKnown && !snap.gpu.verifyOk);

        gpuHw.failReadAfter = 0u;
        assert(sampleGpuPostIfpc(MockGpuHw::read32, &gpuHw, 2u, snap.ifpc));
        char buf[kFormatBufBytes]{};
        assert(formatStatus(buf, sizeof(buf), snap) > 0);
        assert(strstr(buf, "gpu=err(pre=0x0/0x0 post=unknown uche=0x10200e1)") != nullptr);
        assert(strstr(buf, "ifpc=ok(gxOff=2 same=0 ") != nullptr);
    }

    // (e) Worst-case formatted status length strictly fits inside kFormatBufBytes (1024 B).
    {
        Snapshot worst{};
        worst.mode = kModeDispCmpt;
        worst.llcc.attempted = true;
        worst.llcc.accessible = true;
        worst.llcc.hwInfo = 0xffffffffu;
        worst.llcc.status0 = 0xffffffffu;
        worst.llcc.numBanks = 8u;
        worst.llcc.preGlobals = {0xffffffffu, 0xffffffffu, true, 0xffffffffu, true, 0xffffffffu};
        worst.llcc.postGlobals = {0xffffffffu, 0xffffffffu, true, 0xffffffffu, true, 0xffffffffu};
        worst.llcc.activeMask = 0xffffffffu;
        worst.llcc.errCount = 99u;
        worst.llcc.failStep = FailStep::PreStatus;
        worst.llcc.failSid = 31u;
        worst.llcc.failReg = 0x0001f004u;
        worst.llcc.failGot = 0xffffffffu;
        worst.llcc.failWant = 0xffffffffu;
        for (size_t i = 0; i < kSliceCount; ++i) {
            worst.llcc.slices[i] = {kSliceConfigs[i].sid, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
        }
        worst.gpu = {true, true, true, false, false, true, true, true, false,
                     0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu};
        worst.ifpc = {true, false, 0xffffffffu, 0xffffffffu, 0xffffffffu, 999999u};
        char buf[kFormatBufBytes]{};
        assert(formatStatus(buf, sizeof(buf), worst) > 0);
        const int n = formatStatus(buf, sizeof(buf), worst);
        assert(n > 0 && size_t(n) < kFormatBufBytes);
    }

    // (f) Silent write drop on CNTL1 (write32 returns 0, readback mismatch ok0 && !ok1) ->
    //     partialWrite=1, masked rollback of CNTL0 verified, rb=1!
    {
        MockGpuHw gpuHw;
        gpuHw.regs[kRegGbifScacheCntl0] = 0x00010005u;
        gpuHw.regs[kRegGbifScacheCntl1] = 0x56000000u;
        gpuHw.dropCntl1Write = true;

        Snapshot snap{};
        snap.mode = kModeGpuGbif;
        assert(!configureGpuGbif(kModeGpuGbif, true, gpuHw.io(), snap.gpu));
        assert(snap.gpu.valid && !snap.gpu.ioErr && snap.gpu.written);
        assert(snap.gpu.partialWrite && snap.gpu.rollbackAttempted && snap.gpu.rollbackOk);
        assert(snap.gpu.postKnown && !snap.gpu.verifyOk);
        assert(gpuHw.regs[kRegGbifScacheCntl0] == 0x00010005u);
        assert(gpuHw.regs[kRegGbifScacheCntl1] == 0x56000000u);
        assert(snap.gpu.postCntl0 == 0x00010005u && snap.gpu.postCntl1 == 0x56000000u);
    }
}

// The transport can report a failure after committing a write, or accept
// selected fields without programming the whole requested value.
struct IncompleteGpuWrite : MockGpuHw {
    enum Fault { Posted0, Posted1, Partial1, BothPartial, OtherClient, ReadOnce } fault;
    unsigned attempts = 0u;

    static int write(void *cookie, uint32_t reg, uint32_t value) {
        auto &hw = *static_cast<IncompleteGpuWrite *>(cookie);
        const unsigned op = ++hw.attempts;
        if ((op == 1u && hw.fault == Posted0) || (op == 2u && hw.fault == Posted1)) {
            hw.regs[reg] = value;
            return -1;
        }
        if (op == 2u && hw.fault == OtherClient) {
            hw.regs[kRegGbifScacheCntl0] |= 1u << 30;
            return 0;
        }
        if (op == 1u && hw.fault == BothPartial) value &= ~kCntl0Mask | 0xfffu;
        if (op == 2u && (hw.fault == Partial1 || hw.fault == BothPartial))
            value &= ~kCntl1Mask | 0x3ffu;
        return MockGpuHw::write32(&hw, reg, value);
    }

    static int read(void *cookie, uint32_t reg, uint32_t *value) {
        auto &hw = *static_cast<IncompleteGpuWrite *>(cookie);
        if (hw.fault == ReadOnce && hw.readCount == 3u) {
            ++hw.readCount;
            return -1;
        }
        return MockGpuHw::read32(&hw, reg, value);
    }
};

void testGbifIncompleteWrites() {
    using F = IncompleteGpuWrite;
    for (auto fault : {F::Posted0, F::Posted1, F::Partial1, F::BothPartial, F::OtherClient, F::ReadOnce}) {
        F hw;
        hw.fault = fault;
        hw.regs[kRegGbifScacheCntl0] = 0x405u;
        hw.regs[kRegGbifScacheCntl1] = 0x56001234u;
        GpuGbifState result{};
        assert(!configureGpuGbif(kModeGpuGbif, true, {&hw, F::read, F::write}, result));
        assert(!result.verifyOk && result.written && result.partialWrite);
        assert(result.rollbackAttempted && result.rollbackOk && result.postKnown);
        assert(result.postCntl0 == (fault == F::OtherClient ? 0x40000405u : 0x405u));
        assert(result.postCntl1 == 0x56001234u);
        assert(hw.regs[kRegGbifScacheCntl0] == result.postCntl0);
        assert(hw.regs[kRegGbifScacheCntl1] == result.postCntl1);
        if (fault == F::Posted0) assert(hw.attempts == 2u);
    }
}


} // namespace

int main() {
    testLinuxBitEncodingsAndWhitelists();
    testMode0ZeroTouch();
    testStage1CpuMmuOnly();
    testStage2GpuGbifAndBitPreservation();
    testStage3DispAndCmpt();
    testAlreadyActiveSliceUntouched();
    testFailClosedPaths();
    testPostVerifyFinalReadbackDrop();
    testPreStatusAmbiguousFailClosed();
    testGbifPartialWriteRollbackAndUnknownPost();
    testGbifIncompleteWrites();
    printf("PASS gaokun_llcc_host\n");
    return 0;
}
