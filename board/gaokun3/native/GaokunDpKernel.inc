// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpKernel.inc: IOKit adapter, serialized per-route worker and read-only
// sysctl (kern.gaokun_dp_probe) for SC8280XP DP0:
//   gk-dp-probe=1: Milestone 1 (AUX DPCD + EDID + full rollback)
//   gk-dp-probe=2: Milestone 2A (AUX + Link Training + DP0 P0 1080p60 TPG)
//   gk-dp-probe=3: Milestone 2B (AUX + Link Training + DPU CTL2/VIG2/LM2/PP2 -> INTF0 1024x768 Solid)
// Included at the end of GaokunCoverPhy.cpp under #if GK3_MAIN.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "GaokunDpProbe.h"
#include "GaokunDpProbe.cpp"
#include "GaokunDpLink.h"
// Only the serialized DP worker emits these checkpoints. Give the remote
// log reader time to drain before bringing up a new clock domain.
static uint32_t gDpSubstep=0;
static void dpTrainStep(unsigned step,const char *name) {
    __atomic_store_n(&gDpSubstep,step,__ATOMIC_RELEASE);
    IOLog("GK3DP-R5 train=%u %s\n",step,name);
    if (step==600 || step==601 || step==603 || step==605 || step==610 || step==616 || step==619 || step==620)
        IOSleep(20);
}
#define GK_DP_STEP(n,s) dpTrainStep(n,s)
#include "GaokunDpLink.cpp"
#include "GaokunDpMainlink.h"
#include "GaokunDpMainlink.cpp"
#undef GK_DP_STEP
#include "GaokunDpDisplay.h"
#include "GaokunDpDisplay.cpp"
#include "GaokunDpVideo.h"
#include "GaokunDpVideo.cpp"
#include "GaokunDpStream.h"
#include "GaokunDpStream.cpp"
#include "GaokunDpDpu.h"
#include "GaokunDpDpu.cpp"
#include "GaokunDpProvider.h"
#include "GaokunDpProvider.cpp"
#include "GaokunDpDesktop.h"

namespace {

constexpr uint32_t kDpPageMask = 0x3fffu;

constexpr GaokunDp::DpMmioWindow kKernelDpWindows[] = {
    {GaokunDp::kDp0AhbBase,  GaokunDp::kDp0AhbLen,  "dp0_ahb"},
    {GaokunDp::kDp0AuxBase,  GaokunDp::kDp0AuxLen,  "dp0_aux"},
    {GaokunDp::kDp0LinkBase, GaokunDp::kDp0LinkLen, "dp0_link"},
    {GaokunDp::kDp0P0Base,   GaokunDp::kDp0P0Len,   "dp0_p0"},
    {GaokunDp::kDp0PhyBase,  GaokunDp::kDp0PhyLen,  "dp0_phy"},
    {GaokunDp::kTlmmBase,    GaokunDp::kTlmmLen,    "tlmm"},
    {GaokunDp::kQmp0Base,    GaokunDp::kQmp0Len,    "qmp0"},
    {GaokunDp::kGccBase,     GaokunDp::kGccLen,     "gcc"},
    {GaokunDp::kDispcc0Base, GaokunDp::kDispcc0Len, "dispcc0"},
    {GaokunDp::kDpDpuBase,   0x0008f000u,           "dpu0"},
};
constexpr uint32_t kKernelDpWindowCount =
    (uint32_t)(sizeof(kKernelDpWindows) / sizeof(kKernelDpWindows[0]));

struct KernelDpBus {
    IOMemoryMap *maps[kKernelDpWindowCount] = {};
    uint32_t alignedBase[kKernelDpWindowCount] = {};
    uint32_t alignedLen[kKernelDpWindowCount] = {};
    uintptr_t virtBase[kKernelDpWindowCount] = {};

    bool openAll() {
        for (uint32_t i = 0; i < kKernelDpWindowCount; ++i) {
            const auto &w = kKernelDpWindows[i];
            const uint32_t ab = w.base & ~kDpPageMask;
            const uint32_t end = (w.base + w.length + kDpPageMask) & ~kDpPageMask;
            const uint32_t al = end - ab;
            auto *mem = IODeviceMemory::withRange(ab, al);
            IOMemoryMap *m = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
            if (mem) mem->release();
            if (!m || !m->getVirtualAddress() || m->getLength() < al) {
                OSSafeReleaseNULL(m);
                closeAll();
                return false;
            }
            maps[i] = m;
            alignedBase[i] = ab;
            alignedLen[i] = al;
            virtBase[i] = m->getVirtualAddress();
        }
        return true;
    }

    void closeAll() {
        for (uint32_t i = 0; i < kKernelDpWindowCount; ++i) {
            OSSafeReleaseNULL(maps[i]);
            alignedBase[i] = 0;
            alignedLen[i] = 0;
            virtBase[i] = 0;
        }
    }

    volatile uint32_t *resolve(uint32_t addr) const {
        if (addr & 3u) return nullptr;
        for (uint32_t i = 0; i < kKernelDpWindowCount; ++i) {
            const auto &w = kKernelDpWindows[i];
            if (addr >= w.base && w.length >= 4u && addr - w.base <= w.length - 4u && virtBase[i]) {
                return reinterpret_cast<volatile uint32_t *>(virtBase[i] + (addr - alignedBase[i]));
            }
        }
        return nullptr;
    }

    static uint32_t sRead32(void *ctx, uint32_t addr) {
        auto *self = static_cast<const KernelDpBus *>(ctx);
        auto *p = self->resolve(addr);
        if (!p) return GaokunDp::kMmioReadInvalid;
        const uint32_t v = *p;
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }

