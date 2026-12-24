// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpuRefresh.h: SC8280XP DPU 8.0 + DSI6G 60Hz -> 120Hz DSC VFP dynamic
// refresh switch for Huawei MateBook E Go (HX83121A dual-DSI DSC 1600x2560).
//
// Grounded in gaokun3-linux:
//   - drivers/gpu/drm/panel/panel-himax-hx83121a.c:
//       60Hz DSC:  vtotal=5472 (vdisplay=2560, vfp=2890, vsw=4, vbp=18)
//       120Hz DSC: vtotal=2736 (vdisplay=2560, vfp=154,  vsw=4, vbp=18)
//       UEFI HBP 60 per link (Android patch 0039), same clock (630374 kHz), identical H-timing & DSC,
//       identical va_start=22 / va_end=2582. Only VFP / vtotal halves.
//   - drivers/gpu/drm/msm/disp/dpu1/dpu_hw_ctl.c (DPU 8.0 v1 flush):
//       CTL_FLUSH=0x018 (INTF_IDX=31 -> 0x80000000), CTL_INTF_FLUSH=0x110.
//   - drivers/gpu/drm/msm/disp/dpu1/dpu_hw_intf.c:
//       INTF_VSYNC_PERIOD_F0=0x00c, INTF_FRAME_COUNT=0x0ac, INTF_LINE_COUNT=0x0b0.
//   - drivers/gpu/drm/msm/dsi/dsi_host.c + registers/display/dsi.xml:
//       mdss0_dsi0 @ 0x0ae94000, mdss0_dsi1 @ 0x0ae96000, DSI_6G_REG_SHIFT=4:
//       DSI_6G_HW_VERSION=0x000, DSI_CTRL=0x004, DSI_ACTIVE_V=0x028, DSI_TOTAL=0x02c.
//
// Safety contract (closed-loop):
//   - Opt-in only (`gaokun-dpu-hz=120`). Zero writes unless all 4 timing engines
//     (INTF1, INTF2, DSI0, DSI1) agree on 60Hz AND VFP safe-line window is hit.
//   - Runtime gk-pair=4 also requires panel adoption and DSI shortening in
//     the following active interval, AFTER the INTF flush has retired.
//   - Enforces safe-line timeout (`safe-line-timeout`, zero writes).
//   - Verifies post-latch 4-way readback consistency + live frame progression.
//   - Auto-rolls back all 4 registers + CTL flush on stall or mismatch, then
//     explicitly verifies rollback readback (5472 on all 4) + live frame recovery.
#pragma once
#include "GaokunDpuProbe.h"
#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL) || defined(GK3_MAIN)
#include <sys/systm.h>
#else
#include <stdio.h>
#endif

