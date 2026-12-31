#!/usr/bin/env python3
"""Host tests for Gaokun3 DP M2/M3: link, ownership/SBU, video, stream, display.

The script is self-contained: it audits the new native sources for kernel
constraints (no FP, STL, IOKit, libc or kernel API), writes the embedded C++17
harness to a temporary file, compiles it with the six new .cpp files and runs
it. The M1 AUX suite (tests/test_gaokun_dp_aux.py) is separate and still runs.

Covered by the embedded harness (1226 checks):
  * DPCD CR/EQ link trainer: TPS1/2/3/4, voltage/pre-emphasis adjustment,
    HBR3->HBR2 rate fallback, RBR lane fallback, EQ lane fallback, exhausted
    CR/EQ, ASSR, enhanced-frame bit, stream vs standalone pattern handling;
  * QMP0/QMP1 mainlink tables, PHY power-on handshake, swing/pre-emphasis,
    DP controller mainlink/pattern/READY, DISPCC link RCG + branches, C1
    address/orientation deltas (table-level only; no silicon claim);
  * ownership lease vs GaokunUsbStoreCore::ExternalPortTable (Store/Cover
    blocked while DP held); C0/C1 SBU GPIO164/47 normal/reverse/rollback;
  * EDID mode list/fallback/dedupe, broker hotplug/swap/vsync/topology,
    display error paths;
  * BGRA test patterns, DPU INTF0 timing (wide-bus OFF 1024x768 and 1080p60),
    DP P0 checkerboard TPG, DPU CTL2/VIG2/LM2/INTF0 solid+linear+flip+stop,
    DSI0/1 guard and fail-closed topology/busy/guard checks;
  * DP stream: pixel RCG M/N/D examples, MSA, MVID/NVID, simple TU, peripheral
    flush, SEND_VIDEO ready wait, C1 stream address deltas.

Hardware truth: no E Go device was available. These tests prove tables,
register writes and state-machine invariants only; every silicon-dependent
point is marked TODO(verify) in the sources and README.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NATIVE = Path(os.environ.get("GAOKUN_NATIVE_DIR", str(ROOT / "board" / "gaokun3" / "native")))

SOURCES = [
    "GaokunDpLink.cpp",
    "GaokunDpDisplay.cpp",
    "GaokunDpVideo.cpp",
    "GaokunDpDpu.cpp",
    "GaokunDpMainlink.cpp",
    "GaokunDpStream.cpp",
    "GaokunDpProvider.cpp",
    "GaokunDpSession.cpp",
    "GaokunDpGlue.cpp",
    "GaokunDpHotplug.cpp",
    "GaokunDpExtController.cpp",
]
HEADERS = [
    "GaokunDpAux.h", "GaokunDpPort.h", "GaokunDpLink.h", "GaokunDpOwnership.h",
    "GaokunDpSbu.h", "GaokunDpDisplay.h", "GaokunDpVideo.h", "GaokunDpDpu.h",
    "GaokunDpMainlink.h", "GaokunDpStream.h", "GaokunDpProvider.h",
    "GaokunDpSession.h",
    "GaokunDpGlue.h",
    "GaokunDpHotplug.h",
    "GaokunDpExtController.h",
]
AUDIT_FILES = HEADERS + SOURCES + ["GaokunUsb.h", "GaokunUsbStoreCore.h"]

# Kernel/freestanding constraints for the new DP modules. GaokunUsb.h is an
# existing IOKit header and is only checked for the new owner value; the
# StoreCore header is an existing host-testable pure header.
FORBIDDEN = [
    (r"\bstd::(vector|map|string|function|unique_ptr|shared_ptr|optional|array)\b", "STL container"),
    (r"#include\s*<(vector|map|string|iostream|functional|memory|algorithm|atomic|mutex|thread)>", "STL include"),
    (r"#include\s*<(IOKit|libkern|sys|kern|mach)/", "IOKit/kernel include in pure layer"),
    (r"\b(printf|snprintf|sprintf|memcpy|memset|malloc|free|new|delete)\s*\(", "libc/new/delete"),
    (r"\b(float|double)\b", "floating point"),
    (r"\bIOLog\b|\bIOSleep\b|\bIODelay\b", "IOKit call"),
]

EMBEDDED_CPP = r"""// Host tests for GaokunDpLink / GaokunDpSbuMux / GaokunDpOwnership.
// Embedded by tests/test_gaokun_dp_bringup.py.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "GaokunDpAux.h"
#include "GaokunDpDisplay.h"
#include "GaokunDpDpu.h"
#include "GaokunDpExtController.h"
#include "GaokunDpLink.h"
#include "GaokunDpMainlink.h"
#include "GaokunDpOwnership.h"
#include "GaokunDpPort.h"
#include "GaokunDpGlue.h"
#include "GaokunDpHotplug.h"
#include "GaokunDpProvider.h"
// Reference-counted IOKit stand-ins for the staged property builder.
#define GK_DP_PROPERTY_TEST
static int liveOS=0, allocFail=-1;
struct OSObject {
    int refs=1;
    std::vector<OSObject*> children;
    OSObject(){++liveOS;}
    virtual ~OSObject(){for(auto *v:children)v->release();--liveOS;}
    void release(){if(--refs==0)delete this;}
    bool setObject(OSObject *o){++o->refs;children.push_back(o);return true;}
    bool setObject(const char*,OSObject *o){return setObject(o);}
    static OSObject* withCapacity(unsigned){return allocFail--==0?nullptr:new OSObject;}
    static OSObject* withNumber(unsigned,unsigned){return withCapacity(0);}
    static OSObject* withCString(const char*){return withCapacity(0);}
    static OSObject* withBytes(const void*,unsigned){return withCapacity(0);}
};
using OSArray=OSObject;using OSNumber=OSObject;using OSDictionary=OSObject;
using OSString=OSObject;using OSData=OSObject;using OSSet=OSObject;
#include "GaokunDpNativeProperties.h"
extern "C" OSObject *native_legacy_ioav_timing(const void*,uint32_t,uint32_t){
    return OSObject::withCapacity(0);
}
extern "C" void native_legacy_ioav_timing_colors(OSObject *t,OSArray *c){t->setObject(c);}
extern "C" OSObject *native_legacy_ioav_color(uint32_t,uint32_t,uint32_t,uint32_t,
    uint32_t,uint32_t,bool,const OSDictionary*,const OSDictionary*,const OSDictionary*,const OSSet*){
    return OSObject::withCapacity(0);
}
#include "GaokunDpScanout.h"
#include "GaokunDpDesktop.h"
#include "GaokunDpSbu.h"
#include "GaokunDpSession.h"
#include "GaokunDpStream.h"
#include "GaokunDpVideo.h"
#include "GaokunUsbStoreCore.h"

using namespace GaokunDp;

static unsigned gChecks = 0, gFails = 0;
#define CHECK(x) do { ++gChecks; if (!(x)) { ++gFails; std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)
#define CHECK_EQ(a,b) do { ++gChecks; const auto _a=(a); const auto _b=(b); if (_a != _b) { ++gFails; std::printf("  FAIL %s:%d: %s == %s (got %lld vs %lld)\n", __FILE__, __LINE__, #a, #b, (long long)_a, (long long)_b); } } while (0)

// ---------------------------------------------------------------------------
// Mock DPCD sink + AUX/AHB controller for DpAux + DpLinkTrainer.
// ---------------------------------------------------------------------------
class MockLinkSink {
public:
    std::vector<uint8_t> dpcd;
    std::vector<uint32_t> delays;
    std::vector<uint8_t> patternsWritten;
    std::vector<std::pair<uint32_t, uint8_t>> dpcdWrites;
    uint32_t nowUs = 0, auxCtrl = 0, lastTrans = 0, limits = 0, timeoutCount = 0;
    uint32_t ahbMasks = 0, pending = 0;
    uint32_t statusReads = 0;
    uint8_t trainingPattern = 0, lastBw = 0, lastLanes = 0;
    uint8_t laneLevels[4] = {};
    std::function<void(MockLinkSink &, uint8_t[6])> statusGen;

    MockLinkSink() : dpcd(0x1000, 0) { reset(); }

    void reset() {
        std::fill(dpcd.begin(), dpcd.end(), 0);
        dpcd[0x000] = 0x14; // DPCD 1.4
        dpcd[0x001] = 0x1e; // HBR3
        dpcd[0x002] = 0xc4; // 4 lanes + TPS3 + enhanced framing
        dpcd[0x003] = 0x81; // TPS4 + 0.5% downspread
        dpcd[0x006] = 0x01; // ANSI 8b/10b
        dpcd[0x007] = 0x05;
        dpcd[0x00e] = 0x00; // training AUX read interval -> defaults
        pending = ahbMasks = auxCtrl = lastTrans = 0;
        trainingPattern = lastBw = lastLanes = 0;
        std::memset(laneLevels, 0, sizeof(laneLevels));
        statusReads = 0;
        statusGen = [](MockLinkSink &s, uint8_t st[6]) { s.statusCrEq(st, s.lastLanes, true, true); };
    }

    static uint32_t norm(uint32_t a) {
        if (a >= kDp0AhbBase && a < kDp0AhbBase + kDp0AhbLen) return a - kDp0AhbBase;
        if (a >= kDp0AuxBase && a < kDp0AuxBase + kDp0AuxLen) return a - kDp0AuxBase;
        return a;
    }

    void statusCrEq(uint8_t st[6], uint8_t lanes, bool cr, bool eq) const {
        std::memset(st, 0, 6);
        uint8_t b0 = 0, b1 = 0;
        for (uint8_t lane = 0; lane < lanes && lane < 4; ++lane) {
            const uint8_t v = (uint8_t)((cr ? 0x1u : 0u) | (eq ? 0x6u : 0u));
            if (lane < 2) b0 |= (uint8_t)(v << (4 * lane));
            else b1 |= (uint8_t)(v << (4 * (lane - 2)));
        }
        st[0] = b0; st[1] = b1;
        st[2] = eq ? 0x01u : 0x00u; // interlane alignment done
        st[4] = 0; st[5] = 0;
    }
    void statusFailingCr(uint8_t st[6], uint8_t lanes) const {
        statusCrEq(st, lanes, false, false);
        st[4] = 0xffu; st[5] = 0xffu; // request max v/p on every lane
    }
    // lanes 0/1 clock-recovery done, lanes 2/3 not (for lane fallback test).
    void statusPartialCr(uint8_t st[6]) const {
        std::memset(st, 0, 6);
        st[0] = 0x11u; // lane0 and lane1 CR done
    }

    uint32_t read32(uint32_t a) {
        switch (norm(a)) {
            case kDpAhbRegIntrStatus: return pending | ahbMasks;
            case kDpAuxRegCtrl: return auxCtrl;
            case kDpAuxRegTransCtrl: return lastTrans;
            case kDpAuxRegLimits: return limits;
            case kDpAuxRegTimeoutCount: return timeoutCount;
            case kDpAuxRegPhyIntStatus: return 0;
            case kDpAuxRegData: return readData();
            default: return 0;
        }
    }
    void write32(uint32_t a, uint32_t v) {
        const uint32_t n = norm(a);
        switch (n) {
            case kDpAhbRegIntrStatus:
                ahbMasks = v & kDpIntrAuxMaskBits;
                if (pending && (((v >> kDpIntrAckShift) & pending) != 0)) pending = 0;
                break;
            case kDpAuxRegCtrl:
                auxCtrl = v;
                if (v & kDpAuxCtrlReset) pending = 0;
                break;
            case kDpAuxRegTransCtrl:
                lastTrans = v;
                if (v & kDpAuxTransCtrlGo) onGo(v);
                break;
            case kDpAuxRegData: onDataWrite(v); break;
            case kDpAuxRegLimits: limits = v; break;
            case kDpAuxRegTimeoutCount: timeoutCount = v; break;
            default: break;
        }
    }
    void delayUs(uint32_t us) { nowUs += us; delays.push_back(us); }
    MmioBus bus() {
        return MmioBus{this, &thunkRead, &thunkWrite, &thunkDelay};
    }

private:
    std::vector<uint8_t> cmdBytes;
    bool cmdOpen = false, readPrimed = false;
    uint32_t readDiscard = 0, fifoPos = 0;
    std::vector<uint8_t> fifo;
    static uint32_t thunkRead(void *c, uint32_t a) { return static_cast<MockLinkSink *>(c)->read32(a); }
    static void thunkWrite(void *c, uint32_t a, uint32_t v) { static_cast<MockLinkSink *>(c)->write32(a, v); }
    static void thunkDelay(void *c, uint32_t u) { static_cast<MockLinkSink *>(c)->delayUs(u); }

    void onDataWrite(uint32_t val) {
        if (val == (kDpAuxDataIndexWrite | kDpAuxDataRead)) {
            readPrimed = true; readDiscard = 1; fifoPos = 0; return;
        }
        readPrimed = false;
        const uint8_t b = (uint8_t)((val & kDpAuxDataMask) >> kDpAuxDataOffset);
        if ((val & kDpAuxDataIndexWrite) != 0) { cmdBytes.clear(); cmdOpen = true; }
        if (cmdOpen) cmdBytes.push_back(b);
    }
    uint32_t readData() {
        if (!readPrimed) return 0;
        if (readDiscard) { --readDiscard; return 0; }
        if (fifoPos >= fifo.size()) return 0;
        const uint32_t idx = fifoPos++;
        return ((uint32_t)fifo[fifoPos - 1] << kDpAuxDataOffset) | (idx << kDpAuxDataIndexOffset);
    }
    void onGo(uint32_t val) {
        if (cmdBytes.size() < 4) return;
        const uint8_t *h = cmdBytes.data();
        const bool isRead = (h[0] & 0x10u) != 0;
        const bool native = (val & kDpAuxTransCtrlI2c) == 0;
        if (!native) return; // M2 link tests use native AUX only
        const uint32_t addr = ((uint32_t)(h[0] & 0x0fu) << 16) | ((uint32_t)h[1] << 8) | h[2];
        const uint32_t len = (uint32_t)h[3] + 1u;
        fifo.clear();
        if (isRead) {
            if (addr == kDpcdLane0_1Status && len == kDpLinkStatusSize) {
                uint8_t st[6];
                statusGen(*this, st);
                ++statusReads;
                for (uint32_t i = 0; i < 6; ++i) fifo.push_back(st[i]);
            } else {
                for (uint32_t i = 0; i < len; ++i)
                    fifo.push_back((addr + i < dpcd.size()) ? dpcd[addr + i] : 0);
            }
        } else {
            for (uint32_t i = 0; i < len; ++i) {
                if (i + 4u >= cmdBytes.size()) break;
                const uint32_t a = addr + i;
                const uint8_t v = cmdBytes[4u + i];
                if (a < dpcd.size()) dpcd[a] = v;
                dpcdWrites.emplace_back(a, v);
                if (a >= kDpcdTrainingLane0Set && a < kDpcdTrainingLane0Set + 4)
                    laneLevels[a - kDpcdTrainingLane0Set] = v;
                if (a == kDpcdTrainingPatternSet) {
                    trainingPattern = v;
                    patternsWritten.push_back(v & 0x0f);
                }
                if (a == kDpcdLinkBwSet) lastBw = v;
                if (a == kDpcdLaneCountSet) lastLanes = (uint8_t)(v & 0x0fu);
            }
        }
        pending = kDpIntrAuxXferDone;
    }
};

// ---------------------------------------------------------------------------
// Simple TLMM mock for SBU tests.
// ---------------------------------------------------------------------------
class MockTlmm {
public:
    std::map<uint32_t, uint32_t> regs;
    std::vector<uint32_t> delays;
    bool ignoreNextCtlWrite = false;
    uint32_t read32(uint32_t a) {
        auto it = regs.find(a);
        return it == regs.end() ? 0u : it->second;
    }
    void write32(uint32_t a, uint32_t v) {
        if (a == tlmmGpioCtlAddr(kTlmmGpioSbuC0) && ignoreNextCtlWrite) {
            ignoreNextCtlWrite = false;
            return;
        }
        regs[a] = v;
    }
    void delayUs(uint32_t us) { delays.push_back(us); }
    MmioBus bus() { return MmioBus{this, &r, &w, &d}; }
private:
    static uint32_t r(void *c, uint32_t a) { return static_cast<MockTlmm *>(c)->read32(a); }
    static void w(void *c, uint32_t a, uint32_t v) { static_cast<MockTlmm *>(c)->write32(a, v); }
    static void d(void *c, uint32_t u) { static_cast<MockTlmm *>(c)->delayUs(u); }
};

// ---------------------------------------------------------------------------
// Link tests.
// ---------------------------------------------------------------------------
struct PhyCapture {
    int configureCalls = 0;
    int patternCalls = 0;
    int swingCalls = 0;
    int resetCalls = 0;
    std::vector<uint32_t> rates;
    std::vector<uint8_t> lanes;
    std::vector<uint8_t> patterns;
    std::vector<std::pair<uint8_t, uint8_t>> swings;
    bool failConfigure = false;
    int failPatternCalls = 0; // fail this many non-zero TPS arm calls first
};

static bool capConfigure(void *ctx, uint32_t rate, uint8_t lanes, bool enhanced, bool ssc) {
    auto *c = static_cast<PhyCapture *>(ctx);
    ++c->configureCalls;
    c->rates.push_back(rate); c->lanes.push_back(lanes);
    (void)enhanced; (void)ssc;
    return !c->failConfigure;
}
static bool capPattern(void *ctx, uint8_t pattern) {
    auto *c = static_cast<PhyCapture *>(ctx);
    ++c->patternCalls; c->patterns.push_back(pattern);
    if (pattern != 0u && c->failPatternCalls > 0) {
        --c->failPatternCalls;
        return false;
    }
    return true;
}
static bool capSwing(void *ctx, uint8_t v, uint8_t p) {
    auto *c = static_cast<PhyCapture *>(ctx);
    ++c->swingCalls; c->swings.emplace_back(v, p);
    return true;
}
static void capReset(void *ctx) { ++static_cast<PhyCapture *>(ctx)->resetCalls; }

static DpLinkPhyOps captureOps(PhyCapture &c) {
    DpLinkPhyOps ops{};
    ops.ctx = &c;
    ops.configureLink = &capConfigure;
    ops.setPattern = &capPattern;
    ops.setSwing = &capSwing;
    ops.resetLink = &capReset;
    return ops;
}

static DpDpcdInfo sinkCaps(const MockLinkSink &s) {
    DpDpcdInfo d;
    parseDpcd(s.dpcd.data(), d);
    return d;
}

static DpLinkError train(MockLinkSink &s, PhyCapture &c, const DpLinkConfig &cfg,
                         DpLinkResult &out) {
    MmioBus bus = s.bus();
    DpAuxConfig acfg;
    acfg.pollStepUs = 1; acfg.pollTimeoutUs = 2000;
    DpAux aux(bus, acfg);
    const DpAuxStatus initStatus = aux.init();
    if (initStatus != DpAuxStatus::Ok) {
        return DpLinkError::InvalidCaps;
    }
    DpLinkTrainer trainer(aux, captureOps(c), cfg);
    return trainer.run(sinkCaps(s), out);
}

static void testLinkSuccess() {
    std::printf("[link success: HBR3 4 lanes TPS4]\n");
    MockLinkSink s;
    PhyCapture c;
    DpLinkConfig cfg; cfg.shortTrainingDelays = true;
    DpLinkResult out;
    CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::Ok);
    CHECK_EQ(out.trainedRateKbps, kDpRateHbr3Kbps);
    CHECK_EQ(out.trainedLanes, 4u);
    CHECK_EQ(out.trainingPattern, kDpTrainingPattern4);
    CHECK(out.patternCleared);
    CHECK(out.enhancedFraming);
    CHECK(out.ssc);
    CHECK_EQ(out.attempts, 1u);
    CHECK_EQ(out.configureCount, 1u);
    CHECK_EQ(c.configureCalls, 1);
    CHECK_EQ(c.rates.size(), 1u); CHECK_EQ(c.rates[0], kDpRateHbr3Kbps);
    CHECK_EQ(c.lanes[0], 4u);
    CHECK(out.crAttempts >= 1u);
    CHECK(out.eqAttempts >= 1u);
    CHECK_EQ(s.dpcd[kDpcdLinkBwSet], kDpLinkBwHbr3);
    CHECK_EQ(s.dpcd[kDpcdLaneCountSet], (uint8_t)(4u | kDpLaneCountEnhancedFrame));
    CHECK_EQ(s.dpcd[kDpcdDownspreadCtrl], kDpSpreadAmp0_5);
    CHECK_EQ(s.dpcd[kDpcdMainLinkCodingSet], kDpSetAnsi8b10b);
    CHECK_EQ(s.dpcd[kDpcdTrainingPatternSet] & 0x0f, 0u);
    // Pattern sequence: TPS1 -> TPS4 -> disable.
    CHECK_EQ(c.patterns.size(), 3u);
    CHECK_EQ(c.patterns[0], 1u); CHECK_EQ(c.patterns[1], 4u); CHECK_EQ(c.patterns[2], 0u);
    bool sawTps1 = false, sawTps4 = false;
    for (auto &p : s.patternsWritten) {
        if (p == 1u) sawTps1 = true;
        if (p == 7u) sawTps4 = true; // TPS4 does not set scrambling-disable bit
    }
    CHECK(sawTps1); CHECK(sawTps4);
    // 0x102 TPS1 includes DP_LINK_SCRAMBLING_DISABLE; TPS4 is raw 7.
    bool sawTps1Raw = false;
    for (auto &w : s.dpcdWrites)
        if (w.first == kDpcdTrainingPatternSet && w.second == (1u | kDpLinkScramblingDisable)) sawTps1Raw = true;
    CHECK(sawTps1Raw);
    CHECK(c.swingCalls >= 1);

    // TPS3/TPS2 selection when TPS4 is disabled/unavailable.
    MockLinkSink s3; s3.dpcd[0x003] = 0x01; // no TPS4; 0.5% downspread
    PhyCapture c3; DpLinkResult o3;
    CHECK_EQ((int)train(s3, c3, cfg, o3), (int)DpLinkError::Ok);
    CHECK_EQ(o3.trainingPattern, kDpTrainingPattern3);
    CHECK_EQ(s3.dpcd[kDpcdTrainingPatternSet] & 0xf, 0u);
    MockLinkSink s2; s2.dpcd[0x002] = 0x04; s2.dpcd[0x003] = 0x00;
    PhyCapture c2; DpLinkResult o2;
    CHECK_EQ((int)train(s2, c2, cfg, o2), (int)DpLinkError::Ok);
    CHECK_EQ(o2.trainingPattern, kDpTrainingPattern2);
    CHECK(!o2.enhancedFraming); CHECK(!o2.ssc);
    // Linux always sets ENHANCED_FRAME_EN in DPCD 0x101, even when the sink's
    // capability bit is clear; controller/out.enhancedFraming stays false.
    CHECK_EQ(s2.dpcd[kDpcdLaneCountSet], 0x84u);
    CHECK_EQ(s2.dpcd[kDpcdDownspreadCtrl], 0u);

    // ASSR capability (DPCD 0x00d bit0) -> 0x10a=1 before CR.
    MockLinkSink sa; sa.dpcd[0x00d] = 0x01;
    PhyCapture ca; DpLinkResult oa;
    CHECK_EQ((int)train(sa, ca, cfg, oa), (int)DpLinkError::Ok);
    CHECK_EQ(sa.dpcd[kDpcdEdpConfigSet], 0x01u);
    // Stream-mode training leaves the sink pattern armed until on_stream.
    MockLinkSink ss; PhyCapture cs; DpLinkConfig streamCfg; streamCfg.shortTrainingDelays = true;
    streamCfg.clearPatternOnSuccess = false; DpLinkResult os;
    CHECK_EQ((int)train(ss, cs, streamCfg, os), (int)DpLinkError::Ok);
    CHECK(!os.patternCleared);
    CHECK_EQ(ss.dpcd[kDpcdTrainingPatternSet], 0x07u); // TPS4 still armed
}