    static void sWrite32(void *ctx, uint32_t addr, uint32_t val) {
        auto *self = static_cast<const KernelDpBus *>(ctx);
        auto *p = self->resolve(addr);
        if (!p) return;
        *p = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    static void sDelayUs(void *, uint32_t us) {
        if (us >= 1000u) IOSleep(us / 1000u);
        if (us % 1000u) IODelay(us % 1000u);
    }

    GaokunDp::MmioBus asBus() {
        return {this, &KernelDpBus::sRead32, &KernelDpBus::sWrite32, &KernelDpBus::sDelayUs};
    }
};

enum : uint32_t { kLaneIdle, kLaneUsbPreparing, kLaneUsb, kLaneVideo, kLaneFault };
static uint32_t gDpLane = kLaneIdle;
static uint32_t gDpCompleted = 0;
static uint32_t gDpParked = 0;
static uint32_t gDpSwitchEnabled = 0;
// No active probe on boot. Bind a manual request to one physical route epoch.
static uint32_t gDpCommand=0, gDpAuxPassed=0, gDpPhase=0;
// Bits 0..2 carry the operation. Bit 3 distinguishes an opt-in boot read
// from a manual read. Only its successful rollback can advance to desktop.
static constexpr uint32_t kDpCancelled = 8u; // mode zero, no auto re-arm
static constexpr uint32_t kDpBootAux = 8u | 1u;
static unsigned dpMode(unsigned r) {
    const auto token=__atomic_load_n(&gDpCommand,__ATOMIC_ACQUIRE);
    return r && (token>>10)==(r>>10) ? token&7u : 0u;
}
static void dpPhase(unsigned id, const char *name) {
    __atomic_store_n(&gDpPhase,id,__ATOMIC_RELEASE);
    IOLog("GK3DP-R5 phase=%u %s\n",id,name);
}
static uint32_t gDpParks=0,gDpResumes=0,gDpSwitchErrors=0;
static uint32_t gDpThreadStarted = 0;
static GaokunDp::GkDpEcState gDpPendingEc{};
static char gDpReportScratch[4096] = {};
static uint32_t gDpLatest = 0;
static uint32_t gDpIrq = 0;
static uint32_t gDpPendingRoute = 0;
static constexpr uint32_t kDpWholePortOwner = 4u; // ExternalPortOwner::Dp
static constexpr uint32_t kDpRouteMask = 0x3ffu;

// Single writer. Keep sysctl copyout independent of worker lifetime and never
// overwrite a pinned snapshot. Slow readers can only delay a diagnostic.
struct DpReportSlot { uint32_t lock; char text[4096]; };
static DpReportSlot gDpReports[3] = {};
static uint32_t gDpPublished = 3;
static bool dpPin(DpReportSlot &slot) {
    uint32_t free = 0;
    return __atomic_compare_exchange_n(&slot.lock, &free, 1u, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void dpPublish(const char *data) {
    const auto current = __atomic_load_n(&gDpPublished, __ATOMIC_ACQUIRE);
    for (unsigned j=0; j<3; ++j) {
        auto &slot = gDpReports[j];
        if (j == current || !dpPin(slot)) continue;
        snprintf(slot.text, sizeof(slot.text), "%s", data);
        __atomic_store_n(&slot.lock, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gDpPublished, j, __ATOMIC_RELEASE);
        break;
    }
}
static bool dpUsbBusy() {
    const auto lane = __atomic_load_n(&gDpLane, __ATOMIC_ACQUIRE);
    return lane != kLaneIdle && lane != kLaneVideo;
}
static bool dpUsbCommitted() {
    return __atomic_load_n(&gDpLane, __ATOMIC_ACQUIRE) == kLaneUsb;
}
static bool dpTakeLane(uint32_t owner) {
    uint32_t free = kLaneIdle;
    return __atomic_compare_exchange_n(&gDpLane,&free,owner,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
static bool dpBeginUsb() {
    if (__atomic_load_n(&gDpParked,__ATOMIC_ACQUIRE)) return false;
    const auto r = __atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    // A pin D boot must not race a USB-only PHY reset, including during
    // the AUX rollback -> desktop handoff. Keep the USB2 host independent.
    const unsigned mux = (r >> 2) & 3u;
    if ((r & 0x100u) && (r & 3u) < 2u &&
        (mux == 2u || (dpMode(r) && GaokunDp::dpSupportedMux(mux, (r >> 4) & 15u))))
        return false;
    return dpTakeLane(kLaneUsbPreparing);
}
static void dpEndUsbPrepare(int rc) {
    uint32_t expected = kLaneUsbPreparing;
    const uint32_t next = rc == 0 ? kLaneUsb : rc == -12 ? kLaneFault : kLaneIdle;
    __atomic_compare_exchange_n(&gDpLane,&expected,next,false,
                                 __ATOMIC_RELEASE,__ATOMIC_RELAXED);
}
static void dpSchedule();
// Called by the existing C0 watcher every 250ms. One physical change gets
// one transition attempt. IRQ-only repeats never reset the PHY.
static bool dpRouteMatches(unsigned route) {
    return __atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE)==route &&
           gaokun_ext_usb_owner(0u)==kGaokunExtUsbCover;
}
static bool dpWatchUsb(void *ctx, bool (*idle)(void *),
                       int (*change)(void *,bool,unsigned,unsigned), unsigned &attempted) {
    if (!__atomic_load_n(&gDpSwitchEnabled,__ATOMIC_ACQUIRE)) return dpUsbCommitted();
    static uint32_t candidate=0, tried=0;
    const uint32_t r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    const bool parked=__atomic_load_n(&gDpParked,__ATOMIC_ACQUIRE)!=0;
    const unsigned mux=(r>>2)&3u, cc=r&3u;
    const bool park=dpMode(r) && mux==2u && (r&0x100u) && cc<2u && !parked;
    // Restore immediately on a confirmed unplug, before USB2 enumeration
    // starts. For a fast swap use the freshly reported USB polarity.
    const bool unplug=mux==0u && !(r&0x100u);
    const bool resume=parked && (unplug || (mux==1u && cc<2u));
    if (!park && !resume) { candidate=0; return dpUsbCommitted(); }
    if (gaokun_ext_usb_owner(0u)!=kGaokunExtUsbCover ||
        __atomic_load_n(&gDpLane,__ATOMIC_ACQUIRE)!=(park?kLaneUsb:kLaneIdle) ||
        tried==r || !idle(ctx)) { candidate=0; return false; }
    if (candidate!=r) { candidate=r; return false; }
    candidate=0;
    uint32_t old=park?kLaneUsb:kLaneIdle;
    if (!__atomic_compare_exchange_n(&gDpLane,&old,kLaneUsbPreparing,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
    if (__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE)!=r ||
        gaokun_ext_usb_owner(0u)!=kGaokunExtUsbCover || !idle(ctx)) {
        __atomic_store_n(&gDpLane,old,__ATOMIC_RELEASE);
        return false;
    }
    const unsigned state=unplug?0u:1u|(cc<<1);
    if (park && !dpMode(r)) {
        __atomic_store_n(&gDpLane,old,__ATOMIC_RELEASE);
        return false;
    }
    dpPhase(park?2:11,park?"park-ss":"resume-ss");
    const int rc=change(ctx,park,state,r);
    tried=r;
    if (rc) __atomic_add_fetch(&gDpSwitchErrors,1u,__ATOMIC_RELAXED);
    if (!rc) {
        __atomic_add_fetch(park?&gDpParks:&gDpResumes,1u,__ATOMIC_RELAXED);
        attempted=park ? 0u : state;
        __atomic_store_n(&gDpParked,park?1u:0u,__ATOMIC_RELEASE);
    }
    const uint32_t next=rc<0?kLaneFault:rc>0?old:park?kLaneIdle:kLaneUsb;
    __atomic_store_n(&gDpLane,next,__ATOMIC_RELEASE);
    IOLog("GK3DP-switch route=%u park=%u rc=%d lane=%u\n",r,unsigned(park),rc,next);
    if (next==kLaneIdle) dpSchedule();
    return false;
}
static void dpFinishThread(uint32_t route, bool completed) {
    if (completed) __atomic_store_n(&gDpCompleted,route,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpThreadStarted,0u,__ATOMIC_RELEASE);
    if (__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE) != route) dpSchedule();
}
static uint32_t dpRoute(const GaokunDp::GkDpEcState &ec) {
    return ec.cc | (ec.mux << 2) | (ec.pin << 4) | (ec.hpd << 8) | 0x200u;
}
// Never park a live USB3 host for pin D.
// Video requires a completed AUX read and rollback on this exact attachment.
static bool dpMixedAllowed(unsigned r, unsigned mode) {
    if (((r >> 2) & 3u) != 3u) return true;
    if (mode == 1u) return true;
    return (mode == 2u || mode == 4u) &&
           __atomic_load_n(&gDpAuxPassed, __ATOMIC_ACQUIRE) == r;
}
// Count transitions, not reports. A fast unplug/replug can have the same CC.
// gDpEdgeSeq increments whenever CC, mux, or pin changes (or mux leaves DP-only)
// so a fast same-orientation unplug/replug between two 250ms polls never keeps
// a stale live session, while brief HPD-low pulses on the same mux/cc/pin do
// not bump it.
static uint32_t gDpEdgeSeq = 0;
static uint32_t dpRecordRoute(uint32_t route) {
    uint32_t old = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
    while ((old & kDpRouteMask) != route) {
        const uint32_t next = ((old & ~kDpRouteMask) + 1024u) | route;
        if (__atomic_compare_exchange_n(&gDpLatest, &old, next, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const uint32_t oldCfg = old & 0xffu;
            const uint32_t newCfg = route & 0xffu;
            const unsigned newMux = (route >> 2) & 3u;
            if (oldCfg != newCfg || !GaokunDp::dpSupportedMux(newMux, (route >> 4) & 15u)) {
                __atomic_add_fetch(&gDpEdgeSeq, 1u, __ATOMIC_RELEASE);
            }
            return next;
        }
    }
    return old;
}
static bool dpStillConnected(const GaokunDp::GkDpEcState &ec) {
    return dpMode(gDpPendingRoute) && !dpUsbBusy() && GaokunDp::dpSupportedMux(ec.mux, ec.pin) &&
        (gDpPendingRoute & kDpRouteMask) == dpRoute(ec) &&
        __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE) == gDpPendingRoute;
}

static void appendFmt(char *buf, size_t cap, uint32_t &pos, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void appendFmt(char *buf, size_t cap, uint32_t &pos, const char *fmt, ...) {
    if (pos + 1u >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf + pos, cap - pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        const uint32_t avail = (uint32_t)(cap - 1u - pos);
        pos += (uint32_t)n < avail ? (uint32_t)n : avail;
    }
}

static void dpProbeThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gaokun-dp-probe");
    // Keep the boot settle window, debounce later cable edges more briefly.
    const bool checkedBootRoute = dpMode(gDpPendingRoute) == 4u &&
        __atomic_load_n(&gDpAuxPassed,__ATOMIC_ACQUIRE) == gDpPendingRoute;
    IOSleep(checkedBootRoute || __atomic_load_n(&gDpCompleted,__ATOMIC_ACQUIRE) ? 250 : 1500);

    const unsigned modeBg=dpMode(gDpPendingRoute);
    GaokunDp::DpProbeRequest req{};
    req.bootArgValue = (modeBg >= 1u && modeBg <= 4u) ? 1u : 0u;
    req.ec = gDpPendingEc;
    req.usb3Owned = dpUsbBusy();
    if (!dpStillConnected(req.ec) || !req.bootArgValue) {
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    // Keep M1 configured when running M2A (2) or M2B (3); rollback in M1 (1).
    req.keepConfigured = (modeBg >= 2u);

    if (!dpTakeLane(kLaneVideo)) {
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    // Before login Cover has not published xHCI yet. On internal-only
    // boots no standalone USB store can start (GaokunNvme.cpp rootPath).
    // In this case hold only the PHY lane so Cover can still publish USB2.
    // Every other boot retains the exclusive whole-port storage interlock.
    unsigned store = 0, boot = 0;
    PE_parse_boot_argn("gaokun-usb-store", &store, sizeof(store));
    PE_parse_boot_argn(GaokunDp::kDpProbeBootArg, &boot, sizeof(boot));
    const bool laneOnly = !store && boot == 4u;
    const bool wholePort = !laneOnly && gaokun_ext_usb_try_claim(0u, kDpWholePortOwner);
    const auto owner = gaokun_ext_usb_owner(0u);
    if (!wholePort && owner != kGaokunExtUsbCover && !(laneOnly && owner == 0u)) {
        dpPublish("status=external_port_busy\n");
        __atomic_store_n(&gDpLane, kLaneIdle, __ATOMIC_RELEASE);
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    auto dropLane = [&](bool safe) {
        if (wholePort && safe) safe = gaokun_ext_usb_release(0u,kDpWholePortOwner);
        __atomic_store_n(&gDpLane, safe ? kLaneIdle : kLaneFault, __ATOMIC_RELEASE);
    };
    bool clean = true;
    static GaokunDp::DpProbeResult res{};
    res = GaokunDp::DpProbeResult{};
    res.ec = req.ec;
    KernelDpBus kbus{};
    uint32_t pos = 0;
    char *reportBuf = gDpReportScratch;
    const size_t reportCap = sizeof(gDpReportScratch);
    reportBuf[0] = '\0';

    dpPhase(3,"mapping");
    if (!kbus.openAll()) {
        res.status = GaokunDp::DpProbeStatus::FailedPreflight;
        snprintf(res.detail, sizeof(res.detail), "iokit_map_failed");
        pos = GaokunDp::formatDpProbeResult(res, reportBuf, reportCap);
    } else if (!dpStillConnected(req.ec)) {
        kbus.closeAll();
        dropLane(true);
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    } else {
        auto bus = kbus.asBus();
        dpPhase(4,"aux-enter");
        (void)GaokunDp::gaokunDpProbeRun(bus, req, res);
        dpPhase(5,res.status==GaokunDp::DpProbeStatus::Ok?"aux-ok":"aux-failed");
        pos = GaokunDp::formatDpProbeResult(res, reportBuf, reportCap);
        const uint32_t probeEnd = pos;
        appendFmt(reportBuf, reportCap, pos, "mode_bg=%u\n", modeBg);

        // Only mode 3/4 needs DPU access, after a successful preflight.
        if (modeBg >= 3u && res.status == GaokunDp::DpProbeStatus::Ok && dpStillConnected(req.ec)) {
            GaokunDp::DpDpuDsiGuard dg{};
            const bool dgOk = GaokunDp::dpCaptureDsiGuard(bus, dg);
            const uint32_t ctl1Act = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl1Base + GaokunDp::kCtlIntfActive);
            const uint32_t ctl2Act = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl2Base + GaokunDp::kCtlIntfActive);
            const uint32_t ctl2Fetch = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl2Base + GaokunDp::kCtlFetchPipeActive);
            const uint32_t intf0En = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + GaokunDp::kIntfTimingEngineEn);
            const uint32_t intf0Mux = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + 0x25cu);
            const uint32_t intf1Mux = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf1Base + 0x25cu);
            const uint32_t intf2Mux = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf2Base + 0x25cu);
            const uint32_t intf1Fc0 = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf1Base + 0x0acu);
            const uint32_t intf2Fc0 = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf2Base + 0x0acu);
            appendFmt(reportBuf, reportCap, pos,
                      "dpu_ro=ok:%u ctl0_top:0x%x ctl0_intf:0x%x ctl0_master:0x%x ctl0_dsc:0x%x ctl0_fetch:0x%x\n",
                      dgOk ? 1u : 0u, dg.ctlTop, dg.ctlIntfActive, dg.ctlIntfMaster,
                      dg.ctlDscActive, dg.ctlFetchPipe);
            appendFmt(reportBuf, reportCap, pos,
                      "dpu_ro2=ctl1_intf:0x%x ctl2_intf:0x%x ctl2_fetch:0x%x intf0_en:0x%x intf_mux:0x%x/0x%x/0x%x vig0_addr:0x%x vig1_addr:0x%x dsi_fc0:%u/%u\n",
                      ctl1Act, ctl2Act, ctl2Fetch, intf0En, intf0Mux, intf1Mux, intf2Mux,
                      dg.vigSrcAddr[0], dg.vigSrcAddr[1], intf1Fc0, intf2Fc0);
        }