namespace GaokunDpuRefresh {

using namespace GaokunDpuProbe;

// SC8280XP DSI0 / DSI1 controller MMIO bases (page-aligned 4 KiB windows).
constexpr uint32_t kDsi0Base = 0x0ae94000U;
constexpr uint32_t kDsi1Base = 0x0ae96000U;
constexpr uint32_t kDsiLen   = 0x00001000U;

// DSI6G v2.x register offsets (DSI_6G_REG_SHIFT = 4 applied except HW_VERSION).
constexpr uint32_t kDsi6gHwVerOff = 0x000U;
constexpr uint32_t kDsiCtrlOff    = 0x004U;
constexpr uint32_t kDsiActiveVOff = 0x028U;
constexpr uint32_t kDsiTotalOff   = 0x02cU;

// DPU 8.0 CTL v1 flush registers (relative to CTL_0 base 0x15000).
constexpr uint32_t kCtlFlushOff     = 0x018U;
constexpr uint32_t kCtlIntfFlushOff = 0x110U;
constexpr uint32_t kCtlFlushIntfBit = (1U << 31);

// HX83121A DSC vertical totals.
constexpr uint32_t kVtotal60Hz  = 5472U;
constexpr uint32_t kVtotal120Hz = 2736U;
constexpr uint32_t kVactiveEnd  = 2582U; // vsw(4) + vbp(18) + vdisplay(2560)
constexpr uint32_t kVfpSafeLine = 2600U; // Past active v_end (2582)

// Linux gaokun3 dpu_hw_intf.c:18,64,284-306, dpu_8_0_sc8280xp.h:305,314 (worst_case=24) &
// dpu_encoder_phys_vid.c:171-249 (vbp=18 + vsw=4 = 22 -> needed_vfp_lines = 2).
constexpr uint32_t kIntfCfgOff              = 0x004U;
constexpr uint32_t kIntfProgFetchOff        = 0x170U;
constexpr uint32_t kIntfCfgProgFetchBit     = (1U << 31);
constexpr uint32_t kLinuxProgFetchVfpLines  = 2U;

using GateFn = bool (*)(bool acquire, void *gateCtx);

// Update INTF_PROG_FETCH_START when scaling vtotal 5472 -> 2736:
//   - If firmware programmed a tail-of-VFP lead (e.g. Linux (5472-2)*ht+1) that fits inside
//     the 154-line 120 Hz VFP, preserve that exact lead.
//   - If firmware programmed an early-VFP start (e.g. real Gaokun3 UEFI #75040 2583*ht+1 = 1102942,
//     lead=2889 lines >= 154), switch to Linux's exact (2736-2)*ht+1 so DPU only prefetches in the
//     final 2 lines of VFP instead of the entire 120 Hz vertical blanking interval.
inline bool computeFetch120(uint32_t cfg, uint32_t origFetch, uint32_t ht, uint32_t &outFetch) {
    outFetch = origFetch;
    if (!(cfg & kIntfCfgProgFetchBit) || !ht) return false;
    const uint32_t activeEndCnt = kVactiveEnd * ht;
    const uint32_t total60Cnt   = kVtotal60Hz * ht;
    const uint32_t total120Cnt  = kVtotal120Hz * ht;
    if (origFetch <= activeEndCnt || origFetch >= total60Cnt) return false;
    const uint32_t lead = total60Cnt - origFetch;
    if (lead < total120Cnt - activeEndCnt) {
        outFetch = total120Cnt - lead;
        return true;
    }
    const uint32_t linuxFetch120 = (kVtotal120Hz - kLinuxProgFetchVfpLines) * ht + 1U;
    if (linuxFetch120 <= activeEndCnt || linuxFetch120 >= total120Cnt) return false;
    outFetch = linuxFetch120;
    return outFetch != origFetch;
}

struct DsiTiming {
    uint32_t hwVer;
    uint32_t ctrl;
    uint32_t activeV;
    uint32_t totalReg;
    uint32_t htotal;
    uint32_t vtotal;
};

struct SwitchReport {
    DsiTiming dsi0;
    DsiTiming dsi1;
    uint32_t intf2Vtotal;
    uint32_t intf2VtotalAfter;
    uint32_t fcBefore;
    uint32_t fcAfter;
    uint32_t fcDelta;
    uint32_t vtotalAfter;
    uint8_t  writesMask; // bit0=INTF1, bit1=INTF2, bit2=DSI0, bit3=DSI1
    bool     safeWindowHit;
    bool     rolledBack;
    bool     rollbackVerified;
    uint32_t activeLine; // last line checked immediately before DSI shortening
    bool     rollbackBlocked; // no lease after programming; never report the old rate
};

template <typename Bus>
inline bool readDsi(Bus &bus, uint32_t base, DsiTiming &out) {
    out = {};
    if (!bus.map(base, kDsiLen)) return false;
    out.hwVer = bus.read(kDsi6gHwVerOff);
    if (!out.hwVer || out.hwVer == UINT32_MAX) return false;
    out.ctrl     = bus.read(kDsiCtrlOff);
    out.activeV  = bus.read(kDsiActiveVOff);
    out.totalReg = bus.read(kDsiTotalOff);
    out.htotal   = (out.totalReg & 0xffffU) + 1U;
    out.vtotal   = (out.totalReg >> 16) + 1U;
    return true;
}

template <typename RoBus>
inline const char *probeDsi(RoBus &dsi0, RoBus &dsi1, const Survey &s, SwitchReport &out) {
    out = {};
    out.intf2Vtotal = s.intf2.vtotal;
    const bool ok0 = readDsi(dsi0, kDsi0Base, out.dsi0);
    const bool ok1 = readDsi(dsi1, kDsi1Base, out.dsi1);
    if (!ok0 && !ok1) return "dsi-unclocked";
    return "probe";
}

// The SPI worker exclusively owns this receipt. A pre-existing 120 Hz
// mode or a failed switch must never grant permission for a later write.
struct TimingReceipt {
    uint32_t ht, vs1, vs2, total0, total1;
    bool armed;
    uint32_t fetch1, fetch2, fetch1_120, fetch2_120;
    uint8_t fetchMask; // bit0=INTF1 adjusted, bit1=INTF2 adjusted
    bool ordered=false;
};

inline bool progressed(const Scan &a, const Scan &b) {
    const uint32_t delta = b.master - a.master;
    return delta && delta < 0x80000000U && delta == b.secondary - a.secondary;
}

// gaokun3-dev/linux-patches 023f5d79fe81, Android drm 0035/0037.
// An INTF period is shadowed until the next frame, but DSI_TOTAL takes
// effect immediately. Never shorten a link in the old 2890-line porch.
struct Retiming {
    void *ctx;
    bool (*adopt)(void *);
    void (*critical)(void *,bool);
};

template<class Bus>
inline bool setHosts(Bus &master,Bus &slave,uint32_t total0,uint32_t total1) {
    slave.write(kDsiTotalOff,total1);
    if(slave.read(kDsiTotalOff)!=total1)return false;
    master.write(kDsiTotalOff,total0);
    return master.read(kDsiTotalOff)==total0;
}

template<class Bus>
inline bool shortenAfterLatch(Bus &dpu,Bus &dsi0,Bus &dsi1,const Scan &before,
                              const TimingReceipt &r,Retiming &ops,SwitchReport &out) {
    const auto period=r.ht*kVtotal120Hz;
    const auto total0=(r.total0&65535U)|((kVtotal120Hz-1U)<<16);
    const auto total1=(r.total1&65535U)|((kVtotal120Hz-1U)<<16);
    auto safe=[](uint32_t line){return line>=87 && line<=kVactiveEnd;};
    for(unsigned n=0;n<500;++n) {
        Scan now{};
        if(readScan(dpu,now) && now.activeMask==3U && progressed(before,now) &&
           !(now.flush & (kCtlFlushIntfBit|3U)) &&
           dpu.read(kIntf1Base+kIntfVsyncPerF0Off)==period &&
           dpu.read(kIntf2Base+kIntfVsyncPerF0Off)==period &&
           dsi0.read(kDsiTotalOff)==r.total0 && dsi1.read(kDsiTotalOff)==r.total1 &&
           safe(dpu.read(kIntf1Base+kIntfLineCntOff))) {
            // Only the final line checks and bounded paired stores/readbacks
            // need IRQ exclusion. No sleeping, allocation or polling here.
            ops.critical(ops.ctx,true);
            const auto l=dpu.read(kIntf1Base+kIntfLineCntOff);
            const auto rline=dpu.read(kIntf2Base+kIntfLineCntOff);
            const bool ready=safe(l) && safe(rline);
            const bool written=ready && setHosts(dsi0,dsi1,total0,total1);
            ops.critical(ops.ctx,false);
            if(ready) {
                out.activeLine=l;
                if(written)out.writesMask|=12u;
                return written;
            }
        }
        dpu.delayUs(50U);
    }
    return false;
}

template<class RwBus>
inline void restoreTiming(RwBus &dpu, RwBus &dsi0, RwBus &dsi1,
                          const TimingReceipt &r, SwitchReport &out,
                          GateFn gate, void *gateCtx) {
    constexpr auto ctlBase = kCtlBase;
    constexpr auto intfMask = 6U;
    const auto origIntf1 = r.vs1, origIntf2 = r.vs2;
    const auto origDsi0 = r.total0, origDsi1 = r.total1;
    // Both callers have already obtained the lease (or are the exclusive boot path).
    // Lengthening is the reverse. Never latch a longer INTF while
    // either host still generates the short frame.
    if(r.ordered && !setHosts(dsi0,dsi1,origDsi0,origDsi1)) {
        if(gate)(void)gate(false,gateCtx);
        out.rolledBack=true;
        return;
    }
    dpu.write(kIntf1Base + kIntfVsyncPerF0Off, origIntf1);
    dpu.write(kIntf2Base + kIntfVsyncPerF0Off, origIntf2);
    if (r.fetchMask & 1U) dpu.write(kIntf1Base + kIntfProgFetchOff, r.fetch1);
    if (r.fetchMask & 2U) dpu.write(kIntf2Base + kIntfProgFetchOff, r.fetch2);
    if(!r.ordered) {
        dsi0.write(kDsiTotalOff, origDsi0);
        dsi1.write(kDsiTotalOff, origDsi1);
    }
    dpu.write(ctlBase + kCtlIntfFlushOff, intfMask);
    dpu.write(ctlBase + kCtlFlushOff, kCtlFlushIntfBit);
    if (gate) (void)gate(false, gateCtx);
    out.rolledBack = true;

    // A stalled link may lag its peer after recovery. Require both
    // counters to advance, without requiring the old absolute phase.
    Scan rb0{}, rb1{};
    const bool startOk = readScan(dpu, rb0);
    dpu.delayUs(25000U);
    const bool endOk = readScan(dpu, rb1);

    const uint32_t rbVsync1 = dpu.read(kIntf1Base + kIntfVsyncPerF0Off);
    const uint32_t rbVsync2 = dpu.read(kIntf2Base + kIntfVsyncPerF0Off);
    const bool rbFetchOk =
        (!(r.fetchMask & 1U) || dpu.read(kIntf1Base + kIntfProgFetchOff) == r.fetch1) &&
        (!(r.fetchMask & 2U) || dpu.read(kIntf2Base + kIntfProgFetchOff) == r.fetch2);
    out.vtotalAfter      = r.ht ? (rbVsync1 / r.ht) : 0U;
    out.intf2VtotalAfter = r.ht ? (rbVsync2 / r.ht) : 0U;
    out.dsi0.totalReg    = dsi0.read(kDsiTotalOff);
    out.dsi0.vtotal      = (out.dsi0.totalReg >> 16) + 1U;
    out.dsi1.totalReg    = dsi1.read(kDsiTotalOff);
    out.dsi1.vtotal      = (out.dsi1.totalReg >> 16) + 1U;

    out.rollbackVerified =
        rbVsync1 == origIntf1 && rbVsync2 == origIntf2 && rbFetchOk &&
        out.dsi0.totalReg == origDsi0 && out.dsi1.totalReg == origDsi1 &&
        startOk && endOk && rb0.activeMask == 3U && rb1.activeMask == 3U &&
        progressed(rb0, rb1);
}

// #49028: the first valid idle report after latching did not guarantee
// continued sensing. Reacquire both buses and verify the exact latched
// timing before restoring. No address, clock, reset or SMMU programming.
template<class RoBus, class RwBus>
inline const char *restoreOnTouchLoss(RoBus &mdss, RwBus &dpu, RwBus &dsi0, RwBus &dsi1,
                                     TimingReceipt &r, SwitchReport &out,
                                     GateFn gate = nullptr, void *gateCtx = nullptr) {
    out = {};
    if (!r.armed) return "unarmed";
    Survey s{};
    const auto state = survey(mdss,dpu,s);
    if (!state || state[0]!='r' || s.mdssHwVer!=0x80000000U ||
        s.activeCtl!=0 || s.ctlIntfActive!=6 || !s.intf1.dsc || !s.intf1.widebus ||
        !(s.intf1.en & 1U) || !r.ht || s.intf1.htotal!=r.ht || s.intf2.htotal!=r.ht ||
        !readDsi(dsi0,kDsi0Base,out.dsi0) || !readDsi(dsi1,kDsi1Base,out.dsi1))
        return "changed";
    auto matches = [&] {
        return dpu.read(kIntf1Base+kIntfVsyncPerF0Off)==r.ht*kVtotal120Hz &&
               dpu.read(kIntf2Base+kIntfVsyncPerF0Off)==r.ht*kVtotal120Hz &&
               (!(r.fetchMask&1U) || dpu.read(kIntf1Base+kIntfProgFetchOff)==r.fetch1_120) &&
               (!(r.fetchMask&2U) || dpu.read(kIntf2Base+kIntfProgFetchOff)==r.fetch2_120) &&
               dsi0.read(kDsiTotalOff)==((r.total0&65535U)|((kVtotal120Hz-1U)<<16)) &&
               dsi1.read(kDsiTotalOff)==((r.total1&65535U)|((kVtotal120Hz-1U)<<16)) &&
               dpu.read(kCtlBase+kCtlIntfActiveOff)==6U;
    };
    if (!matches()) return "drift";
    if (gate && !gate(true, gateCtx)) return "gate-busy";
    for (unsigned i=0; i<500; ++i) {
        Scan scan{};
        const auto atBlank = [](uint32_t l){return l>=kVfpSafeLine && l<kVtotal120Hz-32U;};
        if (atBlank(dpu.read(kIntf1Base+kIntfLineCntOff)) &&
            readScan(dpu,scan) && scan.activeMask==3 && scan.master==scan.secondary &&
            !(scan.flush & (kCtlFlushIntfBit|3U)) && matches() &&
            atBlank(dpu.read(kIntf1Base+kIntfLineCntOff)) &&
            atBlank(dpu.read(kIntf2Base+kIntfLineCntOff))) {
            r.armed=false;
            out.safeWindowHit=true;
            restoreTiming(dpu,dsi0,dsi1,r,out,gate,gateCtx);
            return out.rollbackVerified ? "restored" : "unverified";
        }
        dpu.delayUs(20U);
    }
    if (gate) (void)gate(false, gateCtx);
    return "no-window";
}

// Guarded 60Hz -> 120Hz DSC VFP switch with closed-loop safety gates.
// `RwBus` requires: map(addr, len), read(off), write(off, val), delayUs(us).
// When `gate` is provided, CTL_0 exclusion is held ONLY across the VBlank wait + timing
// register latch (<20 ms) and released before the 50 ms counter window and postScan touch check.
template <typename RoBus, typename RwBus>
inline const char *switchTo120Hz(RoBus &mdss, RwBus &dpu, RwBus &dsi0, RwBus &dsi1,
                                 Survey &s, SwitchReport &out,
                                 bool (*postScan)(void *) = nullptr, void *context = nullptr,
                                 TimingReceipt *receipt = nullptr,
                                 GateFn gate = nullptr, void *gateCtx = nullptr,
                                 Retiming *ops = nullptr) {
    if (receipt) *receipt = {};
    out = {};
    const char *baseRes = GaokunDpuProbe::survey(mdss, dpu, s);
    if (!baseRes || (baseRes[0] != 'r')) return baseRes ? baseRes : "survey-fail";

    out.intf2Vtotal = s.intf2.vtotal;
    const bool ok0 = readDsi(dsi0, kDsi0Base, out.dsi0);
    const bool ok1 = readDsi(dsi1, kDsi1Base, out.dsi1);

    // Strict hardware identity & geometry guards.
    if (s.mdssHwVer != 0x80000000U) return "bad-hw";
    if (s.activeCtl != 0 || s.ctlIntfActive != 0x6U) return "bad-ctl";
    if ((s.intf1.en & 1U) == 0U) return "intf1-off";
    if (!s.intf1.dsc || !s.intf1.widebus) return "no-dsc-wb";
    if (s.intf1.htotal < 300U || s.intf1.htotal > 1000U) return "bad-ht";
    if (!ok0 || !ok1) return "dsi-unclocked";
    if (s.intf1.vtotal == kVtotal120Hz && s.intf2.vtotal == kVtotal120Hz &&
        out.dsi0.vtotal == kVtotal120Hz && out.dsi1.vtotal == kVtotal120Hz) {
        out.vtotalAfter = kVtotal120Hz;
        out.intf2VtotalAfter = kVtotal120Hz;
        return "preset"; // Geometry only. The two frame counters are sampled separately.
    }
    // Require all 4 timing engines (dual-INTF + dual-DSI) to agree on 60Hz before writing.
    if (s.intf1.vtotal != kVtotal60Hz || s.intf2.vtotal != kVtotal60Hz ||
        s.intf2.htotal != s.intf1.htotal ||
        out.dsi0.vtotal != kVtotal60Hz || out.dsi1.vtotal != kVtotal60Hz) {
        return "asym-60";
    }

    // #36924: the secondary's programmed enable can be clear while both
    // links scan. Use the same bracketed STATUS and counters as DPU4.
    auto dual = [&](Scan &scan) {
        for (unsigned n = 0; n < 3; ++n)
            if (readScan(dpu, scan) && scan.activeMask == 3U &&
                scan.master == scan.secondary) return true;
        return false;
    };
    Scan before{}, after{};
    if (!dual(before)) return "split-off";

    // Snapshot original values (including Linux DPU programmable fetch start) for rollback.
    const uint32_t origIntf1  = s.intf1.vsyncPeriod;
    const uint32_t origIntf2  = s.intf2.vsyncPeriod;
    const uint32_t origDsi0   = out.dsi0.totalReg;
    const uint32_t origDsi1   = out.dsi1.totalReg;
    const uint32_t origCfg1   = dpu.read(kIntf1Base + kIntfCfgOff);
    const uint32_t origCfg2   = dpu.read(kIntf2Base + kIntfCfgOff);
    const uint32_t origFetch1 = dpu.read(kIntf1Base + kIntfProgFetchOff);
    const uint32_t origFetch2 = dpu.read(kIntf2Base + kIntfProgFetchOff);
    uint32_t fetch1_120 = origFetch1, fetch2_120 = origFetch2;
    uint8_t fetchMask = 0U;
    if (computeFetch120(origCfg1, origFetch1, s.intf1.htotal, fetch1_120)) fetchMask |= 1U;
    if (computeFetch120(origCfg2, origFetch2, s.intf2.htotal, fetch2_120)) fetchMask |= 2U;

    // Do not change a single link or use an inaccessible register as a restore image.
    if (origCfg1 == UINT32_MAX || origCfg2 == UINT32_MAX ||
        ((origCfg1 ^ origCfg2) & kIntfCfgProgFetchBit) ||
        ((origCfg1 & kIntfCfgProgFetchBit) && (fetchMask != 3U ||
          origFetch1 != origFetch2 || fetch1_120 != fetch2_120))) return "fetch-invalid";

    const TimingReceipt original{s.intf1.htotal, origIntf1, origIntf2, origDsi0, origDsi1,
                                 true, origFetch1, origFetch2, fetch1_120, fetch2_120, fetchMask, ops!=nullptr};

    if(ops) {
        const auto bonded=[](const DsiTiming &d) {
            return (d.ctrl&0x1f3U)==0x1f3U && d.ctrl!=UINT32_MAX && d.htotal==427U &&
                   d.activeV==((kVactiveEnd<<16)|22U);
        };
        if(!gate || !receipt || !postScan || !ops->critical || !ops->adopt ||
           !bonded(out.dsi0) || !bonded(out.dsi1) || out.dsi0.hwVer!=out.dsi1.hwVer ||
           s.intf1.htotal!=427 || origIntf1!=427U*kVtotal60Hz || origIntf2!=origIntf1 ||
           fetchMask!=3 || fetch1_120!=1167419U)return "panel-geometry";
        if(!ops->adopt(ops->ctx))return "panel-dcs";
    }

    if (gate && !gate(true, gateCtx)) return "gate-busy";

    // Acquisition can sleep while the last page retires. Revalidate the snapshot under CTL0.
    if (dpu.read(kCtlBase + kCtlIntfActiveOff) != 6U ||
        dpu.read(kIntf1Base + kIntfVsyncPerF0Off) != origIntf1 ||
        dpu.read(kIntf2Base + kIntfVsyncPerF0Off) != origIntf2 ||
        dpu.read(kIntf1Base + kIntfCfgOff) != origCfg1 ||
        dpu.read(kIntf2Base + kIntfCfgOff) != origCfg2 ||
        (fetchMask && (dpu.read(kIntf1Base + kIntfProgFetchOff) != origFetch1 ||
                       dpu.read(kIntf2Base + kIntfProgFetchOff) != origFetch2)) ||
        dsi0.read(kDsiTotalOff) != origDsi0 || dsi1.read(kDsiTotalOff) != origDsi1) {
        if (gate) (void)gate(false, gateCtx);
        return "drift";
    }

    // Wait up to 20 ms for VFP blanking (lineCount in [2600, 5440)).
    // Never write registers outside the safe blanking window.
    for (unsigned i = 0U; i < 200U; ++i) {
        const uint32_t lc = dpu.read(kIntf1Base + kIntfLineCntOff);
        const uint32_t lc2 = dpu.read(kIntf2Base + kIntfLineCntOff);
        if (lc >= kVfpSafeLine && lc < kVtotal60Hz - 32U &&
            lc2 >= kVfpSafeLine && lc2 < kVtotal60Hz - 32U && dual(before)) {
            out.safeWindowHit = true;
            break;
        }
        dpu.delayUs(100U);
    }
    if (!out.safeWindowHit) {
        if (gate) (void)gate(false, gateCtx);
        return "safe-line-timeout";
    }

    dpu.write(kIntf1Base + kIntfVsyncPerF0Off, s.intf1.htotal * kVtotal120Hz);
    out.writesMask |= 1U;
    dpu.write(kIntf2Base + kIntfVsyncPerF0Off, s.intf2.htotal * kVtotal120Hz);
    out.writesMask |= 2U;
    if (fetchMask & 1U) {
        dpu.write(kIntf1Base + kIntfProgFetchOff, fetch1_120);
        out.writesMask |= 16U;
    }
    if (fetchMask & 2U) {
        dpu.write(kIntf2Base + kIntfProgFetchOff, fetch2_120);
        out.writesMask |= 32U;
    }
    if(!ops) {
        dsi0.write(kDsiTotalOff, (origDsi0 & 0xffffU) | ((kVtotal120Hz - 1U) << 16));
        out.writesMask |= 4U;
        dsi1.write(kDsiTotalOff, (origDsi1 & 0xffffU) | ((kVtotal120Hz - 1U) << 16));
        out.writesMask |= 8U;
    }

    // Latch via DPU 8.0 v1 CTL_0 INTF flush, then immediately release scan_gate
    // so WindowServer page flips are never blocked during 50 ms + postScan.
    const uint32_t ctlBase = kCtlBase;
    const uint32_t intfMask = s.ctlIntfActive;
    dpu.write(ctlBase + kCtlIntfFlushOff, intfMask);
    dpu.write(ctlBase + kCtlFlushOff, kCtlFlushIntfBit);
    out.fcBefore = before.master;
    if(ops && !shortenAfterLatch(dpu,dsi0,dsi1,before,original,*ops,out)) {
        restoreTiming(dpu,dsi0,dsi1,original,out,gate,gateCtx);
        return "dsi-rollback";
    }
    if (gate) (void)gate(false, gateCtx);

    // Measure live frame counter progression over 50 ms (60Hz ~= 3, 120Hz ~= 6).
    dpu.delayUs(50000U);
    const bool running = dual(after) && progressed(before, after);
    out.fcAfter = after.master;
    out.fcDelta = out.fcAfter - out.fcBefore;

    // Read back all programmed timing + prog_fetch registers to verify clean latch.
    const uint32_t curVsync1 = dpu.read(kIntf1Base + kIntfVsyncPerF0Off);
    const uint32_t curVsync2 = dpu.read(kIntf2Base + kIntfVsyncPerF0Off);
    const bool fetchConsistent =
        (!(fetchMask & 1U) || dpu.read(kIntf1Base + kIntfProgFetchOff) == fetch1_120) &&
        (!(fetchMask & 2U) || dpu.read(kIntf2Base + kIntfProgFetchOff) == fetch2_120);
    out.vtotalAfter      = s.intf1.htotal ? (curVsync1 / s.intf1.htotal) : 0U;
    out.intf2VtotalAfter = s.intf2.htotal ? (curVsync2 / s.intf2.htotal) : 0U;
    out.dsi0.totalReg    = dsi0.read(kDsiTotalOff);
    out.dsi0.vtotal      = (out.dsi0.totalReg >> 16) + 1U;
    out.dsi1.totalReg    = dsi1.read(kDsiTotalOff);
    out.dsi1.vtotal      = (out.dsi1.totalReg >> 16) + 1U;

    const bool latchConsistent =
        curVsync1 == s.intf1.htotal * kVtotal120Hz &&
        curVsync2 == s.intf2.htotal * kVtotal120Hz &&
        fetchConsistent &&
        out.dsi0.totalReg == ((origDsi0 & 0xffffU) | ((kVtotal120Hz - 1U) << 16)) &&
        out.dsi1.totalReg == ((origDsi1 & 0xffffU) | ((kVtotal120Hz - 1U) << 16));

    // The touch controller shares panel timing. A latched display with no
    // valid HX83121A event stack must not strand the user without input.
    const bool lostTouch = running && latchConsistent && postScan && !postScan(context);
    if (!running || !latchConsistent || lostTouch) {
        // The scanout owner may have changed during touch recovery. Each gate
        // call already has a bounded wait. Never flush CTL0 without exclusion.
        if (gate && !gate(true, gateCtx) && !gate(true, gateCtx)) {
            out.rollbackBlocked = true;
            if (receipt && latchConsistent && running) *receipt = original;
            return "rollback-busy";
        }
        if (lostTouch) {
            // At 120 Hz the common VFP is short. Prefer it for the restore,
            // but a stalled scan must never suppress the existing rollback.
            for (unsigned i = 0; i < 500; ++i) {
                const auto a = dpu.read(kIntf1Base + kIntfLineCntOff);
                const auto b = dpu.read(kIntf2Base + kIntfLineCntOff);
                if (a >= kVfpSafeLine && a < kVtotal120Hz - 32U &&
                    b >= kVfpSafeLine && b < kVtotal120Hz - 32U) break;
                dpu.delayUs(20U);
            }
        }
        restoreTiming(dpu,dsi0,dsi1,original,out,gate,gateCtx);
        if (lostTouch) return "touch-rollback";
        return !running ? "stalled-rollback" : "asym-rollback";
    }

    // The first 50 ms includes the mode transition. A changing counter is
    // evidence of progress, not proof of the steady-state refresh rate.
    if (receipt) *receipt=original;
    return "latched";
}

// hakios-xnu-gaokun3 cd0835cb9e8a, MiniIOMobileFramebuffer::measurePanel.
// Use the existing session ticks instead of another sleeping thread. Sample
// both INTFs, using SC8280XP offsets from GaokunDpuProbe, not SM7325 bases.
// No active mappings survive a tick. A gap must not bridge a disabled engine.
struct Cadence {
    static constexpr unsigned maxSamples = 4;
    unsigned samples = 0;
    uint64_t previousUs = 0;
    Scan previous{};
    bool havePrevious = false;