static void testR5Diagnostic() {
    DpLinkConfig cfg;
    cfg.desiredRateKbps = kDpRateRbrKbps;
    cfg.desiredLanes = 4;
    cfg.allowTps3 = cfg.allowTps4 = false;
    cfg.singleAttempt = true;
    MockLinkSink s; PhyCapture c; DpLinkResult out;
    CHECK_EQ(train(s,c,cfg,out),DpLinkError::Ok);
    CHECK_EQ(out.trainedRateKbps,kDpRateRbrKbps);
    CHECK_EQ(out.trainedLanes,4u);
    CHECK_EQ(out.trainingPattern,kDpTrainingPattern2);
    MockLinkSink bad; PhyCapture cap;
    bad.statusGen=[](MockLinkSink &m,uint8_t st[6]) {
        m.statusFailingCr(st,m.lastLanes);
        st[4]=st[5]=(m.dpcdWrites.size()%2)?0x11:0x22;
    };
    cfg.desiredRateKbps=kDpRateHbr2Kbps;
    CHECK_EQ(train(bad,cap,cfg,out),DpLinkError::ClockRecoveryFailed);
    CHECK_EQ(out.attempts,1u);
    CHECK_EQ(out.fallbacks,0u);
    CHECK(out.crAttempts<=16);
    CHECK_EQ(cap.resetCalls,1);
}
static void testLinkFallbackRate() {
    std::printf("[link fallback: HBR3 CR fail -> HBR2]\n");
    MockLinkSink s;
    s.statusGen = [](MockLinkSink &m, uint8_t st[6]) {
        if (m.lastBw == kDpLinkBwHbr3) m.statusFailingCr(st, m.lastLanes);
        else m.statusCrEq(st, m.lastLanes, true, true);
    };
    PhyCapture c; DpLinkConfig cfg; cfg.shortTrainingDelays = true;
    DpLinkResult out;
    CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::Ok);
    CHECK_EQ(out.trainedRateKbps, kDpRateHbr2Kbps);
    CHECK_EQ(out.trainedLanes, 4u);
    CHECK_EQ(out.fallbacks, 1u);
    CHECK_EQ(out.attempts, 2u);
    CHECK_EQ(c.configureCalls, 2);
    CHECK_EQ(c.rates[0], kDpRateHbr3Kbps); CHECK_EQ(c.rates[1], kDpRateHbr2Kbps);
    CHECK_EQ(s.dpcd[kDpcdLinkBwSet], kDpLinkBwHbr2);
    CHECK_EQ(s.dpcd[kDpcdTrainingPatternSet] & 0xf, 0u);
    CHECK_EQ(out.finalLinkStatus[2] & 1u, 1u);
}

static void testLinkFallbackLaneCr() {
    std::printf("[link fallback: CR lanes4 fails, lanes2 ok at RBR]\n");
    MockLinkSink s;
    s.dpcd[0x001] = kDpLinkBwRbr;
    s.statusGen = [](MockLinkSink &m, uint8_t st[6]) {
        if (m.lastLanes == 4u) m.statusPartialCr(st);
        else m.statusCrEq(st, m.lastLanes, true, true);
    };
    PhyCapture c; DpLinkConfig cfg; cfg.shortTrainingDelays = true;
    DpLinkResult out;
    CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::Ok);
    CHECK_EQ(out.trainedRateKbps, kDpRateRbrKbps);
    CHECK_EQ(out.trainedLanes, 2u);
    CHECK_EQ(out.fallbacks, 1u);
    CHECK_EQ(out.attempts, 2u);
    CHECK_EQ(s.dpcd[kDpcdLinkBwSet], kDpLinkBwRbr);
    CHECK_EQ(s.dpcd[kDpcdLaneCountSet], (uint8_t)(2u | kDpLaneCountEnhancedFrame));
}

static void testLinkFallbackLaneEq() {
    std::printf("[link fallback: EQ lanes4 fails -> lanes2]\n");
    MockLinkSink s;
    s.statusGen = [](MockLinkSink &m, uint8_t st[6]) {
        if (m.trainingPattern == kDpTrainingPattern1) {
            m.statusCrEq(st, m.lastLanes, true, true);
        } else if (m.lastLanes > 2u) {
            m.statusCrEq(st, m.lastLanes, true, false); // CR ok, EQ not done
        } else {
            m.statusCrEq(st, m.lastLanes, true, true);
        }
    };
    PhyCapture c; DpLinkConfig cfg; cfg.shortTrainingDelays = true;
    DpLinkResult out;
    CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::Ok);
    CHECK_EQ(out.trainedRateKbps, kDpRateHbr3Kbps);
    CHECK_EQ(out.trainedLanes, 2u);
    CHECK_EQ(out.fallbacks, 1u);
    CHECK_EQ(out.attempts, 2u);
    CHECK_EQ(s.dpcd[kDpcdLaneCountSet], (uint8_t)(2u | kDpLaneCountEnhancedFrame));
}

static void testLinkFailures() {
    std::printf("[link failure: CR exhausted / EQ exhausted]\n");
    {
        MockLinkSink s;
        s.statusGen = [](MockLinkSink &m, uint8_t st[6]) { m.statusFailingCr(st, m.lastLanes); };
        PhyCapture c; DpLinkConfig cfg; cfg.shortTrainingDelays = true;
        DpLinkResult out;
        CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::ClockRecoveryFailed);
        CHECK_EQ(out.error, DpLinkError::ClockRecoveryFailed);
        CHECK_EQ(out.fallbacks, 3u); // HBR3->HBR2->HBR->RBR, then no lanes recover
        CHECK_EQ(out.attempts, 4u);
        CHECK_EQ(s.dpcd[kDpcdTrainingPatternSet] & 0x0f, 0u);
        CHECK_EQ(c.resetCalls, 1);
    }
    {
        MockLinkSink s;
        s.statusGen = [](MockLinkSink &m, uint8_t st[6]) {
            if (m.trainingPattern == kDpTrainingPattern1) m.statusCrEq(st, m.lastLanes, true, true);
            else m.statusCrEq(st, m.lastLanes, true, false);
        };
        s.dpcd[0x001] = kDpLinkBwRbr;
        PhyCapture c; DpLinkConfig cfg;
        cfg.shortTrainingDelays = true; cfg.desiredLanes = 1; // 1 lane: no lane fallback
        DpLinkResult out;
        CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::ChannelEqualizationFailed);
        CHECK_EQ(out.attempts, 1u);
        CHECK_EQ(out.trainedLanes, 0u);
        CHECK_EQ(s.dpcd[kDpcdTrainingPatternSet] & 0x0f, 0u);
        CHECK_EQ(c.resetCalls, 1);
    }
    {
        // configureLink failing is terminal and must not be retried as CR/EQ.
        MockLinkSink s; PhyCapture c; c.failConfigure = true;
        DpLinkConfig cfg; cfg.shortTrainingDelays = true;
        DpLinkResult out;
        CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::ConfigureLinkFailed);
        CHECK_EQ(out.attempts, 1u);
    }
    {
        // Transient TPS arm failure: one controller retry recovers.
        MockLinkSink s; PhyCapture c; c.failPatternCalls = 1;
        DpLinkConfig cfg; cfg.shortTrainingDelays = true;
        DpLinkResult out;
        CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::Ok);
        CHECK_EQ(out.attempts, 1u);
        CHECK_EQ(out.patternRetries, 1u);
        CHECK_EQ(out.configureCount, 1u);
        CHECK_EQ(s.dpcd[kDpcdTrainingPatternSet] & 0x0f, 0u);
    }
    {
        // Persistent TPS1 arm failure: bounded to 3 tries, terminal error.
        MockLinkSink s; PhyCapture c; c.failPatternCalls = 99;
        DpLinkConfig cfg; cfg.shortTrainingDelays = true;
        DpLinkResult out;
        CHECK_EQ((int)train(s, c, cfg, out), (int)DpLinkError::TrainingPatternFailed);
        CHECK_EQ(out.patternRetries, 2u);
        CHECK_EQ(out.patternSourceTimeouts, 3u);
        CHECK_EQ(out.patternAuxFailures, 0u);
        CHECK_EQ(out.attempts, 1u);
        CHECK_EQ(c.resetCalls, 1);
        CHECK_EQ(c.failPatternCalls, 96);
    }
    {
        // Bad caps/config.
        MockLinkSink s;
        DpDpcdInfo bad;
        MmioBus bus = s.bus(); DpAuxConfig acfg; DpAux aux(bus, acfg);
        CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
        PhyCapture pc; DpLinkTrainer t(aux, captureOps(pc), DpLinkConfig{});
        DpLinkResult badOut;
        CHECK_EQ((int)t.run(bad, badOut), (int)DpLinkError::InvalidCaps);
        DpDpcdInfo good = sinkCaps(s);
        DpLinkConfig badcfg; badcfg.desiredRateKbps = 12345u;
        DpLinkTrainer t2(aux, captureOps(pc), badcfg);
        DpLinkResult o; CHECK_EQ((int)t2.run(good, o), (int)DpLinkError::InvalidConfig);
        DpLinkConfig badlanes; badlanes.desiredLanes = 3u;
        PhyCapture c; DpLinkTrainer t3(aux, captureOps(c), badlanes);
        CHECK_EQ((int)t3.run(good, o), (int)DpLinkError::Ok);
        CHECK_EQ(o.trainedLanes, 2u); // normalized down to 2
        CHECK_EQ(o.trainedRateKbps, kDpRateHbr3Kbps);
    }
}

static void testPureLinkHelpers() {
    std::printf("[link pure helpers]\n");
    CHECK_EQ(dpLinkBwCodeToRate(dpLinkRateToBwCode(kDpRateHbr3Kbps)), kDpRateHbr3Kbps);
    CHECK_EQ(dpLinkBwCodeToRate(dpLinkRateToBwCode(kDpRateHbr2Kbps)), kDpRateHbr2Kbps);
    CHECK_EQ(dpLinkNextLowerRate(kDpRateHbr3Kbps), kDpRateHbr2Kbps);
    CHECK_EQ(dpLinkNextLowerRate(kDpRateRbrKbps), 0u);
    uint8_t st[6] = {};
    st[0] = 0x11u; // lanes0/1 CR done only
    CHECK(dpLinkClockRecoveryOk(st, 2));
    CHECK(!dpLinkClockRecoveryOk(st, 4));
    st[0] = 0x77u; st[1] = 0x77u; st[2] = 0x01u;
    CHECK(dpLinkChannelEqOk(st, 4));
    st[2] = 0u;
    CHECK(!dpLinkChannelEqOk(st, 4));
    st[2] = 0x01u; st[1] = 0x70u; // lane2 lacks CR done
    CHECK(!dpLinkChannelEqOk(st, 4));
    CHECK(dpLinkChannelEqOk(st, 2));
    // Adjust levels: lane0 v=1,p=2; lane1 v=2,p=0 => v=2,p=max(2,0) then p<=3-2=1.
    st[4] = (uint8_t)((0x01u | (0x02u << 2)) | ((0x02u | (0x00u << 2)) << 4));
    uint8_t v = 0, p = 0;
    dpLinkAdjustLevels(st, 4, v, p);
    CHECK_EQ(v, 2u); CHECK_EQ(p, 1u);
    // v=3 lane forces p=0 (allowed p = 3-v).
    st[4] = (uint8_t)(0x03u | (0x03u << 4));
    v = 0; p = 3; dpLinkAdjustLevels(st, 2, v, p);
    CHECK_EQ(v, 3u); CHECK_EQ(p, 0u);
    CHECK_EQ(dpLinkLaneCountSetValue(4, true), 0x84u);
    CHECK_EQ(dpLinkLaneCountSetValue(2, false), 0x02u);
}

// ---------------------------------------------------------------------------
// SBU / ownership tests.
// ---------------------------------------------------------------------------
static void testSbu() {
    std::printf("[SBU C0=GPIO164 / C1=GPIO47]\n");
    CHECK_EQ(dpPortMap(0u)->sbuGpio, 164u);
    CHECK_EQ(dpPortMap(1u)->sbuGpio, 47u);
    CHECK(dpPortMap(2u) == nullptr);
    CHECK_EQ(dpPortMap(0u)->dpAhbBase, 0x0ae90000u);
    CHECK_EQ(dpPortMap(1u)->dpAhbBase, 0x0ae98000u);
    CHECK_EQ(dpPortMap(0u)->qmpBase, 0x088eb000u);
    CHECK_EQ(dpPortMap(1u)->qmpBase, 0x08903000u);
    CHECK_EQ(dpPortMap(0u)->dpuIntfBase, 0x0ae35000u);
    CHECK_EQ(dpPortMap(1u)->dpuIntfBase, 0x0ae39000u);
    CHECK_EQ(dpPortMap(0u)->gccUsb30Gdsc, 0x0000f004u);
    CHECK_EQ(dpPortMap(1u)->gccUsb30Gdsc, 0x00010004u);
    CHECK_EQ(kDpPortC1.dispccAuxCbcr, 0x20a0u);
    CHECK_EQ(kDpPortC1.dispccAuxCmdRcg, 0x22d0u);
    CHECK_EQ(kDpPortC1.dispccAuxCfgRcg, 0x22d4u);
    CHECK_EQ(kDpPortC1.gccAuxCbcr, 0x10054u);
    CHECK_EQ(kDpPortC1.gccAuxCmdRcg, 0x10068u);

    {
        MockTlmm hw;
        hw.regs[tlmmGpioCtlAddr(164u)] = 0x00000440u;
        hw.regs[tlmmGpioIoAddr(164u)] = 0x00000001u;
        MmioBus bus = hw.bus();
        DpSbuMux sbu(bus, kDpPortC0);
        CHECK_EQ((int)sbu.configure(0), (int)DpSbuError::Ok);
        CHECK(sbu.configured());
        CHECK_EQ(sbu.ctlAddress(), tlmmGpioCtlAddr(164u));
        CHECK_EQ(hw.regs[tlmmGpioCtlAddr(164u)], (0x00000440u & ~0x3dfu) | 0x3c0u);
        CHECK_EQ(hw.regs[tlmmGpioIoAddr(164u)] & 2u, 0u); // normal = low
        CHECK_EQ((int)sbu.restore(), (int)DpSbuError::Ok);
        CHECK_EQ(hw.regs[tlmmGpioCtlAddr(164u)], 0x00000440u);
        CHECK_EQ(hw.regs[tlmmGpioIoAddr(164u)], 1u);
    }
    {
        MockTlmm hw;
        hw.regs[tlmmGpioCtlAddr(47u)] = 0x00000440u;
        hw.regs[tlmmGpioIoAddr(47u)] = 0x00000001u;
        MmioBus bus = hw.bus();
        DpSbuMux sbu(bus, kDpPortC1);
        CHECK_EQ((int)sbu.configure(1), (int)DpSbuError::Ok);
        CHECK_EQ(sbu.level(), 1u);
        CHECK_EQ(hw.regs[tlmmGpioIoAddr(47u)] & 2u, 2u); // reverse = high
        CHECK_EQ((int)sbu.restore(), (int)DpSbuError::Ok);
        CHECK_EQ(hw.regs[tlmmGpioCtlAddr(47u)], 0x00000440u);
        CHECK_EQ(hw.regs[tlmmGpioIoAddr(47u)], 1u);
    }
    {
        // One-shot ignored ctl write: readback fails, but restore still works.
        MockTlmm hw;
        hw.regs[tlmmGpioCtlAddr(164u)] = 0x00000440u;
        hw.regs[tlmmGpioIoAddr(164u)] = 0x00000001u;
        hw.ignoreNextCtlWrite = true;
        MmioBus bus = hw.bus();
        DpSbuMux sbu(bus, kDpPortC0);
        CHECK_EQ((int)sbu.configure(0), (int)DpSbuError::ReadbackMismatch);
        CHECK_EQ((int)sbu.restore(), (int)DpSbuError::Ok);
        CHECK_EQ(hw.regs[tlmmGpioCtlAddr(164u)], 0x00000440u);
        CHECK_EQ(hw.regs[tlmmGpioIoAddr(164u)], 1u);
    }
}

struct OwnerTableCtx { GaokunUsbStoreCore::ExternalPortTable table; };

static bool tableTry(void *ctx, uint8_t port) {
    return static_cast<OwnerTableCtx *>(ctx)->table.tryClaim(
        port, GaokunUsbStoreCore::ExternalPortOwner::Dp);
}
static bool tableRelease(void *ctx, uint8_t port) {
    return static_cast<OwnerTableCtx *>(ctx)->table.release(
        port, GaokunUsbStoreCore::ExternalPortOwner::Dp);
}
static uint32_t tableOwner(void *ctx, uint8_t port) {
    return static_cast<uint32_t>(
        static_cast<OwnerTableCtx *>(ctx)->table.owner(port));
}
static DpOwnerOps tableOps(OwnerTableCtx &c) {
    DpOwnerOps o{};
    o.ctx = &c; o.tryClaim = &tableTry; o.release = &tableRelease; o.owner = &tableOwner;
    return o;
}

static void testOwnership() {
    std::printf("[ownership lease + USB3/DP exclusion]\n");
    OwnerTableCtx ctx;
    DpOwnerOps ops = tableOps(ctx);
    DpPortLease lease, second;
    auto r = lease.acquire(ops, 0u);
    CHECK_EQ((int)r.status, (int)DpLeaseStatus::Held);
    CHECK(r.held && lease.held());
    CHECK_EQ(tableOwner(&ctx, 0u), 4u);
    // Store/Cover cannot claim while DP owns the port.
    CHECK(!ctx.table.tryClaim(0u, GaokunUsbStoreCore::ExternalPortOwner::Cover));
    CHECK(!ctx.table.tryClaim(0u, GaokunUsbStoreCore::ExternalPortOwner::UsbStore));
    // Second DP lease is refused and does not steal.
    auto r2 = second.acquire(ops, 0u);
    CHECK_EQ((int)r2.status, (int)DpLeaseStatus::PortBusy);
    CHECK(!second.held());
    CHECK_EQ(r2.previousOwner, 4u);
    // Release restores Free; then Cover can claim, and DP must refuse.
    CHECK(lease.release());
    CHECK(!lease.held());
    CHECK_EQ(tableOwner(&ctx, 0u), 0u);
    CHECK(ctx.table.tryClaim(0u, GaokunUsbStoreCore::ExternalPortOwner::Cover));
    auto r3 = lease.acquire(ops, 0u);
    CHECK_EQ((int)r3.status, (int)DpLeaseStatus::PortBusy);
    CHECK_EQ(r3.previousOwner, 2u);
    CHECK(ctx.table.release(0u, GaokunUsbStoreCore::ExternalPortOwner::Cover));
    // Quarantine blocks DP.
    ctx.table.quarantine(0u);
    auto r4 = lease.acquire(ops, 0u);
    CHECK_EQ((int)r4.status, (int)DpLeaseStatus::PortBusy);
    CHECK_EQ(r4.previousOwner, 3u);
    // Port 1 is independent.
    auto r5 = lease.acquire(ops, 1u);
    CHECK_EQ((int)r5.status, (int)DpLeaseStatus::Held);
    CHECK_EQ(tableOwner(&ctx, 0u), 3u);
    CHECK_EQ(tableOwner(&ctx, 1u), 4u);
    CHECK(lease.release());
    // Invalid port is rejected without touching the table.
    auto r6 = lease.acquire(ops, 2u);
    CHECK_EQ((int)r6.status, (int)DpLeaseStatus::InvalidPort);
}

// ---------------------------------------------------------------------------
// Display broker tests: EDID mode list, hotplug, swaps, vsync, topology.
// ---------------------------------------------------------------------------
struct DispEvents {
    int hotplug = 0, modeChanged = 0, swapsCompleted = 0, swapsFailed = 0;
    int vsync = 0, topology = 0;
    bool lastConnected = false;
    uint32_t lastModeCount = 0, lastPreferred = 0;
    uint16_t lastW = 0, lastH = 0;
    uint32_t lastSeq = 0;
    uint64_t lastTimestamp = 0;
    DpTopology lastTopology = DpTopology::Extended;
    std::vector<std::string> log;
};
static void evHotplug(void *ctx, bool connected, uint32_t count, uint8_t pref) {
    auto *e = static_cast<DispEvents *>(ctx);
    ++e->hotplug; e->lastConnected = connected; e->lastModeCount = count; e->lastPreferred = pref;
    e->log.push_back(connected ? "hotplug-on" : "hotplug-off");
}
static void evMode(void *ctx, const DpDisplayMode &m) {
    auto *e = static_cast<DispEvents *>(ctx);
    ++e->modeChanged; e->lastW = m.width; e->lastH = m.height;
    e->log.push_back("mode");
}
static void evSwap(void *ctx, uint32_t seq, bool ok) {
    auto *e = static_cast<DispEvents *>(ctx);
    if (ok) ++e->swapsCompleted; else ++e->swapsFailed;
    e->lastSeq = seq; e->log.push_back(ok ? "swap-ok" : "swap-fail");
}
static void evVsync(void *ctx, uint64_t ts) {
    auto *e = static_cast<DispEvents *>(ctx);
    ++e->vsync; e->lastTimestamp = ts; e->log.push_back("vsync");
}
static void evTopo(void *ctx, DpTopology t) {
    auto *e = static_cast<DispEvents *>(ctx);
    ++e->topology; e->lastTopology = t; e->log.push_back("topo");
}

static DpEdidReadResult makeEdid2() {
    DpEdidReadResult r{};
    r.transport = DpAuxStatus::Ok; r.parse = EdidError::Ok;
    r.blocksRead = 1;
    r.info.valid = true;
    r.info.modeCount = 2;
    DpVideoMode a{};
    a.pixelClockKHz = 148500; a.hActive = 1920; a.hFrontPorch = 88; a.hSyncWidth = 44;
    a.hBackPorch = 148; a.hTotal = 2200; a.vActive = 1080; a.vFrontPorch = 4;
    a.vSyncWidth = 5; a.vBackPorch = 36; a.vTotal = 1125; a.refreshMilliHz = 60000;
    a.hSyncPositive = true; a.vSyncPositive = true;
    DpVideoMode b{};
    b.pixelClockKHz = 74250; b.hActive = 1280; b.hFrontPorch = 110; b.hSyncWidth = 40;
    b.hBackPorch = 220; b.hTotal = 1650; b.vActive = 720; b.vFrontPorch = 5;
    b.vSyncWidth = 5; b.vBackPorch = 20; b.vTotal = 750; b.refreshMilliHz = 60000;
    b.hSyncPositive = true; b.vSyncPositive = true;
    r.info.modes[0] = a; r.info.modes[1] = b;
    r.info.hasPreferredMode = true; r.info.preferredModeIndex = 0; r.info.preferredMode = a;
    return r;
}