        // Milestone 2A (modeBg==2) or 2B (modeBg==3): Link Training + Video!
        if (modeBg >= 2u && res.status == GaokunDp::DpProbeStatus::Ok) {
            uint32_t savedPcs = 0;
            bool pcsChanged = false;
            bool stopOk = true;
            const uint32_t startEdgeSeq = __atomic_load_n(&gDpEdgeSeq, __ATOMIC_ACQUIRE);
            // Separate immutable live and final reports. Keep the original
            // stream/DPU objects alive until EC indicates a route transition
            // or the user cancels via kern.gaokun_dp_run=0.
            auto waitDisconnect = [&]() {
                const uint32_t before = pos;
                appendFmt(reportBuf, reportCap, pos, "m2_video=started route=%u\n", gDpPendingRoute);
                dpPublish(reportBuf);
                pos = before;
                reportBuf[pos] = 0;
                dpPhase(9,"stream-live");
                // Tolerate brief (<1.5s) HPD IRQ/re-sync pulses from the sink while
                // the cable stays in the original DP mode with unchanged CC/pin; exit immediately
                // on manual cancel (run=0), physical unplug, or fast unplug/replug.
                uint32_t hpdLowTicks = 0;
                for (;;) {
                    if (!dpMode(gDpPendingRoute)) break;
                    if (__atomic_load_n(&gDpEdgeSeq, __ATOMIC_ACQUIRE) != startEdgeSeq) break;
                    const uint32_t cur = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
                    const unsigned curMux = (cur >> 2) & 3u;
                    const unsigned curHpd = (cur >> 8) & 1u;
                    const unsigned curCc = cur & 3u;
                    const unsigned curPin = (cur >> 4) & 15u;
                    if (curMux != req.ec.mux || curCc != req.ec.cc || curPin != req.ec.pin) break;
                    if (curHpd == 0u) {
                        if (++hpdLowTicks >= 6u) break;
                    } else {
                        hpdLowTicks = 0u;
                    }
                    IOSleep(250);
                }
            };
            auto runVideo = [&]() -> bool {
                if (!dpStillConnected(req.ec)) return false;
                const bool reverse = (res.ec.cc == 1u);
                // Match Linux qmp_combo_com_init PCS power-down bit (8-bit masked).
                const uint32_t pcsPd = bus.read32(bus.ctx, GaokunDp::kQmp0Base + 0x1440u);
                if (pcsPd == GaokunDp::kMmioReadInvalid) return false;
                savedPcs = pcsPd;
                pcsChanged = (pcsPd & 1u) == 0;
                if (pcsChanged) {
                    bus.write32(bus.ctx, GaokunDp::kQmp0Base + 0x1440u, pcsPd | 1u);
                }

                GaokunDp::DpAux aux(bus);
                const auto auxReinit = aux.init();
                if (auxReinit != GaokunDp::DpAuxStatus::Ok || !dpStillConnected(req.ec)) {
                    appendFmt(reportBuf, reportCap, pos, "m2_abort=aux:%s\n", GaokunDp::dpAuxStatusName(auxReinit));
                    return false;
                }

                GaokunDp::DpLinkHardware hw(bus, GaokunDp::kDpPortC0, reverse);
                hw.markPrepared(); // M1 already did DP reset + QMP COM/AUX init!

                GaokunDp::DpLinkConfig lcfg{};
                lcfg.clearPatternOnSuccess = true;
                // 1080p60 at RGB888 needs 3.564 Gbit/s. Two HBR lanes provide
                // 4.32 Gbit/s. The trainer may otherwise clamp HBR to RBR.
                const bool mixed = req.ec.mux == 3u;
                lcfg.desiredRateKbps = mixed ? GaokunDp::kDpRateHbrKbps : GaokunDp::kDpRateRbrKbps;
                lcfg.desiredLanes = mixed ? 2u : 4u;
                if (res.dpcd.maxLaneCount < lcfg.desiredLanes ||
                    res.dpcd.maxLinkRateKbps < lcfg.desiredRateKbps) {
                    appendFmt(reportBuf,reportCap,pos,"m2_abort=insufficient_link\n");
                    return false;
                }
                lcfg.singleAttempt = true;
                lcfg.allowTps3 = false;
                lcfg.allowTps4 = false;
                lcfg.shortTrainingDelays = false;

                GaokunDp::DpLinkTrainer trainer(aux, hw.phyOps(), lcfg);
                GaokunDp::DpLinkResult lres{};
                dpPhase(6,"train-enter");
                const auto lerr = trainer.run(res.dpcd, lres);
                IOLog("GK3DP-R5 result=%s hw=%u phy=%u clk=%u cr=%u eq=%u\n",
                    GaokunDp::dpLinkErrorName(lerr),hw.lastStep(),hw.qmp().lastStep(),
                    hw.clocks().lastStep(),lres.crAttempts,lres.eqAttempts);
                dpPhase(7,"train-return");
                appendFmt(reportBuf,reportCap,pos,
                          "train_retry=%u source_timeout=%u ready=0x%x aux_failure=%u\n",
                          lres.patternRetries, lres.patternSourceTimeouts,
                          hw.ctrl().lastPatternTimeout(), lres.patternAuxFailures);

                if (lerr != GaokunDp::DpLinkError::Ok || !dpStillConnected(req.ec)) {
                    appendFmt(reportBuf, reportCap, pos, "m2_abort=link:%s\n", GaokunDp::dpLinkErrorName(lerr));
                    if (lerr == GaokunDp::DpLinkError::Ok && !dpUsbBusy()) hw.resetLink();
                    if (!hw.resetOk()) stopOk = false;
                    return false;
                }
                const uint32_t mlReady = bus.read32(bus.ctx, GaokunDp::kDp0LinkBase + GaokunDp::kDpLinkMainlinkReady);
                const uint32_t qmpStatus = bus.read32(bus.ctx, GaokunDp::kQmp0Base + GaokunDp::kQmpDpPhyOff + GaokunDp::kQmpDpPhyStatus);
                const uint32_t linkCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + GaokunDp::kDpPortC0.dispccLinkCbcr);
                const uint32_t linkIntfCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + GaokunDp::kDpPortC0.dispccLinkIntfCbcr);