    template <typename RoBus, typename Clock>
    bool sample(RoBus &dpu, Clock nowUs, char *row, size_t len) {
        if (samples >= maxSamples) return false;
        ++samples;
        if (!dpu.map(kDpu0Base, kDpu0Len)) return unavailable(row, len);
        Scan s{};
        if (!readScan(dpu, s)) return unavailable(row, len);
        const uint64_t now = nowUs();
        const uint64_t us = now - previousUs;
        if (havePrevious && (now <= previousUs || us > UINT32_MAX))
            return unavailable(row, len);
        const bool valid = havePrevious && previous.activeMask == s.activeMask &&
                           previous.enableMask == s.enableMask;
        // eq and fl describe the two interval endpoints, not the unseen
        // frames between them. They are never used to release a buffer.
        const unsigned pending = (previous.flush | s.flush) & 3U;
        if (valid && s.activeMask == 3U) {
            const bool equal = previous.master == previous.secondary && s.master == s.secondary;
            snprintf(row, len, "DPU4 n=%u us=%u a=%u b=%u en=%u st=3 eq=%u fl=%u",
                     samples, uint32_t(us), s.master - previous.master,
                     s.secondary - previous.secondary, s.enableMask, unsigned(equal), pending);
        } else if (valid) {
            snprintf(row, len, "DPU4 n=%u us=%u a=%u b=na en=%u st=1 eq=na fl=%u",
                     samples, uint32_t(us), s.master - previous.master, s.enableMask, pending);
        }
        previous = s;
        previousUs = now;
        havePrevious = true;
        return valid;
    }

    bool unavailable(char *row, size_t len) {
        havePrevious = false;
        snprintf(row, len, "DPU4 n=%u unavailable", samples);
        return true;
    }
};

inline void formatRow(const char *result, const SwitchReport &r, char *row, size_t len) {
    snprintf(row, len,
             "DPU3 end=%s w=%x vt=%u i2=%u d0=%u d1=%u fc=%u+%u rb=%u/%u",
             result ? result : "null",
             unsigned(r.writesMask), r.vtotalAfter,
             r.intf2VtotalAfter ? r.intf2VtotalAfter : r.intf2Vtotal,
             r.dsi0.vtotal, r.dsi1.vtotal,
             r.fcBefore, r.fcDelta,
             unsigned(r.rolledBack), unsigned(r.rollbackVerified));
}

} // namespace GaokunDpuRefresh
