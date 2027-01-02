#ifndef GK3_DP_QHD_TPG
#define GK3_DP_QHD_TPG 1
#endif
// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpKernel.inc: IOKit adapter, serialized per-route worker and read-only
// sysctl (kern.gaokun_dp_probe) for SC8280XP DP0/DP1. Boot profiles:
//   gk-dp-probe=1/2: manual AUX / training and test pattern diagnostics.
//   gk-dp-probe=3: one automatic QHD/FHD desktop on an enabled connector.
//   gk-dp-probe=4: legacy C0-only 1080p boot path.
// Port eligibility follows gk-ssmask. The manual sysctl uses separate mode IDs.
// Included at the end of GaokunCoverPhy.cpp under #if GK3_MAIN.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "GaokunDpProbe.h"
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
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

// Both controllers live in MDSS0, but have separate DP and QMP windows.
struct DpWindows { GaokunDp::DpMmioWindow entries[10]; };
constexpr DpWindows dpWindows(const GaokunDp::DpPortMap &p) {
    return {{
    {p.dpAhbBase,  GaokunDp::kDp0AhbLen,  "dp_ahb"},
    {p.dpAuxBase,  GaokunDp::kDp0AuxLen,  "dp_aux"},
    {p.dpLinkBase, GaokunDp::kDp0LinkLen, "dp_link"},
    {p.dpP0Base,   GaokunDp::kDp0P0Len,   "dp_p0"},
    {p.dpPhyBase,  GaokunDp::kDp0PhyLen,  "dp_phy"},
    {GaokunDp::kTlmmBase,    GaokunDp::kTlmmLen,    "tlmm"},
    {p.qmpBase,    p.qmpLen,    "qmp"},
    {GaokunDp::kGccBase,     GaokunDp::kGccLen,     "gcc"},
    {GaokunDp::kDispcc0Base, GaokunDp::kDispcc0Len, "dispcc0"},
    {GaokunDp::kDpDpuBase,   0x0008f000u,           "dpu0"},
}};
}
constexpr DpWindows kKernelDpWindows[] = {
    dpWindows(GaokunDp::kDpPortC0), dpWindows(GaokunDp::kDpPortC1)
};
constexpr uint32_t kKernelDpWindowCount =
    sizeof(kKernelDpWindows[0].entries) / sizeof(GaokunDp::DpMmioWindow);

struct KernelDpBus {
    const GaokunDp::DpPortMap *port=&GaokunDp::kDpPortC0;
    IOMemoryMap *maps[kKernelDpWindowCount] = {};
    uint32_t alignedBase[kKernelDpWindowCount] = {};
    uint32_t alignedLen[kKernelDpWindowCount] = {};
    uintptr_t virtBase[kKernelDpWindowCount] = {};

    bool openAll() {
        for (uint32_t i = 0; i < kKernelDpWindowCount; ++i) {
            const auto &w = kKernelDpWindows[port->port].entries[i];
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
            const auto &w = kKernelDpWindows[port->port].entries[i];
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
        return {this, &KernelDpBus::sRead32, &KernelDpBus::sWrite32, &KernelDpBus::sDelayUs, port};
    }
};

enum : uint32_t { kLaneIdle, kLaneUsbPreparing, kLaneUsb, kLaneVideo, kLaneFault };
// Only one CTL2/LM2 external pipeline is available. USB ownership and
// parking, in contrast, always belong to the individual physical connector.
struct DpUsbState {
    uint32_t lane=kLaneIdle, parked=0, wire=0;
    uint32_t candidate=0, tried=0; // sole writer: this port's USB watcher
};
static DpUsbState gDpPorts[2]{};
static constexpr uint32_t kDpPortBit=0x400u;
static constexpr uint32_t kDpRouteMask=0x7ffu;
static uint32_t gDpLatest=0;
static unsigned dpIndex(uint32_t route) { return unsigned((route & kDpPortBit)!=0); }
static unsigned dpIndexNow() { return dpIndex(__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE)); }
// Written on the display work loop. Keep both attempts after the DP worker
// exits, including cases where the next desktop has already been restored.
struct DpRetimeStamp {
    uint32_t stage, detail, rate, idle;
    int32_t rc;
};
static DpRetimeStamp gSwitchAttempt[2]={};
static uint32_t gRetimeSerial=0, gRetimeRescueRoute=0;
static void dpStamp(bool rollback,const GaokunDp::RetimeAttempt &a) {
    auto &out=gSwitchAttempt[rollback?1:0];
    __atomic_store_n(&out.rc,a.error,__ATOMIC_RELAXED);
    __atomic_store_n(&out.detail,a.detail,__ATOMIC_RELAXED);
    __atomic_store_n(&out.rate,a.rate,__ATOMIC_RELAXED);
    __atomic_store_n(&out.idle,unsigned(a.idle),__ATOMIC_RELAXED);
    __atomic_store_n(&out.stage,unsigned(a.stage),__ATOMIC_RELEASE);
}
static void dpObserveRetime(bool rollback,const GaokunDp::RetimeAttempt &a) {
    if (!rollback && a.stage==GaokunDp::RetimeStage::Validate && !a.error) {
        dpStamp(true,{});
        __atomic_add_fetch(&gRetimeSerial,1u,__ATOMIC_RELAXED);
    }
    dpStamp(rollback,a);
    if (a.error || a.stage==GaokunDp::RetimeStage::Running)
        IOLog("GK3DP-R42c: rollback=%u stage=%u rc=%d detail=%u rate=%u idle=%u idle_result=%u\n",
              unsigned(rollback),unsigned(a.stage),a.error,a.detail,a.rate,
              unsigned(a.idle==GaokunDp::DpIdleResult::Confirmed),unsigned(a.idle));
}