                appendFmt(reportBuf, reportCap, pos,
                          "m2_link=err:%s aux_reinit:%s rate:%u lanes:%u pat:%u cleared:%u att:%u cr:%u eq:%u fb:%u v:%u p:%u\n",
                          GaokunDp::dpLinkErrorName(lerr), GaokunDp::dpAuxStatusName(auxReinit),
                          lres.trainedRateKbps, unsigned(lres.trainedLanes),
                          unsigned(lres.trainingPattern), lres.patternCleared ? 1u : 0u,
                          lres.attempts, lres.crAttempts, lres.eqAttempts, lres.fallbacks,
                          unsigned(lres.voltageLevel), unsigned(lres.preEmphasisLevel));
                appendFmt(reportBuf, reportCap, pos,
                          "m2_link_st=%02x%02x%02x%02x%02x%02x hw_step:%u qmp_step:%u qmp_rd:0x%x clk_step:%u ctrl_step:%u ml_rdy:0x%x qmp_st:0x%x link_cbcr:0x%x/0x%x\n",
                          lres.finalLinkStatus[0], lres.finalLinkStatus[1],
                          lres.finalLinkStatus[2], lres.finalLinkStatus[3],
                          lres.finalLinkStatus[4], lres.finalLinkStatus[5],
                          hw.lastStep(), hw.qmp().lastStep(), hw.qmp().lastReadDetail(),
                          hw.clocks().lastStep(), hw.ctrl().lastStep(),
                          mlReady, qmpStatus, linkCbcr, linkIntfCbcr);

                IOLog("GK3DP-M2: link=%s rate=%u lanes=%u st=%02x%02x%02x ml_rdy=0x%x\n",
                      GaokunDp::dpLinkErrorName(lerr), lres.trainedRateKbps,
                      unsigned(lres.trainedLanes),
                      lres.finalLinkStatus[0], lres.finalLinkStatus[1], lres.finalLinkStatus[2],
                      mlReady);


                if (!dpStillConnected(req.ec)) {
                    if (!dpUsbBusy()) hw.resetLink();
                    stopOk = hw.resetOk();
                    return false;
                }
                if (lerr == GaokunDp::DpLinkError::Ok && modeBg == 2u) {
                    // M2A: DP0 P0 built-in 1080p60 checkerboard TPG (zero DPU writes!).
                    // CRITICAL: Enable DISPCC PIXEL0 clock BEFORE any DP0_P0 (0x0ae91000)
                    // MMIO access, and disable TPG BEFORE stopping PIXEL0 clock!
                    const GaokunDp::DpDisplayMode mode = GaokunDp::dpMode1080p60();
                    GaokunDp::DpStream stream(bus, GaokunDp::kDpPortC0, hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    dpPhase(8,"pixclk-enter");
                    const bool pixOk = stream.startPixelClock(mode, lres.trainedRateKbps, &sres);

                    GaokunDp::DpControllerTpg tpg(bus, GaokunDp::kDpPortC0);
                    GaokunDp::DpControllerTpgResult tres{};
                    dpPhase(81,"tpg-enter");
                    const bool tpgOk = pixOk && tpg.enable(mode, &tres);

                    dpPhase(82,"stream-enter");
                    const auto serr = tpgOk
                        ? stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres)
                        : (pixOk ? GaokunDp::DpStreamError::BadMode : GaokunDp::DpStreamError::PixelClockFailed);

                    const uint32_t mlReady2 = bus.read32(bus.ctx, GaokunDp::kDp0LinkBase + GaokunDp::kDpLinkMainlinkReady);
                    const uint32_t pixCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + GaokunDp::kDpPortC0.dispccPixel0Cbcr);
                    const uint32_t p0En = pixOk ? bus.read32(bus.ctx, GaokunDp::kDp0P0Base + GaokunDp::kDpP0TimingEngineEn) : 0u;
                    const uint32_t ahbSt2 = bus.read32(bus.ctx, GaokunDp::kDp0AhbBase + GaokunDp::kDpAhbIntrStatus2);