static void testDisplayModes() {
    std::printf("[display EDID mode list]\n");
    DpModeList l;
    DpEdidReadResult e = makeEdid2();
    CHECK(dpBuildModeList(e, true, l));
    CHECK_EQ(l.count, 2u);
    CHECK_EQ(l.preferredIndex, 0u);
    CHECK(l.modes[0].preferred); CHECK(!l.modes[1].preferred);
    CHECK_EQ(l.modes[0].width, 1920u); CHECK_EQ(l.modes[0].height, 1080u);
    CHECK_EQ(l.modes[0].refreshMilliHz, 60000u);
    CHECK_EQ(l.modes[0].hTotal, 2200u); CHECK_EQ(l.modes[0].vTotal, 1125u);
    CHECK(dpModeFitsLink(l.modes[0], kDpRateHbr3Kbps, 4));
    CHECK(dpModeFitsLink(l.modes[0], kDpRateHbr2Kbps, 4));
    CHECK(!dpModeFitsLink(l.modes[0], kDpRateRbrKbps, 2));
    CHECK(dpModeFitsLink(l.modes[1], kDpRateRbrKbps, 2));

    // No DTD -> fallback modes only when allowed.
    DpEdidReadResult empty{};
    empty.info.valid = true;
    DpModeList f;
    CHECK(!dpBuildModeList(empty, false, f));
    CHECK_EQ(f.count, 0u);
    CHECK(dpBuildModeList(empty, true, f));
    CHECK_EQ(f.count, 2u); CHECK(f.usedFallback);
    CHECK_EQ(f.modes[0].width, 1920u); CHECK_EQ(f.modes[0].height, 1080u);
    CHECK_EQ(f.modes[1].width, 1280u); CHECK_EQ(f.modes[1].height, 720u);
    CHECK_EQ(f.modes[0].refreshMilliHz, 60000u);
    // Zero input refresh is derived from pixel clock and totals.
    DpEdidReadResult e2 = makeEdid2();
    e2.info.modes[0].refreshMilliHz = 0; e2.info.preferredMode.refreshMilliHz = 0;
    DpModeList l2; CHECK(dpBuildModeList(e2, false, l2));
    CHECK_EQ(l2.modes[0].refreshMilliHz, 60000u);

    // Duplicates collapse; an out-of-range preferred mode is still exposed.
    DpEdidReadResult dup = makeEdid2();
    dup.info.modeCount = 3;
    dup.info.modes[2] = dup.info.modes[0];
    dup.info.modes[2].pixelClockKHz = 148500;
    DpModeList ld; CHECK(dpBuildModeList(dup, false, ld));
    CHECK_EQ(ld.count, 2u);
    DpEdidReadResult many{};
    many.info.valid = true;
    many.info.modeCount = kEdidMaxModes;
    for (uint8_t i = 0; i < kEdidMaxModes; ++i) {
        many.info.modes[i] = many.info.modes[0];
        many.info.modes[i].hActive = (uint16_t)(1000 + i);
        many.info.modes[i].hTotal = (uint16_t)(1200 + i);
        many.info.modes[i].vActive = 1000;
        many.info.modes[i].vTotal = 1100;
        many.info.modes[i].pixelClockKHz = 100000;
    }
    many.info.modes[5].pixelClockKHz = 150000;
    many.info.hasPreferredMode = true;
    many.info.preferredModeIndex = 5;
    many.info.preferredMode = many.info.modes[5];
    DpModeList lm; CHECK(dpBuildModeList(many, false, lm));
    CHECK_EQ(lm.count, kDpDisplayMaxModes);
    CHECK(lm.modes[lm.preferredIndex].preferred);
    CHECK_EQ(lm.modes[lm.preferredIndex].width, 1005u);
    uint8_t prefCount = 0;
    for (uint8_t i = 0; i < lm.count; ++i) if (lm.modes[i].preferred) ++prefCount;
    CHECK_EQ(prefCount, 1u);

    // Capacity filter: first-light 1-LM DPU only drives width <= 1080.
    DpModeList lf = l2; // 1080p60 + 720p60
    DpDisplayLimits lim;
    lim.maxWidth = 1080u; lim.maxHeight = 1080u;
    lim.linkRateKbps = kDpRateHbr2Kbps; lim.lanes = 4u;
    DpDisplayLimits defaultLim;
    CHECK_EQ(defaultLim.maxWidth, 2560u);
    CHECK_EQ(defaultLim.maxHeight, 1440u);
    DpModeList ldef = l2;
    CHECK_EQ(dpApplyDisplayLimits(ldef, defaultLim), 2u); // 1080p+720p via 2-LM path
    CHECK_EQ(dpApplyDisplayLimits(lf, lim), 0u);
    CHECK_EQ(lf.count, 0u);
    // Allow 720-wide: 1080p dropped, 720p remains and becomes preferred.
    DpDisplayLimits lim720 = lim; lim720.maxWidth = 1280u; lim720.maxHeight = 720u;
    DpModeList lf2 = l2;
    CHECK_EQ(dpApplyDisplayLimits(lf2, lim720), 1u);
    CHECK_EQ(lf2.modes[0].width, 1280u);
    CHECK(lf2.modes[0].preferred); CHECK_EQ(lf2.preferredIndex, 0u);
    // Broker with first-light limits: only 1080p in EDID -> safe 1024x768 fallback.
    DispEvents lev;
    DpDisplayCallbacks lcb{};
    lcb.ctx = &lev; lcb.onHotplug = &evHotplug; lcb.onModeChanged = &evMode;
    lcb.onSwapComplete = &evSwap; lcb.onVsync = &evVsync;
    DpDisplayBroker lb(lcb);
    DpEdidReadResult only1080 = makeEdid2();
    only1080.info.modeCount = 1; only1080.info.modes[0] = only1080.info.modes[0];
    only1080.info.preferredMode = only1080.info.modes[0];
    CHECK(lb.onEdid(only1080, true, &lim));
    CHECK_EQ(lb.modes().count, 1u);
    CHECK_EQ(lb.modes().modes[0].width, 1024u);
    CHECK_EQ(lb.modes().modes[0].height, 768u);
    CHECK(lb.modes().usedFallback);

    // CTA-861 Video Data Blocks: DTD-less TVs/adapters expose SVD VICs.
    DpDisplayMode cv;
    CHECK(dpCtaVicMode(16u, cv));
    CHECK_EQ(cv.width, 1920u); CHECK_EQ(cv.height, 1080u);
    CHECK_EQ(cv.hTotal, 2200u); CHECK_EQ(cv.vTotal, 1125u);
    CHECK_EQ(cv.pixelClockKHz, 148500u); CHECK_EQ(cv.refreshMilliHz, 60000u);
    CHECK(cv.hSyncPositive && cv.vSyncPositive);
    CHECK(dpCtaVicMode(97u, cv));
    CHECK_EQ(cv.width, 3840u); CHECK_EQ(cv.height, 2160u);
    CHECK_EQ(cv.pixelClockKHz, 594000u); CHECK_EQ(cv.refreshMilliHz, 60000u);
    CHECK(!dpCtaVicMode(5u, cv)); // interlaced VIC deliberately not offered
    CHECK(!dpCtaVicMode(0u, cv));
    // Native SVD16 first, SVD4 second, no DTD -> two modes, 1080p native pref.
    DpEdidReadResult cta{};
    cta.info.extensionIncluded = true;
    cta.blocksRead = 2u;
    cta.raw[128] = 0x02u; cta.raw[129] = 0x03u; cta.raw[130] = 8u;
    cta.raw[132] = 0x42u; // tag2 (video), len2
    cta.raw[133] = 0x90u; // native VIC16
    cta.raw[134] = 0x04u; // VIC4
    cta.raw[135] = 0x00u;
    DpModeList cml;
    CHECK(dpBuildModeList(cta, true, cml));
    CHECK_EQ(cml.count, 2u);
    CHECK_EQ(cml.modes[0].width, 1920u);
    CHECK_EQ(cml.modes[1].width, 1280u);
    CHECK(cml.modes[0].preferred); CHECK_EQ(cml.preferredIndex, 0u);
    CHECK(!cml.usedFallback);
    // VIC-only 720p display (no native bit): first VIC becomes preferred.
    DpEdidReadResult cta720{};
    cta720.info.extensionIncluded = true; cta720.blocksRead = 2u;
    cta720.raw[128] = 0x02u; cta720.raw[129] = 0x03u; cta720.raw[130] = 8u;
    cta720.raw[132] = 0x41u; cta720.raw[133] = 0x04u; // VIC4 only
    DpModeList cm720;
    CHECK(dpBuildModeList(cta720, false, cm720));
    CHECK_EQ(cm720.count, 1u); CHECK_EQ(cm720.modes[0].width, 1280u);
    CHECK(cm720.modes[0].preferred);
    // Unknown/interlaced-only VIC list with no fallback is rejected.
    DpEdidReadResult ctaBad = cta720;
    ctaBad.raw[133] = 0x05u; // 1080i60 not offered
    DpModeList cmb;
    CHECK(!dpBuildModeList(ctaBad, false, cmb));
    // 4K VIC97 survives list build; capacity limits decide if usable.
    DpEdidReadResult cta4k = cta720;
    cta4k.raw[133] = 0x61u; // VIC97
    DpModeList cm4k;
    CHECK(dpBuildModeList(cta4k, false, cm4k));
    CHECK_EQ(cm4k.count, 1u); CHECK_EQ(cm4k.modes[0].width, 3840u);
    CHECK(!dpCtaVicMode(98u, cv)); // 4096-wide not in table (TODO later)
    // CTA VICs may live in a later extension block (live HKC declares two
    // extensions: block1 non-CTA, block2 CTA with SVDs).
    DpEdidReadResult cta2{};
    cta2.info.extensionIncluded = true;
    cta2.blocksRead = 3u; cta2.info.blocksParsed = 3u;
    cta2.raw[128] = 0x70u; // first extension: DisplayID, not CTA
    cta2.raw[256] = 0x02u; cta2.raw[257] = 0x03u; cta2.raw[258] = 8u;
    cta2.raw[260] = 0x42u; cta2.raw[261] = 0x90u; // native VIC16
    cta2.raw[262] = 0x61u; // VIC97
    DpModeList cml2;
    CHECK(dpBuildModeList(cta2, false, cml2));
    CHECK_EQ(cml2.count, 2u);
    CHECK_EQ(cml2.modes[0].width, 1920u);
    CHECK_EQ(cml2.modes[1].width, 3840u);
    CHECK(cml2.modes[0].preferred);
    // Live HKC "Warship S7W" base DTD: 2560x1440@60, 241.7 MHz, positive sync.
    DpDisplayMode m1440{};
    m1440.width = 2560u; m1440.height = 1440u;
    m1440.hFrontPorch = 48u; m1440.hSyncWidth = 32u; m1440.hBackPorch = 80u;
    m1440.hTotal = 2720u;
    m1440.vFrontPorch = 3u; m1440.vSyncWidth = 5u; m1440.vBackPorch = 33u;
    m1440.vTotal = 1481u;
    m1440.pixelClockKHz = 241700u; m1440.refreshMilliHz = 60000u;
    m1440.hSyncPositive = true; m1440.vSyncPositive = true;
    CHECK(dpModeFitsLink(m1440, kDpRateHbr2Kbps, 4u, 24u));
    CHECK(dpModeFitsLink(m1440, kDpRateHbr2Kbps, 2u, 24u));
    CHECK(!dpModeFitsLink(m1440, kDpRateRbrKbps, 4u, 24u));
    DpModeList lm1440{};
    m1440.preferred = true; m1440.modeId = dpModeId(m1440.width, m1440.height, m1440.refreshMilliHz);
    lm1440.modes[0] = m1440; lm1440.count = 1u;
    CHECK_EQ(dpApplyDisplayLimits(lm1440, defaultLim), 1u);
}

static void testDisplayBroker() {
    std::printf("[display broker hotplug/swaps/vsync/topology]\n");
    DispEvents ev;
    DpDisplayCallbacks cb{};
    cb.ctx = &ev; cb.onHotplug = &evHotplug; cb.onModeChanged = &evMode;
    cb.onSwapComplete = &evSwap; cb.onVsync = &evVsync; cb.onTopologyChanged = &evTopo;
    DpDisplayBroker b(cb);
    CHECK_EQ((int)b.state(), (int)DpDisplayState::Disconnected);
    DpSwapRequest sw{}; sw.sequence = 1; sw.width = 1920; sw.height = 1080; sw.strideBytes = 7680;
    CHECK(!b.submitSwap(sw));
    CHECK_EQ((int)b.status().lastError, (int)DpDisplayError::NotStreaming);
    CHECK_EQ(b.status().swapsRejected, 1u);
    CHECK(!b.setTopology(DpTopology::Mirror));

    DpEdidReadResult e = makeEdid2();
    CHECK(b.onEdid(e, true));
    CHECK_EQ((int)b.state(), (int)DpDisplayState::Ready);
    CHECK(b.published());
    CHECK_EQ(ev.hotplug, 1); CHECK(ev.lastConnected); CHECK_EQ(ev.lastModeCount, 2u);
    CHECK_EQ(ev.modeChanged, 1); CHECK_EQ(ev.lastW, 1920u);
    CHECK_EQ(b.modes().count, 2u);
    CHECK_EQ(b.status().currentModeIndex, 0u);
    CHECK_EQ((int)b.startVideo(), (int)DpDisplayError::Ok);
    CHECK_EQ((int)b.state(), (int)DpDisplayState::Streaming);
    CHECK_EQ(ev.hotplug, 1); // no duplicate publication
    CHECK_EQ((int)b.startVideo(), (int)DpDisplayError::AlreadyStreaming);

    // selectMode in streaming: updates mode + callback; caller reprograms video.
    CHECK(b.selectMode(1));
    CHECK_EQ(ev.modeChanged, 2); CHECK_EQ(ev.lastW, 1280u);
    CHECK(!b.selectMode(2));
    CHECK_EQ((int)b.status().lastError, (int)DpDisplayError::BadMode);
    CHECK(b.selectMode(0));
    CHECK_EQ(b.status().currentModeIndex, 0u);

    sw.width = 1920; sw.height = 1080; sw.strideBytes = 7680; sw.format = kDpPixelFormatBgra8888;
    sw.sequence = 0; CHECK(!b.submitSwap(sw)); // sequence 0 rejected
    sw.sequence = 10; sw.format = 0x12345678; CHECK(!b.submitSwap(sw));
    sw.format = kDpPixelFormatBgra8888; sw.width = 1280; CHECK(!b.submitSwap(sw));
    sw.width = 1920; sw.strideBytes = 7676; CHECK(!b.submitSwap(sw));
    sw.strideBytes = 7680; sw.width = 1920; sw.height = 1080;
    CHECK(b.submitSwap(sw));
    CHECK_EQ(b.status().swapsAccepted, 1u);
    DpSwapRequest sw2 = sw; sw2.sequence = 11;
    CHECK(!b.submitSwap(sw2)); // only one pending
    CHECK_EQ(b.status().swapsBusy, 1u);
    b.onVsync(123456789ull);
    CHECK_EQ(ev.swapsCompleted, 1); CHECK_EQ(ev.lastSeq, 10u);
    CHECK_EQ(ev.vsync, 1); CHECK_EQ(ev.lastTimestamp, 123456789ull);
    CHECK_EQ(b.status().lastCompletedSequence, 10u);
    CHECK(b.submitSwap(sw2));
    CHECK(!b.submitSwap(sw)); // stale sequence after completion
    b.onVsync(123456999ull);
    CHECK_EQ(ev.swapsCompleted, 2); CHECK_EQ(ev.lastSeq, 11u);
    CHECK_EQ(b.status().swapsCompleted, 2u);
    b.stopVideo();
    CHECK_EQ((int)b.state(), (int)DpDisplayState::Ready);
    b.onVsync(2ull);
    CHECK_EQ(ev.vsync, 2); // stopVideo: vsync after stop is ignored
    CHECK(!b.submitSwap(sw2));

    CHECK(b.setTopology(DpTopology::Mirror));
    CHECK_EQ(ev.topology, 1); CHECK_EQ((int)ev.lastTopology, (int)DpTopology::Mirror);
    CHECK(b.setTopology(DpTopology::Mirror));
    CHECK_EQ(ev.topology, 1);
    CHECK(b.setTopology(DpTopology::Extended));
    CHECK_EQ(ev.topology, 2);
    CHECK(b.startVideo() == DpDisplayError::Ok);
    sw.sequence = 20;
    CHECK(b.submitSwap(sw));
    b.onDisconnect();
    CHECK_EQ(ev.swapsFailed, 1); CHECK_EQ(ev.lastSeq, 20u);
    CHECK_EQ(ev.hotplug, 2); CHECK(!ev.lastConnected);
    CHECK_EQ((int)b.state(), (int)DpDisplayState::Disconnected);
    CHECK(!b.published());
    CHECK(!b.setTopology(DpTopology::Mirror));
    CHECK(!b.submitSwap(sw));
    b.onDisconnect();
    CHECK_EQ(ev.hotplug, 2); // idempotent

    // Empty EDID: fallback succeeds; disallow fallback -> failed + hotplug off.
    DispEvents ev2;
    DpDisplayCallbacks cb2 = cb; cb2.ctx = &ev2;
    DpDisplayBroker b2(cb2);
    DpEdidReadResult empty{};
    empty.info.valid = true;
    CHECK(b2.onEdid(empty, true));
    CHECK_EQ(b2.modes().count, 2u); CHECK(b2.modes().usedFallback);
    DpDisplayBroker b3(cb2);
    ev2.hotplug = 0;
    CHECK(!b3.onEdid(empty, false));
    CHECK_EQ((int)b3.state(), (int)DpDisplayState::Failed);
    CHECK_EQ(ev2.hotplug, 1); CHECK(!ev2.lastConnected);
    CHECK_EQ((int)b3.startVideo(), (int)DpDisplayError::NotConnected);
}

// ---------------------------------------------------------------------------
// Test patterns, DPU INTF timing, DP P0 TPG.
// ---------------------------------------------------------------------------
class MockRegs {
public:
    std::map<uint32_t, uint32_t> regs;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    uint32_t base = 0;
    uint32_t intf0Frames = 0;
    uint32_t read32(uint32_t a) {
        // Model two self-clearing DPU statuses used by the driver waits:
        // CTL_FLUSH bits clear once consumed; INTF0 FRAME_COUNT advances.
        if (a == kDpDpuIntf0Base + 0x0acu) return ++intf0Frames;
        if (a == kDpDpuCtl2Base + kCtlFlush) {
            auto it = regs.find(a);
            if (it == regs.end()) return 0u;
            const uint32_t v = it->second;
            it->second = 0u;
            return v;
        }
        auto it = regs.find(a);
        return it == regs.end() ? 0u : it->second;
    }
    void write32(uint32_t a, uint32_t v) {
        regs[a] = v; writes.emplace_back(a, v);
    }
    void delayUs(uint32_t) {}
    MmioBus bus() { return MmioBus{this, &r, &w, &d}; }
private:
    static uint32_t r(void *c, uint32_t a) { return static_cast<MockRegs *>(c)->read32(a); }
    static void w(void *c, uint32_t a, uint32_t v) { static_cast<MockRegs *>(c)->write32(a, v); }
    static void d(void *c, uint32_t u) { static_cast<MockRegs *>(c)->delayUs(u); }
};

static uint32_t bgraAt(const std::vector<uint8_t> &buf, uint32_t stride, uint32_t x, uint32_t y) {
    const size_t o = (size_t)y * stride + (size_t)x * 4u;
    return (uint32_t)buf[o] | ((uint32_t)buf[o + 1] << 8) |
           ((uint32_t)buf[o + 2] << 16) | ((uint32_t)buf[o + 3] << 24);
}

static void testPatterns() {
    std::printf("[test patterns BGRA]\n");
    const uint32_t w = 64, h = 8, stride = w * 4u + 16u;
    std::vector<uint8_t> buf((size_t)stride * h, 0xa5);
    CHECK_EQ(dpFillTestPattern(buf.data(), w, h, stride, DpTestPattern::SolidRed), w * 4u * h);
    CHECK_EQ(bgraAt(buf, stride, 0, 0), 0xffff0000u);
    CHECK_EQ(bgraAt(buf, stride, 63, 7), 0xffff0000u);
    CHECK_EQ((unsigned)buf[w * 4u], 0xa5u); // row padding untouched
    CHECK_EQ((unsigned)buf[stride + w * 4u], 0xa5u);
    CHECK_EQ(dpFillTestPattern(buf.data(), w, h, stride, DpTestPattern::SolidGreen), w * 4u * h);
    CHECK_EQ(bgraAt(buf, stride, 10, 2), 0xff00ff00u);
    CHECK_EQ(dpFillTestPattern(buf.data(), w, h, stride, DpTestPattern::SolidBlue), w * 4u * h);
    CHECK_EQ(bgraAt(buf, stride, 10, 2), 0xff0000ffu);
    CHECK_EQ(dpFillTestPattern(buf.data(), w, h, stride, DpTestPattern::SolidBlack), w * 4u * h);
    CHECK_EQ(bgraAt(buf, stride, 10, 2), 0xff000000u);
    CHECK_EQ(dpFillTestPattern(buf.data(), w, h, stride, DpTestPattern::ColorBars8), w * 4u * h);
    static constexpr uint32_t bars[8] = {0xffffffffu, 0xffffff00u, 0xff00ffffu, 0xff00ff00u,
                                         0xffff00ffu, 0xffff0000u, 0xff0000ffu, 0xff000000u};
    for (uint32_t i = 0; i < 8; ++i) {
        CHECK_EQ(bgraAt(buf, stride, i * 8u + 3u, 5), bars[i]);
        CHECK_EQ(bgraAt(buf, stride, i * 8u + 8u - 1u, 7), bars[i]);
    }
    CHECK_EQ(dpFillTestPattern(buf.data(), w, h, stride, DpTestPattern::GrayscaleRamp), w * 4u * h);
    CHECK_EQ(bgraAt(buf, stride, 0, 0), 0xff000000u);
    CHECK_EQ(bgraAt(buf, stride, 63, 7), 0xffffffffu);
    CHECK_EQ(dpFillTestPattern(buf.data(), w, h, stride, DpTestPattern::Checkerboard), w * 4u * h);
    CHECK_EQ(bgraAt(buf, stride, 0, 0), 0xff000000u);
    CHECK_EQ(bgraAt(buf, stride, 32, 0), 0xffffffffu);
    CHECK_EQ(bgraAt(buf, stride, 0, 32 > h - 1 ? h - 1 : 32), 0xff000000u); // row limited to h=8
    // Invalid arguments.
    CHECK_EQ(dpFillTestPattern(nullptr, 8, 8, 32, DpTestPattern::SolidWhite), 0u);
    CHECK_EQ(dpFillTestPattern(buf.data(), 0, 8, 32, DpTestPattern::SolidWhite), 0u);
    CHECK_EQ(dpFillTestPattern(buf.data(), 8, 8, 31, DpTestPattern::SolidWhite), 0u);
    CHECK_EQ(dpFillTestPattern(buf.data(), 8, 8, 30, DpTestPattern::SolidWhite), 0u);
    CHECK_EQ(dpFillTestPattern(buf.data(), 8, 8, 32, DpTestPattern::SolidWhite), 8u * 4u * 8u);
    CHECK_EQ(dpTestPatternCount(), 8u);
    CHECK(std::strcmp(dpTestPatternName(DpTestPattern::ColorBars8), "color-bars-8") == 0);
}

static void testIntfTiming() {
    std::printf("[DPU INTF0 timing formulas]\n");
    DpDpuIntfTiming t;
    CHECK(dpComputeDpuIntfTiming(dpMode1080p60(), t));
    CHECK(t.valid);
    CHECK_EQ(t.hsyncPeriod, 2200u); CHECK_EQ(t.vsyncPeriod, 1125u);
    CHECK_EQ(t.hsyncCtl, (2200u << 16) | 44u);
    CHECK_EQ(t.vsyncPeriodF0, 2200u * 1125u);
    CHECK_EQ(t.vsyncPulseWidthF0, 5u * 2200u);
    CHECK_EQ(t.displayVStartF0, 99280u);
    CHECK_EQ(t.displayVEndF0, 2474999u);
    CHECK_EQ(t.activeVStartF0, 99280u);
    CHECK_EQ(t.activeVEndF0, 2475279u);
    CHECK_EQ(t.activeHctl, (2199u << 16) | 280u);
    CHECK_EQ(t.displayHctl, t.activeHctl);
    CHECK_EQ(t.polarityCtl, 0u);
    CHECK_EQ(t.config, kIntfCfgActiveH | kIntfCfgActiveV);
    CHECK(dpComputeDpuIntfTiming(dpMode1024x768p60(), t));
    CHECK_EQ(t.hsyncCtl, (1344u << 16) | 136u);
    CHECK_EQ(t.vsyncPeriodF0, 1344u * 806u);
    CHECK_EQ(t.vsyncPulseWidthF0, 6u * 1344u);
    CHECK_EQ(t.displayVStartF0, 51392u);
    CHECK_EQ(t.displayVEndF0, 1083263u);
    CHECK_EQ(t.activeVStartF0, 51392u);
    CHECK_EQ(t.activeVEndF0, 1083583u);
    CHECK_EQ(t.activeHctl, (1343u << 16) | 320u);
    CHECK_EQ(t.polarityCtl, 3u);
    DpDisplayMode bad = dpMode1080p60(); bad.hTotal = 2100;
    CHECK(!dpComputeDpuIntfTiming(bad, t));
    bad = dpMode1080p60(); bad.interlaced = true;
    CHECK(!dpComputeDpuIntfTiming(bad, t));
    bad = dpMode1080p60(); bad.hSyncWidth = 0;
    CHECK(!dpComputeDpuIntfTiming(bad, t));
}

static void testControllerTpg() {
    std::printf("[DP P0 checkerboard TPG]\n");
    MockRegs r; MmioBus bus = r.bus();
    DpControllerTpg tpg(bus, kDpPortC0);
    DpControllerTpgResult res;
    CHECK(tpg.enable(dpMode1080p60(), &res));
    CHECK(res.ok && res.enabled);
    CHECK(tpg.active());
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0TpgMainControl], kDpP0TpgCheckerRect);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0TpgVideoConfig], kDpP0TpgVideo8BitRgb);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0BistEnable], 1u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0TimingEngineEn], 1u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0IntfHsyncCtl], (2200u << 16) | 44u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0IntfVsyncPeriodF0], 2475000u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0IntfVsyncPulseWidthF0], 11000u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0DisplayHctl], (2111u << 16) | 192u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0DisplayVStartF0], 90392u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0DisplayVEndF0], 2466111u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0IntfConfig], 0u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0PolarityCtl], 0u);
    CHECK(res.writes >= 20u);
    CHECK(tpg.disable(&res));
    CHECK(res.ok && !res.enabled && !tpg.active());
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0TpgMainControl], 0u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0BistEnable], 0u);
    CHECK_EQ(r.regs[kDpPortC0.dpP0Base + kDpP0TimingEngineEn], 0u);

    // Port C1 P0 is a different window; nothing under DP0 P0 changes.
    MockRegs r1; MmioBus bus1 = r1.bus();
    DpControllerTpg t1(bus1, kDpPortC1);
    CHECK(t1.enable(dpMode720p60()));
    CHECK_EQ(r1.regs[kDpPortC1.dpP0Base + kDpP0TpgMainControl], kDpP0TpgCheckerRect);
    CHECK(r1.regs.find(kDpPortC0.dpP0Base + kDpP0TpgMainControl) == r1.regs.end());
    DpDisplayMode bad = dpMode1080p60(); bad.interlaced = true;
    CHECK(!t1.enable(bad));
    // Interlaced enable is rejected before changing state.
}