static uint32_t gDpCompleted = 0;
static uint32_t gDpSwitchEnabled = 0;
// No active probe on boot. Bind a manual request to one physical route epoch.
static uint32_t gDpCommand=0, gDpAuxPassed=0, gDpPhase=0;
static uint32_t gDpLiveMode=0, gDpBootRoute=0;
static uint32_t gFirstDpMs=0;
// A first C1 attach validates the sink with AUX before requesting video.
// The flag is outside the 5 mode bits and inside the route generation mask.
// Explicit run=0 or run=1 never opts into this automatic continuation.
constexpr uint32_t kAutoAux=0x40u;
static uint32_t gDp1Presented=0;
// R42b: reserve before the compositor and its large surfaces fragment low
// physical memory. State 2 is a full QHD slot, 3 is the compact FHD slot.
// Only the worker may opt into the latter, after the early QHD retry.
static constexpr unsigned kNativePitch=2560u*4u,kFhdPitch=1920u*4u;
static constexpr unsigned kNativeBytes=kNativePitch*1440u,kFhdBytes=kFhdPitch*1080u;
static_assert(kNativeBytes==0x00e10000u && !(kNativeBytes&0x3fffu));
static_assert(kFhdBytes==0x007e9000u && kFhdBytes<kNativeBytes);
static uint32_t gNativeState=0, gNativeAddress=0, gNativeTries=0;
static int gNativeError=0,gFullError=0;
static IOBufferMemoryDescriptor *gNativeMem=nullptr;
static uint8_t *gNativeCpu=nullptr;
static unsigned nativeCapacity() {
    const uint32_t state=__atomic_load_n(&gNativeState,__ATOMIC_ACQUIRE);
    return state==2u?kNativeBytes:(state==3u?kFhdBytes:0u);
}
static bool nativeReady() { return nativeCapacity()==kNativeBytes; }
static int nativeTrySlot(unsigned need) {
    const IOOptionBits opts=IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryMapperNone)|
        IOOptionBits(kIOMemoryHostPhysicallyContiguous)|IOOptionBits(kIOMapWriteCombineCache);
    const unsigned rounded=(need+0x3fffu)&~0x3fffu;
    auto *buf=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,opts,rounded,0xffffc000ULL);
    IOByteCount bytes=0;
    uint64_t pa=buf?buf->getPhysicalSegment(0,&bytes,kIOMemoryMapperNone):0;
    auto *cpu=buf?static_cast<uint8_t *>(buf->getBytesNoCopy()):nullptr;
    // Mapping constraints apply to the physical segment. The compositor
    // accesses its CPU alias only through naturally aligned 32/64-bit words.
    if (!cpu || (uintptr_t(cpu)&7u) || bytes<need || !pa || (pa&0x3fffu) ||
        pa>0x100000000ULL-rounded || (pa<0xc8600000ULL && pa+rounded>0xc6200000ULL)) {
        const int rc=!buf ? ENOMEM : EINVAL;
        OSSafeReleaseNULL(buf);
        return rc;
    }
    gNativeMem=buf;gNativeCpu=cpu;gNativeAddress=uint32_t(pa);
    return 0;
}
static int nativeAllocate(bool compact=false) {
    const unsigned cap=nativeCapacity();
    if (cap) return (cap==kNativeBytes || compact) ? 0 : EBUSY;
    uint32_t state=0;
    if (!__atomic_compare_exchange_n(&gNativeState,&state,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return EBUSY;
    __atomic_add_fetch(&gNativeTries,1u,__ATOMIC_RELAXED);
    int rc=nativeTrySlot(kNativeBytes);
    __atomic_store_n(&gFullError,rc,__ATOMIC_RELAXED);
    uint32_t ready=2u;
    if (rc && compact) {ready=3u;rc=nativeTrySlot(kFhdBytes);}
    __atomic_store_n(&gNativeError,rc,__ATOMIC_RELAXED);
    __atomic_store_n(&gNativeState,rc?0u:ready,__ATOMIC_RELEASE);
    return rc;
}
// R38 step 2: one small buffer forced below 3 GiB to test whether CB126's
// stage-2 mapping is limited to a physical address range.
static void dpPublish(const char *data);
static constexpr unsigned kLowBytes=0x10000u;
static uint32_t gLowState=0,gLowAddress=0;
static IOBufferMemoryDescriptor *gLowMem=nullptr;
static uint8_t *gLowCpu=nullptr;
static bool lowReady() {
    return __atomic_load_n(&gLowState,__ATOMIC_ACQUIRE)==2u;
}
static int nativeAllocateLow() {
    if (lowReady()) return 0;
    uint32_t state=0;
    if (!__atomic_compare_exchange_n(&gLowState,&state,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return EBUSY;
    const IOOptionBits opts=IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryMapperNone)|
        IOOptionBits(kIOMemoryHostPhysicallyContiguous)|IOOptionBits(kIOMapWriteCombineCache);
    auto *buf=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,opts,kLowBytes,0x00000000bffff000ULL);
    IOByteCount bytes=0;
    uint64_t pa=buf?buf->getPhysicalSegment(0,&bytes,kIOMemoryMapperNone):0;
    auto *cpu=buf?static_cast<uint8_t *>(buf->getBytesNoCopy()):nullptr;
    if (!cpu || bytes<kLowBytes || !pa || (pa&0x3fffu) || pa>=0xc0000000ULL ||
        pa>0xc0000000ULL-kLowBytes || (pa<0xc8600000ULL && pa+kLowBytes>0xc6200000ULL)) {
        const bool failed=!buf;
        OSSafeReleaseNULL(buf);
        __atomic_store_n(&gLowState,0u,__ATOMIC_RELEASE);
        return failed ? ENOMEM : EINVAL;
    }
    gLowMem=buf;gLowCpu=cpu;gLowAddress=uint32_t(pa);
    __atomic_store_n(&gLowState,2u,__ATOMIC_RELEASE);
    return 0;
}
static void publishLowAlloc() {
    char text[192];
    snprintf(text,sizeof(text),"low_alloc=ok:1 pa:0x%x bytes:0x%x state:%u\n",
             gLowAddress,kLowBytes,__atomic_load_n(&gLowState,__ATOMIC_ACQUIRE));
    dpPublish(text);
}
static unsigned dpMode(unsigned r) {
    const auto token=__atomic_load_n(&gDpCommand,__ATOMIC_ACQUIRE);
    return r && (token&~kDpRouteMask)==(r&~kDpRouteMask) ? token&0x1fu : 0u;
}
static void dpPhase(unsigned id, const char *name) {
    __atomic_store_n(&gDpPhase,id,__ATOMIC_RELEASE);
    IOLog("GK3DP-R5 phase=%u %s\n",id,name);
}
static uint32_t gDpParks=0,gDpResumes=0,gDpSwitchErrors=0;
static uint32_t gDpThreadStarted = 0;
static GaokunDp::GkDpEcState gDpPendingEc{};
static char gDpReportScratch[4096] = {};
static uint32_t gDpIrq = 0;
static uint32_t gDpPendingRoute = 0;
static constexpr uint32_t kDpWholePortOwner = 4u; // ExternalPortOwner::Dp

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
static void publishNativeAlloc() {
    char text[192];
    snprintf(text, sizeof(text),
             "native_alloc=ok:1 pa:0x%x bytes:0x%x state:%u\n",
             gNativeAddress, kNativeBytes, __atomic_load_n(&gNativeState, __ATOMIC_ACQUIRE));
    dpPublish(text);
}
static unsigned dpUsbStorageMode() {
    unsigned mode=0;
    PE_parse_boot_argn("gaokun-usb-store",&mode,sizeof(mode));
    return mode;
}
static bool dpUsbBusy() {
    const auto lane = __atomic_load_n(&gDpPorts[dpIndexNow()].lane, __ATOMIC_ACQUIRE);
    return lane != kLaneIdle && lane != kLaneVideo;
}
static bool dpUsbCommitted(unsigned index=0u) {
    return __atomic_load_n(&gDpPorts[index].lane, __ATOMIC_ACQUIRE) == kLaneUsb;
}
static bool dpTakeLane(uint32_t owner, unsigned index) {
    uint32_t free = kLaneIdle;
    return __atomic_compare_exchange_n(&gDpPorts[index].lane,&free,owner,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
static bool dpBeginUsb(unsigned index=0u) {
    if (__atomic_load_n(&gDpPorts[index].parked,__ATOMIC_ACQUIRE)) return false;
    const auto r = __atomic_load_n(&gDpPorts[index].wire,__ATOMIC_ACQUIRE);
    // A known DP-only connection at boot uses the USB2 fallback.
    if (((r >> 2) & 3u) == 2u && (r & 0x100u) && (r & 3u) < 2u) return false;
    return dpTakeLane(kLaneUsbPreparing,index);
}
static void dpEndUsbPrepare(int rc, unsigned index=0u) {
    uint32_t expected = kLaneUsbPreparing;
    const uint32_t next = rc == 0 ? kLaneUsb : rc == -12 ? kLaneFault : kLaneIdle;
    __atomic_compare_exchange_n(&gDpPorts[index].lane,&expected,next,false,
                                 __ATOMIC_RELEASE,__ATOMIC_RELAXED);
}
static void dpSchedule();
// Called by the existing C0 watcher every 250ms. One physical change gets
// one transition attempt. IRQ-only repeats never reset the PHY.
static bool dpRouteMatches(unsigned route) {
    const unsigned index=dpIndex(route);
    return __atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE)==route &&
           gaokun_ext_usb_owner(index)==kGaokunExtUsbCover;
}
static bool dpWatchUsb(void *ctx, bool (*idle)(void *),
                       int (*change)(void *,bool,unsigned,unsigned), unsigned &attempted,
                       unsigned index=0u) {
    if (index>=2u) return false;
    if (!__atomic_load_n(&gDpSwitchEnabled,__ATOMIC_ACQUIRE)) return dpUsbCommitted(index);
    auto &candidate=gDpPorts[index].candidate;
    auto &tried=gDpPorts[index].tried;
    const uint32_t r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    if (dpIndex(r)!=index) { candidate=0; return dpUsbCommitted(index); }
    const bool parked=__atomic_load_n(&gDpPorts[index].parked,__ATOMIC_ACQUIRE)!=0;
    const unsigned mux=(r>>2)&3u, cc=r&3u;
    const bool park=dpMode(r) && mux==2u && (r&0x100u) && cc<2u && !parked;
    // Restore immediately on a confirmed unplug, before USB2 enumeration
    // starts. For a fast swap use the freshly reported USB polarity.
    const bool unplug=mux==0u && !(r&0x100u);
    const bool resume=parked && (unplug || (mux==1u && cc<2u));
    if (!park && !resume) { candidate=0; return dpUsbCommitted(index); }
    if (gaokun_ext_usb_owner(index)!=kGaokunExtUsbCover ||
        __atomic_load_n(&gDpPorts[index].lane,__ATOMIC_ACQUIRE)!=(park?kLaneUsb:kLaneIdle) ||
        tried==r || !idle(ctx)) { candidate=0; return false; }
    if (candidate!=r) { candidate=r; return false; }
    candidate=0;
    uint32_t old=park?kLaneUsb:kLaneIdle;
    if (!__atomic_compare_exchange_n(&gDpPorts[index].lane,&old,kLaneUsbPreparing,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
    if (__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE)!=r ||
        gaokun_ext_usb_owner(index)!=kGaokunExtUsbCover || !idle(ctx)) {
        __atomic_store_n(&gDpPorts[index].lane,old,__ATOMIC_RELEASE);
        return false;
    }
    const unsigned state=unplug?0u:1u|(cc<<1);
    if (park && !dpMode(r)) {
        __atomic_store_n(&gDpPorts[index].lane,old,__ATOMIC_RELEASE);
        return false;
    }
    dpPhase(park?2:11,park?"park-ss":"resume-ss");
    const int rc=change(ctx,park,state,r);
    tried=r;
    if (rc) __atomic_add_fetch(&gDpSwitchErrors,1u,__ATOMIC_RELAXED);
    if (!rc) {
        __atomic_add_fetch(park?&gDpParks:&gDpResumes,1u,__ATOMIC_RELAXED);
        attempted=park ? 0u : state;
        __atomic_store_n(&gDpPorts[index].parked,park?1u:0u,__ATOMIC_RELEASE);
    }
    const uint32_t next=rc<0?kLaneFault:rc>0?old:park?kLaneIdle:kLaneUsb;
    __atomic_store_n(&gDpPorts[index].lane,next,__ATOMIC_RELEASE);
    IOLog("GK3DP-switch route=%u park=%u rc=%d lane=%u\n",r,unsigned(park),rc,next);
    if (next==kLaneIdle) dpSchedule();
    return false;
}
static void dpFinishThread(uint32_t route, bool completed) {
    if (completed) __atomic_store_n(&gDpCompleted,route,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpThreadStarted,0u,__ATOMIC_RELEASE);
    if (__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE) != route) dpSchedule();
}
static uint32_t dpRoute(const GaokunDp::GkDpEcState &ec, unsigned port) {
    return unsigned(ec.cc) | (unsigned(ec.mux) << 2) | (unsigned(ec.pin) << 4) | (unsigned(ec.hpd) << 8) | 0x200u | (port ? kDpPortBit : 0u);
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
        const uint32_t next = ((old & ~kDpRouteMask) + kDpRouteMask + 1u) | route;
        if (__atomic_compare_exchange_n(&gDpLatest, &old, next, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const uint32_t oldCfg = old & 0xffu;
            const uint32_t newCfg = route & 0xffu;
            const unsigned newMux = (route >> 2) & 3u;
            if (oldCfg != newCfg || ((old^route)&kDpPortBit) || newMux != 2u) {
                __atomic_add_fetch(&gDpEdgeSeq, 1u, __ATOMIC_RELEASE);
            }
            return next;
        }
    }
    return old;
}
static bool dpStillConnected(const GaokunDp::GkDpEcState &ec) {
    return dpMode(gDpPendingRoute) && !dpUsbBusy() && ec.mux == 2u &&
        (gDpPendingRoute & kDpRouteMask) == dpRoute(ec,dpIndex(gDpPendingRoute)) &&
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


struct DpMdssSmmuInfo {
    bool ok = false;
    bool bypass = false;
    uint32_t hit = 0, bp = 0, tr = 0, ft = 0;
    uint32_t s2fsr=~0u;
    bool trialRoute() const {
        // Only a route/fault check. This does not prove an identity mapping.
        return ok && hit==15u && tr==15u && !bp && !ft && cb==4u && cbar==0x37e03u &&
               !s1m && !tt0 && s2==126u && s2m && !((fsr|s2fsr)&0xc00001feu);
    }
    bool stage1Route() const {
        // CB4 identity Stage-1 + S2 bypass (gCb4S1Mem wired in mode16).
        return ok && hit==15u && tr==15u && !bp && !ft && cb==4u &&
               cbar==0x1f300u && s1m && tt0 && !(fsr&0xc00001feu);
    }
    uint32_t cb = 0xffu, cbar = 0, s1m = 0, tt0 = 0, s2 = 0xffu, s2m = 0, fsr = 0;
};

static DpMdssSmmuInfo dpProbeMdssSmmuRo() {
    DpMdssSmmuInfo info{};
    auto *grMem = IODeviceMemory::withRange(0x15000000u, 0x2000u);
    IOMemoryMap *grMap = grMem ? grMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (grMem) grMem->release();
    if (!grMap || !grMap->getVirtualAddress() || grMap->getLength() < 0x2000u) {
        OSSafeReleaseNULL(grMap);
        return info;
    }
    auto rd = [&](uintptr_t base, uint32_t off) -> uint32_t {
        uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    };
    const uintptr_t gr = grMap->getVirtualAddress();
    static constexpr uint32_t kSids[4] = {0x1000u, 0x1002u, 0x1400u, 0x1402u};
    for (uint32_t g = 0; g < 212u; ++g) {
        const uint32_t smr = rd(gr, 0x800u + 4u * g);
        if (!(smr >> 31)) continue;
        const uint32_t id = smr & 0x7fffu;
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        for (uint32_t i = 0; i < 4u; ++i) {
            if ((kSids[i] & ~mask) != (id & ~mask)) continue;
            info.hit |= (1u << i);
            const uint32_t s2cr = rd(gr, 0xc00u + 4u * g);
            const uint32_t typ = (s2cr >> 16) & 3u;
            if (typ == 0u) {
                info.tr |= (1u << i);
                if (info.cb == 0xffu) info.cb = s2cr & 0xffu;
            } else if (typ == 1u) {
                info.bp |= (1u << i);
            } else {
                info.ft |= (1u << i);
            }
        }
    }
    if (info.cb < 127u && info.cb != 15u) {
        info.cbar = rd(gr, 0x1000u + 4u * info.cb);
        auto *cbMem = IODeviceMemory::withRange(0x15080000u + info.cb * 0x1000u, 0x100u);
        IOMemoryMap *cbMap = cbMem ? cbMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (cbMem) cbMem->release();
        if (cbMap && cbMap->getVirtualAddress() && cbMap->getLength() >= 0x100u) {
            const uintptr_t cb = cbMap->getVirtualAddress();
            const uint32_t sctlr = rd(cb, 0x00u);
            const uint32_t tt0lo = rd(cb, 0x20u);
            const uint32_t tt0hi = rd(cb, 0x24u);
            info.s1m = sctlr & 1u;
            info.tt0 = (tt0lo | tt0hi) ? 1u : 0u;
            info.fsr = rd(cb, 0x58u);
        }
        OSSafeReleaseNULL(cbMap);
        const uint32_t cbarType = (info.cbar >> 16) & 3u;
        if (cbarType == 3u) {
            info.s2 = (info.cbar >> 8) & 0xffu;
            if (info.s2 < 127u && info.s2 != 15u) {
                auto *s2Mem = IODeviceMemory::withRange(0x15080000u + info.s2 * 0x1000u, 0x100u);
                IOMemoryMap *s2Map = s2Mem ? s2Mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
                if (s2Mem) s2Mem->release();
                if (s2Map && s2Map->getVirtualAddress() && s2Map->getLength() >= 0x100u) {
                    info.s2m = rd(s2Map->getVirtualAddress(), 0x00u) & 1u;
                    info.s2fsr = rd(s2Map->getVirtualAddress(), 0x58u);
                }
                OSSafeReleaseNULL(s2Map);
            }
        }
    }
    OSSafeReleaseNULL(grMap);
    info.ok = true;
    // CB126 may have stage two enabled. Never infer identity from a bank number.
    info.bypass = info.hit == 0xfu && info.bp == 0xfu && !info.tr && !info.ft;
    return info;
}

// R38 step 2: strictly read-only CB4/CB6/CB126 and SMR/S2CR comparison.
// No SMMU register is written here.
static void dpProbeSmmuCompare() {
    char buf[2048]; uint32_t pos=0; buf[0]=0;
    auto *grMem=IODeviceMemory::withRange(0x15000000u,0x2000u);
    IOMemoryMap *grMap=grMem?grMem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if (grMem) grMem->release();
    if (!grMap || !grMap->getVirtualAddress() || grMap->getLength()<0x2000u) {
        OSSafeReleaseNULL(grMap);
        dpPublish("smmu_cmp=map_failed\n");
        return;
    }
    const uintptr_t gr=static_cast<uintptr_t>(grMap->getVirtualAddress());
    auto r32=[&](uint32_t off,uint32_t &v)->bool {
        if (off+4u>0x2000u) return false;
        v=*reinterpret_cast<volatile uint32_t *>(gr+off);
        __asm__ volatile("dsb ld" ::: "memory");
        return true;
    };
    uint32_t cr0=0,id0=0,id1=0,id2=0,gfsr=0;
    r32(0,cr0); r32(0x20,id0); r32(0x24,id1); r32(0x28,id2); r32(0x48,gfsr);
    appendFmt(buf,sizeof(buf),pos,"smmu_cmp gr0:%x/%x/%x/%x gfsr:%x\n",
              cr0,id0,id1,id2,gfsr);
    auto bankRead=[&](uint32_t cb,uint32_t off,uint32_t &v)->bool {
        auto *mem=IODeviceMemory::withRange(0x15080000u+cb*0x1000u,0x1000u);
        IOMemoryMap *m=mem?mem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if (mem) mem->release();
        if (!m || !m->getVirtualAddress() || m->getLength()<off+4u) {
            OSSafeReleaseNULL(m);
            return false;
        }
        v=*reinterpret_cast<volatile uint32_t *>(
            static_cast<uintptr_t>(m->getVirtualAddress())+off);
        __asm__ volatile("dsb ld" ::: "memory");
        OSSafeReleaseNULL(m);
        return true;
    };
    auto dumpCtx=[&](const char *name,uint32_t cb) {
        uint32_t cbar=0,cba2r=0,sctlr=0,fsr=0,fmt=0;
        const bool okc=r32(0x1000u+4u*cb,cbar) && r32(0x1800u+4u*cb,cba2r);
        const bool okb=bankRead(cb,0,sctlr) && bankRead(cb,0x58u,fsr) &&
                       bankRead(cb,0x800u,fmt);
        appendFmt(buf,sizeof(buf),pos,
                  "%s cb=%u ok:%u/%u cbar:%x cba2r:%x sctlr:%x fsr:%x fmt:%x type:%u next:%u tag:%u\n",
                  name,cb,unsigned(okc),unsigned(okb),cbar,cba2r,sctlr,fsr,fmt,
                  (cbar>>16)&3u,(cbar>>8)&255u,cbar&255u);
    };
    dumpCtx("ctx4",4); dumpCtx("ctx6",6); dumpCtx("ctx126",126);
    static const uint32_t sids[]={0x1000u,0x1002u,0x1400u,0x1402u,0x800u};
    const uint32_t groups=id0&0xffu;
    for (uint32_t si=0;si<sizeof(sids)/sizeof(sids[0]);++si) {
        const uint32_t sid=sids[si];
        for (uint32_t g=0;g<groups && g<212u;++g) {
            uint32_t smr=0,s2cr=0;
            if (!r32(0x800u+4u*g,smr) || !(smr>>31)) continue;
            const uint32_t mask=(smr>>16)&0x7fffu, id=smr&0x7fffu;
            if ((sid&~mask)!=(id&~mask)) continue;
            r32(0xc00u+4u*g,s2cr);
            appendFmt(buf,sizeof(buf),pos,
                      "sid=%x slot=%u smr=%x s2cr=%x type=%u cb=%u\n",
                      sid,g,smr,s2cr,(s2cr>>16)&3u,s2cr&255u);
        }
    }
    OSSafeReleaseNULL(grMap);
    dpPublish(buf);
}

// R38 step 2: install a Stage-1 identity map for the MDSS context bank CB4
// (same construction as the proven USB CB100 workaround), so CB4 can reach
// system memory without relying on CB126's Stage-2.  All 64 GiB are mapped
// as 1 GiB Normal-WB identity blocks, which includes the whole internal and
// external carveout [0xc6200000, 0xc8600000).  All writes are to CB4/GR1;
// no internal DSI (CTL0/VIG0/VIG1/LM0/LM1) register is touched.
static IOBufferMemoryDescriptor *gCb4S1Mem=nullptr;
static int cb4ArmStage1() {
    char buf[512]; uint32_t pos=0; buf[0]=0;
    auto *grMem=IODeviceMemory::withRange(0x15000000u,0x2000u);
    IOMemoryMap *grMap=grMem?grMem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if (grMem) grMem->release();
    auto *bkMem=IODeviceMemory::withRange(0x15084000u,0x1000u);
    IOMemoryMap *bkMap=bkMem?bkMem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
    if (bkMem) bkMem->release();
    if (!grMap || !bkMap || !grMap->getVirtualAddress() || !bkMap->getVirtualAddress() ||
        grMap->getLength()<0x2000u || bkMap->getLength()<0x1000u) {
        OSSafeReleaseNULL(grMap); OSSafeReleaseNULL(bkMap);
        dpPublish("cb4_s1=map_failed\n");
        return EINVAL;
    }
    const uintptr_t gr=static_cast<uintptr_t>(grMap->getVirtualAddress());
    const uintptr_t bk=static_cast<uintptr_t>(bkMap->getVirtualAddress());
    auto rr=[&](uintptr_t base,uint32_t off)->uint32_t {
        uint32_t v=*reinterpret_cast<volatile uint32_t *>(base+off);
        __asm__ volatile("dsb sy" ::: "memory");
        return v;
    };
    auto ww=[&](uintptr_t base,uint32_t off,uint32_t v) {
        *reinterpret_cast<volatile uint32_t *>(base+off)=v;
        __asm__ volatile("dsb sy" ::: "memory");
    };
    const uint32_t oldCbar=rr(gr,0x1000u+4u*4u);
    const uint32_t oldCba2r=rr(gr,0x1800u+4u*4u);
    const uint32_t oldSctlr=rr(bk,0);
    const uint32_t oldFsr=rr(bk,0x58u);
    const uint32_t gfsr=rr(gr,0x48u);
    if (((oldCbar>>16)&3u)!=3u || oldCbar!=0x37e03u || oldCba2r!=1u ||
        (oldSctlr&1u) || gfsr || (oldFsr&0xc00001feu)) {
        appendFmt(buf,sizeof(buf),pos,
                  "cb4_s1=abort old:%x/%x/%x fsr:%x gfsr:%x\n",
                  oldCbar,oldCba2r,oldSctlr,oldFsr,gfsr);
        OSSafeReleaseNULL(grMap); OSSafeReleaseNULL(bkMap);
        dpPublish(buf);
        return EINVAL;
    }
    const IOOptionBits opts=IOOptionBits(kIODirectionInOut)|
        IOOptionBits(kIOMemoryPhysicallyContiguous);
    auto *mem=IOBufferMemoryDescriptor::withOptions(opts,4096u,4096u);
    const bool prep=mem && mem->prepare()==kIOReturnSuccess;
    const uint64_t pa=prep?mem->getPhysicalSegment(0,nullptr,kIOMemoryMapperNone):0ULL;
    void *cpu=prep?mem->getBytesNoCopy():nullptr;
    if (!mem || !prep || !pa || (pa&4095u) || pa>=(1ULL<<36) || !cpu) {
        if (mem && prep) mem->complete();
        OSSafeReleaseNULL(mem);
        OSSafeReleaseNULL(grMap); OSSafeReleaseNULL(bkMap);
        appendFmt(buf,sizeof(buf),pos,"cb4_s1=alloc_fail pa:%x%08x\n",
                  uint32_t(pa>>32),uint32_t(pa));
        dpPublish(buf);
        return ENOMEM;
    }
    auto *l1=static_cast<uint64_t *>(cpu);
    for (unsigned i=0;i<512u;++i) l1[i]=0;
    for (uint64_t i=0;i<64u;++i)
        l1[i]=(i<<30)|(1ULL<<10)|(3ULL<<8)|(1ULL<<6)|1ULL;
    for (uintptr_t at=reinterpret_cast<uintptr_t>(l1);
         at<reinterpret_cast<uintptr_t>(l1)+4096u;at+=64u) {
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t id2=rr(gr,0x28u);
    const uint32_t oas=(id2>>4)&0xfu;
    ww(bk,0,0u);
    ww(gr,0x1800u+4u*4u,1u);
    ww(gr,0x1000u+4u*4u,0x1f300u);
    ww(bk,0x10u,(7u<<15)|oas);
    ww(bk,0x30u,28u|(1u<<8)|(1u<<10)|(3u<<12)|(1u<<23));
    ww(bk,0x20u,uint32_t(pa));
    ww(bk,0x24u,uint32_t(pa>>32));
    ww(bk,0x28u,0u); ww(bk,0x2cu,0u);
    ww(bk,0x38u,0xffu); ww(bk,0x3cu,0u);
    ww(bk,0x610u,0u); ww(bk,0x7f0u,0u);
    for (unsigned t=0;t<1000u && (rr(bk,0x7f4u)&1u);++t) IODelay(10);
    ww(bk,0x58u,0xffffffffu);
    ww(bk,0,0x1027u);
    const uint32_t rbCbar=rr(gr,0x1000u+4u*4u);
    const uint32_t rbCba2r=rr(gr,0x1800u+4u*4u);
    const uint32_t rbSctlr=rr(bk,0);
    const uint32_t rbFsr=rr(bk,0x58u);
    const uint32_t rbGfsr=rr(gr,0x48u);
    appendFmt(buf,sizeof(buf),pos,
              "cb4_s1=arm:%u tbl:0x%x%08x old:%x/%x/%x new:%x/%x/%x fsr:%x gfsr:%x\n",
              unsigned((rbSctlr&1u) && !(rbFsr&0xc00001feu) && !rbGfsr),
              uint32_t(pa>>32),uint32_t(pa),oldCbar,oldCba2r,oldSctlr,
              rbCbar,rbCba2r,rbSctlr,rbFsr,rbGfsr);
    if (!(rbSctlr&1u) || (rbFsr&0xc00001feu) || rbGfsr) {
        ww(bk,0,0u);
        ww(gr,0x1000u+4u*4u,oldCbar);
        ww(gr,0x1800u+4u*4u,oldCba2r);
        mem->complete(); OSSafeReleaseNULL(mem);
        OSSafeReleaseNULL(grMap); OSSafeReleaseNULL(bkMap);
        dpPublish(buf);
        return EINVAL;
    }
    gCb4S1Mem=mem;
    OSSafeReleaseNULL(grMap); OSSafeReleaseNULL(bkMap);
    IOLog("GK3DP-R38: cb4_s1 armed table_pa=0x%llx\n",(unsigned long long)pa);
    dpPublish(buf);
    return 0;
}

static void dpProbeThread(void *, wait_result_t) {
    const unsigned index=dpIndex(gDpPendingRoute);
    const auto &port=*GaokunDp::dpPortMap(uint8_t(index));
    thread_set_thread_name(current_thread(), "gaokun-dp-probe");
    // Keep the boot settle window, debounce later cable edges more briefly.
    const bool early=gDpPendingRoute==__atomic_load_n(&gDpBootRoute,__ATOMIC_ACQUIRE);
    IOSleep(early || __atomic_load_n(&gDpCompleted,__ATOMIC_ACQUIRE) ? 250 : 1500);

    const unsigned modeBg=dpMode(gDpPendingRoute);
    GaokunDp::DpProbeRequest req{};
        req.bootArgValue = (modeBg >= 1u && modeBg <= 17u) ? 1u : 0u;
    req.ec = gDpPendingEc;
    req.usb3Owned = dpUsbBusy();
    if (!dpStillConnected(req.ec) || !req.bootArgValue) {
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    // Keep M1 configured when running M2A (2) or M2B (3); rollback in M1 (1).
    req.keepConfigured = (modeBg >= 2u);

    if (!dpTakeLane(kLaneVideo,dpIndex(gDpPendingRoute))) {
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    // Both early EC profiles precede Cover's one-shot USB2 publication.
    // As in c6737d0, keep C0 claimable by Cover on internal-only boots.
    // dpTakeLane above still excludes SS. GaokunNvme may start a standalone
    // store for fallback (1) or external root (2), so keep the full interlock
    // whenever storage is enabled or the boot profile is not an early one.
    unsigned boot=0;
    PE_parse_boot_argn(GaokunDp::kDpProbeBootArg,&boot,sizeof(boot));
    const bool laneOnly = (boot==3u || boot==4u) && !dpUsbStorageMode();
    const bool wholePort = !laneOnly && gaokun_ext_usb_try_claim(index,kDpWholePortOwner);
    const auto owner = gaokun_ext_usb_owner(index);
    if (!wholePort && owner!=kGaokunExtUsbCover && !(laneOnly && owner==0u)) {
        dpPublish("status=external_port_busy\n");
        __atomic_store_n(&gDpPorts[index].lane, kLaneIdle, __ATOMIC_RELEASE);
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    auto dropLane = [&](bool safe) {
        if (wholePort && safe) safe = gaokun_ext_usb_release(index,kDpWholePortOwner);
        __atomic_store_n(&gDpPorts[index].lane, safe ? kLaneIdle : kLaneFault, __ATOMIC_RELEASE);
    };
    bool clean = true, retryDesktop = false;
    static GaokunDp::DpProbeResult res{};
    res = GaokunDp::DpProbeResult{};
    res.ec = req.ec;
    KernelDpBus kbus{};
    kbus.port=&port;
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
        // Only display scanout diagnostics require DPU access, after a successful preflight.
        if (modeBg >= 3u && res.status == GaokunDp::DpProbeStatus::Ok && dpStillConnected(req.ec)) {
            if (modeBg>=7u) {
                const DpMdssSmmuInfo mdssSmmu = dpProbeMdssSmmuRo();
                appendFmt(reportBuf, reportCap, pos,
                          "mdss_smmu=ok:%u bypass:%u hit:0x%x bp:0x%x tr:0x%x ft:0x%x cb:%u cbar:0x%x s1m:%u tt0:%u s2:%u s2m:%u fsr:0x%x\n",
                          unsigned(mdssSmmu.ok), unsigned(mdssSmmu.bypass), mdssSmmu.hit, mdssSmmu.bp,
                          mdssSmmu.tr, mdssSmmu.ft, mdssSmmu.cb, mdssSmmu.cbar, mdssSmmu.s1m,
                          mdssSmmu.tt0, mdssSmmu.s2, mdssSmmu.s2m, mdssSmmu.fsr);

            }
            GaokunDp::DpDpuDsiGuard dg{};
            const bool dgOk = GaokunDp::dpCaptureDsiGuard(bus, dg);
            const uint32_t ctl1Act = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl1Base + GaokunDp::kCtlIntfActive);
            const uint32_t ctl2Act = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl2Base + GaokunDp::kCtlIntfActive);
            const uint32_t ctl2Fetch = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl2Base + GaokunDp::kCtlFetchPipeActive);
            const uint32_t intf0En = bus.read32(bus.ctx, port.dpuIntfBase + GaokunDp::kIntfTimingEngineEn);
            const uint32_t intf0Mux = bus.read32(bus.ctx, port.dpuIntfBase + 0x25cu);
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
                // the cable stays in DP mux==2 with unchanged CC/pin; exit immediately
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
                    if (curMux != 2u || curCc != req.ec.cc || curPin != req.ec.pin) break;
                    if (curHpd == 0u) {
                        if (++hpdLowTicks >= 6u) break;
                    } else {
                        hpdLowTicks = 0u;
                    }
                    IOSleep(250);
                }
            };
            auto runVideo = [&]() -> bool {
                if (modeBg==9u || modeBg==10u) {
                    auto path=dpProbeMdssSmmuRo();
                    if (modeBg==10u) {
                        // A failed allocation must not modify the display route.
                        if (!nativeCapacity()) {
                            const int allocRc=nativeAllocate(true);
                            appendFmt(reportBuf,reportCap,pos,"slot_retry=%d fb_cap=%u\n",allocRc,nativeCapacity());
                            if (allocRc && !nativeCapacity()) return false;
                        }
                        if (!gCb4S1Mem && path.trialRoute()) (void)cb4ArmStage1();
                        path=dpProbeMdssSmmuRo();
                    }
                    appendFmt(reportBuf,reportCap,pos,"native_route=%u s1=%u fsr=%x/%x\n",
                              unsigned(path.trialRoute()),unsigned(path.stage1Route()),path.fsr,path.s2fsr);
                    if (modeBg==10u && (!nativeCapacity() || !path.stage1Route())) return false;
                }
                if (early && modeBg==8u) {
                    const auto &id=res.edid.info;
                    if (!id.valid || !dpStillConnected(req.ec)) {
                        appendFmt(reportBuf,reportCap,pos,"m2_abort=boot_sink_changed\n");
                        return false;
                    }
                }
                if (!dpStillConnected(req.ec)) return false;
                const bool reverse = (res.ec.cc == 1u);
                // Match Linux qmp_combo_com_init PCS power-down bit (8-bit masked).
                const uint32_t pcsPd = bus.read32(bus.ctx, port.qmpBase + 0x1440u);
                if (pcsPd == GaokunDp::kMmioReadInvalid) return false;
                savedPcs = pcsPd;
                pcsChanged = (pcsPd & 1u) == 0;
                if (pcsChanged) {
                    bus.write32(bus.ctx, port.qmpBase + 0x1440u, pcsPd | 1u);
                }

                GaokunDp::DpAux aux(bus);
                const auto auxReinit = aux.init();
                if (auxReinit != GaokunDp::DpAuxStatus::Ok || !dpStillConnected(req.ec)) {
                    appendFmt(reportBuf, reportCap, pos, "m2_abort=aux:%s\n", GaokunDp::dpAuxStatusName(auxReinit));
                    return false;
                }

                GaokunDp::DpLinkHardware hw(bus, port, reverse);
                hw.markPrepared(); // M1 already did DP reset + QMP COM/AUX init!

                GaokunDp::DpLinkConfig lcfg{};
                lcfg.clearPatternOnSuccess = true;
                // 4 x RBR delivers 5.184 Gbit/s, sufficient for the 1080p60 TPG.
                // Keep this diagnostic at one rate rather than reprogramming a live PLL.
                if (res.dpcd.maxLaneCount < 4u) {
                    appendFmt(reportBuf,reportCap,pos,"m2_abort=rbr_needs_four_lanes\n");
                    return false;
                }
                lcfg.desiredRateKbps = GaokunDp::kDpRateRbrKbps;
                GaokunDp::DpDisplayMode tpgMode = GaokunDp::dpMode1080p60();
#if defined(GK3_DP_QHD_TPG) && GK3_DP_QHD_TPG
                // Diagnostic only. Never change boot auto-arm, M3A, M3B or the scanout range.
                if (modeBg == 2u || modeBg >= 5u) {
                    if ((modeBg!=10u || nativeReady()) &&
                        res.dpcd.maxLinkRateKbps >= GaokunDp::kDpRateHbrKbps &&
                        GaokunDp::dpQhdTrialMode(res.edid,tpgMode) &&
                        (modeBg!=10u || GaokunDp::dpModeFitsLink(tpgMode,GaokunDp::kDpRateHbrKbps,4,24))) {
                        lcfg.desiredRateKbps = GaokunDp::kDpRateHbrKbps;
                    } else if (modeBg==10u && GaokunDp::dpFindFhd60(res.edid,tpgMode)) {
                        // A pure FHD sink can also use the native WC allocation.
                        lcfg.desiredRateKbps=GaokunDp::kDpRateRbrKbps;
                    } else if (modeBg!=2u) {
                        appendFmt(reportBuf,reportCap,pos,"m2_abort=qhd_caps_or_edid\n");
                        return false;
                    }
                }
#endif
                lcfg.desiredLanes = 4;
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

                if (lerr != GaokunDp::DpLinkError::Ok || !dpStillConnected(req.ec)) {
                    appendFmt(reportBuf, reportCap, pos, "m2_abort=link:%s\n", GaokunDp::dpLinkErrorName(lerr));
                    appendFmt(reportBuf,reportCap,pos,"train_fail=ctrl:%u aux:%u code:%d retries:%u cr:%u eq:%u\n",
                              lres.patternCtrlFailures,lres.patternAuxFailures,int(lres.patternAuxError),
                              lres.patternRetries,lres.crAttempts,lres.eqAttempts);
                    if (lerr == GaokunDp::DpLinkError::Ok && !dpUsbBusy()) hw.resetLink();
                    return false;
                }
                const uint32_t mlReady = bus.read32(bus.ctx, port.dpLinkBase + GaokunDp::kDpLinkMainlinkReady);
                const uint32_t qmpStatus = bus.read32(bus.ctx, port.qmpBase + GaokunDp::kQmpDpPhyOff + GaokunDp::kQmpDpPhyStatus);
                const uint32_t linkCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + port.dispccLinkCbcr);
                const uint32_t linkIntfCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + port.dispccLinkIntfCbcr);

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


                if (!dpStillConnected(req.ec)) { hw.resetLink(); return false; }
                if (lerr == GaokunDp::DpLinkError::Ok && modeBg == 2u) {
                    // M2A: DP0 P0 built-in checkerboard TPG (zero DPU writes!).
                    // CRITICAL: Enable DISPCC PIXEL0 clock BEFORE any DP0_P0 (0x0ae91000)
                    // MMIO access, and disable TPG BEFORE stopping PIXEL0 clock!
                    const auto &mode = tpgMode;
                    if (!GaokunDp::dpModeFitsLink(mode,lres.trainedRateKbps,lres.trainedLanes,24u)) {
                        appendFmt(reportBuf,reportCap,pos,"m2_abort=insufficient_payload\n");
                        hw.resetLink();
                        return false;
                    }
                    appendFmt(reportBuf,reportCap,pos,"tpg_mode=%ux%u pclk_khz=%u\n",
                              unsigned(mode.width),unsigned(mode.height),mode.pixelClockKHz);
                    GaokunDp::DpStream stream(bus, port, hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    dpPhase(8,"pixclk-enter");
                    const bool pixOk = stream.startPixelClock(mode, lres.trainedRateKbps, &sres);

                    GaokunDp::DpControllerTpg tpg(bus, port);
                    GaokunDp::DpControllerTpgResult tres{};
                    dpPhase(81,"tpg-enter");
                    const bool tpgOk = pixOk && tpg.enable(mode, &tres);

                    dpPhase(82,"stream-enter");
                    const auto serr = tpgOk
                        ? stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres)
                        : (pixOk ? GaokunDp::DpStreamError::BadMode : GaokunDp::DpStreamError::PixelClockFailed);

                    const uint32_t mlReady2 = bus.read32(bus.ctx, port.dpLinkBase + GaokunDp::kDpLinkMainlinkReady);
                    const uint32_t pixCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + port.dispccPixel0Cbcr);
                    const uint32_t p0En = pixOk ? bus.read32(bus.ctx, port.dpP0Base + GaokunDp::kDpP0TimingEngineEn) : 0u;
                    const uint32_t ahbSt2 = bus.read32(bus.ctx, port.dpAhbBase + GaokunDp::kDpAhbIntrStatus2);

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
                    if (serr == GaokunDp::DpStreamError::Ok) stream.pushIdle();
                    // A failed readback may follow a successful enable write.
                    // Quiesce the partially programmed TPG while PIXEL0 is on.
                    stopOk = !pixOk || tpg.disable();
                    if (pixOk) stream.stop();
                    if (!dpUsbBusy()) hw.resetLink();
                    return started;
                } else if (modeBg == 9u || modeBg == 12u || modeBg == 15u || modeBg == 17u) {
                    // R38 minimal bisect, no DpDesktop/provider:
                    //   mode 9  (1A): safe 0xc8200000, 2560x720 centered (3.51 MiB < 4 MiB)
                    //   mode 12 (1B): system gNativeAddress, 2560x12 centered (60 KiB)
                    //   mode 15 (1B-low): same 60 KiB plane from the low-PA buffer
                    const bool lowTest = modeBg == 15u;
                    const bool fullTest = modeBg == 17u;
                    const bool tiny = modeBg == 12u || lowTest;
                    const bool sysbuf = tiny || fullTest;
                    const char *tag = fullTest ? "1C-full" : (lowTest ? "1B-low" : (tiny ? "1B" : "1A"));
                    const auto mode = tpgMode;
                    constexpr uint32_t kScanStride=5120u;
                    const uint16_t planeH = fullTest ? 1440u : (tiny ? 12u : 720u);
                    const uint16_t planeY = fullTest ? 0u : (tiny ? 714u : 360u);
                    const uint32_t scanAddr = lowTest ? gLowAddress :
                        (sysbuf ? gNativeAddress : 0xc8200000u);
                    if (mode.width!=2560u || mode.height!=1440u || mode.pixelClockKHz!=241700u ||
                        mode.hTotal!=2720u || mode.vTotal!=1481u ||
                        lres.trainedRateKbps!=GaokunDp::kDpRateHbrKbps || lres.trainedLanes!=4u ||
                        (modeBg==12u && (!nativeReady() || !gNativeCpu)) ||
                        (fullTest && (!nativeReady() || !gNativeCpu)) ||
                        (lowTest && (!lowReady() || !gLowCpu)) ||
                        !GaokunDp::dpModeFitsLink(mode,lres.trainedRateKbps,4,16)) {
                        appendFmt(reportBuf,reportCap,pos,"r38_abort=precond:%s\n",tag);
                        stopOk=false;
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    IOMemoryMap *safeMap=nullptr;
                    uint16_t *fcpu=nullptr;
                    if (sysbuf) {
                        fcpu=reinterpret_cast<uint16_t *>(lowTest ? gLowCpu : gNativeCpu);
                    } else {
                        auto *mem=IODeviceMemory::withRange(0xc8200000u,0x00400000u);
                        safeMap=mem?mem->map(kIOMapAnywhere|kIOMapWriteCombineCache):nullptr;
                        if (mem) mem->release();
                        if (!safeMap || !safeMap->getVirtualAddress() || safeMap->getLength()<0x00400000u) {
                            appendFmt(reportBuf,reportCap,pos,"r38_abort=safe_map\n");
                            OSSafeReleaseNULL(safeMap);
                            stopOk=false;
                            if (!dpUsbBusy()) hw.resetLink();
                            return false;
                        }
                        fcpu=reinterpret_cast<uint16_t *>(safeMap->getVirtualAddress());
                    }
                    static const uint16_t kR38Bars[8] = {
                        0xffffu, 0xffe0u, 0x07ffu, 0x07e0u, 0xf81fu, 0xf800u, 0x001fu, 0x2104u
                    };
                    for (uint32_t y=0;y<planeH;++y) {
                        uint16_t *row=fcpu+static_cast<size_t>(y)*2560u;
                        for (uint32_t x=0;x<2560u;++x) row[x]=kR38Bars[(x*8u)/2560u];
                    }
                    __asm__ volatile("dsb sy" ::: "memory");
                    appendFmt(reportBuf,reportCap,pos,
                              "r38_probe=%s pa:0x%x plane:2560x%u y:%u bytes:%u\n",
                              tag,scanAddr,unsigned(planeH),unsigned(planeY),
                              kScanStride*planeH);
                    if (sysbuf) appendFmt(reportBuf,reportCap,pos,"native_pa=0x%x\n",scanAddr);
                    dpPublish(reportBuf);
                    GaokunDp::DpDpuPipe dpu(bus);
                    GaokunDp::DpDpuResult dprep{}, dkick{};
                    dpPhase(83,"r38-dpu-prep");
                    const auto perr=dpu.preparePackedTrialPlane(mode,scanAddr,kScanStride,
                                                                 planeH,planeY,dprep);
                    GaokunDp::DpStream stream(bus,port,hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    auto serr=GaokunDp::DpStreamError::BadMode;
                    auto kerr=GaokunDp::DpDpuError::NotActive;
                    if (perr==GaokunDp::DpDpuError::Ok) {
                        dpPhase(84,"r38-stream");
                        serr=stream.program(mode,lres.trainedRateKbps,lres.trainedLanes,&sres);
                        if (serr==GaokunDp::DpStreamError::Ok) {
                            dpPublish(reportBuf); // address is in probe before kickoff
                            dpPhase(85,"r38-kick");
                            kerr=dpu.kickoff(&dkick);
                        }
                    }
                    const bool scanOk = kerr==GaokunDp::DpDpuError::Ok;
                    appendFmt(reportBuf,reportCap,pos,
                              "r38_scan=%s prep:%s stream:%s kick:%s guard:%u rb:0x%x\n",
                              tag,GaokunDp::dpDpuErrorName(perr),
                              GaokunDp::dpStreamErrorName(serr),GaokunDp::dpDpuErrorName(kerr),
                              unsigned(dkick.guardOk),dkick.failedReadback);
                    IOLog("GK3DP-R38: %s pa=0x%x plane=2560x%u y=%u prep=%s stream=%s kick=%s\n",
                          tag,scanAddr,unsigned(planeH),unsigned(planeY),
                          GaokunDp::dpDpuErrorName(perr),GaokunDp::dpStreamErrorName(serr),
                          GaokunDp::dpDpuErrorName(kerr));
                    uint32_t st[4]={0},sfc[4]={0},sf4[4]={0},ss2[4]={0},sn=0;
                    if (scanOk) {
                        __atomic_store_n(&gDpLiveMode,modeBg,__ATOMIC_RELEASE);
                        dpPhase(9,"r38-live");
                        dpPublish(reportBuf);
                        static const uint32_t kSampleMs[4]={1000u,5000u,15000u,30000u};
                        uint32_t t=0,hpdLow=0;
                        for (;;) {
                            IOSleep(250);
                            t+=250;
                            if (!dpMode(gDpPendingRoute) ||
                                __atomic_load_n(&gDpEdgeSeq,__ATOMIC_ACQUIRE)!=startEdgeSeq) break;
                            const uint32_t cur=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
                            if (((cur>>2)&3u)!=2u || (cur&3u)!=req.ec.cc ||
                                ((cur>>4)&15u)!=req.ec.pin) break;
                            if (((cur>>8)&1u)==0u) { if (++hpdLow>=6u) break; }
                            else hpdLow=0;
                            if (sn<4u && t>=kSampleMs[sn]) {
                                const uint32_t fc=bus.read32(bus.ctx,
                                    port.dpuIntfBase+0x0acu);
                                const auto sm=dpProbeMdssSmmuRo();
                                st[sn]=t; sfc[sn]=fc; sf4[sn]=sm.fsr; ss2[sn]=sm.s2fsr;
                                ++sn;
                                const uint32_t keep=pos;
                                appendFmt(reportBuf,reportCap,pos,
                                          "r38_tick=%s t:%u fc:%u cb4_fsr:0x%x s2_fsr:0x%x\n",
                                          tag,t,fc,sm.fsr,sm.s2fsr);
                                dpPublish(reportBuf);
                                pos=keep; reportBuf[pos]=0;
                            }
                            // Keep scanning after the 30s sample so the host can
                            // issue run=0 to exercise the software stop path.
                            if (sn>=4u && t>=90000u) break;
                        }
                        appendFmt(reportBuf,reportCap,pos,
                                  "r38_samples=n:%u t:%u/%u/%u/%u fc:%u/%u/%u/%u cb4:%x/%x/%x/%x s2:%x/%x/%x/%x\n",
                                  sn,st[0],st[1],st[2],st[3],sfc[0],sfc[1],sfc[2],sfc[3],
                                  sf4[0],sf4[1],sf4[2],sf4[3],ss2[0],ss2[1],ss2[2],ss2[3]);
                        IOLog("GK3DP-R38: %s n=%u fc=%u/%u/%u/%u cb4=%x/%x/%x/%x s2=%x/%x/%x/%x\n",
                              tag,sn,sfc[0],sfc[1],sfc[2],sfc[3],
                              sf4[0],sf4[1],sf4[2],sf4[3],ss2[0],ss2[1],ss2[2],ss2[3]);
                    }
                    __atomic_store_n(&gDpLiveMode,0u,__ATOMIC_RELEASE);
                    const bool sent=serr==GaokunDp::DpStreamError::Ok;
                    if (sent) stream.pushIdle();
                    stopOk = dpu.stop()==GaokunDp::DpDpuError::Ok;
                    appendFmt(reportBuf,reportCap,pos,
                              "fetch_stop=%u dpu=%s rb=%x guard=%u recovered=%u stage=%u value=%x\n",
                              unsigned(stopOk),GaokunDp::dpDpuErrorName(dpu.last().error),
                              dpu.last().failedReadback,unsigned(dpu.last().guardOk),
                              unsigned(dpu.recoveredFlush()),dpu.stopStage(),dpu.stopValue());
                    if (perr==GaokunDp::DpDpuError::Ok) {
                        stream.stop();
                        appendFmt(reportBuf,reportCap,pos,"idle_confirmed=%u\n",
                                  unsigned(stream.idleConfirmed()));
                    }
                    if (!dpUsbBusy()) {
                        if (sent && stopOk) {
                            const bool reset=hw.finishVideo();
                            appendFmt(reportBuf,reportCap,pos,"link_soft_reset=%u\n",unsigned(reset));
                        } else hw.resetLink();
                    }
                    OSSafeReleaseNULL(safeMap);
                    return scanOk;
                } else if (modeBg == 4u || modeBg == 7u || modeBg == 8u || modeBg == 10u) {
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
                    const bool scaled = modeBg==8u;
                    const bool nativeSlot=modeBg==10u;
                    const bool preview = modeBg==7u || scaled || nativeSlot;
                    const auto mode = preview ? tpgMode : GaokunDp::dpMode1080p60();
                    const bool nativeFhd=nativeSlot && GaokunDp::dpFhd60(mode);
                    if (preview && !nativeFhd && (mode.width!=2560u || mode.height!=1440u ||
                                    lres.trainedRateKbps!=GaokunDp::kDpRateHbrKbps ||
                                    lres.trainedLanes!=4u || !GaokunDp::dpModeFitsLink(mode,lres.trainedRateKbps,4,24))) {
                        appendFmt(reportBuf,reportCap,pos,"preview_abort=mode_or_link\n");
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    const uint32_t scanStride=nativeSlot?(nativeReady()?kNativePitch:kFhdPitch):kStride;
                    const uint32_t scanCap=nativeSlot?nativeCapacity():kSlotCap;
                    if (nativeSlot) {
                        appendFmt(reportBuf,reportCap,pos,"native_slot=bgra8888 stride=%u capacity=%u initial=%ux%u\n",
                                  scanStride,scanCap,unsigned(mode.width),unsigned(mode.height));
                        dpPhase(80,"native-qhd-map");
                        dpPublish(reportBuf);
                    } else if (preview) {
                        appendFmt(reportBuf, reportCap,pos,"qhd_preview=2560x1440 plane=1920x1080 requested_xy=%u,%u bytes=4147200\n",scaled?0u:320u,scaled?0u:180u);
                        if (scaled) appendFmt(reportBuf,reportCap,pos,"qhd_scale=VIG2 1920x1080->2560x1440 bilinear\n");
                        dpPhase(80,"preview-map");
                        dpPublish(reportBuf);
                    }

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
                        &KernelDpBus::sDelayUs, &port
                    };
                    static GaokunDp::DpDpuPipe *sDesktopPipe = nullptr;
                    if (!sDesktopPipe) sDesktopPipe = new GaokunDp::DpDpuPipe(fwdBus);
                    if (!sDesktopPipe || !sDesktopPipe->selectPort(port)) {
                        sLiveBus=nullptr;
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    GaokunDp::DpDpuPipe &dpu = *sDesktopPipe;

                    auto *frontMem = nativeSlot ? nullptr : IODeviceMemory::withRange(kFrontIova, kSlotCap);
                    IOMemoryMap *frontMap = frontMem ? frontMem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
                    if (frontMem) frontMem->release();
                    auto *cpu=nativeSlot?gNativeCpu:(frontMap?reinterpret_cast<uint8_t *>(frontMap->getVirtualAddress()):nullptr);
                    const uint32_t scanAddr=nativeSlot?gNativeAddress:kFrontIova;
                    const bool mapsOk=cpu && (nativeSlot ?
                        scanCap && scanStride>=uint32_t(mode.width)*4u &&
                        uint64_t(scanStride)*mode.height<=scanCap :
                        frontMap && frontMap->getLength()>=scanCap);
                    if (mapsOk) {
                        if (nativeSlot) {
                            auto *fcpu=reinterpret_cast<uint32_t *>(cpu);
                            for (uint32_t i=0;i<scanCap/4u;++i) fcpu[i]=0xff101418u;
                        } else {
                            auto *fcpu=reinterpret_cast<uint16_t *>(cpu);
                            for (uint32_t i=0;i<1920u*1080u;++i) fcpu[i]=0x10a3u;
                        }
                        __asm__ volatile("dsb sy" ::: "memory");
                    }
                    GaokunDp::DpDpuResult dprep{}, dkick{};
                    dpPhase(83,"m3b-dpu-prep");
                    const auto perr = mapsOk
                        ? nativeFhd ? dpu.prepareLinear(mode,scanAddr,scanStride,&dprep,false)
                        : nativeSlot ? dpu.preparePackedTrial(mode,scanAddr,scanStride,dprep,false) : (preview ? (scaled ? dpu.prepareScaledPreview(mode,dprep) : dpu.preparePreview(mode,dprep)) : dpu.prepareLinear(mode, kFrontIova, kStride, &dprep, true))
                        : GaokunDp::DpDpuError::BufferInvalid;
                    GaokunDp::DpStream stream(bus, port, hw.ctrl());
                    // Mode changes execute on the external work loop. Only
                    // read FC under the retimer gate while the loop is online.
                    GaokunDp::DpRetimer retimer(dpu,stream,bus,scanAddr,scanStride,
                        lres.trainedRateKbps,lres.trainedLanes,
                        []() { return dpStillConnected(gDpPendingEc); },
                        []() { return nativeReady() && dpProbeMdssSmmuRo().stage1Route(); });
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

                    const unsigned activeMode=dprep.centeredFallback?7u:modeBg;
                    if (scaled) {
                        appendFmt(reportBuf,reportCap,pos,"scale_op=ver:%x read:%x want:%x mode:%u exp:%x got:%x\n",
                                  dprep.scalerVersion,dprep.scalerOpRead,dprep.scalerOpTarget,activeMode,
                                  dkick.expectedReg,dkick.actualReg);
                        appendFmt(reportBuf,reportCap,pos,"scale_ready=prep:%s stream:%s kick:%s readback:%x guard:%u\n",
                                  GaokunDp::dpDpuErrorName(perr),GaokunDp::dpStreamErrorName(serr),
                                  GaokunDp::dpDpuErrorName(kerr),dkick.failedReadback,unsigned(dkick.guardOk));
                        dpPublish(reportBuf);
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
                        // Keep actual alternate DTDs on a native QHD link.
                        // Preview and fixed FHD get the programmed mode only.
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
                        vm.hSyncPositive = mode.hSyncPositive; vm.vSyncPositive = mode.vSyncPositive;
                        const bool liveTimings=nativeSlot && nativeReady() && !nativeFhd &&
                            synthEdid.info.preferredModeIndex<synthEdid.info.modeCount;
                        const uint8_t initial=liveTimings ? synthEdid.info.preferredModeIndex : 0u;
                        synthEdid.info.modes[initial] = vm;
                        synthEdid.info.preferredMode = vm;
                        if (!liveTimings) synthEdid.info.modeCount = 1u;
                        synthEdid.info.preferredModeIndex = initial;
                        synthEdid.info.hasPreferredMode = true;
                        synthEdid.info.valid = true;

                        GaokunDp::NativeDesktopInput inp{};
                        inp.edid = &synthEdid;
                        inp.index = initial;
                        const GaokunDp::DpScanSlot slot{
                            cpu, scanCap, scanAddr, scanStride, !nativeSlot
                        };
                        inp.front = slot;
                        inp.back  = slot;
                        inp.ctx = nullptr;
                        inp.sync = syncFn;
                        inp.allowSingleSlot = true;
                        if (liveTimings) {
                            retimer.bindLink(hw,aux,res.dpcd,lcfg,dpObserveRetime);
                            inp.control=retimer.control();
                        }

                        if (preview) {
                            dpPhase(87,"preview-fc");
                            uint32_t f0=bus.read32(bus.ctx,port.dpuIntfBase+0xacu);
                            IOSleep(100);
                            uint32_t f1=bus.read32(bus.ctx,port.dpuIntfBase+0xacu);
                            appendFmt(reportBuf,reportCap,pos,"preview_fc=%u/%u guard=%u\n",f0,f1,unsigned(dkick.guardOk));
                            dpPublish(reportBuf);
                            bool fault=false;
                            if (nativeSlot) {
                                const auto path=dpProbeMdssSmmuRo();
                                fault=!(gCb4S1Mem ? path.stage1Route() : path.trialRoute());
                                appendFmt(reportBuf,reportCap,pos,"native_fc=%u/%u fsr=%x/%x fault=%u\n",f0,f1,path.fsr,path.s2fsr,unsigned(fault));
                                dpPublish(reportBuf);
                            }
                            if (fault || f0==f1 || f0==GaokunDp::kMmioReadInvalid || f1==GaokunDp::kMmioReadInvalid || !dpStillConnected(req.ec)) {
                                stream.pushIdle();
                                stopOk=dpu.stop()==GaokunDp::DpDpuError::Ok;
                                stream.stop();
                                if (!dpUsbBusy()) hw.resetLink();
                                sLiveBus=nullptr;
                                if (stopOk) OSSafeReleaseNULL(frontMap);
                                return false;
                            }
                        }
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
                            __atomic_store_n(&gDpLiveMode,activeMode,__ATOMIC_RELEASE);
                            dpPhase(9,"m3b-live");
                            uint32_t lastFc = 0;
                            (void)retimer.sample(lastFc);
                            GaokunDp::DesktopActivity stats{};
                            uint32_t hpdLowTicks = 0;
                            uint32_t checkCounter = 0;
                            for (;;) {
                                IOSleep(1);
                                if (retimer.failed()) {
                                    // A failed in-place rollback can still recover by
                                    // re-entering the known-good cold desktop path once.
                                    retryDesktop=retimer.restore().error!=0 &&
                                        retimer.restore().error!=-100 && retimer.restore().error!=-101 &&
                                        retimer.restore().stage!=GaokunDp::RetimeStage::Drain &&
                                        retimer.restore().stage!=GaokunDp::RetimeStage::LinkOff;
                                    IOLog("GK3DP-R42: retime lost, ending external session\n");
                                    break;
                                }
                                uint32_t fc=0;
                                if (retimer.sample(fc) && fc != lastFc) {
                                    lastFc = fc;
                                    ++vsyncTicks;
                                    const uint64_t absT = mach_absolute_time();
                                    const uint64_t contT = mach_continuous_time();
                                    if (GaokunDp::nativeDesktopFrame(tok, absT, contT,&stats)) ++vsyncOk;
                                    if (index==1u && activeMode==10u && stats.completed &&
                                        !__atomic_load_n(&gDp1Presented,__ATOMIC_RELAXED))
                                        __atomic_store_n(&gDp1Presented,1u,__ATOMIC_RELEASE);
                                    if (vsyncTicks == 1u || (vsyncTicks%60u)==0u) {
                                        const auto saved=pos;
                                        appendFmt(reportBuf,reportCap,pos,"preview_live=connect:1 frame:%u vsync:%u/%u submitted:%u completed:%u notify:%u active_mode:%u\n",
                                                  fc,vsyncOk,vsyncTicks,stats.submitted,stats.completed,stats.notifications,activeMode);
                                        if (nativeSlot) {
                                            appendFmt(reportBuf,reportCap,pos,
                                                "qhd_native=%ux%u fmt=bgra8888 stride=%u bytes=%u scaling=off\n"
                                                "timing_id=%u switches=%u failures=%u cancelled=%u\n",
                                                stats.width,stats.height,scanStride,stats.height*scanStride,
                                                stats.timing,stats.switches,stats.failures,stats.cancelled);
                                        }
                                        dpPublish(reportBuf);
                                        pos=saved; reportBuf[pos]=0;
                                    }
                                    // Phase-locked sleep: INTF0 ticks every 16.67 ms (60 Hz),
                                    // so sleep 13 ms immediately after a tick to cut wakeups ~5x.
                                    IOSleep(13);
                                    checkCounter += 14u;
                                } else {
                                    ++checkCounter;
                                }
                                if (checkCounter >= 250u) { // every ~250 ms
                                    checkCounter = 0u;
                                    const uint32_t cur = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
                                    const unsigned curMux = (cur >> 2) & 3u;
                                    const unsigned curHpd = (cur >> 8) & 1u;
                                    const unsigned curCc = cur & 3u;
                                    if (!dpMode(gDpPendingRoute) || curMux!=2u || curCc!=req.ec.cc ||
                                        ((cur>>4)&15u)!=req.ec.pin ||
                                        __atomic_load_n(&gDpEdgeSeq,__ATOMIC_ACQUIRE)!=startEdgeSeq) break;
                                    if (curHpd == 0u) {
                                        if (++hpdLowTicks >= 6u) break;
                                    } else {
                                        hpdLowTicks = 0u;
                                    }
                                }
                            }
                        } else if (!preview) {
                            waitDisconnect();
                        }
                    }

                    appendFmt(reportBuf, reportCap, pos,
                              "m3b_end=connect:%u vsync:%u/%u prep:%s stream:%s kick:%s\n",
                              unsigned(connected), vsyncOk, vsyncTicks,
                              GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                              GaokunDp::dpDpuErrorName(kerr));
                    __atomic_store_n(&gDpLiveMode,0u,__ATOMIC_RELEASE);
                    // Let the final CTL flush complete while video is running.
                    const bool sentVideo=serr==GaokunDp::DpStreamError::Ok;
                    if (connected) {
                        stopOk = GaokunDp::nativeDesktopStopFetch();
                    } else {
                        stopOk = dpu.stop() == GaokunDp::DpDpuError::Ok;
                    }
                    appendFmt(reportBuf,reportCap,pos,"fetch_stop=%u dpu=%s rb=%x guard=%u recovered=%u stage=%u value=%x\n",
                              unsigned(stopOk),GaokunDp::dpDpuErrorName(dpu.last().error),
                              dpu.last().failedReadback,unsigned(dpu.last().guardOk),unsigned(dpu.recoveredFlush()),dpu.stopStage(),dpu.stopValue());
                    if (sentVideo) stream.pushIdle();
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        stream.stop();
                        appendFmt(reportBuf,reportCap,pos,"idle_confirmed=%u\n",unsigned(stream.idleConfirmed()));
                    }
                    if (!dpUsbBusy()) {
                        if (sentVideo && stopOk) {
                            const bool reset=hw.finishVideo();
                            appendFmt(reportBuf,reportCap,pos,"link_soft_reset=%u\n",unsigned(reset));
                            if (!reset) IOLog("GK3DP-EXT: controller reset unconfirmed\n");
                        } else hw.resetLink();
                    }
                    if (connected && stopOk) stopOk=GaokunDp::nativeDesktopFinishDisconnect();
                    sLiveBus = nullptr;
                    if (stopOk) OSSafeReleaseNULL(frontMap);
                    return connected;
                } else {
                    const bool qhd = modeBg == 5u || modeBg == 6u;
                    const bool band = modeBg == 6u;
                    const auto mode = qhd ? tpgMode : GaokunDp::dpMode720p60();
                    if (qhd && (mode.width != 2560u || mode.height != 1440u ||
                                lres.trainedRateKbps != GaokunDp::kDpRateHbrKbps ||
                                lres.trainedLanes != 4u || !GaokunDp::dpModeFitsLink(mode,lres.trainedRateKbps,4,24))) {
                        appendFmt(reportBuf,reportCap,pos,"qhd_abort=link_or_mode\n");
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    constexpr uint32_t kExtBufIova = 0xc8200000u;
                    constexpr uint32_t kExtBytes = 1280u * 720u * 4u;
                    static_assert(kExtBytes == 2560u*360u*4u && kExtBufIova+kExtBytes<=0xc8600000u,
                                  "external plane must fit in the independent slot");
                    const uint32_t kExtStride = mode.width * 4u;
                    uint32_t filled = 0;
                    if (modeBg != 5u) {
                        auto *fbMem = IODeviceMemory::withRange(kExtBufIova, kExtBytes);
                        IOMemoryMap *fbMap = fbMem ? fbMem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
                        if (fbMem) fbMem->release();
                        if (fbMap && fbMap->getVirtualAddress() && fbMap->getLength() >= kExtBytes) {
                            auto *dst = reinterpret_cast<uint8_t *>(fbMap->getVirtualAddress());
                            filled = GaokunDp::dpFillTestPattern(dst,mode.width,band?360u:720u,kExtStride,
                                                               GaokunDp::DpTestPattern::ColorBars8);
                            __asm__ volatile("dsb sy" ::: "memory");
                        }
                        OSSafeReleaseNULL(fbMap);
                    }
                    if ((band && filled != kExtBytes) || !dpStillConnected(req.ec)) {
                        appendFmt(reportBuf,reportCap,pos,"dpu_abort=fill_or_route\n");
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    GaokunDp::DpDpuPipe dpu(bus);
                    GaokunDp::DpDpuResult dprep{}, dkick{};
                    dpPhase(83,"dpu-prep");
                    if (qhd) appendFmt(reportBuf,reportCap,pos,"qhd_lm2=2560x1440 plane=%s bytes=%u\n",
                                       band?"2560x360":"solid",filled);
                    const auto perr = qhd ? dpu.prepareQhdProbe(mode,band,dprep)
                        : (filled == kExtBytes ? dpu.prepareLinear(mode,kExtBufIova,kExtStride,&dprep)
                                              : dpu.prepareSolid(mode,0xff00cc44u,&dprep));
                    GaokunDp::DpStream stream(bus, port, hw.ctrl());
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
                    const uint32_t intf0Fc = bus.read32(bus.ctx, port.dpuIntfBase + 0x0acu);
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
                    if (serr == GaokunDp::DpStreamError::Ok) stream.pushIdle();
                    stopOk = dpu.stop() == GaokunDp::DpDpuError::Ok;
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        stream.stop();
                    }
                    if (!dpUsbBusy()) hw.resetLink();
                    return started;
                }
            };
            const bool started = runVideo();
            dpPhase(10,"restore");
            bool pcsOk = !pcsChanged;
            bool released = false;
            if (!dpUsbBusy()) {
                if (pcsChanged) {
                    const uint32_t addr = port.qmpBase + 0x1440u;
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
    clean = clean && __atomic_load_n(&gDpPorts[index].lane,__ATOMIC_ACQUIRE)!=kLaneFault;
    appendFmt(reportBuf, reportCap, pos, "route=%u clean=%u\n", gDpPendingRoute, unsigned(clean));
    dpPublish(reportBuf);
    bool advance=false;
    // No rescue after unplug, cancellation, failed cleanup or a second
    // failure on the same connector generation. Preserve the command word.
    if (retryDesktop && modeBg==10u && clean && dpStillConnected(req.ec) &&
        dpMode(gDpPendingRoute)==10u && nativeReady() && dpProbeMdssSmmuRo().stage1Route() &&
        __atomic_load_n(&gRetimeRescueRoute,__ATOMIC_RELAXED)!=gDpPendingRoute) {
        __atomic_store_n(&gRetimeRescueRoute,gDpPendingRoute,__ATOMIC_RELEASE);
        advance=true;
        IOLog("GK3DP-R42c: re-arm native desktop once route=%u\n",gDpPendingRoute);
    }
    if (modeBg==1 && clean && res.status==GaokunDp::DpProbeStatus::Ok &&
        res.rollbackAttempted && res.rollbackOk && dpStillConnected(req.ec)) {
        __atomic_store_n(&gDpAuxPassed,gDpPendingRoute,__ATOMIC_RELEASE);
        const auto generation=gDpPendingRoute&~kDpRouteMask;
        uint32_t expected=generation|kAutoAux|1u;
        GaokunDp::DpDisplayMode sink{};
        if (index==1u && res.dpcd.maxLaneCount>=4u &&
            ((res.dpcd.maxLinkRateKbps>=GaokunDp::kDpRateHbrKbps &&
              GaokunDp::dpQhdTrialMode(res.edid,sink) &&
              GaokunDp::dpModeFitsLink(sink,GaokunDp::kDpRateHbrKbps,4,24)) ||
             GaokunDp::dpFindFhd60(res.edid,sink)) &&
            __atomic_compare_exchange_n(&gDpCommand,&expected,generation|10u,false,
                                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            advance=true;
            IOLog("GK3DP-R42: C1 AUX verified, queue native route=%u\n",gDpPendingRoute);
        }
    }
    dpPhase(clean?12:13,clean?"finished":"fault");
    dpFinishThread(gDpPendingRoute, !advance);
    if (advance) dpSchedule();
    thread_terminate(current_thread());
}

static int sysctlDpProbe SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    const auto lane = __atomic_load_n(&gDpPorts[dpIndexNow()].lane, __ATOMIC_ACQUIRE);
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
        mux != 2u ? "not_dp_only" : "waiting";
    snprintf(msg, sizeof(msg), "status=%s\nec_cc=%u\nec_mux=%u\nec_pin=%u\nec_hpd=%u\nusb3_owned=%u\n",
             state, route & 3u, mux, (route >> 4) & 15u, (route >> 8) & 1u, unsigned(busy));
    return SYSCTL_OUT(req, msg, strlen(msg) + 1u);
}

// 0 cancels, 1 reads EDID and restores, 2 runs the P0 TPG only after a
// verified read/restore on the same attachment, 3 runs the DPU INTF0 path
// (requires boot arg gk-dp-probe>=3). No persisted arming.
static int dpRequest(unsigned mode) {
    const auto r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    if (!mode) {
        // Mode bits stay zero. Keep a non-empty token for this route so a
        // pending auto-arm cannot undo a manual stop during EC debounce.
        __atomic_store_n(&gDpCommand,(r&~kDpRouteMask)|0x20u,__ATOMIC_RELEASE);
        return 0;
    }
    unsigned bg=0;
    if (mode==13u) {
        if (!PE_parse_boot_argn(GaokunDp::kDpProbeBootArg,&bg,sizeof(bg)) || bg!=3u) return EINVAL;
        dpProbeSmmuCompare();
        return 0;
    }
    if (mode==11u) {
        if (!PE_parse_boot_argn(GaokunDp::kDpProbeBootArg,&bg,sizeof(bg)) || bg!=3u) return EINVAL;
        if (!dpProbeMdssSmmuRo().trialRoute()) return EINVAL;
        const int rc=nativeAllocate();
        if (rc==0) {
            IOLog("GK3DP-R38: native_alloc pa=0x%x bytes=0x%x\n",gNativeAddress,kNativeBytes);
            publishNativeAlloc();
        }
        return rc;
    }
    if (mode==14u) {
        if (!PE_parse_boot_argn(GaokunDp::kDpProbeBootArg,&bg,sizeof(bg)) || bg!=3u) return EINVAL;
        if (!dpProbeMdssSmmuRo().trialRoute()) return EINVAL;
        const int rc=nativeAllocateLow();
        if (rc==0) {
            IOLog("GK3DP-R38: low_alloc pa=0x%x bytes=0x%x\n",gLowAddress,kLowBytes);
            publishLowAlloc();
        } else {
            char text[128];
            snprintf(text,sizeof(text),"low_alloc=fail rc:%d state:%u\n",rc,
                     __atomic_load_n(&gLowState,__ATOMIC_ACQUIRE));
            IOLog("GK3DP-R38: low_alloc fail rc=%d\n",rc);
            dpPublish(text);
        }
        return rc;
    }
    if (mode==16u) {
        if (!PE_parse_boot_argn(GaokunDp::kDpProbeBootArg,&bg,sizeof(bg)) || bg!=3u) return EINVAL;
        if (__atomic_load_n(&gDpPorts[dpIndexNow()].lane,__ATOMIC_ACQUIRE)!=kLaneIdle ||
            __atomic_load_n(&gDpThreadStarted,__ATOMIC_ACQUIRE)) return EBUSY;
        if (!dpProbeMdssSmmuRo().trialRoute()) return EINVAL;
        return cb4ArmStage1();
    }
    if ((mode==12u || mode==17u) && !nativeReady()) return EINVAL;
    if (mode==15u && !lowReady()) return EINVAL;
    if (mode>17u || !PE_parse_boot_argn(GaokunDp::kDpProbeBootArg,&bg,sizeof(bg)) ||
        bg<1 || bg>4 || (mode<=3 && bg<mode) || (mode>=4 && bg<3)) return EINVAL;
    if ((r&3u)>1 || ((r>>2)&3u)!=2 || !(r&0x100u)) return ENXIO;
    const auto lane=__atomic_load_n(&gDpPorts[dpIndexNow()].lane,__ATOMIC_ACQUIRE);
    if (lane==kLaneFault || lane==kLaneUsbPreparing || lane==kLaneVideo ||
        __atomic_load_n(&gDpThreadStarted,__ATOMIC_ACQUIRE)) return EBUSY;
    if ((mode==2 || mode>=5) && __atomic_load_n(&gDpAuxPassed,__ATOMIC_ACQUIRE)!=r) return EINVAL;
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
            nullptr,0,sysctlDpRun,"I","DP manual 0 cancel 1 AUX 2 TPG 3 DPU 4 Desktop 5 QHD-solid 6 QHD-band 7 QHD-preview 8 QHD-scaled 9 R38-safe720 10 QHD-native 11 reserve-WC 12 R38-sysmem12 13 SMMU-cmp 14 R38-lowalloc 15 R38-low12 16 CB4-S1 17 R38-fullsys");
static int sysctlDpSwitch SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char msg[768] = {};
    const auto r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    const auto lane=__atomic_load_n(&gDpPorts[dpIndex(r)].lane,__ATOMIC_ACQUIRE);
    const char *name=lane==kLaneUsb?"usb":lane==kLaneVideo?"dp":
        lane==kLaneUsbPreparing?"transition":lane==kLaneIdle?"idle":"fault";
    const auto stage=__atomic_load_n(&gSwitchAttempt[0].stage,__ATOMIC_ACQUIRE);
    const auto idle=__atomic_load_n(&gSwitchAttempt[0].idle,__ATOMIC_RELAXED);
    snprintf(msg,sizeof(msg),"R42c step=%u mode=%u phase=%u mux=%u hpd=%u aux_ok=%u enabled=%u lane=%s parked=%u route=%u parks=%u resumes=%u errors=%u live_mode=%u first_dp_ms=%u wc=%u port=%u c0=0x%x c1=0x%x c1_ready=%u fb_cap=%u fb_tries=%u full_rc=%d fb_rc=%d retime_seq=%u retime_stage=%u retime_rc=%d detail=%u rate=%u idle=%u undo_stage=%u undo_rc=%d undo_detail=%u undo_rate=%u rescue_route=%u idle_result=%u undo_idle_result=%u\n",
             __atomic_load_n(&gDpSubstep,__ATOMIC_ACQUIRE),dpMode(r),__atomic_load_n(&gDpPhase,__ATOMIC_ACQUIRE),(r>>2)&3u,(r>>8)&1u,
             unsigned(r && __atomic_load_n(&gDpAuxPassed,__ATOMIC_ACQUIRE)==r),
             __atomic_load_n(&gDpSwitchEnabled,__ATOMIC_ACQUIRE),name,
             __atomic_load_n(&gDpPorts[dpIndex(r)].parked,__ATOMIC_ACQUIRE),
             r,
             __atomic_load_n(&gDpParks,__ATOMIC_RELAXED),
             __atomic_load_n(&gDpResumes,__ATOMIC_RELAXED),
             __atomic_load_n(&gDpSwitchErrors,__ATOMIC_RELAXED),
             __atomic_load_n(&gDpLiveMode,__ATOMIC_ACQUIRE),__atomic_load_n(&gFirstDpMs,__ATOMIC_ACQUIRE),__atomic_load_n(&gNativeState,__ATOMIC_ACQUIRE),dpIndex(r),
             __atomic_load_n(&gDpPorts[0].wire,__ATOMIC_ACQUIRE),
             __atomic_load_n(&gDpPorts[1].wire,__ATOMIC_ACQUIRE),
             __atomic_load_n(&gDp1Presented,__ATOMIC_ACQUIRE),nativeCapacity(),
             __atomic_load_n(&gNativeTries,__ATOMIC_RELAXED),
             __atomic_load_n(&gFullError,__ATOMIC_RELAXED),
             __atomic_load_n(&gNativeError,__ATOMIC_RELAXED),
             __atomic_load_n(&gRetimeSerial,__ATOMIC_RELAXED),
             stage,
             __atomic_load_n(&gSwitchAttempt[0].rc,__ATOMIC_RELAXED),
             __atomic_load_n(&gSwitchAttempt[0].detail,__ATOMIC_RELAXED),
             __atomic_load_n(&gSwitchAttempt[0].rate,__ATOMIC_RELAXED),
             unsigned(idle==unsigned(GaokunDp::DpIdleResult::Confirmed)),
             __atomic_load_n(&gSwitchAttempt[1].stage,__ATOMIC_ACQUIRE),
             __atomic_load_n(&gSwitchAttempt[1].rc,__ATOMIC_RELAXED),
             __atomic_load_n(&gSwitchAttempt[1].detail,__ATOMIC_RELAXED),
             __atomic_load_n(&gSwitchAttempt[1].rate,__ATOMIC_RELAXED),
             __atomic_load_n(&gRetimeRescueRoute,__ATOMIC_RELAXED),idle,
             __atomic_load_n(&gSwitchAttempt[1].idle,__ATOMIC_RELAXED));
    return SYSCTL_OUT(req,msg,strlen(msg)+1u);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_dp_switch,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDpSwitch, "A", "Gaokun3 DP0/DP1 and USB3 handoff");

SYSCTL_PROC(_kern, OID_AUTO, gaokun_dp_probe,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDpProbe, "A", "Gaokun3 DP0/DP1 probe/bring-up result");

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
    ec.irq = uint8_t(__atomic_load_n(&gDpIrq,__ATOMIC_ACQUIRE));
    // DP_ONLY programs all four lanes. A mixed USB/DP mux cannot use it.
    if (ec.mux != 2u || GaokunDp::gaokunDpProbeGate(1u, ec, dpUsbBusy()) !=
        GaokunDp::DpProbeStatus::Ok) return;
    const auto portOwner = gaokun_ext_usb_owner(dpIndexNow());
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

// Called once by the primary framebuffer startup, before the offline
// display allocates its default surface. Allocation only, no MMIO or PHY.
extern "C" void gaokun_dp_reserve_scanout(void) {
    const int rc=nativeAllocate();
    IOLog("GK3DP-R42b: early scanout rc=%d fb_cap=%u\n",rc,nativeCapacity());
}

// Only after Cover aborts a failed publication and verifies halt. Never on HPD.
extern "C" bool gaokun_dp_usb_aborted(unsigned index, unsigned halted) {
    if (index>=2u || !halted || gaokun_ext_usb_owner(index) != kGaokunExtUsbCover) return false;
    uint32_t expected = kLaneUsb;
    return __atomic_compare_exchange_n(&gDpPorts[index].lane,&expected,kLaneIdle,false,
                                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

// Queueing is distinct from owning the lanes. If USB3 initialized first,
// dpWatchUsb needs a pending mode before it can park an idle Cover PHY.
// dpSchedule still refuses USB-owned lanes and only the watcher can park
// them, after rechecking the route, owner and both companion ports.
static bool dpCanQueueQhd() {
    const auto lane=__atomic_load_n(&gDpPorts[dpIndexNow()].lane,__ATOMIC_ACQUIRE);
    if (lane==kLaneIdle) return true;
    return lane==kLaneUsb && gaokun_ext_usb_owner(dpIndexNow())==kGaokunExtUsbCover &&
           !dpUsbStorageMode();
}

extern "C" void gaokun_dp_ec_update(unsigned port, unsigned cc, unsigned mux,
                                    unsigned pin, unsigned hpd, unsigned irq) {
    if (port >= 2u) return;
    uint32_t bg = 0;
    if (!PE_parse_boot_argn(GaokunDp::kDpProbeBootArg, &bg, sizeof(bg)) || bg < 1u || bg > 4u)
        return;
    if (port && bg==4u) return; // original C0-only 1080p profile
    GaokunDp::GkDpEcState ec{};
    ec.valid = true;
    ec.cc = uint8_t(cc & 3u);
    ec.mux = uint8_t(mux & 3u);
    ec.pin = uint8_t(pin & 15u);
    ec.hpd = uint8_t(hpd & 1u);
    ec.irq = uint8_t(irq & 1u);
    const auto wire=dpRoute(ec,port);
    __atomic_store_n(&gDpPorts[port].wire,wire,__ATOMIC_RELEASE);
    const auto previous=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    const auto oldPort=dpIndex(previous);
    const bool selecting=port!=oldPort;
    if (selecting) {
        // EC is the sole route writer. Never let a USB-only sample from
        // the other port mask a DP disconnect or interrupt a live session.
        if (ec.mux!=2u || !ec.hpd || ec.cc>=2u ||
            (((previous>>2)&3u)==2u && (previous&0x100u))) return;
        uint32_t idle=0;
        if (!__atomic_compare_exchange_n(&gDpThreadStarted,&idle,2u,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return;
        const auto oldLane=__atomic_load_n(&gDpPorts[oldPort].lane,__ATOMIC_ACQUIRE);
        if ((oldLane!=kLaneIdle && oldLane!=kLaneUsb) ||
            __atomic_load_n(&gDpPorts[oldPort].parked,__ATOMIC_ACQUIRE)) {
            __atomic_store_n(&gDpThreadStarted,0u,__ATOMIC_RELEASE);
            return;
        }
    }
    __atomic_store_n(&gDpIrq, unsigned(ec.irq), __ATOMIC_RELEASE);
    const uint32_t route = dpRecordRoute(wire);
    if (selecting) __atomic_store_n(&gDpThreadStarted,0u,__ATOMIC_RELEASE);
    // R41: EC thread is the sole route writer. Queue the selected mode at boot
    // and on physical replug (new route generation after 3 stable samples).
    // Manual cancel (run=0) or IRQ on the same route never re-arms.
    static uint32_t candidate=0, samples=0;
    if (bg==3u && ec.mux==2u && ec.hpd==1u && ec.cc<2u && (ec.pin==3u || ec.pin==9u)) {
        if (route!=candidate) { candidate=route; samples=0; }
        if (samples<3u) ++samples;
        uint64_t ns=0;
        absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
        uint32_t unset=0;
        __atomic_compare_exchange_n(&gFirstDpMs,&unset,unsigned(ns/1000000ull),false,
                                    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        const uint32_t lastArmed=__atomic_load_n(&gDpBootRoute,__ATOMIC_ACQUIRE);
        if (samples==3u && route!=lastArmed && dpCanQueueQhd() &&
            !__atomic_load_n(&gDpThreadStarted,__ATOMIC_ACQUIRE)) {
            // Replace only a stale generation or an empty command. A concurrent
            // sysctl write wins even if it arrived after the idle checks above.
            const uint32_t generation=route&~kDpRouteMask;
            const unsigned target=port && !__atomic_load_n(&gDp1Presented,__ATOMIC_ACQUIRE) ? 1u : 10u;
            uint32_t token=__atomic_load_n(&gDpCommand,__ATOMIC_ACQUIRE);
            if ((!token || (token&~kDpRouteMask)!=generation) &&
                __atomic_compare_exchange_n(&gDpCommand,&token,generation|target|(target==1u?kAutoAux:0u),false,
                                            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                __atomic_store_n(&gDpBootRoute,route,__ATOMIC_RELEASE);
                __atomic_store_n(&gDpSwitchEnabled,1u,__ATOMIC_RELEASE);
                IOLog("GK3DP-R42: auto-arm c%u mode=%u ms=%u route=%u\n",
                      port,target,unsigned(ns/1000000ull),route);
            }
        }
    } else if (bg==3u) {
        candidate=0; samples=0;
    }
    // Only explicit opt-in gk-dp-probe=4 auto-arms M3B (mode=4) once at boot
    // when C0 is already in DP-only mode (mux=2, hpd=1) and USB3 is not busy.
    if (port==0u && bg == 4u && ec.mux == 2u && ec.hpd == 1u && ec.cc < 2u && !dpUsbBusy()) {
        static uint32_t sAutoArmed = 0;
        uint32_t zero = 0;
        if (__atomic_compare_exchange_n(&sAutoArmed, &zero, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            unsigned empty=0;
            if (!__atomic_compare_exchange_n(&gDpCommand,&empty,(route & ~kDpRouteMask) | 4u,
                                             false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return;
            __atomic_store_n(&gDpSwitchEnabled, 1u, __ATOMIC_RELEASE);
        }
    }
    dpSchedule();
}