                    appendFmt(reportBuf, reportCap, pos,
                              "m2a_tpg=pix:%u ok:%u en:%u step:%u rb:0x%x stream:%s sstep:%u pix_on:%u sent:%u ml_rdy:%u m:%u n:0x%x d:0x%x mvid:%u nvid:%u tu:%u vb:%u\n",
                              pixOk ? 1u : 0u, tpgOk ? 1u : 0u, tres.enabled ? 1u : 0u, tres.failedStep, tres.readback,
                              GaokunDp::dpStreamErrorName(serr), stream.lastStep(),
                              sres.pixelClockEnabled ? 1u : 0u, sres.videoSent ? 1u : 0u,
                              sres.mainlinkReady ? 1u : 0u,
                              sres.pixelM, sres.pixelN, sres.pixelD,
                              sres.mvid, sres.nvid, sres.tuSizeMinus1, sres.validBoundary);
                    appendFmt(reportBuf, reportCap, pos,
                              "m2a_post=ml_rdy:0x%x pix_cbcr:0x%x p0_en:0x%x ahb_st2:0x%x\n",
                              mlReady2, pixCbcr, p0En, ahbSt2);

                    IOLog("GK3DP-M2A: pix=%u tpg=%u stream=%s sent=%u ml_rdy=0x%x pix_cbcr=0x%x\n",
                          pixOk ? 1u : 0u, tpgOk ? 1u : 0u, GaokunDp::dpStreamErrorName(serr),
                          sres.videoSent ? 1u : 0u, mlReady2, pixCbcr);
                    const bool started = serr == GaokunDp::DpStreamError::Ok && dpStillConnected(req.ec);
                    if (started) waitDisconnect();
                    // Linux teardown: bridge push_idle, then encoder/TPG timing
                    // off, then pixel clock off (stop()). Keep PIXEL0 running
                    // until tpg.disable() has finished touching P0.
                    if (serr == GaokunDp::DpStreamError::Ok)
                        appendFmt(reportBuf,reportCap,pos,"idle_sent=%u\n",unsigned(stream.pushIdle()));
                    stopOk = !tpgOk || tpg.disable();
                    if (pixOk) stream.stop();
                    if (!dpUsbBusy()) hw.resetLink();
                    if (!hw.resetOk()) stopOk = false;
                    return started;
                } else if (modeBg == 4u) {
                    // M3B: Native macOS WindowServer Dual-Display (/arm-io/dispext0)!
                    // UEFI Display Carveout layout [0xc6200000, 0xc8600000) (36 MiB):
                    //   [0xc6200000, 0xc81b4000): internal UBWC 4.0 double-buffer (slots 0 & 1, both orientations)
                    //   [0xc81b4000, 0xc81f4000): PR #162 hardware cursor slots (256 KiB)
                    //   [0xc8200000, 0xc8600000): 4.00 MiB disjoint external scanout window
                    // 1920x1080@60Hz RGB565 = 4,147,200 bytes = 0x3f4800 -> [0xc8200000, 0xc85f4800) < 0xc8600000.
                    constexpr uint32_t kInternalUbwcEnd     = 0xc81b4000u;
                    constexpr uint32_t kCursorReservedBytes = 0x00040000u; // 256 KiB
                    constexpr uint32_t kCarveoutEnd         = 0xc8600000u;
                    constexpr uint32_t kFrontIova           = 0xc8200000u;
                    constexpr uint32_t kSlotCap             = 0x00400000u; // 4.00 MiB
                    constexpr uint32_t kStride              = 1920u * 2u;  // 3840 bytes (RGB565)
                    static_assert(kFrontIova >= kInternalUbwcEnd + kCursorReservedBytes,
                                  "External scanout must stay strictly past internal UBWC + cursor slots");
                    static_assert(kFrontIova + kSlotCap <= kCarveoutEnd,
                                  "External scanout must stay inside UEFI Display Carveout");
                    static_assert(kStride * 1080u <= kSlotCap,
                                  "1080p RGB565 frame must fit inside external scanout window");
                    const GaokunDp::DpDisplayMode mode = GaokunDp::dpMode1080p60();

                    static KernelDpBus *sLiveBus = nullptr;
                    sLiveBus = &kbus;
                    GaokunDp::MmioBus fwdBus{
                        nullptr,
                        [](void *, uint32_t addr) -> uint32_t {
                            return sLiveBus ? KernelDpBus::sRead32(sLiveBus, addr) : GaokunDp::kMmioReadInvalid;
                        },
                        [](void *, uint32_t addr, uint32_t val) {
                            if (sLiveBus) KernelDpBus::sWrite32(sLiveBus, addr, val);
                        },
                        &KernelDpBus::sDelayUs
                    };
                    static GaokunDp::DpDpuPipe *sDesktopPipe = nullptr;
                    if (!sDesktopPipe) sDesktopPipe = new GaokunDp::DpDpuPipe(fwdBus);
                    GaokunDp::DpDpuPipe &dpu = *sDesktopPipe;

                    auto *frontMem = IODeviceMemory::withRange(kFrontIova, kSlotCap);
                    IOMemoryMap *frontMap = frontMem ? frontMem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
                    if (frontMem) frontMem->release();

                    const bool mapsOk = frontMap &&
                        frontMap->getVirtualAddress() &&
                        frontMap->getLength() >= kSlotCap;

                    if (mapsOk) {
                        auto *fcpu = reinterpret_cast<uint16_t *>(frontMap->getVirtualAddress());
                        for (uint32_t i = 0; i < 1920u * 1080u; ++i) fcpu[i] = 0x10a3u;
                        __asm__ volatile("dsb sy" ::: "memory");
                    }

                    GaokunDp::DpDpuResult dprep{}, dkick{};
                    dpPhase(83,"m3b-dpu-prep");
                    const auto perr = mapsOk
                        ? dpu.prepareLinear(mode, kFrontIova, kStride, &dprep, true)
                        : GaokunDp::DpDpuError::BufferInvalid;
                    GaokunDp::DpStream stream(bus, GaokunDp::kDpPortC0, hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    auto serr = GaokunDp::DpStreamError::BadMode;
                    auto kerr = GaokunDp::DpDpuError::NotActive;
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        dpPhase(84,"m3b-stream");
                        serr = stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres);
                        if (serr == GaokunDp::DpStreamError::Ok) {
                            dpPhase(85,"m3b-kick");
                            kerr = dpu.kickoff(&dkick);
                        }
                    }

                    bool connected = false;
                    uint32_t vsyncTicks = 0, vsyncOk = 0;
                    static GaokunDp::DpDesktop *sDesktop = nullptr;
                    if (kerr == GaokunDp::DpDpuError::Ok && dpStillConnected(req.ec)) {
                        auto readyFn = [](void *, void *surface) -> bool {
                            return surface != nullptr;
                        };
                        auto syncFn = [](void *, const GaokunDp::DpScanSlot &, size_t) -> bool {
                            __asm__ volatile("dsb sy" ::: "memory");
                            return true;
                        };
                        GaokunDp::DpDisplayLimits limits{};
                        limits.maxWidth = 2560u; limits.maxHeight = 1440u;
                        if (!sDesktop) {
                            sDesktop = new GaokunDp::DpDesktop(dpu, GaokunDp::nativeDesktopHooks(nullptr, readyFn), limits);
                        }
                        // Build single-mode EDID view matching the programmed 800x600@60Hz
                        // timing while preserving the real sink's raw EDID & identity.
                        GaokunDp::DpEdidReadResult synthEdid = res.edid;
                        if (synthEdid.blocksRead >= 1u &&
                            uint32_t(synthEdid.raw[126]) + 1u != synthEdid.blocksRead) {
                            const uint8_t oldExt = synthEdid.raw[126];
                            const uint8_t newExt = uint8_t(synthEdid.blocksRead - 1u);
                            synthEdid.raw[126] = newExt;
                            synthEdid.raw[127] = uint8_t(synthEdid.raw[127] + oldExt - newExt);
                        }
                        GaokunDp::DpVideoMode vm{};
                        vm.pixelClockKHz = mode.pixelClockKHz;
                        vm.hActive = mode.width; vm.hBlank = mode.hTotal - mode.width;
                        vm.hFrontPorch = mode.hFrontPorch; vm.hSyncWidth = mode.hSyncWidth;
                        vm.hBackPorch = mode.hBackPorch; vm.hTotal = mode.hTotal;
                        vm.vActive = mode.height; vm.vBlank = mode.vTotal - mode.height;
                        vm.vFrontPorch = mode.vFrontPorch; vm.vSyncWidth = mode.vSyncWidth;
                        vm.vBackPorch = mode.vBackPorch; vm.vTotal = mode.vTotal;
                        vm.refreshMilliHz = mode.refreshMilliHz; vm.refreshHz = 60u;
                        vm.hSyncPositive = true; vm.vSyncPositive = true;
                        synthEdid.info.modes[0] = vm;
                        synthEdid.info.preferredMode = vm;
                        synthEdid.info.modeCount = 1u;
                        synthEdid.info.preferredModeIndex = 0u;
                        synthEdid.info.hasPreferredMode = true;
                        synthEdid.info.valid = true;

                        GaokunDp::NativeDesktopInput inp{};
                        inp.edid = &synthEdid;
                        inp.index = 0u;
                        const GaokunDp::DpScanSlot slot{
                            reinterpret_cast<uint8_t *>(frontMap->getVirtualAddress()), kSlotCap, kFrontIova, kStride, true
                        };
                        inp.front = slot;
                        inp.back  = slot;
                        inp.ctx = nullptr;
                        inp.sync = syncFn;
                        inp.allowSingleSlot = true;

                        dpPhase(86,"m3b-connect");
                        connected = sDesktop && GaokunDp::nativeDesktopConnect(*sDesktop, inp);
                        const uint32_t tok = (connected && sDesktop) ? sDesktop->token() : 0u;
                        IOLog("GK3DP-M3B: connect=%u tok=%u maps=%u prep=%s stream=%s kick=%s\n",
                              unsigned(connected), tok, unsigned(mapsOk),
                              GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                              GaokunDp::dpDpuErrorName(kerr));

                        const uint32_t before = pos;
                        appendFmt(reportBuf, reportCap, pos,
                                  "m3b_desktop=connect:%u tok:%u maps:%u prep:%s stream:%s kick:%s\n",
                                  unsigned(connected), tok, unsigned(mapsOk),
                                  GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                                  GaokunDp::dpDpuErrorName(kerr));
                        dpPublish(reportBuf);
                        pos = before;
                        reportBuf[pos] = 0;

                        if (connected && tok) {
                            dpPhase(9,"m3b-live");
                            uint32_t lastFc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + 0x0acu);
                            uint32_t hpdLowTicks = 0;
                            uint32_t checkCounter = 0;
                            for (;;) {
                                IOSleep(1);
                                const uint32_t fc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + 0x0acu);
                                if (fc != GaokunDp::kMmioReadInvalid && fc != lastFc) {
                                    lastFc = fc;
                                    ++vsyncTicks;
                                    const uint64_t absT = mach_absolute_time();
                                    const uint64_t contT = mach_continuous_time();
                                    if (GaokunDp::nativeDesktopFrame(tok, absT, contT)) ++vsyncOk;
                                    // Phase-locked sleep: INTF0 ticks every 16.67 ms (60 Hz),
                                    // so sleep 13 ms immediately after a tick to cut wakeups ~5x.
                                    IOSleep(13);
                                    checkCounter += 14u;
                                } else {
                                    ++checkCounter;
                                }
                                if (checkCounter >= 250u) { // every ~250 ms
                                    checkCounter = 0u;
                                    if (!dpMode(gDpPendingRoute)) break;
                                    if (__atomic_load_n(&gDpEdgeSeq, __ATOMIC_ACQUIRE) != startEdgeSeq) break;
                                    const uint32_t cur = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
                                    const unsigned curMux = (cur >> 2) & 3u;
                                    const unsigned curHpd = (cur >> 8) & 1u;
                                    const unsigned curCc = cur & 3u;
                                    const unsigned curPin = (cur >> 4) & 15u;
                                    if (curMux != req.ec.mux || curCc != req.ec.cc || curPin != req.ec.pin) break;
                                    if (curHpd == 0u) {
                                        if (++hpdLowTicks >= 6u) break;
                                    } else {
                                        hpdLowTicks = 0u;
                                    }
                                }
                            }
                        } else {
                            waitDisconnect();
                        }
                    }

                    appendFmt(reportBuf, reportCap, pos,
                              "m3b_end=connect:%u vsync:%u/%u prep:%s stream:%s kick:%s\n",
                              unsigned(connected), vsyncOk, vsyncTicks,
                              GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                              GaokunDp::dpDpuErrorName(kerr));
                    if (serr == GaokunDp::DpStreamError::Ok)
                        appendFmt(reportBuf,reportCap,pos,"idle_sent=%u\n",unsigned(stream.pushIdle()));
                    if (connected) {
                        stopOk = GaokunDp::nativeDesktopStopFetch();
                    } else {
                        stopOk = dpu.stop() == GaokunDp::DpDpuError::Ok;
                    }
                    if (perr == GaokunDp::DpDpuError::Ok) stream.stop();
                    if (!dpUsbBusy()) hw.resetLink();
                    if (!hw.resetOk()) stopOk = false;
                    if (connected) {
                        const bool finishOk = GaokunDp::nativeDesktopFinishDisconnect();
                        stopOk = stopOk && finishOk;
                    }
                    // Retain frontMap if desktop stop/disconnect failed so a still-live
                    // desktop token cannot dereference a freed mapping. Always clear
                    // sLiveBus before stack-allocated bus leaves scope.
                    sLiveBus = nullptr;
                    if (!connected || stopOk) {
                        OSSafeReleaseNULL(frontMap);
                    }
                    return connected;
                } else {
                    // M3A: DPU CTL2/VIG2/LM2/PP2 -> INTF0 1280x720@60Hz linear BGRA
                    // 8-bar color bars fetched by VIG2 DMA from disjoint carveout tail 0xc8200000
                    // (strictly past internal UBWC slot 1 end 0xc81b4000 + 256 KiB cursor slots).
                    const GaokunDp::DpDisplayMode mode = GaokunDp::dpMode720p60();
                    constexpr uint32_t kExtBufIova = 0xc8200000u;
                    constexpr uint32_t kExtStride = 1280u * 4u;
                    constexpr uint32_t kExtBytes = kExtStride * 720u; // 3,686,400 = 0x384000
                    static_assert(kExtBufIova >= 0xc81b4000u + 0x40000u &&
                                  kExtBufIova + kExtBytes <= 0xc8600000u,
                                  "M3A buffer must stay disjoint from internal UBWC + cursor slots");
                    auto *fbMem = IODeviceMemory::withRange(kExtBufIova, kExtBytes);
                    IOMemoryMap *fbMap = fbMem ? fbMem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
                    if (fbMem) fbMem->release();
                    uint32_t filled = 0;
                    if (fbMap && fbMap->getVirtualAddress() && fbMap->getLength() >= kExtBytes) {
                        auto *dst = reinterpret_cast<uint8_t *>(fbMap->getVirtualAddress());
                        filled = GaokunDp::dpFillTestPattern(dst, 1280u, 720u, kExtStride,
                                                             GaokunDp::DpTestPattern::ColorBars8);
                        __asm__ volatile("dsb sy" ::: "memory");
                    }
                    OSSafeReleaseNULL(fbMap);
                    GaokunDp::DpDpuPipe dpu(bus);
                    GaokunDp::DpDpuResult dprep{}, dkick{};
                    dpPhase(83,"dpu-prep");
                    const auto perr = (filled == kExtBytes)
                        ? dpu.prepareLinear(mode, kExtBufIova, kExtStride, &dprep)
                        : dpu.prepareSolid(mode, 0xff00cc44u, &dprep);
                    GaokunDp::DpStream stream(bus, GaokunDp::kDpPortC0, hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    auto serr = GaokunDp::DpStreamError::BadMode;
                    auto kerr = GaokunDp::DpDpuError::NotActive;
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        dpPhase(84,"dpu-stream");
                        serr = stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres);
                        if (serr == GaokunDp::DpStreamError::Ok) {
                            dpPhase(85,"dpu-kick");
                            kerr = dpu.kickoff(&dkick);
                        }
                    }
                    IOSleep(100);
                    const uint32_t intf0Fc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + 0x0acu);
                    const uint32_t intf1Fc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf1Base + 0x0acu);
                    const uint32_t intf2Fc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf2Base + 0x0acu);
                    appendFmt(reportBuf, reportCap, pos,
                              "m2b_dpu=linear:%u iova:0x%x prep:%s stream:%s kick:%s guard:%u fail_rb:0x%x fc:%u/%u/%u\n",
                              (filled == kExtBytes) ? 1u : 0u, kExtBufIova,
                              GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                              GaokunDp::dpDpuErrorName(kerr), dkick.guardOk ? 1u : 0u,
                              dkick.failedReadback, intf0Fc, intf1Fc, intf2Fc);
                    IOLog("GK3DP-M2B: prep=%s stream=%s kick=%s fc=%u/%u/%u\n",
                          GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                          GaokunDp::dpDpuErrorName(kerr), intf0Fc, intf1Fc, intf2Fc);
                    const bool started = kerr == GaokunDp::DpDpuError::Ok && dpStillConnected(req.ec);
                    if (started) waitDisconnect();
                    // PUSH_IDLE before INTF0 timing off, then pixel clock off.
                    if (serr == GaokunDp::DpStreamError::Ok)
                        appendFmt(reportBuf,reportCap,pos,"idle_sent=%u\n",unsigned(stream.pushIdle()));
                    stopOk = dpu.stop() == GaokunDp::DpDpuError::Ok;
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        stream.stop();
                    }
                    if (!dpUsbBusy()) hw.resetLink();
                    if (!hw.resetOk()) stopOk = false;
                    return started;
                }
            };
            const bool started = runVideo();
            dpPhase(10,"restore");
            bool pcsOk = !pcsChanged;
            bool released = false;
            if (!dpUsbBusy()) {
                if (pcsChanged) {
                    const uint32_t addr = GaokunDp::kQmp0Base + 0x1440u;
                    const uint32_t current = bus.read32(bus.ctx, addr);
                    if (current != GaokunDp::kMmioReadInvalid) {
                        bus.write32(bus.ctx, addr, (current & ~1u) | (savedPcs & 1u));
                        const uint32_t rb = bus.read32(bus.ctx, addr);
                        pcsOk = rb != GaokunDp::kMmioReadInvalid && ((rb ^ savedPcs) & 1u) == 0;
                    }
                }
                released = GaokunDp::gaokunDpProbeRelease(bus, res);
            }
            clean = stopOk && pcsOk && released && res.clocksRestored;
            // Regenerate M1 after release. Preserve M2 diagnostics separately
            // so the terminal report cannot claim the probe is still held.
            static char finalReport[4096] = {};
            const uint32_t finalCap = sizeof(finalReport);
            uint32_t end = GaokunDp::formatDpProbeResult(res, finalReport, finalCap);
            appendFmt(finalReport, finalCap, end,
                      "m2_video=%s stop_ok=%u pcs_ok=%u m1_release=%s errors=%u\n",
                      started ? "ended" : "failed", unsigned(stopOk), unsigned(pcsOk),
                      res.releasePending ? "usb_owned_skip" : released ? "ok" : "failed",
                      res.rollbackErrors);
            if (probeEnd < reportCap)
                appendFmt(finalReport, finalCap, end, "%s", reportBuf + probeEnd);
            memcpy(reportBuf, finalReport, end + 1u);
            pos = end;
        }
        kbus.closeAll();
    }

    char line[256] = {};
    GaokunDp::formatDpProbeLine(res, line, sizeof(line));
    IOLog("GK3DP-M1: %s\n", line);

    const uint32_t copyLen = pos < reportCap ? pos : uint32_t(reportCap - 1u);
    reportBuf[copyLen] = 0;
    clean = clean && (!res.rollbackAttempted || (res.rollbackOk && res.clocksRestored));
    dropLane(clean);
    clean = clean && __atomic_load_n(&gDpLane,__ATOMIC_ACQUIRE)!=kLaneFault;
    appendFmt(reportBuf, reportCap, pos, "route=%u clean=%u\n", gDpPendingRoute, unsigned(clean));
    dpPublish(reportBuf);
    bool startDesktop = false;
    if (modeBg==1 && clean && res.status==GaokunDp::DpProbeStatus::Ok &&
        res.rollbackAttempted && res.rollbackOk && dpStillConnected(req.ec)) {
        __atomic_store_n(&gDpAuxPassed,gDpPendingRoute,__ATOMIC_RELEASE);
        // Never overwrite a manual cancellation, nor reuse this EDID after
        // detach/replug. dpSchedule rechecks the epoch and USB ownership.
        if (req.ec.mux == 3u && res.dpcd.maxLaneCount >= 2u &&
            res.dpcd.maxLinkRateKbps >= GaokunDp::kDpRateHbrKbps) {
            const unsigned epoch = gDpPendingRoute & ~kDpRouteMask;
            unsigned expected = epoch | kDpBootAux;
            startDesktop = __atomic_compare_exchange_n(&gDpCommand, &expected,
                epoch | 4u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
    }
    dpPhase(clean?12:13,clean?"finished":"fault");
    dpFinishThread(gDpPendingRoute, !startDesktop);
    if (startDesktop) dpSchedule();
    thread_terminate(current_thread());
}

static int sysctlDpProbe SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    const auto lane = __atomic_load_n(&gDpLane, __ATOMIC_ACQUIRE);
    if (lane == kLaneUsb || lane == kLaneUsbPreparing) {
        char busyMsg[] = "status=usb3_owned\nusb3_owned=1\n";
        return SYSCTL_OUT(req,busyMsg,sizeof(busyMsg));
    }
    if (lane == kLaneFault && __atomic_load_n(&gDpPublished,__ATOMIC_ACQUIRE) >= 3u) {
        char fault[] = "status=phy_recovery_required\n";
        return SYSCTL_OUT(req,fault,sizeof(fault));
    }
    const unsigned index = __atomic_load_n(&gDpPublished, __ATOMIC_ACQUIRE);
    if (index < 3u) {
        auto &slot = gDpReports[index];
        if (!dpPin(slot)) return EBUSY;
        const int rc = SYSCTL_OUT(req, slot.text, strlen(slot.text) + 1u);
        __atomic_store_n(&slot.lock, 0u, __ATOMIC_RELEASE);
        return rc;
    }
    char msg[192] = {};
    const uint32_t route = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
    const bool busy = dpUsbBusy();
    const unsigned mux = (route >> 2) & 3u;
    const char *state = __atomic_load_n(&gDpThreadStarted, __ATOMIC_ACQUIRE) ?
        "pending" : !route ? "idle" : busy ? "usb3_owned" :
        !GaokunDp::dpSupportedMux(mux, (route >> 4) & 15u) ? "not_dp_only" : "waiting";
    snprintf(msg, sizeof(msg), "status=%s\nec_cc=%u\nec_mux=%u\nec_pin=%u\nec_hpd=%u\nusb3_owned=%u\n",
             state, route & 3u, mux, (route >> 4) & 15u, (route >> 8) & 1u, unsigned(busy));
    return SYSCTL_OUT(req, msg, strlen(msg) + 1u);
}

