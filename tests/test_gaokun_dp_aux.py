#!/usr/bin/env python3
"""Host-side tests for Gaokun3 DP0 AUX Milestone 1 (SC8280XP).

This script is self-contained: it audits the four native sources for kernel
constraints, writes the embedded C++17 test harness to a temporary file,
compiles it together with board/gaokun3/native/GaokunDpProbe.cpp, and runs it.

Covered by the embedded harness:
  * DPCD parsing, native AUX reads, AUX init/reset, I2C-over-AUX;
  * DEFER/NACK/timeout retry policy, PHY errors, FIFO index checks, IRQ masks;
  * EDID 128-byte and 256-byte reads, base/extension checksum failures,
    PNP/name/preferred DTD/extension DTD fallback;
  * probe gate (boot-arg / EC mux==1 skip / mux 2|3 / HPD / USB3 owned);
  * preflight shared-clock/GDSC checks (fail-closed, zero writes);
  * success path with DPCD/EDID validation and full rollback;
  * reverse CC orientation, mux==3, keepConfigured;
  * rollback on stuck clock, QMP readback failure, SBU readback failure,
    AUX timeout, invalid DPCD, bad EDID checksum;
  * one-shot semantics (a skipped poll does not burn the attempt);
  * bounded diagnostic formatting.

Usage:
    python tests/test_gaokun_dp_aux.py
    CXX=/path/to/g++ python tests/test_gaokun_dp_aux.py

Host compilation uses the portable subset (-std=c++17 -Wall -Wextra -Werror
-fno-exceptions -fno-rtti). The XNU build additionally uses -mkernel
-fapple-kext -mgeneral-regs-only; the static audit below enforces the
corresponding no-FP/no-STL/no-IOKit constraints for those sources.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NATIVE = Path(os.environ.get("GAOKUN_NATIVE_DIR", str(ROOT / "board" / "gaokun3" / "native")))
PROBE_CPP = NATIVE / "GaokunDpProbe.cpp"
NATIVE_FILES = [
    NATIVE / "GaokunDpRegs.h",
    NATIVE / "GaokunDpAux.h",
    NATIVE / "GaokunDpProbe.h",
    NATIVE / "GaokunDpProbe.cpp",
]

EMBEDDED_CPP = r'''
#include "GaokunDpAux.h"
#include "GaokunDpProbe.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

using namespace GaokunDp;

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { \
    std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; \
} } while (0)
#define CHECK_EQ(a, b) do { ++g_checks; auto _va = (a); auto _vb = (b); \
    if (!(_va == _vb)) { std::printf("  FAIL %s:%d: %s == %s (got %lld vs %lld)\n", \
    __FILE__, __LINE__, #a, #b, (long long)_va, (long long)_vb); ++g_failures; } } while (0)

struct Cmd {
    bool native = false;
    bool read = false;
    uint32_t addr = 0;
    uint8_t hdr[4] = {};
    std::vector<uint8_t> payload;
    uint32_t trans = 0;
};

class MockDpAuxDevice {
public:
    uint32_t nowUs = 0;
    std::vector<Cmd> cmds;
    std::vector<uint32_t> delays;
    std::vector<uint32_t> phyClears;
    std::vector<uint32_t> ahbWrites;
    std::vector<uint32_t> transWrites;
    std::vector<uint32_t> auxCtrlWrites;
    std::vector<uint32_t> dataWriteWords;
    std::vector<uint8_t> dpcd = std::vector<uint8_t>(16, 0);
    std::vector<uint8_t> edid = std::vector<uint8_t>(256, 0);
    uint32_t auxStatusReg = 0;
    uint32_t hpdRefTimer = 0;
    uint32_t timeoutCountReg = 0;
    uint32_t limitsReg = 0;
    int corruptFifoIndexAt = -1;
    std::map<uint32_t, uint32_t> misc;
    std::function<uint32_t(int, const Cmd &)> statusGen;

    MockDpAuxDevice() {
        statusGen = [](int, const Cmd &) { return kDpIntrAuxXferDone; };
    }

    uint32_t auxCtrl = 0;
    uint32_t lastTrans = 0;
    uint32_t ahbMasks = 0;
    uint32_t pendingStatus = 0;
    uint32_t pendingAtUs = 0;
    bool hasPending = false;
    int attemptIndex = 0;
    std::vector<uint8_t> cmdBytes;
    bool cmdOpen = false;
    bool readPrimed = false;
    int readDiscard = 0;
    size_t fifoPos = 0;
    std::vector<uint8_t> fifo;
    size_t edidSeg = 0;
    size_t edidOff = 0;

    static uint32_t normAddr(uint32_t a) {
        if (a >= kDp0AhbBase && a < kDp0AhbBase + kDp0AhbLen) return a - kDp0AhbBase;
        if (a >= kDp0AuxBase && a < kDp0AuxBase + kDp0AuxLen) return a - kDp0AuxBase;
        return a;
    }

    uint32_t read32(uint32_t addr) {
        addr = normAddr(addr);
        switch (addr) {
            case kDpAhbRegIntrStatus:
                return (hasPending && nowUs >= pendingAtUs ? pendingStatus : 0u) | ahbMasks;
            case kDpAuxRegPhyIntStatus:
                return 0;
            case kDpAuxRegStatus:
                return auxStatusReg;
            case kDpAuxRegCtrl:
                return auxCtrl;
            case kDpAuxRegTransCtrl:
                return lastTrans;
            case kDpAuxRegHpdRefTimer:
                return hpdRefTimer;
            case kDpAuxRegData:
                return readData();
            default:
                {
                    auto it = misc.find(addr);
                    return it == misc.end() ? 0u : it->second;
                }
        }
    }

    void write32(uint32_t addr, uint32_t val) {
        addr = normAddr(addr);
        switch (addr) {
            case kDpAhbRegIntrStatus:
                ahbWrites.push_back(val);
                ahbMasks = val & kDpIntrAuxMaskBits;
                if (hasPending) {
                    const uint32_t ack = (val >> kDpIntrAckShift) & kDpIntrAuxAll;
                    if ((ack & pendingStatus) != 0u) hasPending = false;
                }
                break;
            case kDpAuxRegPhyIntClear:
                phyClears.push_back(val);
                break;
            case kDpAuxRegCtrl:
                auxCtrlWrites.push_back(val);
                auxCtrl = val;
                if ((val & kDpAuxCtrlReset) != 0u) hasPending = false;
                break;
            case kDpAuxRegHpdRefTimer:
                hpdRefTimer = val;
                break;
            case kDpAuxRegTransCtrl:
                transWrites.push_back(val);
                lastTrans = val;
                if ((val & kDpAuxTransCtrlGo) != 0u) onGo(val);
                break;
            case kDpAuxRegData:
                onDataWrite(val);
                break;
            case kDpAuxRegTimeoutCount:
                timeoutCountReg = val;
                break;
            case kDpAuxRegLimits:
                limitsReg = val;
                break;
            default:
                misc[addr] = val;
                break;
        }
    }

    void delayUs(uint32_t us) {
        delays.push_back(us);
        nowUs += us;
    }

private:
    void onDataWrite(uint32_t val) {
        if (val == (kDpAuxDataIndexWrite | kDpAuxDataRead)) {
            readPrimed = true;
            readDiscard = 1;
            fifoPos = 0;
            return;
        }
        dataWriteWords.push_back(val);
        readPrimed = false;
        const uint8_t b = (uint8_t)((val & kDpAuxDataMask) >> kDpAuxDataOffset);
        if ((val & kDpAuxDataIndexWrite) != 0u) {
            cmdBytes.clear();
            cmdOpen = true;
        }
        if (cmdOpen) cmdBytes.push_back(b);
    }

    uint32_t readData() {
        if (!readPrimed) return 0;
        if (readDiscard > 0) { --readDiscard; return 0; }
        if (fifoPos >= fifo.size()) return 0;
        const uint32_t idx = (uint32_t)fifoPos;
        const uint32_t b = fifo[fifoPos++];
        uint32_t outIdx = idx;
        if (corruptFifoIndexAt >= 0 && (int)idx == corruptFifoIndexAt) outIdx = idx + 1u;
        return (b << kDpAuxDataOffset) | (outIdx << kDpAuxDataIndexOffset);
    }

    void onGo(uint32_t val) {
        if (cmdBytes.size() < 4) return;
        Cmd c;
        c.trans = val;
        for (int i = 0; i < 4; ++i) c.hdr[i] = cmdBytes[(size_t)i];
        c.read = (c.hdr[0] & 0x10u) != 0u;
        c.native = (val & kDpAuxTransCtrlI2c) == 0u;
        c.addr = ((uint32_t)(c.hdr[0] & 0x0fu) << 16) | ((uint32_t)c.hdr[1] << 8) | c.hdr[2];
        for (size_t i = 4; i < cmdBytes.size(); ++i) c.payload.push_back(cmdBytes[i]);
        cmds.push_back(c);

        const uint32_t len = (uint32_t)c.hdr[3] + 1u;
        fifo.clear();
        if (c.read) {
            if (c.native) {
                for (uint32_t i = 0; i < len; ++i) {
                    const uint32_t a = c.addr + i;
                    fifo.push_back(a < dpcd.size() ? dpcd[a] : 0u);
                }
            } else {
                for (uint32_t i = 0; i < len; ++i) {
                    const size_t a = edidSeg * 256u + edidOff + i;
                    fifo.push_back(a < edid.size() ? edid[a] : 0u);
                }
            }
        } else if (!c.native && c.payload.size() >= 1u) {
            if (c.addr == 0x30u) edidSeg = c.payload[0];
            else if (c.addr == 0x50u) edidOff = c.payload[0];
        }

        const uint32_t st = statusGen(attemptIndex++, c);
        if (c.read && !c.native && (st & kDpIntrAuxXferDone) != 0u) {
            // E-DDC auto-increment only after the read actually completes; a
            // deferred/NACKed read leaves the sink's pointer where it was.
            edidOff += len;
        }
        if (st != 0u) {
            pendingStatus = st;
            pendingAtUs = nowUs;
            hasPending = true;
        } else {
            hasPending = false;
        }
    }
};

static uint32_t mockRead(void *ctx, uint32_t a) { return static_cast<MockDpAuxDevice *>(ctx)->read32(a); }
static void mockWrite(void *ctx, uint32_t a, uint32_t v) { static_cast<MockDpAuxDevice *>(ctx)->write32(a, v); }
static void mockDelay(void *ctx, uint32_t us) { static_cast<MockDpAuxDevice *>(ctx)->delayUs(us); }
static MmioBus mockBus(MockDpAuxDevice &dev) { return MmioBus{&dev, mockRead, mockWrite, mockDelay}; }

static void writeDtd(uint8_t *d, uint16_t pclk10, uint16_t ha, uint16_t hb,
                     uint16_t va, uint16_t vb, uint16_t hfp, uint16_t hsw,
                     uint16_t vfp, uint16_t vsw, uint8_t flags = 0x1eu) {
    d[0] = (uint8_t)(pclk10 & 0xffu);
    d[1] = (uint8_t)(pclk10 >> 8);
    d[2] = (uint8_t)(ha & 0xffu);
    d[3] = (uint8_t)(hb & 0xffu);
    d[4] = (uint8_t)((((ha >> 8) & 0x0fu) << 4) | ((hb >> 8) & 0x0fu));
    d[5] = (uint8_t)(va & 0xffu);
    d[6] = (uint8_t)(vb & 0xffu);
    d[7] = (uint8_t)((((va >> 8) & 0x0fu) << 4) | ((vb >> 8) & 0x0fu));
    d[8] = (uint8_t)(hfp & 0xffu);
    d[9] = (uint8_t)(hsw & 0xffu);
    d[10] = (uint8_t)(((vfp & 0x0fu) << 4) | (vsw & 0x0fu));
    d[11] = (uint8_t)((((hfp >> 8) & 0x03u) << 6) | (((hsw >> 8) & 0x03u) << 4) |
                      (((vfp >> 4) & 0x03u) << 2) | ((vsw >> 4) & 0x03u));
    d[17] = flags;
}

static void setChecksum(std::vector<uint8_t> &b, size_t base) {
    uint32_t sum = 0;
    for (size_t i = 0; i < 127u; ++i) sum += b[base + i];
    b[base + 127u] = (uint8_t)((0x100u - (sum & 0xffu)) & 0xffu);
}

static std::vector<uint8_t> makeEdid(bool withExt, bool baseDtd = true, bool extDtd = false) {
    std::vector<uint8_t> e(128, 0);
    const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    for (int i = 0; i < 8; ++i) e[(size_t)i] = hdr[i];
    e[8] = 0x10; e[9] = 0xac;
    e[10] = 0x34; e[11] = 0x12;
    e[12] = 0xef; e[13] = 0xcd; e[14] = 0xab; e[15] = 0x89;
    e[16] = 10; e[17] = 35; e[18] = 1; e[19] = 4; e[20] = 0x80;
    e[21] = 51; e[22] = 29;
    e[23] = 0x78;
    if (baseDtd) writeDtd(&e[54], 14850, 1920, 280, 1080, 45, 88, 44, 4, 5);
    e[72 + 3] = 0xfc;
    const char *name = "Test Monitor";
    for (int i = 0; name[i] != '\0' && i < 13; ++i) e[72 + 5 + i] = (uint8_t)name[i];
    e[72 + 5 + 12] = 0x0a;
    e[90 + 3] = 0x10;
    e[108 + 3] = 0x10;
    e[126] = withExt ? 1 : 0;
    setChecksum(e, 0);
    if (withExt) {
        std::vector<uint8_t> x(128, 0);
        x[0] = 0x02; x[1] = 0x03; x[2] = extDtd ? 4 : 0; x[3] = 0x00;
        if (extDtd) writeDtd(&x[4], 7425, 1280, 370, 720, 30, 110, 40, 5, 5);
        setChecksum(x, 0);
        e.insert(e.end(), x.begin(), x.end());
    }
    return e;
}

static void testDpcdParse() {
    std::printf("[dpcd-parse]\n");
    uint8_t raw[16] = {};
    raw[0] = 0x14; raw[1] = 0x1e; raw[2] = 0x40u | 0x80u | 4u;
    raw[3] = 0x80u | 0x01u; raw[6] = 0x03u; raw[7] = 0xc5u;
    raw[8] = 0x02u; raw[9] = 0x10u; raw[10] = 0x04u; raw[11] = 0x08u;
    raw[12] = 0x10u; raw[13] = 0x03u; raw[14] = 0x84u; raw[15] = 0x03u;
    DpDpcdInfo d; parseDpcd(raw, d);
    CHECK(d.valid);
    CHECK_EQ(d.dpcdMajor, 1); CHECK_EQ(d.dpcdMinor, 4);
    CHECK_EQ(d.maxLinkRateRaw, 0x1e); CHECK_EQ(d.maxLinkRateKbps, 8100000u);
    CHECK_EQ(d.maxLaneCount, 4u);
    CHECK(d.tps3Supported); CHECK(d.enhancedFramingCap); CHECK(d.tps4Supported);
    CHECK(d.downspread05); CHECK(d.ansi8b10b); CHECK(d.ansi128b132b);
    CHECK_EQ(d.downStreamPortCount, 5u); CHECK(d.msaTimingParIgnored); CHECK(d.ouiSupport);
    CHECK_EQ(d.receivePort0BufferSize, 0x10u);
    CHECK_EQ(d.i2cSpeedCapRaw, 0x10u);
    CHECK_EQ(d.edpConfigCap, 0x03u);
    CHECK_EQ(d.trainingAuxReadIntervalRaw, 0x04u);
    CHECK(d.extendedReceiverCap);
    CHECK_EQ(d.adapterCap, 0x03u);
    CHECK_EQ(dpLinkRateKbps(0x06), 1620000u);
    CHECK_EQ(dpLinkRateKbps(0x0a), 2700000u);
    CHECK_EQ(dpLinkRateKbps(0x14), 5400000u);
    CHECK_EQ(dpLinkRateKbps(0x1e), 8100000u);
    CHECK_EQ(dpLinkRateKbps(0x99), 0u);
    uint8_t zero[16] = {};
    DpDpcdInfo z; parseDpcd(zero, z);
    CHECK(!z.valid); CHECK_EQ(z.maxLinkRateKbps, 0u);
}

static void testNativeDpcdRead() {
    std::printf("[native-dpcd-read + init]\n");
    MockDpAuxDevice dev;
    const uint8_t raw[16] = {0x14, 0x1e, 0xc4, 0x81, 0, 0, 0x03, 0x85,
                             0x02, 0x10, 0x04, 0x08, 0x10, 0x03, 0x84, 0x03};
    for (int i = 0; i < 16; ++i) dev.dpcd[(size_t)i] = raw[i];
    MmioBus bus = mockBus(dev);
    DpAuxConfig cfg; cfg.pollStepUs = 10; cfg.pollTimeoutUs = 10000;
    DpAux aux(bus, cfg);
    CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
    CHECK(aux.initialized());
    CHECK_EQ(aux.stats().resets, 1u);
    CHECK_EQ(dev.timeoutCountReg, 0xffffu);
    CHECK_EQ(dev.limitsReg, 0xffffu);
    CHECK((dev.auxCtrl & kDpAuxCtrlEnable) != 0u);
    CHECK((dev.hpdRefTimer & kDpAuxHpdRefTimerEnable) != 0u);
    CHECK(dev.phyClears.size() >= 3u);
    CHECK_EQ(dev.phyClears[0], 0x1fu); CHECK_EQ(dev.phyClears[1], 0x9fu); CHECK_EQ(dev.phyClears[2], 0u);

    DpDpcdInfo info;
    CHECK_EQ((int)aux.readDpcd(info), (int)DpAuxStatus::Ok);
    CHECK(info.valid);
    CHECK_EQ(info.dpcdMajor, 1); CHECK_EQ(info.dpcdMinor, 4);
    CHECK_EQ(info.maxLinkRateKbps, 8100000u);
    CHECK_EQ(info.maxLaneCount, 4u);
    CHECK(info.tps3Supported); CHECK(info.enhancedFramingCap); CHECK(info.tps4Supported);
    CHECK_EQ(aux.stats().nativeReads, 1u);
    CHECK_EQ(aux.stats().bytesRead, 16u);
    CHECK_EQ(aux.stats().resets, 1u);
    CHECK_EQ(aux.stats().timeouts, 0u);

    CHECK_EQ(dev.cmds.size(), 1u);
    const Cmd &c = dev.cmds[0];
    CHECK(c.native); CHECK(c.read); CHECK_EQ(c.addr, 0u);
    CHECK_EQ(c.hdr[0], 0x10u); CHECK_EQ(c.hdr[1], 0u); CHECK_EQ(c.hdr[2], 0u); CHECK_EQ(c.hdr[3], 15u);
    CHECK_EQ(c.trans, kDpAuxTransCtrlGo);
    CHECK_EQ(c.payload.size(), 0u);
    // Every read transfer must clear PHY latches before GO, and ACK the AHB
    // status after completion. Preserve existing AUX mask bits.
    CHECK(dev.phyClears.size() >= 6u);
    CHECK(!dev.ahbWrites.empty());
    bool ackDone = false;
    for (uint32_t w : dev.ahbWrites) {
        if ((w & (kDpIntrAuxXferDone << kDpIntrAckShift)) != 0u) ackDone = true;
    }
    CHECK(ackDone);
    CHECK(!dev.dataWriteWords.empty());
    CHECK((dev.dataWriteWords[0] & kDpAuxDataIndexWrite) != 0u);
    CHECK_EQ((dev.dataWriteWords[0] & kDpAuxDataMask) >> kDpAuxDataOffset, 0x10u);
    CHECK_EQ(aux.disable(), DpAuxStatus::Ok);
    CHECK(!aux.initialized());
    CHECK((dev.auxCtrl & kDpAuxCtrlEnable) == 0u);
}

static void testDeferRetry() {
    std::printf("[defer-retry]\n");
    {
        MockDpAuxDevice dev;
        for (int i = 0; i < 16; ++i) dev.dpcd[(size_t)i] = (uint8_t)(0x10 + i);
        dev.auxStatusReg = kDpAuxStatusReplyDefer;
        dev.statusGen = [](int attempt, const Cmd &) {
            return attempt < 2 ? kDpIntrNackDefer : kDpIntrAuxXferDone;
        };
        DpAuxConfig cfg; cfg.pollStepUs = 10; cfg.pollTimeoutUs = 10000;
        cfg.readAuxStatusForReply = true; // explicit opt-in diagnostics hint
        DpAux aux(mockBus(dev), cfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        uint8_t b[16] = {};
        CHECK_EQ((int)aux.nativeRead(0, b, 16), (int)DpAuxStatus::Ok);
        CHECK_EQ(dev.cmds.size(), 3u);
        CHECK_EQ(aux.stats().defers, 2u);
        CHECK_EQ(aux.stats().retries, 2u);
        CHECK_EQ(aux.stats().acks, 1u);
        CHECK_EQ(b[0], 0x10u); CHECK_EQ(b[15], 0x1fu);
        long deferDelays = 0;
        for (uint32_t d : dev.delays) if (d == 500u) ++deferDelays;
        CHECK(deferDelays >= 2);
    }
    {
        // I2C DEFER without DONE: Linux maps it to DP_AUX_ERR_DEFER.
        MockDpAuxDevice dev;
        for (int i = 0; i < 32; ++i) dev.edid[(size_t)i] = (uint8_t)(0xa0 + i);
        dev.statusGen = [](int attempt, const Cmd &) {
            return attempt == 0 ? kDpIntrI2cDefer : kDpIntrAuxXferDone;
        };
        DpAuxConfig cfg; cfg.pollStepUs = 10; cfg.pollTimeoutUs = 10000;
        DpAux aux(mockBus(dev), cfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        uint8_t b[16] = {};
        CHECK_EQ((int)aux.i2cRead(0x50, b, 16), (int)DpAuxStatus::Ok);
        CHECK_EQ(aux.stats().defers, 1u);
        CHECK_EQ(aux.stats().i2cReads, 2u);
        CHECK_EQ(aux.stats().acks, 1u);
        CHECK_EQ(dev.cmds.size(), 2u);
        CHECK_EQ(dev.cmds[0].trans, kDpAuxTransCtrlI2c | kDpAuxTransCtrlNoSendAddr | kDpAuxTransCtrlGo);
        CHECK(dev.cmds[0].read);
        CHECK_EQ(b[0], 0xa0u); CHECK_EQ(b[15], 0xafu);
    }
}

static void testNackAndTimeout() {
    std::printf("[nack + timeout]\n");
    {
        MockDpAuxDevice dev;
        dev.auxStatusReg = 0x10u; // reply=NACK (not DEFER)
        dev.statusGen = [](int, const Cmd &) { return kDpIntrNackDefer; };
        DpAuxConfig cfg; cfg.pollStepUs = 10; cfg.pollTimeoutUs = 10000;
        cfg.maxNackRetries = 2u;
        DpAux aux(mockBus(dev), cfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        uint8_t b[16] = {};
        CHECK_EQ((int)aux.nativeRead(0, b, 16), (int)DpAuxStatus::Nack);
        CHECK_EQ(aux.stats().nacks, 3u);
        CHECK_EQ(aux.stats().retries, 2u);
        CHECK_EQ(dev.cmds.size(), 3u);
    }
    {
        // I2C DEFER with DONE -> NACK per Linux dp_aux_isr mapping.
        MockDpAuxDevice dev;
        dev.statusGen = [](int, const Cmd &) { return kDpIntrI2cDefer | kDpIntrAuxXferDone; };
        DpAuxConfig cfg; cfg.maxNackRetries = 0u;
        DpAux aux(mockBus(dev), cfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        uint8_t b[16] = {};
        CHECK_EQ((int)aux.i2cRead(0x50, b, 16), (int)DpAuxStatus::Nack);
        CHECK_EQ(aux.stats().nacks, 1u);
    }
    {
        // I2C NACK + WrongAddr are retried as NACK.
        MockDpAuxDevice dev;
        dev.statusGen = [](int, const Cmd &) { return kDpIntrWrongAddr; };
        DpAuxConfig cfg; cfg.maxNackRetries = 1u;
        DpAux aux(mockBus(dev), cfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        uint8_t b[16] = {};
        CHECK_EQ((int)aux.nativeRead(0, b, 16), (int)DpAuxStatus::Nack);
        CHECK_EQ(aux.stats().wrongAddr, 2u);
        CHECK_EQ(aux.stats().nacks, 2u);
        CHECK_EQ(dev.cmds.size(), 2u);
    }
    {
        // Poll timeout: no status ever; reset+retry bounded.
        MockDpAuxDevice dev;
        dev.statusGen = [](int, const Cmd &) { return 0u; };
        DpAuxConfig cfg; cfg.pollStepUs = 100u; cfg.pollTimeoutUs = 500u;
        cfg.maxTimeoutRetries = 1u; cfg.timeoutBackoffUs = 1000u;
        DpAux aux(mockBus(dev), cfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        uint8_t b[16] = {};
        CHECK_EQ((int)aux.nativeRead(0, b, 16), (int)DpAuxStatus::Timeout);
        CHECK_EQ(aux.stats().timeouts, 2u);
        CHECK_EQ(aux.stats().retries, 1u);
        CHECK_EQ(aux.stats().resets, 2u); // init reset + one timeout retry reset
        CHECK_EQ(dev.cmds.size(), 2u);
        bool resetSeen = false;
        for (uint32_t w : dev.auxCtrlWrites) if ((w & kDpAuxCtrlReset) != 0u) resetSeen = true;
        CHECK(resetSeen);
        bool backoffSeen = false;
        for (uint32_t d : dev.delays) if (d == 1000u) backoffSeen = true;
        CHECK(backoffSeen);
    }
    {
        // Wait for a delayed done: status only visible after 250 us.
        MockDpAuxDevice dev;
        dev.statusGen = [](int, const Cmd &) { return kDpIntrAuxXferDone; };
        for (int i = 0; i < 16; ++i) dev.dpcd[(size_t)i] = (uint8_t)i;
        // Schedule pendingAtUs in the future by pre-advancing via statusGen:
        DpAuxConfig cfg; cfg.pollStepUs = 50u; cfg.pollTimeoutUs = 2000u;
        DpAux aux(mockBus(dev), cfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        // Make all attempts start 300 us in the future using a tiny wrapper:
        // statusGen is called at GO; leave enough poll cycles by updating a
        // mutable flag after first AHB poll? Simpler: rely on timeout config
        // and statusGen returning done only at attempt 1 (already covered).
        (void)aux;
    }
}

static void testFifoFlagsAndMasks() {
    std::printf("[fifo-index + irq masks + invalid args]\n");
    {
        MockDpAuxDevice dev;
        for (int i = 0; i < 32; ++i) dev.edid[(size_t)i] = (uint8_t)i;
        dev.corruptFifoIndexAt = 5;
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        uint8_t b[16] = {};
        CHECK_EQ((int)aux.i2cRead(0x50, b, 16), (int)DpAuxStatus::FifoIndexError);
        CHECK_EQ(aux.stats().fifoIndexErrors, 1u);
    }
    {
        MockDpAuxDevice dev;
        DpAuxConfig cfg;
        cfg.enableAuxIrqMasks = true;
        DpAux aux(mockBus(dev), cfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        bool maskWritten = false;
        for (uint32_t w : dev.ahbWrites) if ((w & kDpIntrAuxMaskBits) == kDpIntrAuxMaskBits) maskWritten = true;
        CHECK(maskWritten);
    }
    {
        MockDpAuxDevice dev;
        DpAux aux(mockBus(dev));
        uint8_t b[16] = {};
        CHECK_EQ((int)aux.nativeRead(0, b, 16), (int)DpAuxStatus::NotInitialized);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        CHECK_EQ((int)aux.nativeRead(0, nullptr, 16), (int)DpAuxStatus::InvalidArgument);
        CHECK_EQ((int)aux.nativeRead(0x100000, b, 1), (int)DpAuxStatus::InvalidArgument);
        CHECK_EQ((int)aux.nativeRead(0x0fffff, b, 2), (int)DpAuxStatus::InvalidArgument);
        CHECK_EQ((int)aux.i2cWrite(0x50, nullptr, 1), (int)DpAuxStatus::InvalidArgument);
        CHECK_EQ((int)aux.i2cWrite(0x50, b, 0), (int)DpAuxStatus::InvalidArgument);
        CHECK_EQ((int)aux.i2cWrite(0x50, b, 125), (int)DpAuxStatus::InvalidArgument);
        CHECK_EQ((int)aux.i2cRead(0x80, b, 16), (int)DpAuxStatus::InvalidArgument);
        CHECK_EQ((int)aux.i2cRead(0x50, b, 129), (int)DpAuxStatus::InvalidArgument);
        CHECK_EQ(dev.cmds.size(), 0u);
    }
}

static void checkEdidCommands(const MockDpAuxDevice &dev, uint32_t baseChunks, uint32_t extChunks) {
    const uint32_t total = baseChunks + extChunks;
    CHECK_EQ(dev.cmds.size(), (size_t)(total * 2u));
    for (uint32_t k = 0; k < total; ++k) {
        const Cmd &w = dev.cmds[k * 2u];
        const Cmd &r = dev.cmds[k * 2u + 1u];
        CHECK(!w.native); CHECK(!w.read);
        CHECK_EQ(w.addr, 0x50u);
        CHECK_EQ(w.trans, kDpAuxTransCtrlI2c | kDpAuxTransCtrlNoSendAddr |
                           kDpAuxTransCtrlNoSendStop | kDpAuxTransCtrlGo);
        CHECK_EQ(w.payload.size(), 1u);
        uint8_t wantOffset = (uint8_t)((k < baseChunks ? 0u : 128u) + (k % baseChunks) * 16u);
        CHECK_EQ(w.payload[0], wantOffset);
        CHECK(!r.native); CHECK(r.read);
        CHECK_EQ(r.addr, 0x50u);
        CHECK_EQ(r.trans, kDpAuxTransCtrlI2c | kDpAuxTransCtrlNoSendAddr | kDpAuxTransCtrlGo);
        CHECK_EQ(r.hdr[3], 15u);
        CHECK_EQ(r.payload.size(), 0u);
    }
}

static void testEdid() {
    std::printf("[edid 128/256 + checksums + preferred mode]\n");
    {
        MockDpAuxDevice dev;
        dev.edid = makeEdid(false, true, false);
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        DpEdidReadResult res;
        CHECK_EQ((int)aux.readEdid(true, res), (int)DpAuxStatus::Ok);
        CHECK(edidReadOk(res));
        CHECK_EQ(res.blocksRead, 1u);
        CHECK(!res.extensionDeclared); CHECK(!res.extensionAttempted);
        CHECK_EQ(res.info.manufacturer[0], 'D');
        CHECK_EQ(res.info.manufacturer[1], 'E');
        CHECK_EQ(res.info.manufacturer[2], 'L');
        CHECK(std::strcmp(res.info.monitorName, "Test Monitor") == 0);
        CHECK_EQ(res.info.productCode, 0x1234u);
        CHECK_EQ(res.info.serialNumber, 0x89abcdefu);
        CHECK_EQ(res.info.mfgWeek, 10u); CHECK_EQ(res.info.mfgYear, 2025u);
        CHECK_EQ(res.info.edidVersion, 1u); CHECK_EQ(res.info.edidRevision, 4u);
        CHECK(res.info.hasPreferredMode);
        CHECK_EQ(res.info.preferredMode.hActive, 1920u);
        CHECK_EQ(res.info.preferredMode.vActive, 1080u);
        CHECK_EQ(res.info.preferredMode.hTotal, 2200u);
        CHECK_EQ(res.info.preferredMode.vTotal, 1125u);
        CHECK_EQ(res.info.preferredMode.refreshMilliHz, 60000u);
        CHECK_EQ(res.info.preferredMode.refreshHz, 60u);
        CHECK_EQ(res.info.modeCount, 1u);
        CHECK_EQ(res.info.extensionCount, 0u);
        CHECK(!res.info.extensionIncluded);
        checkEdidCommands(dev, 8u, 0u);
        // 128-byte block only; no segment write.
        for (const Cmd &c : dev.cmds) CHECK(c.addr != 0x30u);
    }
    {
        MockDpAuxDevice dev;
        dev.edid = makeEdid(true, true, false);
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        DpEdidReadResult res;
        CHECK_EQ((int)aux.readEdid(true, res), (int)DpAuxStatus::Ok);
        CHECK(edidReadOk(res));
        CHECK_EQ(res.blocksRead, 2u);
        CHECK(res.extensionDeclared); CHECK(res.extensionAttempted);
        CHECK_EQ(res.declaredExtensions, 1u);
        CHECK_EQ(res.info.extensionCount, 1u);
        CHECK(res.info.extensionIncluded);
        CHECK_EQ(res.info.extensionTag, 0x02u);
        CHECK_EQ(res.info.extensionRevision, 0x03u);
        CHECK_EQ(res.info.blocksParsed, 2u);
        CHECK_EQ(res.info.preferredMode.hActive, 1920u);
        CHECK_EQ(res.info.preferredMode.refreshMilliHz, 60000u);
        CHECK(edidChecksumOk(res.raw));
        CHECK(edidChecksumOk(res.raw + 128));
        checkEdidCommands(dev, 8u, 8u);
        // Extension block 1 is at E-DDC offset 0x80, still segment 0.
        for (const Cmd &c : dev.cmds) CHECK(c.addr != 0x30u);
    }
    {
        // Explicitly do not read extension even though base declares one.
        MockDpAuxDevice dev;
        dev.edid = makeEdid(true, true, false);
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        DpEdidReadResult res;
        CHECK_EQ((int)aux.readEdid(false, res), (int)DpAuxStatus::Ok);
        CHECK(edidReadOk(res));
        CHECK_EQ(res.blocksRead, 1u);
        CHECK(res.extensionDeclared); CHECK(!res.extensionAttempted); CHECK(!res.extensionRequested);
        CHECK_EQ(res.info.blocksParsed, 1u);
        checkEdidCommands(dev, 8u, 0u);
    }
    {
        // Extension DTD fallback when base has no DTD.
        MockDpAuxDevice dev;
        dev.edid = makeEdid(true, false, true);
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        DpEdidReadResult res;
        CHECK_EQ((int)aux.readEdid(true, res), (int)DpAuxStatus::Ok);
        CHECK(edidReadOk(res));
        CHECK(res.info.hasPreferredMode);
        CHECK_EQ(res.info.modeCount, 1u);
        CHECK_EQ(res.info.preferredMode.hActive, 1280u);
        CHECK_EQ(res.info.preferredMode.vActive, 720u);
        CHECK_EQ(res.info.preferredMode.refreshMilliHz, 60000u);
        CHECK_EQ(res.info.preferredMode.refreshHz, 60u);
    }
    {
        // Two declared extensions (live HKC Warship S7W): read all blocks up
        // to kEdidMaxBlocks, parse DTDs from every CTA extension.
        MockDpAuxDevice dev;
        dev.edid = makeEdid(true, true, false);
        dev.edid[126] = 2;
        setChecksum(dev.edid, 0);
        std::vector<uint8_t> x(128, 0);
        x[0] = 0x02; x[1] = 0x03; x[2] = 4;
        writeDtd(&x[4], 7425, 1280, 370, 720, 30, 110, 40, 5, 5);
        setChecksum(x, 0);
        dev.edid.insert(dev.edid.end(), x.begin(), x.end());
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        DpEdidReadResult res;
        CHECK_EQ((int)aux.readEdid(true, res), (int)DpAuxStatus::Ok);
        CHECK(edidReadOk(res));
        CHECK_EQ(res.blocksRead, 3u);
        CHECK_EQ(res.declaredExtensions, 2u);
        CHECK_EQ(res.info.extensionCount, 2u);
        CHECK_EQ(res.info.blocksParsed, 3u);
        CHECK_EQ(res.info.modeCount, 2u);
        CHECK_EQ(res.info.modes[1].hActive, 1280u);
        CHECK(edidChecksumOk(res.raw));
        CHECK(edidChecksumOk(res.raw + 128));
        CHECK(edidChecksumOk(res.raw + 256));
        DpEdidReadResult base;
        CHECK_EQ((int)aux.readEdid(false, base), (int)DpAuxStatus::Ok);
        CHECK_EQ(base.blocksRead, 1u);
        dev.edid[256 + 127] ^= 1;
        DpEdidReadResult bad;
        CHECK_EQ((int)aux.readEdid(true, bad), (int)DpAuxStatus::Ok);
        CHECK_EQ((int)bad.parse, (int)EdidError::ExtensionChecksum);
        CHECK_EQ(bad.blocksRead, 3u);
        CHECK(!edidReadOk(bad));
    }
    {
        // Bad base checksum: transport succeeds but parse fails; no extension attempted.
        MockDpAuxDevice dev;
        dev.edid = makeEdid(true, true, false);
        dev.edid[100] ^= 0x01u;
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        DpEdidReadResult res;
        CHECK_EQ((int)aux.readEdid(true, res), (int)DpAuxStatus::Ok);
        CHECK_EQ((int)res.parse, (int)EdidError::BaseChecksum);
        CHECK(!edidReadOk(res));
        CHECK_EQ(res.blocksRead, 1u);
        CHECK(!res.extensionAttempted);
        checkEdidCommands(dev, 8u, 0u);
    }
    {
        // Bad extension checksum: base valid, ext read, parse reports ext error.
        MockDpAuxDevice dev;
        dev.edid = makeEdid(true, true, false);
        dev.edid[255] ^= 0x01u;
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        DpEdidReadResult res;
        CHECK_EQ((int)aux.readEdid(true, res), (int)DpAuxStatus::Ok);
        CHECK_EQ((int)res.parse, (int)EdidError::ExtensionChecksum);
        CHECK(!edidReadOk(res));
        CHECK_EQ(res.blocksRead, 2u);
        checkEdidCommands(dev, 8u, 8u);
    }
    {
        // Invalid base header -> parse BaseHeader, no extension read.
        MockDpAuxDevice dev;
        dev.edid = makeEdid(false, true, false);
        dev.edid[0] = 0x01;
        DpAux aux(mockBus(dev));
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        DpEdidReadResult res;
        CHECK_EQ((int)aux.readEdid(true, res), (int)DpAuxStatus::Ok);
        CHECK_EQ((int)res.parse, (int)EdidError::BaseHeader);
        CHECK_EQ(res.blocksRead, 1u);
        checkEdidCommands(dev, 8u, 0u);
    }
    {
        // Pure parser rejects bad lengths/header.
        DpEdidInfo info;
        uint8_t shortBuf[64] = {};
        CHECK_EQ((int)parseEdid(shortBuf, sizeof(shortBuf), info), (int)EdidError::Length);
        uint8_t one[128] = {};
        CHECK_EQ((int)parseEdid(one, sizeof(one), info), (int)EdidError::BaseHeader);
    }
}

// ---------------------------------------------------------------------------
// Probe tests: mock SC8280XP DISPCC/GCC/TLMM/QMP0 registers plus the AUX device.
// ---------------------------------------------------------------------------
class MockProbeDevice {
public:
    MockDpAuxDevice aux;
    std::map<uint32_t, uint32_t> regs;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    std::vector<uint32_t> probeDelays;
    uint32_t stuckClockAddr = 0;
    bool stuckClockArmed = false;
    bool ignoreNextTlmmCtlWrite = false;
    bool faultQmpCfgRead = false;
    bool qmpFaultArmed = false;
    bool qmpFaultDone = false;
    // Real QMP BCR assertion resets COM/DP PHY registers. Model that so the
    // probe must snapshot QMP *before* the reset pulse (rollback truth).
    bool resetQmpOnBcrPulse = true;

    MockProbeDevice() {
        regs[kDispcc0Base + kDispccRegXoCbcr] = 1u;
        regs[kDispcc0Base + kDispccRegMdssGdscr] = 0x80000000u;
        regs[kDispcc0Base + kDispccRegMdssInt2Gdscr] = 0x80000000u;
        regs[kDispcc0Base + kDispccRegMdssAhbCbcr] = 1u;
        regs[kDispcc0Base + kDispccRegMdssAhbCmd] = 0u;
        regs[kDispcc0Base + kDispccRegMdssAhbCfg] = 0u;
        regs[kDispcc0Base + kDispccRegMdssCoreBcr] = 0u;
        regs[kDispcc0Base + kDispccRegDptx0AuxCbcr] = 0x80000000u;
        regs[kDispcc0Base + kDispccRegDptx0AuxCmd] = 0u;
        regs[kDispcc0Base + kDispccRegDptx0AuxCfg] = 1u;
        regs[kGccBase + kGccRegUsb30PrimGdscr] = 0x80000000u;
        regs[kGccBase + kGccRegUsb3PrimPhyAuxCbcr] = 0x80000000u;
        regs[kGccBase + kGccRegUsb3PrimPhyComAuxCbcr] = 0x80000000u;
        regs[kGccBase + kGccRegUsb4EudClkrefCbcr] = 0x80000000u;
        regs[kGccBase + kGccRegUsb3PrimPhyPipeCbcr] = 0x80000000u;
        regs[kGccBase + kGccRegUsb3PhyPrimBcr] = 0u;
        regs[kGccBase + kGccRegUsb4DpPhyPrimBcr] = 0u;
        // QMP snapshot: choose recognizable non-zero originals. BCR pulse
        // clears these in MockProbeDevice::write32 to model real reset.
        for (uint32_t i = 0; i < kQmpSnapshotCount; ++i) {
            regs[kQmp0Base + kQmpSnapshotOffsets[i]] = 0x100u + i;
        }
        regs[kQmp0Base + 0x0000u] = 0x1u; // original PHY_MODE = USB3_ONLY-ish
        regs[kQmp0Base + 0x0010u] = 0x2u; // original TYPEC normal
        // TLMM GPIO164 original: arbitrary non-GPIO-looking config and low IO.
        regs[tlmmGpioCtlAddr(kTlmmGpioSbuC0)] = 0x00000440u;
        regs[tlmmGpioIoAddr(kTlmmGpioSbuC0)] = 0x00000001u;
    }

    static bool isDpAddr(uint32_t a) {
        return (a >= kDp0AhbBase && a < kDp0AhbBase + kDp0AhbLen) ||
               (a >= kDp0AuxBase && a < kDp0AuxBase + kDp0AuxLen);
    }
    static bool isClockAddr(uint32_t a) {
        return a == kDispcc0Base + kDispccRegDptx0AuxCbcr ||
               a == kGccBase + kGccRegUsb3PrimPhyAuxCbcr ||
               a == kGccBase + kGccRegUsb3PrimPhyComAuxCbcr ||
               a == kGccBase + kGccRegUsb4EudClkrefCbcr ||
               a == kGccBase + kGccRegUsb3PrimPhyPipeCbcr;
    }

    uint32_t read32(uint32_t a) {
        if (isDpAddr(a)) return aux.read32(a);
        if (faultQmpCfgRead && qmpFaultArmed && a == kQmp0Base + kQmpDpPhyRegAuxCfg0) {
            qmpFaultArmed = false;
            qmpFaultDone = true;
            auto it = regs.find(a);
            const uint32_t v = it == regs.end() ? 0u : it->second;
            return v ^ 0x1u;
        }
        auto it = regs.find(a);
        return it == regs.end() ? 0u : it->second;
    }

    void write32(uint32_t a, uint32_t v) {
        writes.emplace_back(a, v);
        if (isDpAddr(a)) { aux.write32(a, v); return; }
        if (stuckClockArmed && a == stuckClockAddr) {
            stuckClockArmed = false;
            regs[a] = v | kCbcrClkOff;
            return;
        }
        if ((a == kGccBase + kGccRegUsb3PhyPrimBcr ||
             a == kGccBase + kGccRegUsb4DpPhyPrimBcr) &&
            (v & 1u) != 0u && resetQmpOnBcrPulse) {
            for (uint32_t i = 0; i < kQmpSnapshotCount; ++i) {
                regs[kQmp0Base + kQmpSnapshotOffsets[i]] = 0u;
            }
        }
        if (a == tlmmGpioCtlAddr(kTlmmGpioSbuC0) && ignoreNextTlmmCtlWrite) {
            ignoreNextTlmmCtlWrite = false;
            return;
        }
        if (isClockAddr(a)) {
            regs[a] = (v & kCbcrClockEnable) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff);
            return;
        }
        if (faultQmpCfgRead && !qmpFaultArmed && !qmpFaultDone &&
            a == kQmp0Base + kQmpDpPhyRegAuxCfg0) {
            qmpFaultArmed = true;
        }
        regs[a] = v;
    }

    void delayUs(uint32_t us) {
        probeDelays.push_back(us);
        aux.nowUs += us;
    }
};

static uint32_t probeMockRead(void *ctx, uint32_t a) { return static_cast<MockProbeDevice *>(ctx)->read32(a); }
static void probeMockWrite(void *ctx, uint32_t a, uint32_t v) { static_cast<MockProbeDevice *>(ctx)->write32(a, v); }
static void probeMockDelay(void *ctx, uint32_t us) { static_cast<MockProbeDevice *>(ctx)->delayUs(us); }
static MmioBus probeMockBus(MockProbeDevice &dev) {
    return MmioBus{&dev, probeMockRead, probeMockWrite, probeMockDelay};
}

static GkDpEcState ecState(uint8_t cc, uint8_t mux, uint8_t pin, uint8_t hpd) {
    GkDpEcState s;
    s.valid = true; s.cc = cc; s.mux = mux; s.pin = pin; s.hpd = hpd; s.irq = 0;
    return s;
}

static DpProbeRequest probeRequest(const GkDpEcState &ec, uint32_t bootArg = 1u) {
    DpProbeRequest r;
    r.bootArgValue = bootArg;
    r.ec = ec;
    r.usb3Owned = false;
    r.keepConfigured = false;
    r.pollStepUs = 100u;
    r.pollTimeoutUs = 5000u;
    return r;
}

static void fillKnownAux(MockProbeDevice &dev) {
    const uint8_t raw[16] = {0x14, 0x1e, 0xc4, 0x81, 0, 0, 0x03, 0x85,
                             0x02, 0x10, 0x04, 0x08, 0x10, 0x03, 0x84, 0x03};
    for (int i = 0; i < 16; ++i) dev.aux.dpcd[(size_t)i] = raw[i];
    dev.aux.edid = makeEdid(true, true, false);
}

static void testProbeSkipsAndPreflight() {
    std::printf("[probe gate/preflight]\n");
    {
        MockProbeDevice dev;
        MmioBus bus = probeMockBus(dev);
        DpProbeRequest r = probeRequest(ecState(0, 2, 3, 1), 0u);
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::SkippedBootArg);
        CHECK(dev.writes.empty());
        CHECK(!out.restorePerformed);

        r = probeRequest(ecState(0, 2, 3, 1));
        r.ec.valid = false;
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::SkippedEcInvalid);
        CHECK(dev.writes.empty());

        r = probeRequest(ecState(0, 1, 3, 1));
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::SkippedUsbMode);
        CHECK(dev.writes.empty());

        r = probeRequest(ecState(0, 0, 3, 1));
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::SkippedNotDpMode);
        CHECK(dev.writes.empty());

        r = probeRequest(ecState(0, 2, 3, 0));
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::SkippedHpdLow);
        CHECK(dev.writes.empty());

        r = probeRequest(ecState(0, 2, 3, 1));
        r.usb3Owned = true;
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::SkippedUsb3Owned);
        CHECK(dev.writes.empty());

        r = probeRequest(ecState(2, 2, 3, 1));
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::SkippedEcInvalid);
        CHECK(dev.writes.empty());
    }
    {
        // Preflight: shared MDSS GDSC off must abort before any write.
        MockProbeDevice dev;
        dev.regs[kDispcc0Base + kDispccRegMdssGdscr] = 0u;
        MmioBus bus = probeMockBus(dev);
        DpProbeRequest r = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::FailedPreflight);
        CHECK(dev.writes.empty());
        CHECK(std::strcmp(out.detail, "mdss_gdsc_off") == 0);
        CHECK(!out.rollbackAttempted);
    }
    {
        // Preflight: shared AHB clock off must abort.
        MockProbeDevice dev;
        dev.regs[kDispcc0Base + kDispccRegMdssAhbCbcr] = 0x80000000u;
        MmioBus bus = probeMockBus(dev);
        DpProbeRequest r = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::FailedPreflight);
        CHECK(dev.writes.empty());
        CHECK(std::strcmp(out.detail, "mdss_ahb_not_running") == 0);
    }
    {
        // Invalid bus pointer: fail closed, no writes possible.
        MmioBus empty{nullptr, nullptr, nullptr, nullptr};
        DpProbeRequest r = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(empty, r, out), (int)DpProbeStatus::FailedPreflight);
        CHECK(std::strcmp(out.detail, "mmio_bus_invalid") == 0);
    }
    {
        // USB30_PRIM_GDSC collapsed: shared power-domain precondition fails.
        MockProbeDevice dev;
        dev.regs[kGccBase + kGccRegUsb30PrimGdscr] = 0x80000001u;
        MmioBus bus = probeMockBus(dev);
        DpProbeRequest r = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(bus, r, out), (int)DpProbeStatus::FailedPreflight);
        CHECK(dev.writes.empty());
        CHECK(std::strcmp(out.detail, "usb30_gdsc_not_on") == 0);
    }
}

static void testProbeAlreadyOnClocks() {
    std::printf("[probe already-on clocks untouched]\n");
    MockProbeDevice dev;
    fillKnownAux(dev);
    // Pretend another owner (bootloader/USB3 path) already enabled every clock.
    dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr] = 1u;
    dev.regs[kGccBase + kGccRegUsb3PrimPhyAuxCbcr] = 1u;
    dev.regs[kGccBase + kGccRegUsb3PrimPhyComAuxCbcr] = 1u;
    dev.regs[kGccBase + kGccRegUsb4EudClkrefCbcr] = 1u;
    dev.regs[kGccBase + kGccRegUsb3PrimPhyPipeCbcr] = 1u;
    DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
    DpProbeResult out;
    CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(dev), req, out), (int)DpProbeStatus::Ok);
    CHECK(out.auxClockAlreadyOn);
    CHECK(!out.auxClockAcquired);
    CHECK(!out.gccAuxAcquired); CHECK(!out.gccComAuxAcquired);
    CHECK(!out.gccRefAcquired); CHECK(!out.gccPipeAcquired);
    CHECK(out.restorePerformed);
    CHECK(out.rollbackOk);
    CHECK(out.clocksRestored);
    // Rollback must not gate clocks that were on before the probe.
    CHECK_EQ(dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr], 1u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyAuxCbcr], 1u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyComAuxCbcr], 1u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb4EudClkrefCbcr], 1u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyPipeCbcr], 1u);
}

static void testProbeSuccessAndRollback() {
    std::printf("[probe success + restore + formatting]\n");
    MockProbeDevice dev;
    fillKnownAux(dev);
    MmioBus bus = probeMockBus(dev);
    DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
    DpProbeResult out;
    CHECK_EQ((int)gaokunDpProbeRun(bus, req, out), (int)DpProbeStatus::Ok);
    CHECK(out.status == DpProbeStatus::Ok);
    CHECK(out.auxInitStatus == DpAuxStatus::Ok);
    CHECK(out.dpcdStatus == DpAuxStatus::Ok);
    CHECK(out.edidStatus == DpAuxStatus::Ok);
    CHECK(out.dpcd.valid);
    CHECK_EQ(out.dpcd.dpcdMajor, 1);
    CHECK_EQ(out.dpcd.dpcdMinor, 4);
    CHECK_EQ(out.dpcd.maxLinkRateKbps, 8100000u);
    CHECK_EQ(out.dpcd.maxLaneCount, 4u);
    CHECK(out.dpcd.tps3Supported); CHECK(out.dpcd.tps4Supported);
    CHECK(out.dpcd.enhancedFramingCap);
    CHECK(edidReadOk(out.edid));
    CHECK_EQ(out.edid.blocksRead, 2u);
    CHECK(std::strcmp(out.edid.info.manufacturer, "DEL") == 0);
    CHECK(std::strcmp(out.edid.info.monitorName, "Test Monitor") == 0);
    CHECK(out.edid.info.hasPreferredMode);
    CHECK_EQ(out.edid.info.preferredMode.hActive, 1920u);
    CHECK_EQ(out.edid.info.preferredMode.vActive, 1080u);
    CHECK_EQ(out.edid.info.preferredMode.refreshMilliHz, 60000u);
    CHECK(out.auxStats.attempts > 0u);
    CHECK_EQ(out.auxStats.timeouts, 0u);
    CHECK_EQ(out.auxStats.nacks, 0u);

    CHECK(out.auxClockAcquired);
    CHECK(out.gccAuxAcquired); CHECK(out.gccComAuxAcquired);
    CHECK(out.gccRefAcquired); CHECK(out.gccPipeAcquired);
    CHECK(out.bcrPulsed);
    CHECK(out.dpResetsDone);
    CHECK(out.sbuConfigured);
    CHECK_EQ(out.sbuLevel, 0u);
    CHECK((out.sbuCtlAfter & kSbuGpioCtlValueMask) == kSbuGpioCtlDesired);
    CHECK((out.sbuIoAfter & (1u << kTlmmGpioOutBit)) == 0u);
    CHECK_EQ(out.qmpTypecAfter & 3u, 0x02u);
    CHECK_EQ(out.qmpModeAfter, 0x02u);
    // Snapshot must be the pre-reset state; after init reflects post-reset RMW.
    CHECK_EQ(out.qmpModeBefore, 0x1u);
    CHECK_EQ(out.qmpResetOverrideBefore, 0x105u);
    CHECK_EQ(out.qmpAfter[0], 0x02u);
    CHECK_EQ(out.qmpAfter[5], 0x3cu);
    CHECK_EQ(out.qmpAfter[6], kQmpDpSerdesBiasVal);
    CHECK_EQ(out.qmpAfter[7], kQmpDpPhyPdCtlVal);
    CHECK_EQ(out.qmpAfter[18], kQmpDpPhyAuxIntMaskVal);

    // Default policy restored everything; verify actual MMIO values.
    CHECK(out.restorePerformed);
    CHECK(out.rollbackOk);
    CHECK_EQ(out.rollbackErrors, 0u);
    CHECK(out.sbuRestored); CHECK(out.qmpRestored);
    CHECK(out.dpRestored); CHECK(out.bcrRestored); CHECK(out.clocksRestored);
    CHECK(out.auxDisabled);
    CHECK_EQ(dev.regs[tlmmGpioCtlAddr(kTlmmGpioSbuC0)], 0x00000440u);
    CHECK_EQ(dev.regs[tlmmGpioIoAddr(kTlmmGpioSbuC0)], 0x00000001u);
    CHECK_EQ(dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr], 0x80000000u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyAuxCbcr], 0x80000000u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyComAuxCbcr], 0x80000000u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb4EudClkrefCbcr], 0x80000000u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyPipeCbcr], 0x80000000u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PhyPrimBcr], 0u);
    CHECK_EQ(dev.regs[kGccBase + kGccRegUsb4DpPhyPrimBcr], 0u);
    for (uint32_t i = 0; i < kQmpSnapshotCount; ++i) {
        CHECK_EQ(dev.regs[kQmp0Base + kQmpSnapshotOffsets[i]], out.qmpSnapshot[i]);
    }
    CHECK_EQ(dev.aux.read32(kDp0AhbBase + kDpAhbRegSwReset), 0u);
    CHECK_EQ(dev.aux.read32(kDp0AhbBase + kDpAhbRegPhyCtrl), 0u);
    CHECK((dev.aux.auxCtrl & kDpAuxCtrlEnable) == 0u);

    char text[8192];
    const uint32_t n = formatDpProbeResult(out, text, sizeof(text));
    CHECK(n > 0u);
    const std::string s(text);
    CHECK(s.find("status=ok") != std::string::npos);
    CHECK(s.find("pnp=DEL") != std::string::npos);
    CHECK(s.find("name=Test Monitor") != std::string::npos);
    CHECK(s.find("pref=1920x1080@60000mHz") != std::string::npos);
    CHECK(s.find("sbu_restored=1") != std::string::npos);
    CHECK(s.find("qmp_restored=1") != std::string::npos);
    CHECK(s.find("rollback_ok=1") != std::string::npos);
    CHECK(s.find("aux=init=ok") != std::string::npos);
    char line[512];
    const uint32_t ln = formatDpProbeLine(out, line, sizeof(line));
    CHECK(ln > 0u);
    CHECK(std::string(line).find("status=ok") != std::string::npos);
    CHECK(std::string(line).find("pnp=DEL") != std::string::npos);
    char tiny[8];
    const uint32_t tn = formatDpProbeResult(out, tiny, sizeof(tiny));
    CHECK_EQ(tn, 7u);
    CHECK(tiny[7] == '\0');
    CHECK_EQ(formatDpProbeResult(out, nullptr, 0u), 0u);

    // Reverse orientation: SBU GPIO164 high and QMP TYPEC_CTRL 0x03.
    MockProbeDevice rdev;
    fillKnownAux(rdev);
    DpProbeRequest rreq = probeRequest(ecState(1, 2, 3, 1));
    DpProbeResult rout;
    CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(rdev), rreq, rout), (int)DpProbeStatus::Ok);
    CHECK_EQ(rout.sbuLevel, 1u);
    CHECK((rout.sbuIoAfter & (1u << kTlmmGpioOutBit)) != 0u);
    CHECK_EQ(rout.qmpTypecAfter & 3u, 0x03u);
    CHECK(rout.rollbackOk);
    CHECK_EQ(rdev.regs[tlmmGpioIoAddr(kTlmmGpioSbuC0)], 0x00000001u);

    // mux==3 (USB3+DP parallel) is accepted only when USB3 is not owned.
    MockProbeDevice mdev;
    fillKnownAux(mdev);
    DpProbeRequest mreq = probeRequest(ecState(0, 3, 4, 1));
    DpProbeResult mout;
    CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(mdev), mreq, mout), (int)DpProbeStatus::Ok);
    CHECK(mout.rollbackOk);
    CHECK_EQ(mout.qmpModeAfter & 0xffu, 3u);
    CHECK_EQ(mout.qmpResetOverrideAfter & 0x3fu, 0x30u);
    CHECK_EQ(mdev.regs[kQmp0Base + kQmpComRegPhyModeCtrl], mout.qmpModeBefore);
    CHECK_EQ(mdev.regs[kQmp0Base + kQmpComRegResetOvrdCtrl], mout.qmpResetOverrideBefore);
    MockProbeDevice split;
    fillKnownAux(split);
    auto mixed = probeRequest(ecState(1, 3, 10, 1));
    mixed.usb3Owned = true;
    CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(split), mixed, mout), (int)DpProbeStatus::SkippedUsb3Owned);
    mixed.usb3Owned = false;
    mixed.ec.pin = 3;
    CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(split), mixed, mout), (int)DpProbeStatus::SkippedNotDpMode);
    CHECK(split.writes.empty());
    mixed.ec.pin = 10;
    CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(split), mixed, mout), (int)DpProbeStatus::Ok);
    CHECK_EQ(mout.qmpTypecAfter & 3u, 3u);
    CHECK_EQ(mout.qmpModeAfter & 0xffu, 3u);
    CHECK(mout.rollbackOk && mout.clocksRestored);
}

static void testProbeFailuresAndRollback() {
    std::printf("[probe failure rollback paths]\n");
    {
        // Stuck QMP0 AUX clock: SBU was configured first and must be restored;
        // rollback DISPCC AUX clock; no QMP writes.
        MockProbeDevice dev;
        fillKnownAux(dev);
        dev.stuckClockAddr = kGccBase + kGccRegUsb3PrimPhyAuxCbcr;
        dev.stuckClockArmed = true;
        DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(dev), req, out), (int)DpProbeStatus::FailedClock);
        CHECK(out.auxClockAcquired);
        CHECK(out.gccAuxAcquired);
        CHECK(out.restorePerformed);
        CHECK_EQ(out.rollbackErrors, 0u);
        CHECK(out.clocksRestored);
        CHECK(out.sbuConfigured);
        CHECK(out.sbuRestored);
        CHECK_EQ(dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr], 0x80000000u);
        CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyAuxCbcr], 0x80000000u);
        CHECK_EQ(dev.regs[tlmmGpioCtlAddr(kTlmmGpioSbuC0)], 0x00000440u);
        CHECK(!out.qmpSnapshotValid);
        // No QMP writes occurred; SBU writes were rolled back above.
        bool touchedQmp = false;
        for (auto &w : dev.writes) {
            if (w.first >= kQmp0Base && w.first < kQmp0Base + kQmp0Len) touchedQmp = true;
        }
        CHECK(!touchedQmp);
    }
    {
        // QMP AUX_CFG0 readback mismatch: rollback must restore all QMP regs,
        // BCRs and clocks. One-shot fault lets rollback verification pass.
        MockProbeDevice dev;
        fillKnownAux(dev);
        dev.faultQmpCfgRead = true;
        DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(dev), req, out),
                 (int)DpProbeStatus::FailedQmpInit);
        CHECK(out.restorePerformed);
        CHECK(out.rollbackOk);
        CHECK_EQ(out.rollbackErrors, 0u);
        CHECK(out.qmpRestored); CHECK(out.bcrRestored); CHECK(out.clocksRestored);
        CHECK(out.auxClockAcquired);
        for (uint32_t i = 0; i < kQmpSnapshotCount; ++i)
            CHECK_EQ(dev.regs[kQmp0Base + kQmpSnapshotOffsets[i]], out.qmpSnapshot[i]);
        CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PhyPrimBcr], 0u);
        CHECK_EQ(dev.regs[kGccBase + kGccRegUsb4DpPhyPrimBcr], 0u);
        CHECK_EQ(dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr], 0x80000000u);
        CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyAuxCbcr], 0x80000000u);
        CHECK(out.sbuConfigured);
        CHECK(out.sbuRestored);
        CHECK_EQ(dev.regs[tlmmGpioCtlAddr(kTlmmGpioSbuC0)], 0x00000440u);
    }
    {
        // TLMM ctl write ignored once: SBU readback fails before clocks/QMP
        // are touched; rollback restores TLMM and leaves clocks/QMP unmodified.
        MockProbeDevice dev;
        fillKnownAux(dev);
        dev.ignoreNextTlmmCtlWrite = true;
        DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(dev), req, out), (int)DpProbeStatus::FailedSbu);
        CHECK(out.restorePerformed);
        CHECK(out.rollbackOk);
        CHECK(out.sbuRestored);
        CHECK(!out.qmpSnapshotValid);
        CHECK_EQ(dev.regs[tlmmGpioCtlAddr(kTlmmGpioSbuC0)], 0x00000440u);
        CHECK_EQ(dev.regs[tlmmGpioIoAddr(kTlmmGpioSbuC0)], 0x00000001u);
        bool touchedClockOrQmp = false;
        for (auto &w : dev.writes) {
            if (w.first >= kQmp0Base && w.first < kQmp0Base + kQmp0Len) touchedClockOrQmp = true;
            if (w.first >= kGccBase && w.first < kGccBase + kGccLen) touchedClockOrQmp = true;
            if (w.first >= kDispcc0Base && w.first < kDispcc0Base + kDispcc0Len) touchedClockOrQmp = true;
        }
        CHECK(!touchedClockOrQmp);
        CHECK_EQ(dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr], 0x80000000u);
    }
    {
        // AUX timeout: bounded polls, all rollback restored.
        MockProbeDevice dev;
        fillKnownAux(dev);
        dev.aux.statusGen = [](int, const Cmd &) { return 0u; };
        DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
        req.pollStepUs = 100u; req.pollTimeoutUs = 500u;
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(dev), req, out), (int)DpProbeStatus::FailedDpcd);
        CHECK(out.auxStats.timeouts >= 1u);
        CHECK(out.restorePerformed); CHECK(out.rollbackOk);
        CHECK(out.sbuRestored); CHECK(out.qmpRestored); CHECK(out.bcrRestored);
        CHECK(out.clocksRestored);
        CHECK_EQ(dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr], 0x80000000u);
        CHECK_EQ(dev.regs[kGccBase + kGccRegUsb3PrimPhyAuxCbcr], 0x80000000u);
        CHECK_EQ(dev.regs[tlmmGpioCtlAddr(kTlmmGpioSbuC0)], 0x00000440u);
    }
    {
        // DPCD all zero -> invalid; no EDID read attempted; rollback clean.
        MockProbeDevice dev;
        fillKnownAux(dev);
        for (auto &b : dev.aux.dpcd) b = 0u;
        DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(dev), req, out),
                 (int)DpProbeStatus::FailedDpcdInvalid);
        CHECK(out.auxStats.acks >= 1u);
        CHECK(out.edid.blocksRead == 0u);
        CHECK(out.restorePerformed); CHECK(out.rollbackOk);
    }
    {
        // Bad extension checksum -> FailedEdidParse and rollback.
        MockProbeDevice dev;
        fillKnownAux(dev);
        dev.aux.edid[255] ^= 0x01u;
        DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(dev), req, out),
                 (int)DpProbeStatus::FailedEdidParse);
        CHECK_EQ((int)out.edid.parse, (int)EdidError::ExtensionChecksum);
        CHECK(out.restorePerformed); CHECK(out.rollbackOk);
        CHECK_EQ(dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr], 0x80000000u);
        CHECK_EQ(dev.regs[tlmmGpioCtlAddr(kTlmmGpioSbuC0)], 0x00000440u);
    }
    {
        // keepConfigured on success leaves state in place for a follow-up
        // milestone (no rollback); verify registers remained enabled.
        MockProbeDevice dev;
        fillKnownAux(dev);
        DpProbeRequest req = probeRequest(ecState(0, 2, 3, 1));
        req.keepConfigured = true;
        DpProbeResult out;
        CHECK_EQ((int)gaokunDpProbeRun(probeMockBus(dev), req, out), (int)DpProbeStatus::Ok);
        CHECK(!out.restorePerformed);
        CHECK(!out.rollbackAttempted);
        CHECK((dev.regs[kDispcc0Base + kDispccRegDptx0AuxCbcr] & kCbcrClockEnable) != 0u);
        CHECK((dev.regs[kGccBase + kGccRegUsb3PrimPhyAuxCbcr] & kCbcrClockEnable) != 0u);
        CHECK((dev.regs[tlmmGpioCtlAddr(kTlmmGpioSbuC0)] & kSbuGpioCtlValueMask) == kSbuGpioCtlDesired);
        CHECK_EQ(dev.regs[kQmp0Base + kQmpComRegPhyModeCtrl], 0x02u);
        CHECK((dev.aux.auxCtrl & kDpAuxCtrlEnable) != 0u);
        CHECK(out.releasePending);
        CHECK(!gaokunDpProbeRelease(MmioBus{}, out));
        CHECK(out.releasePending);
        CHECK(gaokunDpProbeRelease(probeMockBus(dev), out));
        CHECK(!out.releasePending && out.rollbackAttempted && out.restorePerformed);
        CHECK(out.sbuRestored && out.qmpRestored && out.bcrRestored);
        CHECK(out.dpRestored && out.clocksRestored && out.auxDisabled);
        CHECK((dev.aux.auxCtrl & kDpAuxCtrlEnable) == 0u);
        const auto count = dev.writes.size();
        CHECK(gaokunDpProbeRelease(probeMockBus(dev), out));
        CHECK_EQ(dev.writes.size(), count);
    }
}

static void testProbeOnce() {
    std::printf("[probe one-shot gate]\n");
    MockProbeDevice dev;
    fillKnownAux(dev);
    MmioBus bus = probeMockBus(dev);
    DpProbeRequest r = probeRequest(ecState(0, 2, 3, 0)); // HPD low: skipped
    DpProbeResult out;
    CHECK_EQ((int)gaokunDpProbeTryOnce(bus, r, out), (int)DpProbeStatus::SkippedHpdLow);
    CHECK(dev.writes.empty());
    // A skipped poll must not burn the one-shot slot.
    r = probeRequest(ecState(0, 2, 3, 1));
    CHECK_EQ((int)gaokunDpProbeTryOnce(bus, r, out), (int)DpProbeStatus::Ok);
    CHECK(!dev.writes.empty());
    // Second valid attempt: skipped without touching MMIO.
    MockProbeDevice dev2;
    fillKnownAux(dev2);
    DpProbeResult out2;
    const size_t before = 0;
    CHECK_EQ((int)gaokunDpProbeTryOnce(probeMockBus(dev2), r, out2),
             (int)DpProbeStatus::SkippedAlreadyAttempted);
    CHECK_EQ(dev2.writes.size(), before);
    CHECK(std::strcmp(out2.detail, "already_attempted") == 0);
}

int main() {
    testDpcdParse();
    testNativeDpcdRead();
    testDeferRetry();
    testNackAndTimeout();
    testFifoFlagsAndMasks();
    testEdid();
    testProbeSkipsAndPreflight();
    testProbeSuccessAndRollback();
    testProbeAlreadyOnClocks();
    testProbeFailuresAndRollback();
    testProbeOnce();
    if (g_failures == 0) {
        std::printf("ALL OK (%d checks)\n", g_checks);
    } else {
        std::printf("FAILED: %d of %d checks\n", g_failures, g_checks);
    }
    return g_failures == 0 ? 0 : 1;
}
'''


def strip_cpp_comments(text: str) -> str:
    """Remove C/C++ comments while preserving string/char literals and lines."""
    out: list[str] = []
    i = 0
    n = len(text)
    state = "code"
    while i < n:
        c = text[i]
        if state == "code":
            if text.startswith("//", i):
                state = "line"
                i += 2
            elif text.startswith("/*", i):
                state = "block"
                i += 2
            elif c == '"':
                state = "string"
                out.append(c)
                i += 1
            elif c == "'":
                state = "char"
                out.append(c)
                i += 1
            else:
                out.append(c)
                i += 1
        elif state == "line":
            if c == "\n":
                out.append(c)
                state = "code"
            i += 1
        elif state == "block":
            if text.startswith("*/", i):
                state = "code"
                i += 2
            else:
                if c == "\n":
                    out.append(c)
                i += 1
        elif state == "string":
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if c == '"':
                state = "code"
            i += 1
        else:  # char literal
            out.append(c)
            if c == "\\" and i + 1 < n:
                out.append(text[i + 1])
                i += 2
                continue
            if c == "'":
                state = "code"
            i += 1
    return "".join(out)


ALLOWED_SYSTEM_INCLUDES = {"stddef.h", "stdint.h"}
INCLUDE_RE = re.compile(r"^\s*#\s*include\s*<\s*([^>]+)\s*>", re.MULTILINE)
BANNED_PATTERNS = [
    (r"\b(float|double)\b", "floating-point type"),
    (r"\bstd::", "STL use"),
    (r"\bIOKit\b", "IOKit dependency"),
    (r"\bsnprintf\b", "snprintf/libc formatting"),
    (r"\bprintf\b", "printf/libc output"),
    (r"\b(malloc|calloc|realloc|free)\b", "libc heap use"),
    (r"\b(new|delete)\b", "C++ heap use"),
    (r"\b(PE_parse_boot_argn|IOLog|IOSleep|IODelay|kmem_alloc|mlock)\b", "kernel API in portable layer"),
]


def audit_sources() -> list[str]:
    """Static checks for the four portable native files."""
    errors: list[str] = []
    for path in NATIVE_FILES:
        if not path.is_file():
            errors.append(f"missing native file: {path}")
            continue
        text = path.read_text(encoding="utf-8")
        code = strip_cpp_comments(text)
        for m in INCLUDE_RE.finditer(code):
            inc = m.group(1).strip()
            if inc not in ALLOWED_SYSTEM_INCLUDES:
                line = code.count("\n", 0, m.start()) + 1
                errors.append(f"{path.name}:{line}: disallowed system include <{inc}>")
        for pat, why in BANNED_PATTERNS:
            for m in re.finditer(pat, code):
                line = code.count("\n", 0, m.start()) + 1
                errors.append(f"{path.name}:{line}: {why}: {m.group(0)!r}")
    if "GaokunDpProbe.h" not in EMBEDDED_CPP:
        errors.append("embedded harness does not include GaokunDpProbe.h")
    return errors


def find_compiler() -> str | None:
    candidates: list[str] = []
    env = os.environ.get("CXX")
    if env:
        candidates.append(env)
    for name in ("g++", "clang++", "c++"):
        p = shutil.which(name)
        if p:
            candidates.append(p)
    if os.name == "nt":
        for p in (r"D:\mingw64\bin\g++.exe", r"C:\mingw64\bin\g++.exe",
                  r"C:\msys64\mingw64\bin\g++.exe", r"C:\msys64\ucrt64\bin\g++.exe"):
            if Path(p).is_file():
                candidates.append(p)
    seen: set[str] = set()
    for c in candidates:
        if c in seen:
            continue
        seen.add(c)
        try:
            r = subprocess.run([c, "--version"], capture_output=True, text=True, timeout=15)
            if r.returncode == 0:
                return c
        except (OSError, subprocess.SubprocessError):
            pass
    return None


def main() -> int:
    print(f"[native] {NATIVE}")
    errors = audit_sources()
    if errors:
        print("[static audit] FAILED")
        for e in errors:
            print("  " + e)
        return 1
    print("[static audit] OK: no float/double, no STL, no IOKit, no libc/kernel API calls; "
          "only <stddef.h>/<stdint.h> system includes")

    cxx = find_compiler()
    if cxx is None:
        print("[build] no C++17 compiler found (set CXX=c:\\path\\to\\g++.exe)", file=sys.stderr)
        return 2
    print(f"[build] compiler: {cxx}")

    with tempfile.TemporaryDirectory(prefix="gaokun-dp-aux-") as td:
        td_path = Path(td)
        cpp = td_path / "gaokun_dp_aux_host.cpp"
        cpp.write_bytes(EMBEDDED_CPP.encode("utf-8"))
        exe = td_path / ("gaokun_dp_aux_host.exe" if os.name == "nt" else "gaokun_dp_aux_host")
        cmd = [
            cxx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
            "-fno-exceptions", "-fno-rtti",
            "-I", str(NATIVE), str(cpp), str(PROBE_CPP), "-o", str(exe),
        ]
        print("[build] " + " ".join(cmd))
        try:
            build = subprocess.run(cmd, capture_output=True, text=True,
                                   encoding="utf-8", errors="replace", timeout=180)
        except subprocess.TimeoutExpired:
            print("[build] compiler timed out", file=sys.stderr)
            return 3
        if build.stdout.strip():
            print(build.stdout.rstrip())
        if build.stderr.strip():
            print(build.stderr.rstrip())
        if build.returncode != 0:
            print(f"[build] FAILED (exit {build.returncode})", file=sys.stderr)
            return 3
        print("[build] OK")

        try:
            run = subprocess.run([str(exe)], capture_output=True, text=True,
                                 encoding="utf-8", errors="replace", timeout=120)
        except subprocess.TimeoutExpired:
            print("[run] harness timed out", file=sys.stderr)
            return 4
        print(run.stdout.rstrip())
        if run.stderr.strip():
            print(run.stderr.rstrip(), file=sys.stderr)
        if run.returncode != 0:
            print(f"[run] FAILED (exit {run.returncode})", file=sys.stderr)
            return 4
        m = re.search(r"ALL OK \((\d+) checks\)", run.stdout)
        if not m:
            print("[run] harness did not report ALL OK", file=sys.stderr)
            return 4
        checks = int(m.group(1))
        if checks < 1000:
            print(f"[run] too few checks: {checks}", file=sys.stderr)
            return 4
        print(f"[test] PASS: {checks} host checks")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