// ---------------------------------------------------------------------------
// DPU CTL2/VIG2/LM2/PP2 -> INTF0 spare-pipe tests.
// ---------------------------------------------------------------------------
static void seedDsiState(MockRegs &r) {
    // Simulated live internal dual-DSI state; all values are sentinels.
    r.regs[kDpDpuIntf1Base + kIntfTimingEngineEn] = 1u;
    r.regs[kDpDpuIntf1Base + kIntfHsyncCtl] = 0x11111111u;
    r.regs[kDpDpuIntf1Base + kIntfVsyncPeriodF0] = 0x22222222u;
    r.regs[kDpDpuIntf1Base + 0x060u] = 0x00000010u;
    r.regs[kDpDpuIntf2Base + kIntfTimingEngineEn] = 1u;
    r.regs[kDpDpuIntf2Base + kIntfHsyncCtl] = 0x33333333u;
    r.regs[kDpDpuIntf2Base + kIntfVsyncPeriodF0] = 0x44444444u;
    r.regs[kDpDpuIntf2Base + 0x060u] = 0x00000010u;
    r.regs[kDpDpuCtl0Base + kCtlTop] = 0xf0000000u;
    r.regs[kDpDpuCtl0Base + kCtlIntfActive] = 0x6u;
    r.regs[kDpDpuCtl0Base + kCtlDscActive] = 0x3u;
    r.regs[kDpDpuCtl0Base + kCtlFetchPipeActive] = 0x30000u;
    r.regs[kDpDpuCtl0Base + kCtlFlush] = 0u;
    r.regs[kDpDpuVig0Base + kSsppSrc0Addr] = 0xc6200000u;
    r.regs[kDpDpuVig0Base + kSsppSrcSize] = (2560u << 16) | 1600u;
    r.regs[kDpDpuVig0Base + kSsppSrcXy] = 0u;
    r.regs[kDpDpuVig0Base + kSsppYStride0] = 6400u;
    r.regs[kDpDpuVig0Base + kSsppSrcFormat] = 0x237ffu;
    r.regs[kDpDpuVig0Base + kSsppUnpackPattern] = 0x3000002u;
    r.regs[kDpDpuVig0Base + kSsppOpMode] = 0x80000000u;
    r.regs[kDpDpuVig1Base + kSsppSrc0Addr] = 0xc6300000u;
    r.regs[kDpDpuVig1Base + kSsppSrcSize] = (2560u << 16) | 1600u;
    r.regs[kDpDpuVig1Base + kSsppSrcXy] = 0u;
    r.regs[kDpDpuVig1Base + kSsppYStride0] = 6400u;
    r.regs[kDpDpuVig1Base + kSsppSrcFormat] = 0x237ffu;
    r.regs[kDpDpuVig1Base + kSsppUnpackPattern] = 0x3000002u;
    r.regs[kDpDpuVig1Base + kSsppOpMode] = 0x80000000u;
    r.regs[kDpDpuLm0Base + 0] = 0x2u;
    r.regs[kDpDpuLm0Base + kLmOutSize] = (2560u << 16) | 1600u;
    r.regs[kDpDpuLm0Base + kLmBlend0Op] = 0x100u;
    r.regs[kDpDpuLm0Base + kLmBlend0ConstAlpha] = 0x00ff0000u;
    r.regs[kDpDpuLm1Base + 0] = 0x2u;
    r.regs[kDpDpuLm1Base + kLmOutSize] = (2560u << 16) | 1600u;
    r.regs[kDpDpuLm1Base + kLmBlend0Op] = 0x100u;
    r.regs[kDpDpuLm1Base + kLmBlend0ConstAlpha] = 0x00ff0000u;
}

static void testDpu() {
    std::printf("[DPU CTL2/VIG2/LM2/INTF0 solid/linear/flip/guard]\n");
    MockRegs r; seedDsiState(r);
    MmioBus bus = r.bus();
    DpDpuPipe dpu(bus);
    DpDpuDsiGuard g0;
    CHECK(dpu.captureGuard(g0)); CHECK(g0.valid);
    CHECK_EQ((unsigned)g0.intfTimingEn[0], 1u);
    CHECK_EQ(g0.ctlIntfActive, 6u);
    CHECK_EQ(g0.vigSrcAddr[0], 0xc6200000u);

    DpDpuResult res;
    CHECK_EQ((int)dpu.startSolid(dpMode1024x768p60(), 0xffff0000u, &res),
             (int)DpDpuError::Ok);
    CHECK(res.active && res.solid && res.guardOk);
    CHECK_EQ(res.width, 1024u); CHECK_EQ(res.height, 768u);
    CHECK_EQ(res.colorArgb, 0xffff0000u);
    CHECK(res.error == DpDpuError::Ok);
    CHECK(dpu.active());
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfTimingEngineEn], 1u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfHsyncCtl], (1344u << 16) | 136u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfVsyncPeriodF0], 1344u * 806u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfVsyncPulseWidthF0], 6u * 1344u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfDisplayHctl], (1343u << 16) | 320u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfActiveHctl], (1343u << 16) | 320u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfDisplayVStartF0], 51392u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfDisplayVEndF0], 1083263u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfActiveVStartF0], 51392u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfActiveVEndF0], 1083583u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + 0x068u], 0u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfPolarityCtl], 3u);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfConfig], kIntfCfgActiveH | kIntfCfgActiveV);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + 0x060u], kIntfCfg2DataHctlEn);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfPanelFormat], kIntfPanelFormatArgb8888);
    CHECK_EQ(r.regs[kDpDpuIntf0Base + 0x25cu], 2u);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppSrcSize], (768u << 16) | 1024u);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppSrcFormat], kSsppSrcFormatSolidFill);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppUnpackPattern], kSsppUnpackSolid);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppConstColor], 0xffff0000u);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppSrc0Addr], 0u);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppYStride0], 0u);
    CHECK_EQ(r.regs[kDpDpuLm2Base + 0x000u], 2u);
    CHECK_EQ(r.regs[kDpDpuLm2Base + kLmOutSize], (768u << 16) | 1024u);
    CHECK_EQ(r.regs[kDpDpuLm2Base + kLmBlend0Op], 0x100u);
    CHECK_EQ(r.regs[kDpDpuLm2Base + kLmBlend0ConstAlpha], 0x00ff0000u);
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlTop], 0xf0000000u);
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlIntfActive], 1u);
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlIntfMaster], 1u); // solo INTF0 master
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlFetchPipeActive], kCtlFetchVig2);
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlLayerLm2], 0x01000080u);
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlIntfFlush], 1u);
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlStart], 1u);
    CHECK(r.regs[kDpDpuCtl2Base + kCtlFlush] == 0u); // auto-cleared after latch
    CHECK_EQ(r.regs[kDpDpuIntf1Base + kIntfTimingEngineEn], 1u); // DSI alive
    CHECK_EQ(r.regs[kDpDpuCtl0Base + kCtlIntfActive], 6u);

    // Solid pipe refuses linear flip; stop restores project target only.
    CHECK_EQ((int)dpu.flipLinear(0xc7200000u, 4096u), (int)DpDpuError::NotLinear);
    DpDpuResult stopRes;
    CHECK_EQ((int)dpu.stop(&stopRes), (int)DpDpuError::Ok);
    CHECK(stopRes.guardOk && !dpu.active());
    CHECK_EQ(r.regs[kDpDpuIntf0Base + kIntfTimingEngineEn], 0u);
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlIntfActive], 0u);
    CHECK_EQ(r.regs[kDpDpuCtl2Base + kCtlFetchPipeActive], 0u);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppSrcSize], 0u);
    CHECK_EQ(r.regs[kDpDpuIntf1Base + kIntfTimingEngineEn], 1u);
    CHECK_EQ(r.regs[kDpDpuCtl0Base + kCtlFetchPipeActive], 0x30000u);
    CHECK_EQ((int)dpu.stop(), (int)DpDpuError::Ok);

    // Linear color-bar buffer, then flip to a second buffer.
    CHECK_EQ((int)dpu.startLinear(dpMode1024x768p60(), 0xc7200000u, 4096u, &res),
             (int)DpDpuError::Ok);
    CHECK(res.active && !res.solid && res.guardOk);
    CHECK_EQ(res.iova, 0xc7200000u); CHECK_EQ(res.strideBytes, 4096u);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppSrc0Addr], 0xc7200000u);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppYStride0], 4096u);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppSrcFormat], kSsppSrcFormatArgb8888);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppUnpackPattern], kSsppUnpackLinearArgb);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppConstColor], 0u);
    DpDpuResult flipRes;
    CHECK_EQ((int)dpu.flipLinear(0xc7210000u, 4096u, &flipRes), (int)DpDpuError::Ok);
    CHECK(flipRes.guardOk);
    CHECK_EQ(r.regs[kDpDpuVig2Base + kSsppSrc0Addr], 0xc7210000u);
    CHECK_EQ((int)dpu.flipLinear(0xc7210000u, 4095u), (int)DpDpuError::BufferInvalid);
    CHECK_EQ((int)dpu.flipLinear(0u, 4096u), (int)DpDpuError::BufferInvalid);
    CHECK_EQ((int)dpu.stop(), (int)DpDpuError::Ok);

    // 2-LM path: live HKC 2560x1440@60 uses LM2+LM3 halves, MERGE_3D_1 and
    // the combined flush mask; a single VIG2 sources the full 2560x1440
    // frame. (1080p now fits the DPU's 2560-max-mixer single-LM path.)
    DpDisplayMode m2lm{};
    m2lm.width=2560u; m2lm.height=1440u;
    m2lm.hFrontPorch=48u; m2lm.hSyncWidth=32u; m2lm.hBackPorch=80u; m2lm.hTotal=2720u;
    m2lm.vFrontPorch=3u; m2lm.vSyncWidth=5u; m2lm.vBackPorch=33u; m2lm.vTotal=1481u;
    m2lm.pixelClockKHz=241700u; m2lm.refreshMilliHz=60000u;
    m2lm.hSyncPositive=true; m2lm.vSyncPositive=true;
    for (uint32_t addr : {0x0ae3525cu, 0x0ae47000u, 0x0ae48000u}) {
        MockRegs bad; seedDsiState(bad);
        bad.regs[addr] = 0xffffffffu;
        DpDpuPipe pipe(bad.bus());
        CHECK(pipe.prepareSolid(m2lm, 0xff112233u) == DpDpuError::BusReadInvalid);
        CHECK(bad.writes.empty());
    }
    static_assert(kDpDpuCtl2Base == 0x0ae18000u, "SC8280XP CTL2");
    static_assert(kDpDpuMerge3d1Base == 0x0ae50000u, "PP2/3 merge");
    for (auto &w : r.writes) {
        CHECK(w.first / 4096 != 0xae48u && w.first / 4096 != 0xae50u);
    }
    MockRegs r2; seedDsiState(r2); MmioBus bus2 = r2.bus();
    r2.regs[0x0ae3525cu] = 0x1000fu;
    r2.regs[0x0ae47000u] = 0x40000000u;
    r2.regs[0x0ae48000u] = 0x20000000u;
    DpDpuPipe d2(bus2);
    DpDpuResult r2res;
    CHECK_EQ((int)d2.startSolid(m2lm, 0xffffffffu, &r2res),
             (int)DpDpuError::Ok);
    CHECK(r2res.active && r2res.twoLm && r2res.guardOk);
    CHECK_EQ(r2.regs[kDpDpuVig2Base + kSsppSrcSize], (1440u << 16) | 2560u);
    CHECK_EQ(r2.regs[kDpDpuLm2Base + kLmOutSize], (1440u << 16) | 1280u);
    CHECK_EQ(r2.regs[kDpDpuLm3Base + kLmOutSize], (1440u << 16) | 1280u);
    CHECK_EQ(r2.regs[kDpDpuLm3Base + 0x000u], 0x80000002u);
    CHECK_EQ(r2.regs[kDpDpuCtl2Base + kCtlLayerLm2], 0x01000080u);
    CHECK_EQ(r2.regs[kDpDpuCtl2Base + kCtlLayerLm3], 0x01000080u);
    CHECK_EQ(r2.regs[kDpDpuCtl2Base + kCtlMerge3dActive], 2u);
    CHECK_EQ(r2.regs[kDpDpuMerge3d1Base + 0x004u], 3u);
    CHECK_EQ(r2.regs[kDpDpuIntf0Base + kIntfHsyncCtl], (2720u << 16) | 32u);
    bool sawMergedFlush = false;
    for (auto &w : r2.writes)
        if (w.first == kDpDpuCtl2Base + kCtlFlush && w.second == 0x80820304u)
            sawMergedFlush = true;
    CHECK(sawMergedFlush);
    CHECK_EQ((int)d2.stop(), (int)DpDpuError::Ok);
    CHECK_EQ(r2.regs[kDpDpuLm3Base + kLmOutSize], 0u);
    CHECK_EQ(r2.regs[kDpDpuLm3Base + 0x000u], 0x20000000u);
    CHECK_EQ(r2.regs[0x0ae3525cu], 0x1000fu);
    CHECK_EQ(r2.regs[0x0ae47000u], 0x40000000u);
    CHECK_EQ(r2.regs[kDpDpuCtl2Base + kCtlMerge3dActive], 0u);
    CHECK_EQ(r2.regs[kDpDpuMerge3d1Base + 0x004u], 0u);
    CHECK_EQ(r2.regs[kDpDpuCtl2Base + kCtlLayerLm3], 0u);
    // 2-LM flip uses the merge3d bit in the pending flush mask.
    DpDpuResult fl2;
    CHECK_EQ((int)d2.startLinear(m2lm, 0xc7200000u, 10240u),
             (int)DpDpuError::Ok);
    CHECK_EQ((int)d2.flipLinear(0xc7300000u, 10240u, &fl2), (int)DpDpuError::Ok);
    bool sawMergedFlip = false;
    for (auto &w : r2.writes)
        if (w.first == kDpDpuCtl2Base + kCtlFlush && w.second == 0x00820304u)
            sawMergedFlip = true;
    CHECK(sawMergedFlip);
    CHECK_EQ(r2.regs[0x0ae18100u], 2u);
    for (auto &w : r2.writes) {
        CHECK(w.first / 4096 != 0xae17u && w.first / 4096 != 0xae4fu);
    }
    CHECK_EQ((int)d2.stop(), (int)DpDpuError::Ok);
    CHECK_EQ((int)d2.startLinear(dpMode1024x768p60(), 0u, 4096u),
             (int)DpDpuError::BufferInvalid);
    CHECK_EQ((int)d2.startLinear(dpMode1024x768p60(), 0xc7200001u, 4096u),
             (int)DpDpuError::BufferInvalid);
    CHECK_EQ(r2.regs[kDpDpuIntf0Base + kIntfTimingEngineEn], 0u);
    CHECK_EQ(r2.regs[kDpDpuIntf1Base + kIntfTimingEngineEn], 1u);
    DpDisplayMode wide = dpMode1080p60(); wide.width = 5120u;
    CHECK_EQ((int)d2.startSolid(wide, 0xffffffffu), (int)DpDpuError::TooWide);
    DpDisplayMode odd = dpMode1080p60(); odd.width = 1921u;
    CHECK_EQ((int)d2.startSolid(odd, 0xffffffffu), (int)DpDpuError::BadMode);

    // Live HKC 2560x1440@60 DTD: 2-LM split 1280 per mixer.
    DpDisplayMode m1440{};
    m1440.width = 2560u; m1440.height = 1440u;
    m1440.hFrontPorch = 48u; m1440.hSyncWidth = 32u; m1440.hBackPorch = 80u;
    m1440.hTotal = 2720u;
    m1440.vFrontPorch = 3u; m1440.vSyncWidth = 5u; m1440.vBackPorch = 33u;
    m1440.vTotal = 1481u;
    m1440.pixelClockKHz = 241700u; m1440.refreshMilliHz = 60000u;
    m1440.hSyncPositive = true; m1440.vSyncPositive = true;
    MockRegs r1440; seedDsiState(r1440); MmioBus b1440 = r1440.bus();
    DpDpuPipe d1440(b1440);
    DpDpuResult res1440;
    CHECK_EQ((int)d1440.startSolid(m1440, 0xff00cc44u, &res1440),
             (int)DpDpuError::Ok);
    CHECK(res1440.active && res1440.twoLm && res1440.guardOk);
    CHECK_EQ(r1440.regs[kDpDpuVig2Base + kSsppSrcSize], (1440u << 16) | 2560u);
    CHECK_EQ(r1440.regs[kDpDpuLm2Base + kLmOutSize], (1440u << 16) | 1280u);
    CHECK_EQ(r1440.regs[kDpDpuLm3Base + kLmOutSize], (1440u << 16) | 1280u);
    CHECK_EQ(r1440.regs[kDpDpuCtl2Base + kCtlMerge3dActive], 2u);
    CHECK_EQ(r1440.regs[kDpDpuIntf0Base + kIntfHsyncCtl], (2720u << 16) | 32u);
    CHECK_EQ(r1440.regs[kDpDpuIntf0Base + kIntfDisplayHctl],
             (2720u - 1u) << 16 | (48u + 32u + 80u));
    CHECK_EQ((int)d1440.stop(), (int)DpDpuError::Ok);
    CHECK_EQ(r1440.regs[kDpDpuLm3Base + kLmOutSize], 0u);

    // Target already armed -> fail closed.
    MockRegs r3; seedDsiState(r3);
    r3.regs[kDpDpuCtl2Base + kCtlIntfActive] = 1u;
    MmioBus bus3 = r3.bus();
    DpDpuPipe d3(bus3);
    CHECK_EQ((int)d3.startSolid(dpMode1024x768p60(), 0xff00ff00u),
             (int)DpDpuError::TargetBusy);
    CHECK_EQ(r3.regs[kDpDpuIntf0Base + kIntfTimingEngineEn], 0u);
    CHECK_EQ(r3.regs[kDpDpuIntf1Base + kIntfTimingEngineEn], 1u);

    // Guard catches an INTF1 perturbation caused by the enable sequence.
    struct Tamper {
        MockRegs regs;
        static uint32_t rd(void *c, uint32_t a) { return static_cast<Tamper *>(c)->regs.read32(a); }
        static void wr(void *c, uint32_t a, uint32_t v) {
            auto *t = static_cast<Tamper *>(c);
            t->regs.write32(a, v);
            if (a == kDpDpuIntf0Base + kIntfTimingEngineEn && v == 1u)
                t->regs.regs[kDpDpuIntf1Base + kIntfTimingEngineEn] = 0u;
        }
        static void delay(void *, uint32_t) {}
    };
    Tamper tamper; seedDsiState(tamper.regs);
    MmioBus tbus{&tamper, &Tamper::rd, &Tamper::wr, &Tamper::delay};
    DpDpuPipe dt(tbus);
    DpDpuResult tr;
    CHECK_EQ((int)dt.startSolid(dpMode1024x768p60(), 0xffffffffu, &tr),
             (int)DpDpuError::GuardMismatch);
    CHECK(!tr.guardOk && !tr.active && !dt.active());
    CHECK_EQ(tamper.regs.regs[kDpDpuIntf0Base + kIntfTimingEngineEn], 0u);
    // Guard equality helper itself.
    DpDpuDsiGuard a, b2;
    CHECK(dpCaptureDsiGuard(tbus, a));
    CHECK(dpCaptureDsiGuard(tbus, b2));
    CHECK(dpDsiGuardEqual(a, b2));
    tamper.regs.regs[kDpDpuCtl0Base + kCtlIntfActive] = 1u;
    CHECK(dpCaptureDsiGuard(tbus, b2));
    CHECK(!dpDsiGuardEqual(a, b2));

    // Linux split ordering: prepare() programs INTF/VIG/LM/CTL layers but
    // leaves timing engine OFF and writes no CTL flush/start. kickoff() does
    // the commit-tail flush/start and enables timing only afterwards.
    MockRegs rs; seedDsiState(rs); MmioBus bs = rs.bus();
    DpDpuPipe ds(bs);
    DpDpuResult pr, kr;
    CHECK_EQ((int)ds.prepareSolid(dpMode1024x768p60(), 0xff00ff00u, &pr),
             (int)DpDpuError::Ok);
    CHECK(!pr.active && pr.guardOk && ds.last().twoLm == false);
    CHECK_EQ(rs.regs[kDpDpuIntf0Base + kIntfTimingEngineEn], 0u);
    CHECK_EQ(rs.regs[kDpDpuCtl2Base + kCtlIntfActive], 1u);
    CHECK_EQ(rs.regs[kDpDpuCtl2Base + kCtlLayerLm2], 0x01000080u);
    CHECK_EQ(rs.regs[kDpDpuVig2Base + kSsppSrcSize], (768u << 16) | 1024u);
    bool started = false, flushed = false;
    for (auto &w : rs.writes) {
        if (w.first == kDpDpuCtl2Base + kCtlStart) started = true;
        if (w.first == kDpDpuCtl2Base + kCtlFlush) flushed = true;
    }
    CHECK(!started && !flushed);
    DpDpuResult notYet;
    CHECK_EQ((int)ds.flipLinear(0xc7200000u, 4096u, &notYet),
             (int)DpDpuError::NotActive);
    CHECK_EQ((int)ds.kickoff(&kr), (int)DpDpuError::Ok);
    CHECK(kr.active && kr.guardOk);
    CHECK_EQ(rs.regs[kDpDpuIntf0Base + kIntfTimingEngineEn], 1u);
    bool sawKickFlush = false;
    for (auto &w : rs.writes)
        if (w.first == kDpDpuCtl2Base + kCtlFlush && w.second == kCtlFlushOneLmIntf)
            sawKickFlush = true;
    CHECK(sawKickFlush);
    CHECK_EQ((int)ds.stop(), (int)DpDpuError::Ok);
    // Prepared-but-never-kicked pipe can be torn down without underflow.
    DpDpuPipe fresh(bs); DpDpuResult nr;
    CHECK_EQ((int)fresh.kickoff(&nr), (int)DpDpuError::NotActive);
    CHECK_EQ((int)ds.prepareSolid(dpMode1024x768p60(), 0xffffffffu), (int)DpDpuError::Ok);
    CHECK_EQ((int)ds.stop(), (int)DpDpuError::Ok);
    CHECK_EQ(rs.regs[kDpDpuCtl2Base + kCtlIntfActive], 0u);
    CHECK_EQ(rs.regs[kDpDpuIntf0Base + kIntfTimingEngineEn], 0u);
}

// ---------------------------------------------------------------------------
// QMP mainlink / DP controller link / DISPCC link-clock adapter tests.
// ---------------------------------------------------------------------------
class MockLinkHw {
public:
    std::map<uint32_t, uint32_t> regs;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    std::vector<uint32_t> delays;
    std::vector<uint32_t> stateWrites;
    bool idleTimeout = false;
    bool stuckReset = false;