// 0 cancels, 1 reads EDID and restores, 2 runs the P0 TPG only after a
// verified read/restore on the same attachment, 3 runs the DPU INTF0 path
// (requires boot arg gk-dp-probe>=3). No persisted arming.
static int dpRequest(unsigned mode) {
    const auto r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    if (!mode) { __atomic_store_n(&gDpCommand,kDpCancelled,__ATOMIC_RELEASE); return 0; }
    unsigned bg=0;
    if (mode>4 || !PE_parse_boot_argn(GaokunDp::kDpProbeBootArg,&bg,sizeof(bg)) ||
        bg<1 || bg>4 || (mode<=3 && bg<mode) || (mode==4 && bg<3)) return EINVAL;
    const unsigned mux = (r >> 2) & 3u;
    if ((r&3u)>1 || !GaokunDp::dpSupportedMux(mux, (r>>4)&15u) || !(r&0x100u)) return ENXIO;
    if (mux == 3u && dpUsbBusy()) return EBUSY;
    if (!dpMixedAllowed(r, mode)) return EINVAL;
    const auto lane=__atomic_load_n(&gDpLane,__ATOMIC_ACQUIRE);
    if (lane==kLaneFault || lane==kLaneUsbPreparing || lane==kLaneVideo ||
        __atomic_load_n(&gDpThreadStarted,__ATOMIC_ACQUIRE)) return EBUSY;
    if (mode==2 && __atomic_load_n(&gDpAuxPassed,__ATOMIC_ACQUIRE)!=r) return EINVAL;
    if (mode==1) __atomic_store_n(&gDpAuxPassed,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpCompleted,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpSubstep,0u,__ATOMIC_RELEASE);
    dpPhase(1,"requested");
    __atomic_store_n(&gDpCommand,(r&~kDpRouteMask)|mode,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpSwitchEnabled,1u,__ATOMIC_RELEASE);
    dpSchedule();
    return 0;
}
static int sysctlDpRun SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    unsigned v=dpMode(__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE));
    int err=SYSCTL_OUT(req,&v,sizeof(v));
    if (err || !req->newptr) return err;
    if (req->newlen!=sizeof(v)) return EINVAL;
    err=SYSCTL_IN(req,&v,sizeof(v));
    return err?err:dpRequest(v);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_dp_run, CTLTYPE_INT | CTLFLAG_RW,
            nullptr,0,sysctlDpRun,"I","DP manual 0 cancel 1 AUX 2 TPG 3 DPU 4 Desktop");
static int sysctlDpSwitch SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char msg[256] = {};
    const auto lane=__atomic_load_n(&gDpLane,__ATOMIC_ACQUIRE);
    const char *name=lane==kLaneUsb?"usb":lane==kLaneVideo?"dp":
        lane==kLaneUsbPreparing?"transition":lane==kLaneIdle?"idle":"fault";
    const auto r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    snprintf(msg,sizeof(msg),"R23 step=%u mode=%u phase=%u mux=%u hpd=%u aux_ok=%u enabled=%u lane=%s parked=%u route=%u parks=%u resumes=%u errors=%u\n",
             __atomic_load_n(&gDpSubstep,__ATOMIC_ACQUIRE),dpMode(r),__atomic_load_n(&gDpPhase,__ATOMIC_ACQUIRE),(r>>2)&3u,(r>>8)&1u,
             unsigned(r && __atomic_load_n(&gDpAuxPassed,__ATOMIC_ACQUIRE)==r),
             __atomic_load_n(&gDpSwitchEnabled,__ATOMIC_ACQUIRE),name,
             __atomic_load_n(&gDpParked,__ATOMIC_ACQUIRE),
             __atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE),
             __atomic_load_n(&gDpParks,__ATOMIC_RELAXED),
             __atomic_load_n(&gDpResumes,__ATOMIC_RELAXED),
             __atomic_load_n(&gDpSwitchErrors,__ATOMIC_RELAXED));
    return SYSCTL_OUT(req,msg,strlen(msg)+1u);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_dp_switch,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDpSwitch, "A", "Gaokun3 C0 DP and USB3 handoff");