    uint32_t read32(uint32_t a) {
        auto it = regs.find(a);
        return it == regs.end() ? 0u : it->second;
    }
    void write32(uint32_t a, uint32_t v) {
        writes.emplace_back(a, v);
        regs[a] = v;
        const uint32_t q0 = kDpPortC0.qmpBase;
        const uint32_t q1 = kDpPortC1.qmpBase;
        const uint32_t l = kDpPortC0.dpLinkBase;
        const uint32_t ahb = kDpPortC0.dpAhbBase;
        // QMP handshake emulation: RESETSM=0x20 arms C_READY/CMN/STATUS;
        // writing PHY_CFG 0x18/0x19 keeps STATUS bit1 and OP_18 settle.
        for (uint32_t q : {q0, q1}) {
            if (a == q + 0x209cu && v == 0x20u) {
                regs[q + 0x2178u] |= 1u;
                regs[q + 0x2140u] |= 3u;
                regs[q + 0x22dcu] |= 3u;
            }
            if (a == q + 0x2210u && v == 0x18u) regs[q + 0x22dcu] |= 2u;
            if (a == q + 0x2210u && v == 0x19u) regs[q + 0x22dcu] |= 2u;
        }
        if (stuckReset && a == ahb + kDpAhbSwReset) regs[a] |= 1u;
        if (!idleTimeout && a == l + kDpLinkStateCtrl && v == 0x100u)
            regs[ahb + kDpAhbIntrStatus2] |= 8u;
        // CTRL pattern-ready handshake.
        if (a == l + kDpLinkStateCtrl) {
            stateWrites.push_back(v);
            regs[l + kDpLinkMainlinkReady] = (v != 0u) ? 0xffu : 0u;
            if ((v & 0x80u) != 0u) regs[ahb + kDpAhbIntrStatus2] |= 1u;
        }
        // RCG update bit self-clears after CFG write + CMD|=1.
        if ((a == 0x0af00000u + kDpPortC0.dispccLinkCmdRcg ||
             a == 0x0af00000u + kDpPortC1.dispccLinkCmdRcg) &&
            (v & 1u) != 0u)
            regs[a] = v & ~1u;
        if ((a == 0x0af00000u + kDpPortC0.dispccPixel0CmdRcg ||
             a == 0x0af00000u + kDpPortC1.dispccPixel0CmdRcg) &&
            (v & 1u) != 0u)
            regs[a] = v & ~1u;
        // AHB READY_FOR_VIDEO ack (bit1) clears status bit0.
        if (a == ahb + kDpAhbIntrStatus2 && (v & 2u) != 0u)
            regs[a] &= ~1u;
    }
    void delayUs(uint32_t us) { delays.push_back(us); }
    MmioBus bus() { return MmioBus{this, &r, &w, &d}; }
private:
    static uint32_t r(void *c, uint32_t a) { return static_cast<MockLinkHw *>(c)->read32(a); }
    static void w(void *c, uint32_t a, uint32_t v) { static_cast<MockLinkHw *>(c)->write32(a, v); }
    static void d(void *c, uint32_t u) { static_cast<MockLinkHw *>(c)->delayUs(u); }
};

static void testMainlinkHw() {
    std::printf("[QMP mainlink tables + DP controller link + DISPCC clocks]\n");
    MockLinkHw hw;
    MmioBus bus = hw.bus();
    DpQmpConfig qcfg{1u, 20u, 0u, true};
    DpLinkHardware link(bus, kDpPortC0, false, qcfg);
    CHECK(link.prepare());
    CHECK_EQ(link.lastStep(), 0u);
    const uint32_t q = kDpPortC0.qmpBase;
    CHECK_EQ(hw.regs[q + 0x0000u], 0x02u); // PHY_MODE DP_ONLY
    CHECK_EQ(hw.regs[q + 0x0010u], 0x02u); // TYPEC normal
    CHECK_EQ(hw.regs[q + 0x001cu] & 0x03u, 0u); // DP reset released
    CHECK_EQ(hw.regs[q + 0x001cu] & 0x3cu, 0x3cu); // USB3/USB4 stay reset
    CHECK_EQ(hw.regs[q + 0x1440u] & 1u, 1u); // USB3 PCS power-down (Linux)
    CHECK_EQ(hw.regs[q + 0x2218u], 0x67u);
    CHECK_EQ(hw.regs[q + 0x2044u], 0x17u);
    CHECK_EQ(hw.regs[q + 0x2224u], 0x13u);
    CHECK_EQ(hw.regs[q + 0x2228u], 0xa4u);
    CHECK_EQ(hw.regs[q + 0x2254u], 0x1fu);

    // 4-lane HBR3 configure: tables, PD_CTL=0x7d, MODE=0x5c, VCO_DIV=0,
    // clock branches/RGC, mainlink enable. Then swing update.
    CHECK(link.configure(kDpRateHbr3Kbps, 4u, true, true));
    CHECK_EQ(link.lastStep(), 0u);
    CHECK_EQ(hw.regs[q + 0x2184u], 0x05u); // serdes table entry
    CHECK_EQ(hw.regs[q + 0x2158u], 0x00u); // HBR3 HSCLK_SEL
    CHECK_EQ(hw.regs[q + 0x20acu], 0x2fu); // HBR3 LOCK_CMP1
    CHECK_EQ(hw.regs[q + 0x20bcu], 0x69u); // HBR3 DEC_START
    CHECK_EQ(hw.regs[q + 0x0480u], 0x51u); // TXA LANE_MODE_3
    CHECK_EQ(hw.regs[q + 0x0a80u], 0x51u); // TXB LANE_MODE_3
    CHECK_EQ(hw.regs[q + 0x04b0u], 0x40u); // TXA VMODE_CTRL1
    CHECK_EQ(hw.regs[q + 0x2218u], 0x7du); // PD_CTL 4-lane
    CHECK_EQ(hw.regs[q + 0x221cu], 0x5cu); // MODE normal
    CHECK_EQ(hw.regs[q + 0x2270u], 0x00u); // VCO_DIV HBR3
    CHECK_EQ(hw.regs[q + 0x2210u], 0x19u);
    CHECK_EQ(hw.regs[q + 0x0434u], 0x11u); // RES_CODE_LANE_OFFSET_RX
    CHECK_EQ(hw.regs[q + 0x0450u], 0x0au); // TX_POL_INV
    CHECK_EQ(hw.regs[q + 0x0414u], 0x27u); // default DRV_LVL
    CHECK_EQ(hw.regs[q + 0x040cu], 0x20u); // default EMP_POST1
    // The default TX table writes TRANSCEIVER_BIAS_EN=0x1a to 0x48; the
    // per-lane bias then overwrites it to 0x3f for 4 lanes:
    CHECK_EQ(hw.regs[q + 0x0448u], 0x3fu);
    CHECK_EQ(hw.regs[q + 0x044cu], 0x10u); // HIGHZ_DRVR_EN
    CHECK_EQ(hw.regs[q + 0x0a48u], 0x3fu);
    CHECK_EQ(hw.regs[q + 0x0a4cu], 0x10u);
    // Clocks: link RCG CFG, branches on.
    CHECK_EQ(hw.regs[0x0af00000u + kDpPortC0.dispccLinkCmdRcg + 4u], 0x101u);
    CHECK_EQ(hw.regs[0x0af00000u + kDpPortC0.dispccLinkCbcr] & 1u, 1u);
    CHECK_EQ(hw.regs[0x0af00000u + kDpPortC0.dispccLinkIntfCbcr] & 1u, 1u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkMainlinkCtrl] & 1u, 1u);
    CHECK((hw.regs[kDpPortC0.dpLinkBase + kDpLinkMainlinkCtrl] & kDpLinkFbBoundarySel) != 0u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkConfigurationCtrl], 0x4177u);
    CHECK(link.setSwing(1u, 1u));
    CHECK_EQ(hw.regs[q + 0x0414u], 0x39u); // HBR3 swing v1,p1
    CHECK_EQ(hw.regs[q + 0x040cu], 0x2eu); // HBR3 pre v1,p1
    CHECK_EQ(hw.regs[q + 0x0a14u], 0x39u);
    CHECK_EQ(hw.regs[q + 0x0a0cu], 0x2eu);
    CHECK(!link.setSwing(3u, 1u)); // invalid combination in HBR3 table
    CHECK(!link.setSwing(4u, 0u));

    // Pattern state writes 1/4 -> 0 and ready polling; sendVideo handshake.
    CHECK(link.setPattern(1u));
    CHECK(link.setPattern(4u));
    CHECK(link.setPattern(0u));
    CHECK_EQ(hw.stateWrites.size(), 5u);
    CHECK_EQ(hw.stateWrites[0], 0u);
    CHECK_EQ(hw.stateWrites[1], 1u);
    CHECK_EQ(hw.stateWrites[2], 0u);
    CHECK_EQ(hw.stateWrites[3], 8u); // TPS4 state bit 4 -> BIT(3)
    CHECK_EQ(hw.stateWrites[4], 0u);
    CHECK(link.ctrl().sendVideo());
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkStateCtrl], 0x80u);
    CHECK_EQ(hw.regs[kDpPortC0.dpAhbBase + kDpAhbIntrStatus2] & 1u, 0u); // acked

    // Link-rate fallback changes rate table: HBR/RBR uses swing_hbr_rbr.
    CHECK(link.configure(kDpRateRbrKbps, 2u, true, false));
    CHECK_EQ(hw.regs[q + 0x2158u], 0x05u); // RBR HSCLK_SEL
    CHECK_EQ(hw.regs[q + 0x2270u], 0x01u); // RBR VCO_DIV
    CHECK_EQ(hw.regs[q + 0x2218u], 0x75u); // 2-lane normal PD_CTL
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkConfigurationCtrl], 0x4157u);
    CHECK(link.setSwing(3u, 0u));
    CHECK_EQ(hw.regs[q + 0x0414u], 0x3fu); // HBR/RBR swing v3,p0
    CHECK_EQ(hw.regs[q + 0x040cu], 0x24u); // HBR/RBR pre v3,p0
    link.resetLink();
    CHECK_EQ(hw.regs[q + 0x2218u], 2u);
    CHECK_EQ(hw.regs[q + 0x001cu] & 0x03u, 0u); // resetLink does not rewrite COM
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkMainlinkCtrl] & 1u, 0u);
    CHECK_EQ(hw.regs[0x0af00000u + kDpPortC0.dispccLinkCbcr] & 1u, 0u);
    CHECK_EQ(hw.regs[0x0af00000u + kDpPortC0.dispccLinkIntfCbcr] & 1u, 0u);

    // Full trainer over the mock: AUX DPCD sink + hardware adapter. HBR3
    // fails CR, HBR2 succeeds; verify table reprogram and controller pattern.
    MockLinkSink sink;
    sink.statusGen = [](MockLinkSink &m, uint8_t st[6]) {
        if (m.lastBw == kDpLinkBwHbr3) m.statusFailingCr(st, m.lastLanes);
        else m.statusCrEq(st, m.lastLanes, true, true);
    };
    MockLinkHw hw2;
    MmioBus hwbus = hw2.bus();
    DpLinkHardware link2(hwbus, kDpPortC0, false, qcfg);
    CHECK(link2.prepare());
    DpAuxConfig acfg; acfg.pollStepUs = 1; acfg.pollTimeoutUs = 2000;
    MmioBus auxbus = sink.bus();
    DpAux aux(auxbus, acfg);
    CHECK_EQ((int)aux.init(), (int)DpAuxStatus::Ok);
    DpLinkConfig lcfg;
    lcfg.shortTrainingDelays = true;
    lcfg.clearPatternOnSuccess = true;
    DpLinkResult out;
    DpLinkTrainer trainer(aux, link2.phyOps(), lcfg);
    CHECK_EQ((int)trainer.run(sinkCaps(sink), out), (int)DpLinkError::Ok);
    CHECK_EQ(out.trainedRateKbps, kDpRateHbr2Kbps);
    CHECK_EQ(out.trainedLanes, 4u);
    CHECK_EQ(out.fallbacks, 1u);
    CHECK_EQ(out.attempts, 2u);
    CHECK_EQ(link2.lastStep(), 0u);
    CHECK_EQ(hw2.regs[q + 0x2158u], 0x01u); // final rate HBR2
    CHECK_EQ(hw2.regs[q + 0x20acu], 0x1fu); // HBR2 LOCK_CMP1
    CHECK_EQ(hw2.regs[q + 0x2270u], 0x02u); // HBR2 VCO_DIV
    // state sequence: TPS1 -> TPS4 on HBR3, clear, then TPS1/TPS4 HBR2, clear.
    bool sawState1 = false, sawState8 = false;
    for (uint32_t s : hw2.stateWrites) {
        if (s == 1u) sawState1 = true;
        if (s == 8u) sawState8 = true;
    }
    CHECK(sawState1); CHECK(sawState8);
    CHECK_EQ(hw2.stateWrites.back(), 0u);
    CHECK_EQ(hw2.regs[kDpPortC0.dpLinkBase + kDpLinkStateCtrl], 0u);

    // Exercise the R5 training profile through the hardware adapter and stream.
    MockLinkHw rbrHw;
    auto rbrBus = rbrHw.bus();
    DpLinkHardware rbrLink(rbrBus,kDpPortC0,false);
    rbrLink.markPrepared();
    CHECK(rbrLink.configure(kDpRateRbrKbps,4,true,false));
    CHECK_EQ(rbrHw.regs[q+0x2158u],5u);
    CHECK_EQ(rbrHw.regs[q+0x2270u],1u);
    CHECK_EQ(rbrHw.regs[q+0x2218u],0x7du);
    bool earlySwing=false;
    for (const auto &w:rbrHw.writes) {
        if (w.first==q+0x2218u) break;
        if (w.first==q+0x414u && w.second==0x28u) earlySwing=true;
    }
    CHECK(earlySwing);
    DpStream rbrStream(rbrBus,kDpPortC0,rbrLink.ctrl());
    DpStreamResult result{};
    CHECK_EQ(rbrStream.program(dpMode1080p60(),kDpRateRbrKbps,4u,&result),DpStreamError::Ok);
    CHECK(result.pixelClockEnabled && result.videoSent && result.mainlinkReady);
    CHECK_EQ(result.pixelD,0xffc3u);
    rbrStream.stop();
    rbrLink.resetLink();
    CHECK_EQ(rbrHw.regs[q+0x2218u],2u);
    // A stuck LINK clock must never expose controller registers.
    MockLinkHw stuck;
    auto busFail=stuck.bus();
    DpLinkHardware broken(busFail,kDpPortC0,false);
    broken.markPrepared();
    const auto clk=0x0af00000u+kDpPortC0.dispccLinkCbcr;
    stuck.regs[clk]=0x80000000u;
    CHECK(!broken.configure(kDpRateRbrKbps,4,true,false));
    CHECK_EQ(stuck.regs[clk]&1u,0u);
    CHECK_EQ(stuck.regs[q+0x2218u],2u);
    CHECK(stuck.stateWrites.empty());
    // Pin D: AUX already owns QMP in USB3DP, never revert COM to DP-only.
    for (bool reversed : {false, true}) {
        MockLinkHw paired;
        paired.regs[q] = 3u;
        MmioBus mb = paired.bus();
        DpLinkHardware h(mb, kDpPortC0, reversed, qcfg);
        h.markPrepared();
        CHECK(h.configure(kDpRateHbrKbps, 2u, true, false));
        CHECK_EQ(paired.regs[q], 3u);
        CHECK_EQ(paired.regs[q + 0x2218u], reversed ? 0x6du : 0x75u);
        CHECK_EQ(paired.regs[q + 0x221cu], reversed ? 0x4cu : 0x5cu);
        CHECK_EQ(paired.regs[q + 0x2270u], 0x01u);
        CHECK_EQ(paired.regs[kDpPortC0.dpLinkBase + kDpLinkConfigurationCtrl], 0x4157u);
        const size_t begin = paired.writes.size();
        h.resetLink();
        CHECK(h.resetOk());
        const uint32_t reset = kDpPortC0.dpAhbBase + kDpAhbSwReset;
        const uint32_t clk = 0x0af00000u + kDpPortC0.dispccLinkCbcr;
        size_t on=0, off=0, gated=0;
        for (size_t i = begin; i < paired.writes.size(); ++i) {
            const auto w = paired.writes[i];
            if (w.first == reset && (w.second & 1u)) on = i;
            if (w.first == reset && !(w.second & 1u)) off = i;
            if (w.first == clk && !(w.second & 1u)) gated = i;
        }
        CHECK(on >= begin && off > on && gated > off);
        CHECK(h.configure(kDpRateHbrKbps, 2u, true, false));
        paired.stuckReset = true;
        h.resetLink();
        CHECK(!h.resetOk());
        CHECK(!h.configure(kDpRateHbrKbps, 2u, true, false));
    }
    // C1/QMP1 deltas: separate bases, TYPEC reverse 0x03, PD_CTL 2-lane reverse 0x6d.
    MockLinkHw hw3;
    MmioBus bus3 = hw3.bus();
    DpLinkHardware link3(bus3, kDpPortC1, true, qcfg);
    CHECK(link3.prepare());
    CHECK_EQ(hw3.regs[0x08903000u + 0x0010u], 0x03u);
    CHECK_EQ(hw3.regs[0x08903000u + 0x0000u], 0x02u);
    CHECK_EQ(hw3.regs[0x08905000u + 0x0044u], 0x17u);
    CHECK(link3.configure(kDpRateHbr2Kbps, 2u, true, false));
    CHECK_EQ(hw3.regs[0x08903000u + 0x2218u], 0x6du);
    CHECK_EQ(hw3.regs[0x08903000u + 0x221cu], 0x4cu);
    CHECK_EQ(hw3.regs[0x08903000u + 0x2270u], 0x02u);
    CHECK_EQ(hw3.regs[kDpPortC1.dpLinkBase + kDpLinkConfigurationCtrl], 0x4157u);
    CHECK_EQ(hw3.regs[0x0af00000u + kDpPortC1.dispccLinkCmdRcg + 4u], 0x101u);
    CHECK_EQ(hw3.regs[0x0af00000u + kDpPortC1.dispccLinkCbcr] & 1u, 1u);
    CHECK_EQ(hw3.regs[0x0af00000u + kDpPortC1.dispccLinkIntfCbcr] & 1u, 1u);
}

static void testStream() {
    std::printf("[DP controller stream: pixel RCG, MSA, MVID/NVID, TU, SEND_VIDEO]\n");
    uint32_t bn = 0, bd = 0;
    dpRationalBestApproximation(1350000u, 148500u, 0xffffu, 0xffffu, bn, bd);
    CHECK_EQ(bn, 100u); CHECK_EQ(bd, 11u);
    uint32_t m = 0, n = 0, d = 0;
    CHECK(dpPixelClockMnd(kDpRateHbr2Kbps, 148500u, m, n, d));
    CHECK_EQ(m, 0x000bu); CHECK_EQ(n, 0xffa6u); CHECK_EQ(d, 0xff9bu);
    CHECK(dpPixelClockMnd(kDpRateHbr3Kbps, 148500u, m, n, d));
    CHECK_EQ(m, 0x000bu); CHECK_EQ(n, 0xffa6u); CHECK_EQ(d, 0xff9bu);
    CHECK(dpPixelClockMnd(kDpRateHbrKbps, 148500u, m, n, d));
    CHECK_EQ(m, 0x000bu); CHECK_EQ(n, 0xffa6u); CHECK_EQ(d, 0xff9bu);
    CHECK(dpPixelClockMnd(kDpRateRbrKbps, 148500u, m, n, d));
    CHECK_EQ(m, 0x000bu); CHECK_EQ(n, 0xffceu); CHECK_EQ(d, 0xffc3u);
    CHECK(!dpPixelClockMnd(kDpRateHbr2Kbps, 0u, m, n, d));
    uint32_t mvid = 0, nvid = 0;
    CHECK(dpMvidNvid(kDpRateHbr2Kbps, 148500u, mvid, nvid));
    CHECK_EQ(mvid, 17985u); CHECK_EQ(nvid, 65400u);
    CHECK(dpMvidNvid(kDpRateHbr3Kbps, 148500u, mvid, nvid));
    CHECK_EQ(mvid, 17985u); CHECK_EQ(nvid, 98100u);
    CHECK(dpMvidNvid(kDpRateHbrKbps, 148500u, mvid, nvid));
    CHECK_EQ(mvid, 17985u); CHECK_EQ(nvid, 32700u);
    CHECK(dpMvidNvid(kDpRateRbrKbps, 148500u, mvid, nvid));
    CHECK_EQ(mvid, 30030u); CHECK_EQ(nvid, 32760u);
    uint32_t tu = 0, vb = 0;
    CHECK(dpModeFitsLink(dpMode1080p60(), kDpRateHbrKbps, 2u, 24u));
    CHECK(!dpModeFitsLink(dpMode1080p60(), kDpRateRbrKbps, 2u, 24u));
    CHECK(dpSimpleTu(kDpRateHbrKbps, 2u, 148500u, 1920u, 2200u, 24u, tu, vb));
    CHECK_EQ(tu, 39u); CHECK_EQ(vb, 33u);
    CHECK(dpSimpleTu(kDpRateHbr2Kbps, 4u, 148500u, 1920u, 2200u, 24u, tu, vb));
    CHECK_EQ(tu + 1u, 63u); CHECK_EQ(vb, 13u);
    CHECK(dpSimpleTu(kDpRateHbr2Kbps, 4u, 65000u, 1024u, 1344u, 24u, tu, vb));
    CHECK(tu >= 31u && tu <= 63u); CHECK(vb >= 1u);

    MockLinkHw hw;
    MmioBus bus = hw.bus();
    DpCtrl ctrl(bus, kDpPortC0);
    CHECK(ctrl.enableMainlink());
    DpStream st(bus, kDpPortC0, ctrl);
    DpStreamResult r;
    CHECK_EQ((int)st.program(dpMode1024x768p60(), kDpRateHbr2Kbps, 4u, &r),
             (int)DpStreamError::Ok);
    CHECK_EQ(st.lastStep(), 0u);
    CHECK(r.pixelClockEnabled && r.videoSent && r.mainlinkReady);
    CHECK_EQ(r.error, DpStreamError::Ok);
    const uint32_t pc = kDpPortC0.dispccPixel0CmdRcg;
    CHECK_EQ(hw.regs[0x0af00000u + pc + 8u], r.pixelM);
    CHECK_EQ(hw.regs[0x0af00000u + pc + 12u], r.pixelN);
    CHECK_EQ(hw.regs[0x0af00000u + pc + 16u], r.pixelD);
    CHECK_EQ(hw.regs[0x0af00000u + pc + 8u], 0x000du);   // 65000/1350000 -> 13/270
    CHECK_EQ(hw.regs[0x0af00000u + pc + 12u], 0xfefeu); // ~(270-13)
    CHECK_EQ(hw.regs[0x0af00000u + pc + 16u], 0xfef1u); // ~270
    CHECK_EQ(hw.regs[0x0af00000u + pc + 4u] & 0x2200u, 0x2200u);
    CHECK_EQ(hw.regs[0x0af00000u + kDpPortC0.dispccPixel0Cbcr] & 1u, 1u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkL2pLaneMap], 0xe4u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkConfigurationCtrl] & 0x100u, 0x100u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkConfigurationCtrl] & 0x1880u, 0u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkMisc1Misc0], 0x21u);
    CHECK_EQ((hw.regs[kDpPortC0.dpLinkBase + kDpLinkMainlinkCtrl] >> 23) & 3u, 3u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkMsaHorVer], (806u << 16) | 1344u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkStartHorVer], (35u << 16) | 296u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkActiveHorVer], (768u << 16) | 1024u);
    const uint32_t wp = (6u << 16) | (1u << 31) | 136u | (1u << 15);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkWidthPolarity], wp);
    CHECK_EQ(r.msaWidthPol, wp);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkMvid], r.mvid);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkNvid], r.nvid);
    CHECK(r.mvid != 0u && r.nvid != 0u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkTu], r.tuSizeMinus1);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkValidBoundary],
             (r.delayStartLink << 16) | r.validBoundary);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkValidBoundary] >> 16,
             r.delayStartLink);
    CHECK(r.delayStartLink >= 1u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkValidBoundary2], 0u);
    CHECK_EQ(hw.regs[kDpPortC0.dpP0Base + 0x07cu], 0u);
    CHECK_EQ(hw.regs[kDpPortC0.dpP0Base + 0x014u] & (1u << 4), 0u); // widebus OFF
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkStateCtrl], 0x80u);
    CHECK_EQ(hw.regs[kDpPortC0.dpAhbBase + kDpAhbIntrStatus2] & 1u, 0u);
    // PIXEL0 idempotence: same mode/rate succeeds without touching RCG; a
    // different mode or link rate must be rejected while the clock is on.
    DpStreamResult ri;
    CHECK(st.startPixelClock(dpMode1024x768p60(), kDpRateHbr2Kbps, &ri));
    CHECK_EQ(ri.pixelM, 0x000du); CHECK_EQ(ri.pixelN, 0xfefeu);
    CHECK(!st.startPixelClock(dpMode1024x768p60(), kDpRateRbrKbps, &ri));
    CHECK(!st.startPixelClock(dpMode1080p60(), kDpRateHbr2Kbps, &ri));
    CHECK_EQ(hw.regs[0x0af00000u + pc + 8u], 0x000du); // old RCG untouched
    CHECK(st.pushIdle());
    const auto once = hw.stateWrites.size();
    CHECK(st.pushIdle());
    CHECK_EQ(hw.stateWrites.size(), once);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkStateCtrl], 0x100u);
    CHECK_EQ(hw.regs[0x0af00000u + kDpPortC0.dispccPixel0Cbcr] & 1u, 1u); // clock still on
    st.stop();
    CHECK_EQ(hw.regs[0x0af00000u + kDpPortC0.dispccPixel0Cbcr] & 1u, 0u);
    CHECK_EQ(hw.stateWrites.size(), once);
    CHECK(st.startPixelClock(dpMode1080p60(), kDpRateHbr2Kbps, &ri));
    // 1080p60 (needs 2-LM DPU, but the DP controller MSA path is independent).
    DpStreamResult r2;
    CHECK_EQ((int)st.program(dpMode1080p60(), kDpRateHbr2Kbps, 4u, &r2),
             (int)DpStreamError::Ok);
    CHECK_EQ(r2.msaTotal, (1125u << 16) | 2200u);
    CHECK_EQ(r2.msaActive, (1080u << 16) | 1920u);
    CHECK_EQ(r2.msaSyncStart, (41u << 16) | 192u);
    CHECK_EQ(r2.msaWidthPol, (5u << 16) | 44u);
    CHECK_EQ(r2.mvid, 17985u); CHECK_EQ(r2.nvid, 65400u);
    CHECK_EQ(r2.pixelM, 0x000bu);
    hw.idleTimeout = true;
    const auto polls = hw.delays.size();
    CHECK(!st.pushIdle());
    CHECK_EQ(hw.delays.size(), polls + 30u);
    st.stop();
    CHECK_EQ(hw.regs[kDpPortC0.dispccPixel0Cbcr] & 1u, 0u);
    CHECK_EQ(hw.regs[kDpPortC0.dpLinkBase + kDpLinkStateCtrl], 0x100u);
    // Bad inputs.
    DpDisplayMode bad = dpMode1024x768p60(); bad.hTotal = 1u;
    DpStreamError e = st.program(bad, kDpRateHbr2Kbps, 4u, &r2);
    CHECK_EQ((int)e, (int)DpStreamError::BadMode);
    e = st.program(dpMode1024x768p60(), 123u, 4u, &r2);
    CHECK_EQ((int)e, (int)DpStreamError::BadRate);
}