SYSCTL_PROC(_kern, OID_AUTO, gaokun_dp_probe,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDpProbe, "A", "Gaokun3 DP0 probe/bring-up result");

static void dpSchedule() {
    const uint32_t route = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
    const auto completed = __atomic_load_n(&gDpCompleted,__ATOMIC_ACQUIRE);
    if (!dpMode(route) || completed == route) return;
    if (completed) {
        uint32_t bg = 0;
        PE_parse_boot_argn(GaokunDp::kDpProbeBootArg, &bg, sizeof(bg));
        if (bg < 2u || bg > 4u) return;
    }
    GaokunDp::GkDpEcState ec{};
    ec.valid = true;
    ec.cc = route & 3u;
    ec.mux = (route >> 2) & 3u;
    ec.pin = (route >> 4) & 15u;
    ec.hpd = (route >> 8) & 1u;
    ec.irq = __atomic_load_n(&gDpIrq,__ATOMIC_ACQUIRE);
    if (!dpMixedAllowed(route, dpMode(route)) ||
        GaokunDp::gaokunDpProbeGate(1u, ec, dpUsbBusy()) !=
        GaokunDp::DpProbeStatus::Ok) return;
    const auto portOwner = gaokun_ext_usb_owner(0u);
    if (portOwner != 0u && portOwner != kGaokunExtUsbCover) return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gDpThreadStarted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    if (__atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE) != route ||
        __atomic_load_n(&gDpCompleted, __ATOMIC_ACQUIRE) == route) {
        __atomic_store_n(&gDpThreadStarted,0u,__ATOMIC_RELEASE);
        return;
    }
    gDpPendingEc = ec;
    gDpPendingRoute = route;
    thread_t th = nullptr;
    if (kernel_thread_start(dpProbeThread, nullptr, &th) == KERN_SUCCESS)
        thread_deallocate(th);
    else
        __atomic_store_n(&gDpThreadStarted, 0u, __ATOMIC_RELEASE);
}

} // namespace

// Only after Cover aborts a failed publication and verifies halt. Never on HPD.
extern "C" bool gaokun_dp_usb_aborted(unsigned index, unsigned halted) {
    if (index || !halted || gaokun_ext_usb_owner(0u) != kGaokunExtUsbCover) return false;
    uint32_t expected = kLaneUsb;
    return __atomic_compare_exchange_n(&gDpLane,&expected,kLaneIdle,false,
                                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

extern "C" void gaokun_dp_ec_update(unsigned port, unsigned cc, unsigned mux,
                                    unsigned pin, unsigned hpd, unsigned irq) {
    if (port != 0u) return;
    uint32_t bg = 0;
    if (!PE_parse_boot_argn(GaokunDp::kDpProbeBootArg, &bg, sizeof(bg)) || bg < 1u || bg > 4u)
        return;
    GaokunDp::GkDpEcState ec{};
    ec.valid = true;
    ec.cc = uint8_t(cc & 3u);
    ec.mux = uint8_t(mux & 3u);
    ec.pin = uint8_t(pin & 15u);
    ec.hpd = uint8_t(hpd & 1u);
    ec.irq = uint8_t(irq & 1u);
    __atomic_store_n(&gDpIrq, unsigned(ec.irq), __ATOMIC_RELEASE);
    const uint32_t route = dpRecordRoute(dpRoute(ec));
    // Keep gk-dp-probe=1..3 strictly manual (never auto-enable USB/DP switching).
    // Only the EC polling thread writes these. During PD negotiation the
    // first sample can still describe the previous boot (D -> USB -> D).
    // Do not spend the one automatic attempt on a transient D snapshot.
    static uint32_t candidate = 0, samples = 0;
    if (bg == 4u && GaokunDp::dpSupportedMux(ec.mux, ec.pin) &&
        ec.hpd == 1u && ec.cc < 2u && !dpUsbBusy()) {
        if (route != candidate) { candidate = route; samples = 0; }
        if (samples < 3u) ++samples;
        const unsigned op = ec.mux == 3u ? kDpBootAux : 4u;
        // A manual request, including cancel, always wins. Once queued,
        // no subsequent physical route may inherit automatic authorization.
        uint32_t empty = 0;
        if ((ec.mux == 2u || samples == 3u) &&
            __atomic_compare_exchange_n(&gDpCommand, &empty,
                (route & ~kDpRouteMask) | op, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_store_n(&gDpSwitchEnabled, 1u, __ATOMIC_RELEASE);
        }
    } else { candidate = samples = 0; }
    dpSchedule();
}