static void testProviderModel() {
    std::printf("[provider timing payload, UUID, deferred registration/count model]\n");
    DpTimingPayload p;
    CHECK(dpBuildTimingPayload(dpMode1080p60(), p));
    auto le32 = [&](size_t o) {
        return (uint32_t)p.bytes[o] | ((uint32_t)p.bytes[o + 1] << 8) |
               ((uint32_t)p.bytes[o + 2] << 16) | ((uint32_t)p.bytes[o + 3] << 24);
    };
    CHECK_EQ(le32(4), 2200u); CHECK_EQ(le32(8), 1920u);
    CHECK_EQ(le32(12), 44u); CHECK_EQ(le32(16), 148u); CHECK_EQ(le32(20), 88u);
    CHECK_EQ(le32(28), 1u);
    CHECK_EQ(le32(36), 1125u); CHECK_EQ(le32(40), 1080u);
    CHECK_EQ(le32(44), 5u); CHECK_EQ(le32(48), 36u); CHECK_EQ(le32(52), 4u);
    CHECK_EQ(le32(56), 60u << 16);
    uint64_t pclk = 0;
    for (uint32_t i = 0; i < 8u; ++i) pclk |= (uint64_t)p.bytes[68 + i] << (8u * i);
    CHECK_EQ(pclk, 148500000ull);
    CHECK_EQ(p.bytes[0], 0u);
    DpDisplayMode neg = dpMode1024x768p60();
    CHECK(dpBuildTimingPayload(neg, p));
    CHECK_EQ(le32(28), 0u); CHECK_EQ(le32(4), 1344u); CHECK_EQ(le32(36), 806u);
    DpTimingElement te;
    CHECK(dpBuildTimingElement(dpMode1080p60(), 0u, 1u, te));
    CHECK_EQ(te.timingId, 2000u); CHECK_EQ(te.colorId, 200u); CHECK_EQ(te.score, 100000u);
    CHECK_EQ(te.payload.bytes[4], 0x98u); // 2200 = 0x898, low byte at offset4
    CHECK(dpBuildTimingElement(dpMode1080p60(), 1u, 1u, te));
    CHECK_EQ(te.timingId, 2001u); CHECK_EQ(te.score, 200000u);
    CHECK(!dpBuildTimingElement(dpMode1080p60(), 8u, 1u, te));
    // 59.94 Hz rounding to 60 in the 16.16 field (sheng uses integer Hz).
    DpDisplayMode m5994 = dpMode1080p60(); m5994.refreshMilliHz = 59940u;
    CHECK(dpBuildTimingPayload(m5994, p));
    CHECK_EQ(le32(56), 60u << 16);

    char u1[37], u2[37], u3[37];
    CHECK(dpFormatDisplayUuid(u1, "DEL", 0x1234u, 0xabcdef01u));
    CHECK(dpFormatDisplayUuid(u2, "DEL", 0x1234u, 0xabcdef01u));
    CHECK(dpFormatDisplayUuid(u3, "DEL", 0x1235u, 0xabcdef01u));
    CHECK(std::strlen(u1) == 36u);
    CHECK_EQ(u1[8], '-'); CHECK_EQ(u1[13], '-'); CHECK_EQ(u1[18], '-'); CHECK_EQ(u1[23], '-');
    CHECK_EQ(u1[14], '4'); // version nibble
    CHECK(std::strcmp(u1, u2) == 0);
    CHECK(std::strcmp(u1, u3) != 0);
    for (size_t i = 0; i < 36; ++i) {
        const char c = u1[i];
        CHECK((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || c == '-');
    }

    DpExtRegistration g;
    CHECK_EQ((int)g.publish(), (int)DpExtRegError::Disabled);
    CHECK_EQ(g.refFb(), 1u); CHECK_EQ(g.actFb(), 1u);
    g.enable();
    CHECK_EQ((int)g.publish(), (int)DpExtRegError::ModesNotReady);
    g.noteModesReady();
    CHECK_EQ((int)g.publish(), (int)DpExtRegError::Ok);
    CHECK(g.published());
    CHECK_EQ(g.refFb(), 2u); CHECK_EQ(g.actFb(), 2u); CHECK(g.countsConsistent());
    CHECK(!g.hotplug());
    const uint32_t gen = g.generation();
    CHECK_EQ((int)g.startHotplug(gen - 1u), (int)DpExtRegError::StaleGeneration);
    CHECK(!g.hotplug());
    CHECK_EQ((int)g.startHotplug(gen), (int)DpExtRegError::Ok);
    CHECK(g.hotplug());
    CHECK_EQ((int)g.publish(), (int)DpExtRegError::AlreadyPublished);
    CHECK_EQ((int)g.stopHotplug(gen), (int)DpExtRegError::Ok);
    CHECK(!g.hotplug());
    CHECK_EQ((int)g.unpublish(), (int)DpExtRegError::Ok);
    CHECK_EQ(g.refFb(), 1u); CHECK_EQ(g.actFb(), 1u);
    CHECK_EQ((int)g.startHotplug(gen), (int)DpExtRegError::StaleGeneration);
    CHECK_EQ((int)g.unpublish(), (int)DpExtRegError::NotPublished);
    g.disable();
    CHECK(!g.enabled());
    CHECK_EQ(g.refFb(), 1u); CHECK_EQ(g.actFb(), 1u);
    CHECK_EQ((int)g.publish(), (int)DpExtRegError::Disabled);
}

struct BridgeEvents {
    int props = 0, nodeOn = 0, nodeOff = 0, hot1 = 0, hot0 = 0, mode = 0;
    int swapsOk = 0, swapsFail = 0, vsyncs = 0, topo = 0, applies = 0;
    uint32_t lastTimingId = 0, lastModeW = 0;
    uint8_t propCount = 0;
    char lastUuid[37] = {};
    bool applyOk = true;
    std::vector<std::string> log;
};
static bool beProps(void *ctx, const DpModeList &modes,
                    const DpTimingElement *els, uint8_t n, const char *uuid,
                    const DpEdidReadResult *) {
    auto *e = static_cast<BridgeEvents *>(ctx);
    ++e->props; e->propCount = n;
    std::strncpy(e->lastUuid, uuid, 36); e->lastUuid[36] = 0;
    if (n > 0) {
        CHECK_EQ(els[0].timingId, 2000u);
        CHECK_EQ(els[0].colorId, 200u);
    }
    (void)modes;
    e->log.push_back("props");
    return true;
}
static bool beNode(void *ctx, bool present) {
    auto *e = static_cast<BridgeEvents *>(ctx);
    if (present) { ++e->nodeOn; e->log.push_back("node+service on"); }
    else { ++e->nodeOff; e->log.push_back("node+service off"); }
    return true;
}
static void beHot(void *ctx, bool connected) {
    auto *e = static_cast<BridgeEvents *>(ctx);
    if (connected) { ++e->hot1; e->log.push_back("hotplug 1"); }
    else { ++e->hot0; e->log.push_back("hotplug 0"); }
}
static bool beApply(void *ctx, const DpDisplayMode &m, uint32_t idx) {
    auto *e = static_cast<BridgeEvents *>(ctx);
    ++e->applies; e->lastModeW = m.width; (void)idx;
    return e->applyOk;
}
static void beMode(void *ctx, const DpDisplayMode &m, uint32_t timingId) {
    auto *e = static_cast<BridgeEvents *>(ctx);
    ++e->mode; e->lastTimingId = timingId; e->lastModeW = m.width;
    e->log.push_back("mode");
}
static void beSwap(void *ctx, uint32_t, bool ok) {
    auto *e = static_cast<BridgeEvents *>(ctx);
    if (ok) ++e->swapsOk; else ++e->swapsFail;
    e->log.push_back(ok ? "swap ok" : "swap fail");
}
static void beVsync(void *ctx, uint64_t) {
    auto *e = static_cast<BridgeEvents *>(ctx);
    ++e->vsyncs; e->log.push_back("vsync");
}
static void beTopo(void *ctx, DpTopology) {
    auto *e = static_cast<BridgeEvents *>(ctx);
    ++e->topo; e->log.push_back("topology");
}

static void testNativeScanout() {
    BridgeEvents ev;
    DpExtProviderCallbacks cb{};
    cb.ctx=&ev; cb.publishProperties=beProps;cb.publishNodeAndService=beNode;
    cb.hotplugNotify=beHot;cb.swapComplete=beSwap;
    DpDisplayLimits lim;lim.maxWidth=1920;lim.maxHeight=1080;
    lim.linkRateKbps=kDpRateHbr2Kbps;lim.lanes=4;
    const auto edid=makeEdid2();
    auto raw=edid;
    for(int i=1;i<=6;++i)raw.raw[i]=255;
    raw.raw[127]=6;
    DpModeList list{};list.count=1;list.modes[0]=dpMode1080p60();
    DpTimingElement e{};
    CHECK(dpBuildTimingElement(list.modes[0],0,0,e));
    auto setter=[](OSObject*,uint64_t,uint32_t){return true;};
    int successes=0;
    for(int i=0;i<40;++i){
        allocFail=i;
        auto *dict=dpNativeProperties(list,&e,1,"external",raw,setter);
        if(dict){++successes;dict->release();}
        CHECK_EQ(liveOS,0);
    }
    allocFail=-1;CHECK(successes>0 && successes<40);
    // Live-like two-extension EDID: base + ext1 (non-CTA) + ext2 (CTA), all
    // checksums valid, raw[126]=2 -> blocksRead=3 must pass.
    {
        DpEdidReadResult multi = raw;
        multi.blocksRead = 3u;
        multi.raw[126] = 2u;
        multi.raw[127] = 4u; // sum(base 0..126 now 252) -> 256
        for (int b = 1; b <= 2; ++b) {
            uint8_t *x = multi.raw + b * 128;
            for (int i = 0; i < 128; ++i) x[i] = 0;
            x[0] = 0x02u; x[1] = 0x03u;
            x[127] = (uint8_t)((0x100u - 5u) & 0xffu);
        }
        auto *md = dpNativeProperties(list, &e, 1, "external", multi, setter);
        CHECK(md != nullptr);
        if (md) md->release();
        multi.raw[126] = 3u; // declared 4 blocks but only 3 read -> reject
        auto *badMulti = dpNativeProperties(list, &e, 1, "external", multi, setter);
        CHECK(badMulti == nullptr);
    }
    raw.raw[127]^=1;
    CHECK(!dpNativeProperties(list,&e,1,"external",raw,setter));
    auto bad=cb;
    bad.publishProperties=[](void*,const DpModeList&,const DpTimingElement*,
                                 uint8_t,const char*,const DpEdidReadResult*){return false;};
    DpExtProvider noProps(bad,lim);
    CHECK(!noProps.onEdid(edid));
    CHECK(noProps.startVideo()==DpExtRegError::ModesNotReady);
    bad=cb;
    bad.publishNodeAndService=[](void*,bool){return false;};
    DpExtProvider noService(bad,lim);
    CHECK(noService.onEdid(edid));
    CHECK(noService.startVideo()==DpExtRegError::PublishFailed);
    CHECK(noService.registration().refFb()==1 && !noService.registration().hotplug());
    CHECK(!ev.hot1);
    DpExtProvider provider(cb,lim);provider.enable();
    MockRegs regs;seedDsiState(regs);DpDpuPipe pipe(regs.bus());
    DpScanout out(provider,pipe);
    const unsigned stride=7680,n=stride*1080;
    std::vector<uint8_t> a(n),b(n),src(n+4*1080,0x37);
    DpScanSlot x{a.data(),n,0xc7000000u,stride},y{b.data(),n,0xc8000000u,stride};
    bool ok=true;
    auto sync=[](void *ctx,const DpScanSlot&,size_t){return *static_cast<bool*>(ctx);};
    uint32_t last=0;
    for (int cycle=0;cycle<2;++cycle) {
        CHECK(provider.onEdid(edid));
        CHECK(pipe.startLinear(dpMode1080p60(),x.iova,stride)==DpDpuError::Ok);
        CHECK(!out.bind(x,x,&ok,sync));
        auto overflow=y;overflow.iova=0xffff0000u;
        CHECK(!out.bind(x,overflow,&ok,sync));
        CHECK(out.bind(x,y,&ok,sync));
        CHECK(provider.startVideo()==DpExtRegError::Ok);
        CHECK(provider.startVideo()==DpExtRegError::Ok);
        CHECK_EQ(ev.hot1,cycle+1);
        const auto token=out.epoch();
        DpSwapRequest r{};r.width=1920;r.height=1080;r.strideBytes=stride+4;
        r.sequence=1;r.surfaceId=42;
        CHECK(!out.present(last,r,src.data(),src.size()));
        CHECK(!out.present(token,r,src.data(),n));
        CHECK(out.present(token,r,src.data(),src.size()));
        CHECK_EQ(regs.regs[kDpDpuVig2Base+kSsppSrc0Addr],y.iova);
        CHECK(b.back()==0x37 && a.back()==0);
        CHECK(!provider.selectMode(1));
        CHECK(!out.vsync(last,1));
        CHECK(out.vsync(token,2));
        CHECK(!out.vsync(token,2));
        CHECK_EQ(ev.swapsOk,cycle+1);
        r.sequence=2;ok=false;
        CHECK(!out.present(token,r,src.data(),src.size()));
        CHECK(out.blocked() && provider.broker().status().pendingSequence==0);
        CHECK_EQ(ev.swapsFail,cycle+1);
        regs.regs[kDpDpuIntf0Base+kIntfStatus]=1;
        CHECK(!out.detach() && out.blocked());
        CHECK_EQ(regs.regs[kDpDpuVig2Base+kSsppSrc0Addr],y.iova);
        regs.regs[kDpDpuIntf0Base+kIntfStatus]=0;
        CHECK(out.detach());provider.finishDisconnect();
        CHECK(!out.vsync(token,3));
        last=token;ok=true;
        a.back()=0;
    }
    CHECK_EQ(ev.nodeOn,1);CHECK_EQ(ev.hot0,2);
    provider.shutdown();CHECK_EQ(ev.nodeOff,1);
}

static bool deskStage(void *ctx,const DpModeList &m,const DpTimingElement *els,
                      uint8_t n,const char *uuid,const DpEdidReadResult *edid) {
    return beProps(ctx,m,els,n,uuid,edid);
}
static bool deskPublish(void *ctx,bool add) { return beNode(ctx,add); }
static void deskNotify(void *ctx,bool connected) { beHot(ctx,connected); }
static bool deskReadyHook(void *,void *) { return true; }

static void testDesktop() {
    std::printf("[DpDesktop: connect / present / vsync / stop lifecycle]\n");
    BridgeEvents ev;
    DesktopHooks h{};
    h.ctx=&ev; h.stage=&deskStage; h.publish=&deskPublish;
    h.notify=&deskNotify; h.ready=&deskReadyHook;
    DpDisplayLimits lim; lim.maxWidth=1920; lim.maxHeight=1080;
    lim.linkRateKbps=kDpRateHbr2Kbps; lim.lanes=4;
    MockRegs regs; seedDsiState(regs); DpDpuPipe pipe(regs.bus());
    const DpEdidReadResult edid=makeEdid2();
    DpDesktop desk(pipe,h,lim);
    const unsigned stride=7680,n=stride*1080;
    std::vector<uint8_t> a(n),b(n),src(n,0x37);
    DpScanSlot x{a.data(),n,0xc7000000u,stride},y{b.data(),n,0xc8000000u,stride};
    bool ok=true;
    auto sync=[](void *ctx,const DpScanSlot&,size_t){return *static_cast<bool*>(ctx);};
    CHECK_EQ(pipe.startLinear(dpMode1080p60(),x.iova,stride),DpDpuError::Ok);
    CHECK(desk.connect(edid,0,x,y,&ok,sync));
    const uint32_t token=desk.token();
    CHECK(token!=0);
    CHECK_EQ(ev.props,1); CHECK_EQ(ev.nodeOn,1); CHECK_EQ(ev.hot1,1);
    CHECK(desk.ready(&ok)); CHECK(!desk.pending());
    CHECK(!desk.present(0,&ok,stride,src.data(),src.size(),10));
    CHECK(!desk.present(token,&ok,stride,src.data(),src.size(),0)); // stamp=0
    CHECK(desk.present(token,&ok,stride,src.data(),src.size(),10));
    CHECK(desk.pending()); CHECK(!desk.ready(&ok));
    CHECK(!desk.frame(token,10)); // must be > lastSubmit
    CHECK(!desk.frame(token+1,11));
    CHECK(desk.frame(token,11));
    CHECK(!desk.pending()); CHECK(desk.ready(&ok));
    CHECK(desk.present(token,&ok,stride,src.data(),src.size(),12));
    CHECK(desk.frame(token,13));
    CHECK(!desk.frame(token,13));
    CHECK(desk.stopFetch());
    CHECK_EQ(desk.token(),0u);
    CHECK(!desk.blocked());
    CHECK_EQ(ev.hot0,0); // hotplug 0 waits for board stream/link stop
    CHECK(desk.finishDisconnect());
    CHECK_EQ(ev.hot0,1);
    CHECK_EQ(ev.nodeOn,1); // node/service retained across disconnect
    CHECK_EQ(ev.nodeOff,0);
}

static void testProviderBridge() {
    std::printf("[IOKit-adapter bridge: deferred publish, hotplug order, modes]\n");
    BridgeEvents ev;
    DpExtProviderCallbacks cb{};
    cb.ctx = &ev;
    cb.publishProperties = &beProps;
    cb.publishNodeAndService = &beNode;
    cb.hotplugNotify = &beHot;
    cb.applyMode = &beApply;
    cb.modeChanged = &beMode;
    cb.swapComplete = &beSwap;
    cb.vsync = &beVsync;
    cb.topologyChanged = &beTopo;
    DpDisplayLimits lim; // allow 1080p+720p so selectMode has two entries
    lim.maxWidth = 1920u; lim.maxHeight = 1080u;
    lim.linkRateKbps = kDpRateHbr2Kbps; lim.lanes = 4u;
    DpExtProvider prov(cb, lim);
    prov.enable();
    DpEdidReadResult edid = makeEdid2();
    CHECK(prov.onEdid(edid));
    CHECK(ev.props == 1); CHECK_EQ(ev.propCount, 2u);
    CHECK(ev.nodeOn == 0 && ev.hot1 == 0); // not published merely on EDID
    CHECK(!prov.registration().published());
    CHECK_EQ(prov.registration().refFb(), 1u);
    CHECK(std::strlen(ev.lastUuid) == 36u);
    CHECK_EQ(ev.lastUuid[8], '-');
    // Deferred node+service creation, then hotplug(1), then active mode.
    CHECK_EQ((int)prov.startVideo(), (int)DpExtRegError::Ok);
    CHECK_EQ(ev.nodeOn, 1); CHECK_EQ(ev.hot1, 1);
    CHECK(prov.registration().published());
    CHECK_EQ(prov.registration().refFb(), 2u);
    CHECK_EQ(prov.registration().actFb(), 2u);
    CHECK_EQ(ev.mode, 1); CHECK_EQ(ev.lastTimingId, 2000u);
    CHECK_EQ(ev.lastModeW, 1920u);
    // Event order must be node+service before hotplug 1.
    int ni = -1, hi = -1;
    for (size_t i = 0; i < ev.log.size(); ++i) {
        if (ev.log[i] == "node+service on" && ni < 0) ni = (int)i;
        if (ev.log[i] == "hotplug 1" && hi < 0) hi = (int)i;
    }
    CHECK(ni >= 0 && hi > ni);

    // Swap + vsync + topology.
    DpSwapRequest sw{}; sw.sequence = 7; sw.width = 1920; sw.height = 1080;
    sw.strideBytes = 7680; sw.format = kDpPixelFormatBgra8888;
    CHECK(prov.submitSwap(sw));
    prov.onVsync(555ull);
    CHECK_EQ(ev.swapsOk, 1); CHECK_EQ(ev.vsyncs, 1);
    CHECK(prov.setTopology(DpTopology::Mirror));
    CHECK_EQ(ev.topo, 1);
    // Mode switch: adapter applyMode runs before broker commit; timing ID
    // maps index1 -> 2001. A failed hardware apply must preserve old mode.
    ev.applyOk = false;
    CHECK(!prov.selectMode(1));
    CHECK_EQ(prov.broker().status().currentModeIndex, 0u);
    ev.applyOk = true;
    CHECK(prov.selectMode(1));
    CHECK_EQ(ev.applies, 2);
    CHECK_EQ(prov.broker().status().currentModeIndex, 1u);
    CHECK_EQ(ev.lastModeW, 1280u); // 720p (the 1080p preferred was index0)
    CHECK_EQ(ev.lastTimingId, 2001u);
    CHECK(!prov.selectMode(2));
    // Unplug: pending swap fails, hotplug(0), node/service remain 2/2.
    DpSwapRequest sw2{}; sw2.sequence = 8; sw2.width = 1280; sw2.height = 720;
    sw2.strideBytes = 5120; sw2.format = kDpPixelFormatBgra8888;
    CHECK(prov.submitSwap(sw2));
    prov.onDisconnect();
    CHECK_EQ(ev.swapsFail, 1); CHECK_EQ(ev.hot0, 1);
    CHECK(prov.registration().published());
    CHECK_EQ(prov.registration().refFb(), 2u);
    CHECK(!prov.registration().hotplug());
    // Replug: onEdid+startVideo must NOT create a second node/service, and
    // must re-announce hotplug(1).
    CHECK(prov.onEdid(edid));
    CHECK_EQ((int)prov.startVideo(), (int)DpExtRegError::Ok);
    CHECK_EQ(ev.nodeOn, 1);
    CHECK_EQ(ev.hot1, 2);
    CHECK_EQ(prov.registration().refFb(), 2u);
    // Shutdown: node and service withdrawn together (back to 1/1).
    prov.shutdown();
    CHECK_EQ(ev.nodeOff, 1);
    CHECK_EQ(prov.registration().refFb(), 1u);
    CHECK_EQ(prov.registration().actFb(), 1u);
    CHECK(!prov.registration().published());
    CHECK(!prov.registration().hotplug());
}

// --- Ported from tests/test_gaokun_dp_aux.py: polling AUX/DPCD mock ---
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

struct SessOps {
    BridgeEvents *ev = nullptr;
    int fail = 0; // 1 acquire,2 sbu,3 linkPrepare,4 linkTrain,5 dpuPrepare,6 streamProgram,7 dpuKickoff
    bool leased = false, sbu = false, linkPrepared = false, linkTrained = false;
    bool stream = false, dpu = false;
    bool lastReverse = false;
    void log(const char *s) { ev->log.push_back(s); }
    static bool acquire(void *c) {
        auto *o = static_cast<SessOps *>(c); o->log("acquire");
        if (o->fail == 1) return false;
        o->leased = true; return true;
    }
    static void release(void *c) {
        auto *o = static_cast<SessOps *>(c); o->log("release"); o->leased = false;
    }
    static bool sbuConfigure(void *c, bool rev) {
        auto *o = static_cast<SessOps *>(c); o->log("sbu on"); o->lastReverse = rev;
        if (o->fail == 2) return false;
        o->sbu = true; return true;
    }
    static void sbuRestore(void *c) {
        auto *o = static_cast<SessOps *>(c); o->log("sbu restore"); o->sbu = false;
    }
    static bool linkPrepare(void *c) {
        auto *o = static_cast<SessOps *>(c); o->log("link prepare");
        if (o->fail == 3) return false;
        o->linkPrepared = true; return true;
    }
    static bool linkTrain(void *c, uint32_t &rate, uint8_t &lanes) {
        auto *o = static_cast<SessOps *>(c); o->log("link train");
        if (o->fail == 4) return false;
        o->linkTrained = true; rate = kDpRateHbr2Kbps; lanes = 4u; return true;
    }
    static void linkReset(void *c) {
        auto *o = static_cast<SessOps *>(c); o->log("link reset");
        o->linkPrepared = o->linkTrained = false;
    }
    static bool streamProgram(void *c, const DpDisplayMode &, uint32_t, uint8_t) {
        auto *o = static_cast<SessOps *>(c); o->log("stream program");
        if (o->fail == 6) return false;
        o->stream = true; return true;
    }
    static void streamStop(void *c) {
        auto *o = static_cast<SessOps *>(c); o->log("stream stop"); o->stream = false;
    }
    static bool dpuPrepareSolid(void *c, const DpDisplayMode &, uint32_t) {
        auto *o = static_cast<SessOps *>(c); o->log("dpu prepare");
        if (o->fail == 5) return false;
        o->dpu = true; return true;
    }
    static bool dpuKickoff(void *c) {
        auto *o = static_cast<SessOps *>(c); o->log("dpu kickoff");
        if (o->fail == 7) return false;
        return true;
    }
    static void dpuStop(void *c) {
        auto *o = static_cast<SessOps *>(c); o->log("dpu stop"); o->dpu = false;
    }
};
static DpSessionOps sessOps(SessOps &o) {
    DpSessionOps ops{};
    ops.ctx = &o;
    ops.acquire = &SessOps::acquire; ops.release = &SessOps::release;
    ops.sbuConfigure = &SessOps::sbuConfigure; ops.sbuRestore = &SessOps::sbuRestore;
    ops.linkPrepare = &SessOps::linkPrepare; ops.linkTrain = &SessOps::linkTrain;
    ops.linkReset = &SessOps::linkReset;
    ops.streamProgram = &SessOps::streamProgram; ops.streamStop = &SessOps::streamStop;
    ops.dpuPrepareSolid = &SessOps::dpuPrepareSolid;
    ops.dpuKickoff = &SessOps::dpuKickoff; ops.dpuStop = &SessOps::dpuStop;
    return ops;
}
static int lastLog(const BridgeEvents &e, const char *s) {
    int at = -1;
    for (size_t i = 0; i < e.log.size(); ++i) if (e.log[i] == s) at = (int)i;
    return at;
}
static int firstLog(const BridgeEvents &e, const char *s) {
    for (size_t i = 0; i < e.log.size(); ++i) if (e.log[i] == s) return (int)i;
    return -1;
}
static DpExtProviderCallbacks sessCb(BridgeEvents &ev) {
    DpExtProviderCallbacks cb{};
    cb.ctx = &ev;
    cb.publishProperties = &beProps; cb.publishNodeAndService = &beNode;
    cb.hotplugNotify = &beHot; cb.applyMode = &beApply; cb.modeChanged = &beMode;
    cb.swapComplete = &beSwap; cb.vsync = &beVsync; cb.topologyChanged = &beTopo;
    return cb;
}

static void testSession() {
    std::printf("[session bring-up/teardown ordering, rollback, hotplug drain]\n");
    BridgeEvents ev; SessOps so; so.ev = &ev;
    DpExtProviderCallbacks cb = sessCb(ev);
    DpDisplayLimits lim; lim.maxWidth = 1920u; lim.maxHeight = 1080u;
    lim.linkRateKbps = kDpRateHbr2Kbps; lim.lanes = 4u;
    DpSession s(sessOps(so), cb, lim, true);
    s.enable();
    CHECK(s.state() == DpSessionState::Off);
    CHECK(s.onEdid(makeEdid2()));
    CHECK(s.state() == DpSessionState::ModesReady);
    CHECK_EQ(s.provider().registration().refFb(), 1u);
    CHECK(ev.nodeOn == 0 && ev.hot1 == 0);
    CHECK(s.connect(0xff112233u));
    CHECK(s.streaming());
    CHECK_EQ(s.provider().registration().refFb(), 2u);
    CHECK_EQ(s.provider().registration().actFb(), 2u);
    CHECK(ev.nodeOn == 1); CHECK(ev.hot1 == 1);
    CHECK(so.lastReverse); // reverse CC passed to SBU
    CHECK_EQ(so.fail, 0);
    // Bring-up ordering: lease -> SBU -> link prep/train -> DPU prepare ->
    // stream/SEND_VIDEO -> DPU kickoff -> node+service -> hotplug(1).
    CHECK(firstLog(ev, "props") < firstLog(ev, "acquire"));
    CHECK(lastLog(ev, "acquire") < lastLog(ev, "sbu on"));
    CHECK(lastLog(ev, "sbu on") < lastLog(ev, "link prepare"));
    CHECK(lastLog(ev, "link prepare") < lastLog(ev, "link train"));
    CHECK(lastLog(ev, "link train") < lastLog(ev, "dpu prepare"));
    CHECK(lastLog(ev, "dpu prepare") < lastLog(ev, "stream program"));
    CHECK(lastLog(ev, "stream program") < lastLog(ev, "dpu kickoff"));
    CHECK(lastLog(ev, "dpu kickoff") < lastLog(ev, "node+service on"));
    CHECK(lastLog(ev, "node+service on") < lastLog(ev, "hotplug 1"));
    // Unplug: pending swap fails first, then PUSH_IDLE -> timing off -> link
    // reset -> SBU restore -> release, and only then hotplug(0).
    DpSwapRequest sw{}; sw.sequence = 11; sw.width = 1920; sw.height = 1080;
    sw.strideBytes = 7680; sw.format = kDpPixelFormatBgra8888;
    CHECK(s.provider().submitSwap(sw));
    s.disconnect();
    CHECK(s.state() == DpSessionState::Off);
    CHECK(!so.leased && !so.sbu && !so.linkPrepared && !so.linkTrained && !so.stream && !so.dpu);
    CHECK_EQ(ev.swapsFail, 1); CHECK_EQ(ev.hot0, 1); CHECK_EQ(ev.nodeOff, 0);
    CHECK(s.provider().registration().published());
    CHECK_EQ(s.provider().registration().refFb(), 2u);
    const int base = firstLog(ev, "swap fail");
    CHECK(base >= 0 && base < lastLog(ev, "stream stop"));
    CHECK(lastLog(ev, "stream stop") < lastLog(ev, "dpu stop"));
    CHECK(lastLog(ev, "dpu stop") < lastLog(ev, "link reset"));
    CHECK(lastLog(ev, "link reset") < lastLog(ev, "sbu restore"));
    CHECK(lastLog(ev, "sbu restore") < lastLog(ev, "release"));
    CHECK(lastLog(ev, "release") < lastLog(ev, "hotplug 0"));
    // Replug: no second node/service, hotplug(1) again.
    CHECK(s.onEdid(makeEdid2()));
    CHECK(s.connect(0xff112233u));
    CHECK(ev.nodeOn == 1); CHECK(ev.hot1 == 2);
    CHECK_EQ(s.provider().registration().refFb(), 2u);
    s.shutdown();
    CHECK_EQ(ev.nodeOff, 1);
    CHECK_EQ(s.provider().registration().refFb(), 1u);
    CHECK_EQ(s.provider().registration().actFb(), 1u);
    CHECK(s.state() == DpSessionState::Off);

    // Fail-closed rollback at every hardware stage: no node/service/hotplug.
    for (int stage = 1; stage <= 7; ++stage) {
        BridgeEvents fe; SessOps fo; fo.ev = &fe; fo.fail = stage;
        DpExtProviderCallbacks fcb = sessCb(fe);
        DpSession fs(sessOps(fo), fcb, lim, false);
        fs.enable();
        CHECK(fs.onEdid(makeEdid2()));
        CHECK(!fs.connect(0xff112233u));
        CHECK(fs.state() == DpSessionState::Error);
        CHECK(fe.nodeOn == 0 && fe.hot1 == 0);
        CHECK_EQ(fs.provider().registration().refFb(), 1u);
        CHECK(!fo.leased && !fo.sbu && !fo.linkPrepared && !fo.linkTrained &&
              !fo.stream && !fo.dpu);
        if (stage >= 2) CHECK(lastLog(fe, "release") >= 0);
        if (stage == 2) {
            CHECK(firstLog(fe, "sbu restore") >= 0);
            CHECK(firstLog(fe, "link prepare") < 0);
        } else if (stage == 3) {
            CHECK(firstLog(fe, "link reset") >= 0);
            CHECK(firstLog(fe, "dpu prepare") < 0);
        } else if (stage == 4) {
            CHECK(firstLog(fe, "link train") >= 0);
            CHECK(firstLog(fe, "link reset") >= 0);
            CHECK(firstLog(fe, "dpu prepare") < 0);
        } else if (stage == 5) {
            CHECK(firstLog(fe, "dpu stop") >= 0);
            CHECK(firstLog(fe, "stream program") < 0);
        } else if (stage == 6) {
            CHECK(firstLog(fe, "stream stop") >= 0);
            CHECK(lastLog(fe, "stream stop") < lastLog(fe, "dpu stop"));
            CHECK(lastLog(fe, "dpu stop") < lastLog(fe, "link reset"));
        } else if (stage == 7) {
            CHECK(firstLog(fe, "dpu kickoff") >= 0);
            CHECK(lastLog(fe, "dpu kickoff") < lastLog(fe, "dpu stop"));
            CHECK(lastLog(fe, "stream stop") < lastLog(fe, "dpu stop"));
        }
        // After a failure, a fresh EDID + connect retries cleanly.
        fo.fail = 0;
        CHECK(fs.onEdid(makeEdid2()));
        CHECK(fs.connect(0xff112233u));
        CHECK(fe.nodeOn == 1 && fe.hot1 == 1);
        fs.shutdown();
        CHECK_EQ(fs.provider().registration().refFb(), 1u);
    }
    // Bad EDID and connect without modes fail without touching hardware.
    {
        BridgeEvents be; SessOps bo; bo.ev = &be;
        DpExtProviderCallbacks bcb = sessCb(be);
        DpSession bs(sessOps(bo), bcb, lim, false);
        bs.enable();
        CHECK(!bs.connect());
        CHECK(bs.state() == DpSessionState::Error);
        CHECK_EQ(bo.fail, 0);
        CHECK(be.log.empty());
    }
}

// Combined DPU + link + AUX/DPCD mock, matching real address ranges.
struct GlueFabric {
    MockDpAuxDevice aux;
    MockRegs dpu;
    MockLinkHw link;
    uint32_t read32(uint32_t a) {
        if (a >= 0x0ae01000u && a < 0x0ae6f000u) return dpu.read32(a);
        if (a >= kTlmmBase && a < 0x0f300000u) return dpu.read32(a);
        if (a >= 0x0ae90000u && a < 0x0ae90400u) {
            if (a == kDp0AhbBase + kDpAhbRegIntrStatus2) return link.read32(a);
            return aux.read32(a);
        }
        return link.read32(a);
    }
    void write32(uint32_t a, uint32_t v) {
        if (a >= 0x0ae01000u && a < 0x0ae6f000u) { dpu.write32(a, v); return; }
        if (a >= kTlmmBase && a < 0x0f300000u) { dpu.write32(a, v); return; }
        if (a >= 0x0ae90000u && a < 0x0ae90400u) {
            if (a == kDp0AhbBase + kDpAhbRegIntrStatus2) link.write32(a, v);
            else aux.write32(a, v);
            return;
        }
        link.write32(a, v);
    }
    void delayUs(uint32_t us) { aux.delayUs(us); }
};
static uint32_t glueRead(void *c, uint32_t a) { return static_cast<GlueFabric *>(c)->read32(a); }
static void glueWrite(void *c, uint32_t a, uint32_t v) { static_cast<GlueFabric *>(c)->write32(a, v); }
static void glueDelay(void *c, uint32_t us) { static_cast<GlueFabric *>(c)->delayUs(us); }

struct GlueOwners {
    uint32_t owner = 0;
    static bool tryClaim(void *c, uint8_t) {
        auto *o = static_cast<GlueOwners *>(c);
        if (o->owner != 0u) return false;
        o->owner = kDpOwnerValue; return true;
    }
    static bool release(void *c, uint8_t) {
        auto *o = static_cast<GlueOwners *>(c);
        const bool ok = (o->owner == kDpOwnerValue);
        o->owner = 0; return ok;
    }
    static uint32_t get(void *c, uint8_t) {
        return static_cast<GlueOwners *>(c)->owner;
    }
};
static DpOwnerOps glueOwners(GlueOwners &o) {
    DpOwnerOps ops{};
    ops.ctx = &o; ops.tryClaim = &GlueOwners::tryClaim;
    ops.release = &GlueOwners::release; ops.owner = &GlueOwners::get;
    return ops;
}
static void glueDtd(uint8_t *d, uint16_t pclk10, uint16_t ha, uint16_t hb,
                    uint16_t va, uint16_t vb, uint16_t hfp, uint16_t hsw,
                    uint16_t vfp, uint16_t vsw, uint8_t flags = 0x1eu) {
    d[0] = (uint8_t)(pclk10 & 0xffu); d[1] = (uint8_t)(pclk10 >> 8);
    d[2] = (uint8_t)(ha & 0xffu); d[3] = (uint8_t)(hb & 0xffu);
    d[4] = (uint8_t)((((ha >> 8) & 0x0fu) << 4) | ((hb >> 8) & 0x0fu));
    d[5] = (uint8_t)(va & 0xffu); d[6] = (uint8_t)(vb & 0xffu);
    d[7] = (uint8_t)((((va >> 8) & 0x0fu) << 4) | ((vb >> 8) & 0x0fu));
    d[8] = (uint8_t)(hfp & 0xffu); d[9] = (uint8_t)(hsw & 0xffu);
    d[10] = (uint8_t)(((vfp & 0x0fu) << 4) | (vsw & 0x0fu));
    d[11] = (uint8_t)((((hfp >> 8) & 0x03u) << 6) |
                      (((hsw >> 8) & 0x03u) << 4) |
                      (((vfp >> 4) & 0x03u) << 2) | ((vsw >> 4) & 0x03u));
    d[17] = flags;
}
static std::vector<uint8_t> glueEdid1080() {
    std::vector<uint8_t> e(128, 0);
    const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    for (int i = 0; i < 8; ++i) e[(size_t)i] = hdr[i];
    e[8] = 0x10; e[9] = 0xac; e[10] = 0x34; e[11] = 0x12;
    e[12] = 0xef; e[13] = 0xcd; e[14] = 0xab; e[15] = 0x89;
    e[16] = 10; e[17] = 35; e[18] = 1; e[19] = 4; e[20] = 0x80;
    e[21] = 51; e[22] = 29; e[23] = 0x78;
    glueDtd(&e[54], 14850, 1920, 280, 1080, 45, 88, 44, 4, 5);
    e[72 + 3] = 0xfc;
    const char *name = "Glue Test";
    for (int i = 0; name[i] != '\0' && i < 13; ++i) e[72 + 5 + i] = (uint8_t)name[i];
    e[72 + 5 + 12] = 0x0a;
    e[90 + 3] = 0x10; e[108 + 3] = 0x10;
    e[126] = 0;
    uint32_t sum = 0;
    for (int i = 0; i < 127; ++i) sum += e[(size_t)i];
    e[127] = (uint8_t)((0x100u - (sum & 0xffu)) & 0xffu);
    return e;
}

static std::vector<uint8_t> glueEdid1440() {
    // Live HKC 2560x1440@60 DTD (241.7 MHz, positive sync), 128-byte EDID.
    std::vector<uint8_t> e(128, 0);
    const uint8_t hdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    for (int i = 0; i < 8; ++i) e[(size_t)i] = hdr[i];
    e[8] = 0x10; e[9] = 0xac; e[10] = 0x34; e[11] = 0x12;
    e[12] = 0xef; e[13] = 0xcd; e[14] = 0xab; e[15] = 0x89;
    e[16] = 10; e[17] = 35; e[18] = 1; e[19] = 4; e[20] = 0x80;
    e[21] = 51; e[22] = 29; e[23] = 0x78;
    glueDtd(&e[54], 24170, 2560, 160, 1440, 41, 48, 32, 3, 5);
    e[72 + 3] = 0xfc;
    const char *name = "Glue 1440";
    for (int i = 0; name[i] != '\0' && i < 13; ++i) e[72 + 5 + i] = (uint8_t)name[i];
    e[72 + 5 + 12] = 0x0a;
    e[90 + 3] = 0x10; e[108 + 3] = 0x10;
    e[126] = 0;
    uint32_t sum = 0;
    for (int i = 0; i < 127; ++i) sum += e[(size_t)i];
    e[127] = (uint8_t)((0x100u - (sum & 0xffu)) & 0xffu);
    return e;
}

static void testGlue() {
    std::printf("[real DpSessionOps glue: AUX/EDID -> link -> DPU -> stream -> provider]\n");
    GlueFabric f; seedDsiState(f.dpu);
    // DPCD 1.4, HBR3/4 lanes, TPS4+TPS3+enhanced; link status reports CR/EQ
    // complete for all lanes (sink model; writes to 0x100.. are accepted).
    const uint8_t raw[16] = {0x14, 0x1e, 0xc4, 0x81, 0, 0, 0x03, 0x85,
                             0x02, 0x10, 0x04, 0x08, 0x10, 0x03, 0x84, 0x03};
    f.aux.dpcd.assign(0x300, 0);
    for (int i = 0; i < 16; ++i) f.aux.dpcd[(size_t)i] = raw[i];
    for (int i = 0; i < 6; ++i) f.aux.dpcd[0x202 + (size_t)i] = 0x77u;
    f.aux.edid = glueEdid1080();
    MmioBus bus{&f, &glueRead, &glueWrite, &glueDelay};
    GlueOwners go;
    DpGlueConfig gcfg;
    gcfg.reverse = false;
    DpGlue glue(bus, kDpPortC0, glueOwners(go), gcfg);
    DpEdidReadResult edid;
    DpDpcdInfo caps;
    CHECK(glue.readEdidAndCaps(edid, caps));
    CHECK(edidReadOk(edid));
    CHECK(caps.valid); CHECK_EQ(caps.maxLinkRateKbps, 8100000u);
    CHECK_EQ(edid.info.modeCount, 1u);
    CHECK_EQ(edid.info.modes[0].hActive, 1920u);
    CHECK(edid.info.modes[0].pixelClockKHz == 148500u);
    CHECK_EQ(go.owner, 0u); // EDID read does not take the port

    BridgeEvents ev; DpExtProviderCallbacks cb = sessCb(ev);
    DpDisplayLimits lim; // default 1920x1080, link HBR2x4 to fit 1080p
    lim.maxWidth = 1920u; lim.maxHeight = 1080u;
    lim.linkRateKbps = kDpRateHbr2Kbps; lim.lanes = 4u;
    DpSession session(glue.sessionOps(), cb, lim, false);
    session.enable();
    CHECK(session.onEdid(edid));
    CHECK(session.connect(0xff224466u));
    CHECK(session.streaming());
    CHECK_EQ(go.owner, kDpOwnerValue);
    CHECK(glue.linkTrained());
    CHECK(glue.trainedRateKbps() == kDpRateHbr3Kbps ||
          glue.trainedRateKbps() == kDpRateHbr2Kbps);
    CHECK_EQ(glue.trainedLanes(), 4u);
    CHECK(glue.linkResult().error == DpLinkError::Ok);
    CHECK(glue.linkResult().attempts >= 1u);
    CHECK(glue.linkResult().trainedRateKbps == glue.trainedRateKbps());
    CHECK(glue.streamResult().videoSent);
    CHECK(glue.videoActive());
    CHECK(glue.dpuResult().active && !glue.dpuResult().twoLm);
    CHECK(glue.dpuResult().guardOk);
    CHECK_EQ(f.dpu.regs[kDpDpuLm2Base + kLmOutSize], (1080u << 16) | 1920u);
    CHECK_EQ(f.dpu.regs[kDpDpuLm3Base + kLmOutSize], 0u);
    CHECK_EQ(f.dpu.regs[kDpDpuCtl2Base + kCtlMerge3dActive], 0u);
    CHECK_EQ(ev.nodeOn, 1); CHECK_EQ(ev.hot1, 1);
    CHECK_EQ(session.provider().registration().refFb(), 2u);
    // The TX pattern was cleared at stream/program time (not before).
    bool sawPatternZero = false, sawSendVideo = false;
    for (auto &cmd : f.aux.cmds) {
        if (cmd.native && !cmd.read && cmd.addr == 0x102u && cmd.payload.size() == 1u &&
            cmd.payload[0] == 0u)
            sawPatternZero = true;
    }
    for (auto &w : f.link.stateWrites) if (w == 0x80u) sawSendVideo = true;
    CHECK(sawPatternZero && sawSendVideo);

    session.disconnect();
    CHECK(!session.streaming());
    CHECK_EQ(go.owner, 0u);
    CHECK(!glue.videoActive());
    CHECK_EQ(ev.hot0, 1);
    CHECK(session.provider().registration().published());
    CHECK_EQ(session.provider().registration().refFb(), 2u);
    session.shutdown();
    CHECK_EQ(session.provider().registration().refFb(), 1u);
    CHECK_EQ(ev.nodeOff, 1);
}

static void testDesktopGlue() {
    std::printf("[DpGlue bringUpLinear + DpDesktop/DpScanout end-to-end]\n");
    const uint8_t raw[16] = {0x14, 0x1e, 0xc4, 0x81, 0, 0, 0x03, 0x85,
                             0x02, 0x10, 0x04, 0x08, 0x10, 0x03, 0x84, 0x03};
    auto seedFabric = [&](GlueFabric &f) {
        seedDsiState(f.dpu);
        f.aux.dpcd.assign(0x300, 0);
        for (int i = 0; i < 16; ++i) f.aux.dpcd[(size_t)i] = raw[i];
        for (int i = 0; i < 6; ++i) f.aux.dpcd[0x202 + (size_t)i] = 0x77u;
        f.aux.edid = glueEdid1080();
    };
    BridgeEvents ev;
    DesktopHooks h{};
    h.ctx=&ev; h.stage=&deskStage; h.publish=&deskPublish;
    h.notify=&deskNotify; h.ready=&deskReadyHook;
    DpDisplayLimits lim; lim.maxWidth=1920; lim.maxHeight=1080;
    lim.linkRateKbps=kDpRateHbr2Kbps; lim.lanes=4;
    const unsigned stride=7680,n=stride*1080;
    std::vector<uint8_t> a(n),b(n),src(n,0x37);
    DpScanSlot x{a.data(),n,0xc7000000u,stride},y{b.data(),n,0xc8000000u,stride};
    bool ok=true;
    auto sync=[](void *ctx,const DpScanSlot&,size_t){return *static_cast<bool*>(ctx);};
    {
        GlueFabric f; seedFabric(f);
        MmioBus bus{&f,&glueRead,&glueWrite,&glueDelay};
        GlueOwners go; DpGlueConfig gcfg;
        DpGlue glue(bus,kDpPortC0,glueOwners(go),gcfg);
        DpEdidReadResult edid; DpDpcdInfo caps;
        CHECK(glue.readEdidAndCaps(edid,caps));
        CHECK_EQ(go.owner,0u);
        DpDesktop desk(glue.dpu(),h,lim);
        CHECK(glue.bringUpLinear(dpMode1080p60(),x.iova,stride));
        CHECK(glue.desktopActive()); CHECK(glue.videoActive());
        CHECK_EQ(go.owner,kDpOwnerValue);
        CHECK(glue.linkTrained());
        CHECK_EQ(glue.dpuResult().twoLm,false);
        CHECK_EQ(f.dpu.regs[kDpDpuLm2Base + kLmOutSize], (1080u << 16) | 1920u);
        CHECK_EQ(f.dpu.regs[kDpDpuCtl2Base + kCtlMerge3dActive], 0u);
        CHECK(glue.streamResult().videoSent);
        CHECK(desk.connect(edid,0,x,y,&ok,sync));
        const uint32_t token=desk.token();
        CHECK(token!=0u); CHECK_EQ(ev.nodeOn,1); CHECK_EQ(ev.hot1,1);
        CHECK(desk.ready(&ok));
        CHECK(desk.present(token,&ok,stride,src.data(),src.size(),10));
        CHECK(desk.frame(token,11));
        glue.pushIdleLinear();
        CHECK_EQ(f.link.regs[kDpPortC0.dpLinkBase+kDpLinkStateCtrl],0x100u);
        CHECK(desk.stopFetch());
        CHECK(!glue.videoActive());
        CHECK(!desk.blocked());
        glue.disconnectLinear();
        CHECK(!glue.desktopActive());
        CHECK_EQ(go.owner,0u);
        CHECK(!glue.linkTrained());
        CHECK(desk.finishDisconnect());
        CHECK_EQ(ev.hot0,1); CHECK_EQ(ev.nodeOn,1); CHECK_EQ(ev.nodeOff,0);
    }
    {
        // Owner busy: bringUpLinear must fail before touching link/SBU/DPU.
        GlueFabric f; seedFabric(f);
        MmioBus bus{&f,&glueRead,&glueWrite,&glueDelay};
        GlueOwners go; go.owner=kDpOwnerValue; DpGlueConfig gcfg;
        DpGlue glue(bus,kDpPortC0,glueOwners(go),gcfg);
        DpEdidReadResult edid; DpDpcdInfo caps;
        CHECK(glue.readEdidAndCaps(edid,caps));
        CHECK(!glue.bringUpLinear(dpMode1080p60(),x.iova,stride));
        CHECK_EQ(go.owner,kDpOwnerValue);
        CHECK(!glue.desktopActive()); CHECK(!glue.videoActive());
        CHECK(!glue.linkTrained());
    }
    {
        // Link CR failure: roll back SBU and ownership; no DPU activation.
        GlueFabric f; seedFabric(f);
        for (int i = 0; i < 6; ++i) f.aux.dpcd[0x202 + (size_t)i] = 0u;
        MmioBus bus{&f,&glueRead,&glueWrite,&glueDelay};
        GlueOwners go; DpGlueConfig gcfg; gcfg.link.shortTrainingDelays=true;
        DpGlue glue(bus,kDpPortC0,glueOwners(go),gcfg);
        DpEdidReadResult edid; DpDpcdInfo caps;
        CHECK(glue.readEdidAndCaps(edid,caps));
        CHECK(!glue.bringUpLinear(dpMode1080p60(),x.iova,stride));
        CHECK_EQ(go.owner,0u);
        CHECK(!glue.desktopActive()); CHECK(!glue.videoActive());
        CHECK(!glue.linkTrained());
        CHECK(f.link.stateWrites.empty() || f.link.stateWrites.back()==0u);
    }
    {
        // Target resolution: live HKC 2560x1440@60 at HBR2 4 lanes, 2-LM
        // DPU + MERGE_3D_1, then real linear scanout through DpDesktop.
        GlueFabric f; seedDsiState(f.dpu);
        f.aux.dpcd.assign(0x300, 0);
        for (int i = 0; i < 16; ++i) f.aux.dpcd[(size_t)i] = raw[i];
        f.aux.dpcd[1] = 0x14; // HBR2 only (live HKC max 5.4 Gbps)
        for (int i = 0; i < 6; ++i) f.aux.dpcd[0x202 + (size_t)i] = 0x77u;
        f.aux.edid = glueEdid1440();
        MmioBus bus{&f,&glueRead,&glueWrite,&glueDelay};
        GlueOwners go; DpGlueConfig gcfg;
        DpGlue glue(bus,kDpPortC0,glueOwners(go),gcfg);
        DpEdidReadResult edid; DpDpcdInfo caps;
        CHECK(glue.readEdidAndCaps(edid,caps));
        DpModeList ml;
        CHECK(dpBuildModeList(edid,false,ml));
        CHECK_EQ(ml.count,1u);
        CHECK_EQ(ml.modes[0].width,2560u); CHECK_EQ(ml.modes[0].height,1440u);
        BridgeEvents ev2;
        DesktopHooks h2=h; h2.ctx=&ev2;
        DpDisplayLimits lim2; lim2.maxWidth=2560; lim2.maxHeight=1440;
        lim2.linkRateKbps=kDpRateHbr2Kbps; lim2.lanes=4;
        DpDesktop desk(glue.dpu(),h2,lim2);
        const unsigned stride2=10240u,n2=stride2*1440u;
        std::vector<uint8_t> a2(n2),b2(n2),src2(n2,0x5a);
        DpScanSlot x2{a2.data(),n2,0xc7000000u,stride2};
        DpScanSlot y2{b2.data(),n2,0xc8000000u,stride2};
        bool ok2=true;
        CHECK(glue.bringUpLinear(ml.modes[0],x2.iova,stride2));
        CHECK_EQ(glue.trainedRateKbps(),kDpRateHbr2Kbps);
        CHECK_EQ(glue.trainedLanes(),4u);
        CHECK(glue.dpuResult().twoLm && glue.dpuResult().guardOk);
        CHECK_EQ(f.dpu.regs[kDpDpuCtl2Base+kCtlMerge3dActive],2u);
        CHECK_EQ(f.dpu.regs[kDpDpuMerge3d1Base+0x004u],3u);
        CHECK_EQ(f.dpu.regs[kDpDpuLm3Base+kLmOutSize],(1440u<<16)|1280u);
        CHECK_EQ(f.link.regs[kDpPortC0.dpLinkBase+kDpLinkMsaHorVer],
                 (1481u<<16)|2720u);
        CHECK(desk.connect(edid,0,x2,y2,&ok2,sync));
        const uint32_t token=desk.token();
        CHECK(token!=0u);
        CHECK(desk.present(token,&ok2,stride2,src2.data(),src2.size(),20));
        CHECK(desk.frame(token,21));
        glue.pushIdleLinear();
        CHECK(desk.stopFetch());
        glue.disconnectLinear();
        CHECK_EQ(go.owner,0u);
        CHECK(desk.finishDisconnect());
        CHECK_EQ(ev2.nodeOn,1); CHECK_EQ(ev2.hot1,1); CHECK_EQ(ev2.hot0,1);
    }
}

struct HotplugHarness {
    GkDpEcState ec{};
    bool readOk = true, edidOk = true, startOk = true;
    int reads = 0, edids = 0, starts = 0, stops = 0;
    static bool readEc(void *c, GkDpEcState &out) {
        auto *h = static_cast<HotplugHarness *>(c);
        ++h->reads;
        if (!h->readOk) return false;
        out = h->ec;
        return true;
    }
    static bool readEdid(void *c, DpEdidReadResult &out) {
        auto *h = static_cast<HotplugHarness *>(c);
        ++h->edids;
        if (!h->edidOk) return false;
        out = makeEdid2();
        return true;
    }
    static bool start(void *c, const DpEdidReadResult &) {
        auto *h = static_cast<HotplugHarness *>(c);
        ++h->starts;
        return h->startOk;
    }
    static void stop(void *c) {
        ++static_cast<HotplugHarness *>(c)->stops;
    }
    DpHotplugOps ops() {
        DpHotplugOps o{};
        o.ctx = this;
        o.readEc = &readEc; o.readEdid = &readEdid;
        o.start = &start; o.stop = &stop;
        return o;
    }
    void plug() { ec.valid = true; ec.mux = 2u; ec.hpd = 1u; }
    void unplug() { ec.valid = true; ec.mux = 0u; ec.hpd = 0u; }
    void mux3() { ec.valid = true; ec.mux = 3u; ec.hpd = 1u; }
};

static void testHotplug() {
    std::printf("[HPD/EC debounce, mux gate, retry backoff, fail-safe removal]\n");
    HotplugHarness h;
    DpHotplugConfig cfg; // defaults: 200ms plug, 20ms unplug, 500ms retry
    DpHotplugManager m(h.ops(), cfg);
    CHECK(m.tick(0) == DpHotplugAction::None);
    CHECK(m.state() == DpHotplugState::Idle);
    // Plug debounce: 200 ms stable, connection only after debounce.
    h.plug();
    CHECK(m.tick(1000) == DpHotplugAction::None);
    CHECK(m.tick(1100) == DpHotplugAction::None);
    CHECK(m.tick(1199) == DpHotplugAction::None);
    CHECK(m.state() == DpHotplugState::Idle);
    CHECK(m.tick(1200) == DpHotplugAction::Connected);
    CHECK(m.streaming());
    CHECK_EQ(h.starts, 1); CHECK_EQ(h.stops, 0);
    CHECK_EQ(m.connectCount(), 1u); CHECK_EQ(m.retryAttempts(), 0u);
    // HPD bounce shorter than unplug debounce does not disconnect.
    h.ec.hpd = 0; CHECK(m.tick(1400) == DpHotplugAction::None);
    CHECK(m.tick(1410) == DpHotplugAction::None);
    h.ec.hpd = 1; CHECK(m.tick(1420) == DpHotplugAction::None);
    CHECK(m.tick(1700) == DpHotplugAction::None);
    CHECK(m.streaming()); CHECK_EQ(h.stops, 0);
    // Stable unplug: 20 ms debounce, one stop, service remains via session.
    h.unplug();
    CHECK(m.tick(2000) == DpHotplugAction::None);
    CHECK(m.tick(2010) == DpHotplugAction::None);
    CHECK(m.tick(2020) == DpHotplugAction::Disconnected);
    CHECK(m.state() == DpHotplugState::Idle);
    CHECK_EQ(h.stops, 1); CHECK_EQ(m.disconnectCount(), 1u);
    // mux==3 (USB+DP) is rejected after plug debounce and never started.
    h.mux3();
    CHECK(m.tick(3000) == DpHotplugAction::None);
    CHECK(m.tick(3200) == DpHotplugAction::Rejected);
    CHECK(m.state() == DpHotplugState::Rejected);
    CHECK_EQ(m.rejectCount(), 1u); CHECK_EQ(h.starts, 1);
    // Back to DP_ONLY -> reconnect.
    h.plug();
    CHECK(m.tick(4000) == DpHotplugAction::None);
    CHECK(m.tick(4200) == DpHotplugAction::Connected);
    CHECK_EQ(h.starts, 2); CHECK_EQ(m.connectCount(), 2u);
    // Connect failure: RetryWait backoff 500 -> 1000 -> 2000 -> 4000 ms.
    h.unplug();
    CHECK(m.tick(5000) == DpHotplugAction::None);
    CHECK(m.tick(5020) == DpHotplugAction::Disconnected);
    h.plug(); h.startOk = false;
    CHECK(m.tick(5100) == DpHotplugAction::None);
    CHECK(m.tick(5300) == DpHotplugAction::ConnectFailed);
    CHECK(m.state() == DpHotplugState::RetryWait);
    CHECK_EQ(m.retryAttempts(), 1u); CHECK_EQ(m.failureCount(), 1u);
    CHECK_EQ(h.starts, 3);
    CHECK(m.tick(5799) == DpHotplugAction::None);
    CHECK(m.tick(5800) == DpHotplugAction::ConnectFailed);
    CHECK_EQ(m.retryAttempts(), 2u); CHECK_EQ(h.starts, 4);
    CHECK(m.tick(6799) == DpHotplugAction::None);
    CHECK(m.tick(6800) == DpHotplugAction::ConnectFailed);
    CHECK_EQ(m.retryAttempts(), 3u); CHECK_EQ(h.starts, 5);
    CHECK(m.tick(8799) == DpHotplugAction::None);
    CHECK(m.tick(8800) == DpHotplugAction::ConnectFailed);
    CHECK_EQ(m.retryAttempts(), 4u); CHECK_EQ(h.starts, 6);
    h.startOk = true;
    CHECK(m.tick(12799) == DpHotplugAction::None);
    CHECK(m.tick(12800) == DpHotplugAction::Connected);
    CHECK_EQ(m.retryAttempts(), 0u); CHECK_EQ(h.starts, 7);
    // EC read failure while streaming is treated as removal (fail-safe).
    h.readOk = false;
    CHECK(m.tick(13000) == DpHotplugAction::None);
    CHECK(m.tick(13020) == DpHotplugAction::Disconnected);
    CHECK_EQ(h.stops, 3); CHECK(!m.streaming());
    // EC validity false behaves the same as not present.
    h.readOk = true; h.ec.valid = false;
    CHECK(m.tick(14000) == DpHotplugAction::None);

    // EDID failure enters RetryWait as well; retry succeeds when EDID recovers.
    HotplugHarness e; e.edidOk = false; e.plug();
    DpHotplugManager em(e.ops(), cfg);
    CHECK(em.tick(1000) == DpHotplugAction::None);
    CHECK(em.tick(1200) == DpHotplugAction::ConnectFailed);
    CHECK_EQ(e.edids, 1); CHECK_EQ(e.starts, 0); CHECK_EQ(em.failureCount(), 1u);
    CHECK(em.tick(1699) == DpHotplugAction::None);
    CHECK(em.tick(1700) == DpHotplugAction::ConnectFailed); // EDID retry fails
    CHECK_EQ(e.edids, 2); CHECK_EQ(em.retryAttempts(), 2u);
    e.edidOk = true; // next retry at 1700 + 1000
    CHECK(em.tick(2699) == DpHotplugAction::None);
    CHECK(em.tick(2700) == DpHotplugAction::Connected);
    CHECK_EQ(e.edids, 3); CHECK_EQ(e.starts, 1);
    CHECK_EQ(em.connectCount(), 1u); CHECK(em.streaming());
    // reset() clears debounce/state without invoking stop.
    em.reset();
    CHECK(em.state() == DpHotplugState::Idle);
    CHECK_EQ(e.stops, 0);
    // Missing ops -> no action, no crash.
    DpHotplugOps empty{}; DpHotplugManager nm(empty, cfg);
    CHECK(nm.tick(1) == DpHotplugAction::None);
}

struct ExtEcSource {
    GkDpEcState ec{};
    static bool read(void *c, GkDpEcState &out) {
        auto *e = static_cast<ExtEcSource *>(c);
        out = e->ec;
        return true;
    }
};

static void testExtController() {
    std::printf("[end-to-end HPD: EC -> DpHotplug -> DpGlue -> Session -> provider]\n");
    GlueFabric f; seedDsiState(f.dpu);
    const uint8_t raw[16] = {0x14, 0x1e, 0xc4, 0x81, 0, 0, 0x03, 0x85,
                             0x02, 0x10, 0x04, 0x08, 0x10, 0x03, 0x84, 0x03};
    f.aux.dpcd.assign(0x300, 0);
    for (int i = 0; i < 16; ++i) f.aux.dpcd[(size_t)i] = raw[i];
    for (int i = 0; i < 6; ++i) f.aux.dpcd[0x202 + (size_t)i] = 0x77u;
    f.aux.edid = glueEdid1080();
    MmioBus bus{&f, &glueRead, &glueWrite, &glueDelay};
    GlueOwners go;
    DpGlueConfig gcfg; gcfg.reverse = true;
    DpGlue glue(bus, kDpPortC0, glueOwners(go), gcfg);
    BridgeEvents ev; DpExtProviderCallbacks cb = sessCb(ev);
    DpDisplayLimits lim; lim.maxWidth = 1920u; lim.maxHeight = 1080u;
    lim.linkRateKbps = kDpRateHbr2Kbps; lim.lanes = 4u;
    DpSession session(glue.sessionOps(), cb, lim, true);
    session.enable();
    ExtEcSource src;
    DpHotplugConfig hc;
    DpExtController ext(glue, session, DpHotplugEcOps{&src, &ExtEcSource::read},
                        hc, 0xff224466u);
    CHECK(ext.tick(0) == DpHotplugAction::None);
    CHECK(!session.streaming());
    // Plug: EC mux2+hpd1 -> 200ms debounce -> EDID -> connect -> publish.
    src.ec.valid = true; src.ec.mux = 2u; src.ec.hpd = 1u; src.ec.cc = 1u;
    CHECK(ext.tick(1000) == DpHotplugAction::None);
    CHECK(ext.tick(1200) == DpHotplugAction::Connected);
    CHECK(session.streaming());
    CHECK(ext.capsValid());
    CHECK_EQ(ext.caps().maxLinkRateKbps, 8100000u);
    CHECK_EQ(go.owner, kDpOwnerValue);
    CHECK(glue.videoActive());
    CHECK(!glue.dpuResult().twoLm);
    CHECK_EQ(ev.nodeOn, 1); CHECK_EQ(ev.hot1, 1);
    CHECK_EQ(session.provider().registration().refFb(), 2u);
    CHECK_EQ(ext.hotplug().connectCount(), 1u);
    // Unplug: 20ms debounce -> session.disconnect -> hotplug0, owner free.
    src.ec.hpd = 0u; src.ec.mux = 0u;
    CHECK(ext.tick(1300) == DpHotplugAction::None);
    CHECK(ext.tick(1320) == DpHotplugAction::Disconnected);
    CHECK(!session.streaming());
    CHECK_EQ(go.owner, 0u);
    CHECK(!glue.videoActive());
    CHECK_EQ(ev.hot0, 1); CHECK_EQ(ev.nodeOff, 0);
    CHECK_EQ(session.provider().registration().refFb(), 2u);
    // USB3/Store already owns the port: plug/EDID succeed but acquire fails;
    // manager retries; once the owner is free the same cycle connects.
    go.owner = 2u;
    src.ec.mux = 2u; src.ec.hpd = 1u;
    CHECK(ext.tick(2000) == DpHotplugAction::None);
    CHECK(ext.tick(2200) == DpHotplugAction::ConnectFailed);
    CHECK(ext.hotplug().state() == DpHotplugState::RetryWait);
    CHECK_EQ(ev.nodeOn, 1); CHECK_EQ(ev.hot1, 1);
    CHECK_EQ(ext.hotplug().failureCount(), 1u);
    CHECK(ext.tick(2201) == DpHotplugAction::None);
    CHECK(ext.tick(2700) == DpHotplugAction::ConnectFailed); // 500ms retry
    CHECK_EQ(ext.hotplug().failureCount(), 2u);
    CHECK_EQ(ext.hotplug().retryAttempts(), 2u);
    go.owner = 0u;
    CHECK(ext.tick(3699) == DpHotplugAction::None);
    CHECK(ext.tick(3700) == DpHotplugAction::Connected); // 1000ms backoff
    CHECK_EQ(go.owner, kDpOwnerValue);
    CHECK(glue.videoActive());
    CHECK_EQ(ev.nodeOn, 1); // no duplicate node/service on retry/replug
    CHECK_EQ(ev.hot1, 2);
    CHECK_EQ(ext.hotplug().connectCount(), 2u);
    CHECK_EQ(ext.hotplug().retryAttempts(), 0u);
    // mux==3 while streaming: rejected after unplug debounce, stops video.
    src.ec.mux = 3u; src.ec.hpd = 1u;
    CHECK(ext.tick(4000) == DpHotplugAction::None);
    CHECK(ext.tick(4020) == DpHotplugAction::Rejected);
    CHECK(ext.hotplug().state() == DpHotplugState::Rejected);
    CHECK(!session.streaming());
    CHECK_EQ(go.owner, 0u);
    CHECK_EQ(ev.hot0, 2);
    // Back to DP_ONLY: reconnect without re-creating node/service.
    src.ec.mux = 2u; src.ec.hpd = 1u;
    CHECK(ext.tick(5000) == DpHotplugAction::None);
    CHECK(ext.tick(5200) == DpHotplugAction::Connected);
    CHECK(ext.hotplug().connectCount() == 3u);
    CHECK(ev.nodeOn == 1 && ev.hot1 == 3);
    session.shutdown();
    CHECK_EQ(ev.nodeOff, 1);
    CHECK_EQ(session.provider().registration().refFb(), 1u);
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("Gaokun DP M2/M3 host tests (link/SBU/ownership)\n");
    testPureLinkHelpers();
    testLinkSuccess();
    testR5Diagnostic();
    testLinkFallbackRate();
    testLinkFallbackLaneCr();
    testLinkFallbackLaneEq();
    testLinkFailures();
    testSbu();
    testOwnership();
    testDisplayModes();
    testDisplayBroker();
    testPatterns();
    testIntfTiming();
    testControllerTpg();
    testDpu();
    testMainlinkHw();
    testStream();
    testProviderModel();
    testProviderBridge();
    testNativeScanout();
    testDesktop();
    testSession();
    testGlue();
    testDesktopGlue();
    testHotplug();
    testExtController();
    if (gFails == 0) std::printf("ALL OK (%u checks)\n", gChecks);
    else std::printf("FAILED: %u of %u checks\n", gFails, gChecks);
    return gFails == 0 ? 0 : 1;
}
"""

def audit() -> list[str]:
    problems = []
    for name in AUDIT_FILES:
        p = NATIVE / name
        if not p.exists():
            problems.append(f"missing {name}")
            continue
        text = p.read_text(encoding="utf-8")
        if name in ("GaokunUsb.h", "GaokunUsbStoreCore.h"):
            if "Dp = 4," not in text and "kGaokunExtUsbDp = 4," not in text:
                problems.append(f"{name}: missing DP owner value 4")
            continue
        for pat, why in FORBIDDEN:
            m = re.search(pat, text)
            if m:
                problems.append(f"{name}: {why}: {m.group(0)!r}")
    # Guard against accidental editing of the internal DSI paths.
    dpu = (NATIVE / "GaokunDpDpu.cpp").read_text(encoding="utf-8")
    for need in ("kDpDpuCtl2Base", "kDpDpuVig2Base", "kDpDpuLm2Base", "kDpDpuIntf0Base",
                 "kDpDpuCtl0Base", "kDpDpuIntf1Base", "kDpDpuIntf2Base",
                 "dpCaptureDsiGuard", "kCtlFetchVig2", "kCtlFlushOneLmIntf"):
        if need not in dpu:
            problems.append(f"GaokunDpDpu.cpp missing {need}")
    main = (NATIVE / "GaokunDpMainlink.cpp").read_text(encoding="utf-8")
    for need in ("kSerdesTbl", "kRateHbr3", "kTxTbl", "0x65", "0x5c", "0x4c", "0x3f"):
        if need not in main:
            problems.append(f"GaokunDpMainlink.cpp missing {need}")
    stream = (NATIVE / "GaokunDpStream.cpp").read_text(encoding="utf-8")
    for need in ("dpPixelClockMnd", "dpMvidNvid", "dpSimpleTu", "kDpLinkMsaHorVer", "kDpLinkTu"):
        if need not in stream:
            problems.append(f"GaokunDpStream.cpp missing {need}")
    return problems


def find_cxx() -> str | None:
    candidates = [os.environ.get("CXX"), "g++", "clang++"]
    if os.name == "nt":
        candidates += [r"D:\mingw64\bin\g++.exe", r"C:\mingw64\bin\g++.exe"]
    for c in candidates:
        if not c:
            continue
        try:
            p = subprocess.run([c, "--version"], capture_output=True, timeout=20)
            if p.returncode == 0:
                return c
        except (OSError, subprocess.TimeoutExpired):
            pass
    return None


def main() -> int:
    print("[audit] pure-freestanding/table checks")
    problems = audit()
    if problems:
        for p in problems:
            print("  FAIL:", p)
        return 2
    print("[audit] OK")

    cxx = find_cxx()
    if not cxx:
        print("no C++17 compiler found (set CXX)", file=sys.stderr)
        return 2
    print(f"[build] compiler: {cxx}")

    with tempfile.TemporaryDirectory(prefix="gaokun-dp-bringup-") as td:
        td_path = Path(td)
        cpp = td_path / "gaokun_dp_bringup_host.cpp"
        cpp.write_text(EMBEDDED_CPP, encoding="utf-8")
        exe = td_path / ("gaokun_dp_bringup_host.exe" if os.name == "nt" else "gaokun_dp_bringup_host")
        ver = subprocess.run([cxx, "--version"], capture_output=True, text=True,
                             encoding="utf-8", errors="replace", timeout=20)
        is_clang = "clang" in (ver.stdout + ver.stderr).lower()
        warn_flags = [] if is_clang else ["-Wno-class-memaccess"]
        cmd = [
            cxx, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
            *warn_flags, "-fno-exceptions", "-fno-rtti",
            "-I", str(NATIVE), str(cpp),
            *[str(NATIVE / s) for s in SOURCES], "-o", str(exe),
        ]
        print("[build] " + " ".join(cmd))
        try:
            build = subprocess.run(cmd, capture_output=True, text=True,
                                   encoding="utf-8", errors="replace", timeout=240)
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
                                 encoding="utf-8", errors="replace", timeout=180)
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
        if checks < 700:
            print(f"[run] too few checks: {checks}", file=sys.stderr)
            return 4
        print(f"[test] PASS: {checks} host checks")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
