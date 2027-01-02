// SPDX-License-Identifier: BSD-2-Clause-Patent
// One boot, one CB0 lease, one compositor. Neither the register windows nor
// the CP-private pages are BO handles. CB1 remains owned by GaokunPlan.
#include "../../board/gaokun3/native/GaokunBootArgs.h"
#include "GaokunDesktop.h"
#include "GaokunKit.h"
#include "GaokunCp.h"
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "NativeAdrenoABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include "GaokunGpuPerfStats.h"
#include "GaokunGpuIfpc.h"
#include <sys/errno.h>
#if GK3_MAIN
#include "NativeAdrenoPreempt.h"
#include <kern/thread.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include "GaokunCache.h"
#include "GaokunPreflight.h"
#include "GaokunNativeMetal.h"
#include "GaokunLiveRotate.h"
#include "GaokunUbwcProbe.h"
#include "GaokunUbwcTrial.h"
#include "../../board/gaokun3/native/GaokunReadBus.h"
#include "../../board/gaokun3/native/GaokunRscVoter.h"
#include "../../board/gaokun3/native/GaokunOrphanGdsc.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>
#include "../../board/gaokun3/display/GaokunDpuPacked.h"
#include "../../board/gaokun3/display/GaokunPanelMode.h"
#include "GaokunCoherence.h"
#include "../../board/gaokun3/display/GaokunScale.h"
namespace gkpreflight { Gate gate{}; }
namespace gkproof { uint64_t activeEnd=sharedEnd; }
namespace gkcache {
Counters stats{};
Counters wcAudit{};
static unsigned requested;
}
#endif
#if GK3_WC_BUDGET
#include <mach/vm_statistics.h>
#include <vm/vm_kern_xnu.h>
#include <pexpert/pexpert.h>
extern "C" volatile uint32_t native_adreno_pool_stats[8];
#endif

extern "C" {
void gaokun_gpu_log(const char *,...) __attribute__((format(printf,1,2)));
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void publishInit() __asm__("__GLOBAL__sub_I_NativeAdrenoPublish.cpp");
void acceleratorInit() __asm__("__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp");
IOService *native_adreno_accelerator_allocate();
unsigned native_adreno_accelerator_instance_size();
#if GK3_MAIN
unsigned native_adreno_userclient_base_size();
#endif
IOService *native_adreno_published_service();
IOReturn native_adreno_publish(NativeAdrenoVm *,NativeAdrenoSubmit *,NativeAdrenoRing *,
    const NativeAdrenoRingClock *,const NativeAdrenoTimer *,const NativeAdrenoAbiDeviceInfo *,uint32_t,uint32_t);
uint32_t gk_metal_stage;
extern uint32_t gk_ws_map_bits, gk_ws_map_pid;
extern volatile uint32_t native_adreno_method_stats[20][4];
extern volatile uint32_t native_adreno_pool_stats[8];
extern volatile uint64_t native_adreno_import_diag[10];
extern volatile uint64_t native_adreno_wait_outer[4];
void gaokun_wait_sample(char *,size_t);
bool gaokun_desktop_live(void);
extern uint32_t gk_present[6];
#if GK3_MAIN
extern volatile uint32_t native_adreno_client_stats[5][6];
extern volatile uint32_t gaokun_import_unlock_stats[6];
extern volatile uint64_t native_adreno_submit_phase[7],native_adreno_cache_stats[5];
extern uint32_t gk_query[4];
extern volatile uint32_t native_adreno_io_coherent,native_adreno_coherent_skips[4];
extern volatile uint32_t native_adreno_walk_coherent[3];
extern bool gaokun_normal_dram(const NativeAdrenoMemory *);
const NativeAdrenoMemory *gaokun_coherent_output=nullptr;
extern uint32_t gk_fast_query[5], gk_fast_enabled;
unsigned gaokun_gpu_cost_sample(char (*)[96]);
unsigned gaokun_idle_frames_sample(char (*)[96],bool,bool);
void gaokun_acquire_sample(unsigned *,unsigned *);
bool gaokun_perf_power_telemetry(uint32_t *,uint32_t *,uint32_t *,uint32_t *,uint32_t *);
void gaokun_dcvs_thermal_state(unsigned *,unsigned *);
unsigned gaokun_runtime_hz(void);
#endif
void gaokun_gpu_sample(char (*)[96]);
void gaokun_client_sample(char *,size_t);
bool native_adreno_fences(uint32_t *,uint32_t *);
bool gaokun_ifpc_active(void);
void gaokun_ifpc_stats(gaokun::ifpc::BurstLeaseStats *);
}

namespace gaokun {
CpPlatform runtimeCp(Platform &);
void armIfpc(Platform &, NativeAdrenoRing &);
namespace {
constexpr uint64_t desktopLimit(const Device &d) {
    return d.in.command.bytes==priority::bytes ? ringVa+priority::bytes : sqeVa+0xb000;
}
// SC8280XP, as recorded by MSM_GET_PARAM in board/a690-msm.json.
constexpr NativeAdrenoAbiDeviceInfo info={0x06090000,0x400000,0,0x1fffffffff000ULL,
    0x20000000,0x60000000,16,6,1,4,NativeAdrenoDeviceClientIova,0};
static_assert(info.va_start+info.va_size<ringVa && ringVa+priority::bytes<(1ULL<<34));
struct Desktop {
    NativeAdrenoTablePages pages;
    NativeAdrenoSmmuContext smmu;
    NativeAdrenoVm vm;
    NativeAdrenoSubmit submit;
    NativeAdrenoTimer timer;
    Device *device;
    Platform *platform;
    NativeAdrenoRing *ring;
};
Desktop *desktop;
Desktop *published;
IOService *publishedAcc;
perfstats::Tracker perfTracker{};
#if GK3_MAIN
IOLock *gGdscLock = nullptr;
gdsc::SweepReport gGdscReport{};

void sweepOrphanGdscs(bool allowCollapse) {
    IOLock *lock = __atomic_load_n(&gGdscLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        IOLock *fresh = IOLockAlloc();
        if (!fresh) return;
        IOLock *expected = nullptr;
        if (!__atomic_compare_exchange_n(&gGdscLock, &expected, fresh, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            IOLockFree(fresh);
            lock = expected;
        } else {
            lock = fresh;
        }
    }
    IOLockLock(lock);
    if (allowCollapse && gGdscReport.collapsedRun) {
        IOLockUnlock(lock);
        return;
    }
    if (!allowCollapse && gGdscReport.probed) {
        IOLockUnlock(lock);
        return;
    }
    for (unsigned i = 0; i < gdsc::kCandidateCount; ++i) {
        const auto &c = gdsc::kCandidates[i];
        IODeviceMemory *mem = IODeviceMemory::withRange(c.pagePa, gdsc::kGccPageSize);
        const IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache |
                                  (allowCollapse ? 0u : kIOMapReadOnly);
        IOMemoryMap *map = mem ? mem->map(opts) : nullptr;
        if (mem) mem->release();
        const bool ok = map && map->getVirtualAddress() &&
                        map->getPhysicalAddress() == c.pagePa &&
                        map->getLength() == gdsc::kGccPageSize &&
                        (map->getMapOptions() & kIOMapCacheMask) == kIOMapInhibitCache &&
                        (allowCollapse || (map->getMapOptions() & kIOMapReadOnly));
        if (!ok) {
            if (map) map->release();
            gGdscReport.items[i] = {};
            gGdscReport.items[i].status = gdsc::Status::IoError;
            continue;
        }
        auto *regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        auto rd = [&](uint32_t off) -> uint32_t {
            if ((off & 3u) || off >= gdsc::kGccPageSize) return UINT32_MAX;
            const uint32_t v = regs[off / 4u];
            __asm__ volatile("dsb ld" ::: "memory");
            return v;
        };
        auto wr = [&](uint32_t off, uint32_t val) {
            if (!allowCollapse || (off & 3u) || off >= gdsc::kGccPageSize) return;
            regs[off / 4u] = val;
            __asm__ volatile("dsb sy" ::: "memory");
        };
        auto delay = [](unsigned us) { IODelay(us); };
        gGdscReport.items[i] = gdsc::processCandidate(c, allowCollapse, rd, wr, delay);
        map->release();
    }
    gGdscReport.probed = true;
    if (allowCollapse) gGdscReport.collapsedRun = true;
    IOLockUnlock(lock);
}

rsc::UncoreDemand sampleUncoreDemand(uint64_t nowUs) {
    rsc::UncoreDemand d{};
    d.nowUs = nowUs;
    d.panelHz = ::gaokun_runtime_hz();
    d.perfValid = gaokun_perf_power_telemetry(&d.eKHz, &d.pKHz, &d.l3KHz,
                                              &d.eBusyPermille, &d.pBusyPermille);
    unsigned gpuLv = 0u, gpuTemp = 0u;
    gaokun_dcvs_thermal_state(&gpuLv, &gpuTemp);
    d.gpuLevel = gpuLv;
    ifpc::BurstLeaseStats ifpcStats{};
    gaokun_ifpc_stats(&ifpcStats);
    d.gpuIfpcActive = (ifpcStats.active != 0u);
    d.gpuOobHeld = (ifpcStats.oobHeld != 0u);
    return d;
}

void tickUncoreDemand(uint64_t nowUs) {
    auto *s = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
    if (!s || !s->platform || !s->device || s->device->poisoned) return;
    const uint32_t mask = getUncoreStepMask();
    if (!(mask & (rsc::kStepMc0Sh0 | rsc::kStepCxSn | rsc::kStepMx))) return;
    (void)updateUncoreDemand(s->platform->rsc, *s->device, sampleUncoreDemand(nowUs));
}
#endif
void publishPerfStats(const perfstats::Interval &interval, bool busyValid, uint32_t recoveries, uint64_t nowUs, bool force) {
#if GK3_MAIN
    if (nowUs) tickUncoreDemand(nowUs);
#endif
    auto *acc = __atomic_load_n(&publishedAcc, __ATOMIC_ACQUIRE);
    if (!acc) return;
    const uint32_t usedMiB = __atomic_load_n(&native_adreno_pool_stats[3], __ATOMIC_RELAXED);
    const uint64_t pool = NativeAdrenoMemory::poolBytes();
    perfstats::Snapshot snap{};
    if (!perfTracker.observe(interval, busyValid, nowUs, usedMiB, pool, recoveries, snap, force))
        return;
    ifpc::BurstLeaseStats ifpcStats{};
    gaokun_ifpc_stats(&ifpcStats);
    const bool showIfpc = (ifpcStats.active || ifpcStats.sets || ifpcStats.errs);
    auto *dict = OSDictionary::withCapacity(showIfpc ? 13 : 4);
    if (!dict) return;
    auto putNum = [&](const char *key, uint64_t val, unsigned bits) {
        if (auto *num = OSNumber::withNumber(val, bits)) {
            dict->setObject(key, num);
            num->release();
        }
    };
    if (snap.utilValid)
        putNum("Device Utilization %", snap.deviceUtilPct, 32);
    putNum("In use system memory", snap.inUseBytes, 64);
    putNum("Alloc system memory", snap.allocBytes, 64);
    putNum("recoveryCount", snap.recoveryCount, 32);
    if (showIfpc) {
        putNum("GaokunIfpcActive", ifpcStats.active, 32);
        putNum("GaokunIfpcOobHeld", ifpcStats.oobHeld, 32);
        putNum("GaokunIfpcHoldMs", ifpcStats.idleHoldoffMs, 32);
        putNum("GaokunIfpcSets", ifpcStats.sets, 32);
        putNum("GaokunIfpcClears", ifpcStats.clears, 32);
        putNum("GaokunIfpcGxOff", ifpcStats.gxWasOff, 32);
        putNum("GaokunIfpcErrs", ifpcStats.errs, 32);
        putNum("GaokunIfpcWaitUsMax", ifpcStats.setWaitUsMax, 32);
        putNum("GaokunIfpcWaitUsTotal", ifpcStats.setWaitUsTotal, 32);
    }
    acc->setProperty("PerformanceStatistics", dict);
    dict->release();
}
#if GK3_MAIN
// Inside the existing CB0 aperture but outside the client's VA range, with
// seven unmapped guard pages before the CP. No extra MMIO or context bank.
constexpr uint64_t nmBase = ringVa - 0x10000;
static_assert(info.va_start==gkproof::frameBase &&
              info.va_start+info.va_size==gkproof::isolatedEnd &&
              gkproof::isolatedEnd+nm::live::page==nm::blit::ib);
static_assert(info.va_start+info.va_size <= nmBase &&
              nmBase+nm::roBytes+nm::rwBytes < ringVa);
struct NmPort {
    NativeAdrenoVm &vm;
    NativeAdrenoRing &ring;
    NativeAdrenoRingClock clock;
    Platform &p;
    // The ring clock rejects calls after an IRQ fault. Measure the return
    // path without touching the GPU, the fence page or the owner health gate.
    static uint64_t monotonicUs() {
        uint64_t ns=0;
        absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
        return ns/1000;
    }
    bool normal(const NativeAdrenoMemory &m) const {return gaokun_normal_dram(&m);}
    bool ready() const {
        auto &d=*p.device;
        return d.step==Step::CpVerified && !d.poisoned && d.claimed && d.retain &&
            p.gpuAllowed && !faulted(p.events) && !d.owner.healthy(d.owner.cookie) &&
            !vm.poisoned() && !ring.poisoned() && !ring.outstanding() &&
            !desktop->smmu.observe();
    }
};
#include "GaokunPackedBus.inc"
#include "GaokunLivePresent.inc"
#include "GaokunPerProcVm.inc"
nm::Probe<NativeAdrenoMemory> *nmProbe;
nm::RotateProbe<NativeAdrenoMemory> *rotation;
static_assert(coh::base+coh::step+coh::bytes<info.va_start);
coh::Probe<NativeAdrenoMemory> *dataProof;
unsigned cohRequested=0;
int qualifyData(Platform &p,Cp &cp,NativeAdrenoRingClock clock) {
    if(dataProof || nmProbe || rotation || published || native_adreno_io_coherent ||
       native_adreno_walk_coherent[0])return -230;
    dataProof=new coh::Probe<NativeAdrenoMemory>;
    if(!dataProof)return 0;
    NmPort port{desktop->vm,cp.ring,clock,p};
    auto &r=dataProof->result;
    const auto rc=dataProof->execute(port,cp.trialFence);
    gaokun_gpu_log("COHD rc=%u n=%u cold=%u/%u read=%u write=%u",unsigned(rc),r.attempts,
                   r.staleRead,r.staleWrite,r.read,r.write);
    if(rc==coh::Unsafe || !port.ready())return -231;
    if(rc!=coh::Data)return 0;
    // CP_MEMCPY alone does not exercise UCHE or a graphics end-of-pass
    // clean. Test actual NM0 and NM1 output on WB-IS before any import.
    nmProbe=new nm::Probe<NativeAdrenoMemory>;
    if(!nmProbe) {r.status=coh::Setup;return 0;}
    nmProbe->coherent=true;
    const int test=nmProbe->execute(port,nmBase,cp.ring.completedFence());
    r.shader=nmProbe->completed;
    gaokun_gpu_log("COHG rc=%d done=%u retired=%u",test,r.shader,unsigned(nmProbe->retired));
    if(!nmProbe->retired || !port.ready()) {r.status=coh::Unsafe;return -232;}
    if(test || r.shader!=2) {r.status=coh::Mismatch;return 0;}
    r.status=coh::Shader;
    return 0;
}
// Before IOKit publication, lease the same temporary VA hole as NMR. A
// mismatched but retired result still permits the known packed desktop.
// Uncertain DMA never hands its buffers or ring to a second owner.
using PackProbe=nm::RotateProbe<NativeAdrenoMemory,nm::tile::Frame>;
PackProbe *packProof=nullptr;
char packRow[96]{};
unsigned packDone=0;
int runPack(Platform &p,Cp &cp,NativeAdrenoRingClock clock) {
    constexpr auto base=info.va_start+info.va_size+nm::screen::page;
    static_assert(base+PackProbe::inputBytes+nm::screen::page+PackProbe::outputBytes<nmBase);
    if (packProof || rotation || nmProbe || dataProof || published)return -232;
    packProof=new PackProbe;
    if(!packProof)return -233;
    NmPort port{desktop->vm,cp.ring,clock,p};
    gaokun_gpu_log("UBP begin trial=%u hbb=15",cp.trialFence);
    auto &job=*packProof;
    const int rc=job.execute(port,base,cp.trialFence);
    const auto &r=job.result;
    snprintf(packRow,sizeof(packRow),"UBP rc=%d px=%u bad=%u mf=%u g=%u ret=%u us=%llu",
             rc,r.pixels,r.bad,r.flags,r.guard,unsigned(job.retired),(unsigned long long)job.elapsedUs);
    __atomic_store_n(&packDone,1U,__ATOMIC_RELEASE);
    gaokun_gpu_log("%s",packRow);
    if(job.retired && port.ready())return 0;
    p.device->poisoned=1;
    p.device->detail=rc ? rc : -234;
    return -234;
}
int runRotation(Platform &p,Cp &cp,NativeAdrenoRingClock clock) {
    constexpr auto base=info.va_start+info.va_size+nm::screen::page;
    static_assert(base+nm::screen::extent < nmBase);
    if (rotation || nmProbe || published) return -224;
    rotation=new nm::RotateProbe<NativeAdrenoMemory>;
    if (!rotation) return -225;
    NmPort port{desktop->vm,cp.ring,clock,p};
    gaokun_gpu_log("NMR begin trial=%u RGhA 2560x1600->1600x2560",cp.trialFence);
    const int rc=rotation->execute(port,base,cp.trialFence);
    const auto &r=rotation->result;
    gaokun_gpu_log("NMR seq=%u seen=%u dw=%u us=%llu",rotation->seq,rotation->seen,
        rotation->words,(unsigned long long)rotation->elapsedUs);
    gaokun_gpu_log("NMR end=%d px=%u bad=%u guard=%u f=%08X freed=%u",rc,r.pixels,
        r.bad,r.guard,r.fence,unsigned(rotation->retired));
    if (rc) {
        const auto &e=p.events;
        gaokun_gpu_log("NMR fault irq=%u failed=%x seen=%x stop=%u",
            __atomic_load_n(&e.first,__ATOMIC_ACQUIRE),__atomic_load_n(&e.failed,__ATOMIC_ACQUIRE),
            __atomic_load_n(&e.seen,__ATOMIC_ACQUIRE),__atomic_load_n(&e.stopping,__ATOMIC_ACQUIRE));
    }
    // A retired, mismatched image is a failed test but no longer owns any
    // DMA memory. Keep Turnip usable. Never hand off uncertain completion.
    if (rotation->retired && port.ready()) return 0;
    p.device->poisoned=1;
    p.device->detail=rc ? rc : -226;
    return -226;
}
int runNativeMetal(Platform &p,Cp &cp,NativeAdrenoRingClock clock,bool computeOnly) {
    if (nmProbe || rotation || published) return -221;
    nmProbe = new nm::Probe<NativeAdrenoMemory>;
    if (!nmProbe) return -222;
    NmPort port{desktop->vm,cp.ring,clock,p};
    gaokun_gpu_log(computeOnly ? "NM14 compute trial=%u" : "NM14 begin trial=%u",cp.trialFence);
    int rc=nmProbe->execute(port,nmBase,cp.trialFence,computeOnly);
    const auto &result=nmProbe->result;
    char line[nm::runner::kA690CanaryRunnerLogBytes]{};
    nm::runner::formatA690CanaryRunnerLog(result,line,sizeof(line));
    gaokun_gpu_log("%s",line);
    gaokun_gpu_log("NM14 end=%d done=%u seq=%u/%u dw=%u/%u",rc,nmProbe->completed,
                   result.fenceSeq[0],result.fenceSeq[1],result.ibDwords[0],result.ibDwords[1]);
    if (rc) {
        // wait() can also exit early via idle(). Capture only software state.
        // Never inspect an in-flight BO or a potentially fenced GX window.
        const auto &e=p.events;
        gaokun_gpu_log("NM14 fault observed=%u irq=%u failed=%x seen=%x stop=%u",
            nmProbe->observed,__atomic_load_n(&e.first,__ATOMIC_ACQUIRE),
            __atomic_load_n(&e.failed,__ATOMIC_ACQUIRE),__atomic_load_n(&e.seen,__ATOMIC_ACQUIRE),
            __atomic_load_n(&e.stopping,__ATOMIC_ACQUIRE));
        // No second doorbell, no mapping reuse and no user client after an
        // uncertain result. Keep all descriptors and the original evidence.
        p.device->poisoned=1;
        p.device->detail=rc;
        return -223;
    }
    return 0;
}
#endif
}
#if GK3_MAIN
} // namespace gaokun
#include "GaokunPreempt.inc"
#include "GaokunPower.inc"
#include "GaokunRecovery.inc"
namespace gaokun {
#endif
int programDesktopBank(Device &d) {
    // CB numbers are fixed. ASIDs are selected after reading all ten TTBRs
    // on this boot. Never reuse an ID that resolve() deliberately skipped.
    if(desktop)return -219;
    const auto &lease=d.lease;
    if(!validLease(lease.slots,lease.asids) ||
       d.bank[0].ctx.asid!=lease.asids[0] || d.bank[1].ctx.asid!=lease.asids[1]) {
        gaokun_gpu_log("ASID mismatch lease=%u,%u context=%u,%u",
            lease.asids[0],lease.asids[1],d.bank[0].ctx.asid,d.bank[1].ctx.asid);
        return -201;
    }
    auto *s=new Desktop;
    if(!s)return -202;
    desktop=s; // Pin even after an incomplete hardware write.
    s->device=&d;
    auto &b=d.bank[0];
    auto &mmu=s->smmu;
    const auto limit=desktopLimit(d);
    const auto rc=mmu.prepare(&s->pages,0,0,limit,limit/4096,0,b.ctx.asid,4096,36,34);
    if(rc || mmu.program(&d.lease.io)) {
        gaokun_gpu_log("CB0 prepare=%x program=%u",unsigned(rc),unsigned(mmu.programStatus()));
        return -203;
    }
    b.ctx=*mmu.configuration();
    b.program=*mmu.programResult();
    b.ctx.id0=b.program.id0;
    b.ctx.id2=b.program.id2;
    return 0;
}
int checkDesktopBank(Device &d) {
    if(!desktop || desktop->device!=&d || !d.claimed || d.poisoned ||
       d.step!=Step::Translation || d.owner.healthy(d.owner.cookie))return -204;
    auto &mmu=desktop->smmu;
    ArmSmmu4KLiveResult audit{};
    if(mmu.observe() || mmu.configuration()->lower!=d.bank[0].ctx.lower ||
       ArmSmmu4KLiveAudit(mmu.arena(),mmu.stateHandle(),nullptr,0,&audit))return -205;
    return 0;
}
int attachDesktopBank(Device &d,const ArmSmmu4KRange *fixed,size_t count) {
    if(checkDesktopBank(d))return -206;
    // Both banks are programmed but the streams have not been connected.
    // Compare hardware readback with the lease, not with a previous boot.
    unsigned live[2]{};
    for(unsigned n=0;n<2;++n) {
        const auto &bank=d.bank[n];
        const auto &result=bank.program;
        live[n]=unsigned(result.readback.ttbr0>>48);
        if(!result.readback_valid || !result.enabled || live[n]!=d.lease.asids[n] ||
           bank.ctx.asid!=live[n]) {
            gaokun_gpu_log("ASID readback mismatch CB%u lease=%u context=%u hw=%u valid=%u enabled=%u",
                n,d.lease.asids[n],bank.ctx.asid,live[n],result.readback_valid,result.enabled);
            return -220;
        }
    }
    gaokun_gpu_log("ASID readback CB0=%u CB1=%u",live[0],live[1]);
    auto &b=d.bank[0];
    auto &s=*desktop;
    if(s.smmu.attach(b.routes,b.count))return -207;
    b.state=*s.smmu.streamsHandle();
    b.report=*s.smmu.streamResult();
    NativeAdrenoVmRegion lower{&s.pages,s.smmu.arenaHandle(),s.smmu.stateHandle()};
    auto rc=s.vm.attach(&d.lease.io,&b.ctx,&b.state,&lower,nullptr,262144,524288);
    if(!rc)rc=s.vm.installCp(fixed,count);
    if(!rc)gaokun::perproc::saveCpFixed(fixed,count,d.lease.asids[0],d.lease.asids[1]);
    const size_t leaves=s.smmu.stateHandle()->tables.leaf_pages;
    const size_t expectedLeaves=count==5 ? 22u+(priority::bytes-commandBytes)/4096 :
        (A690GmuEnableIfpc ? 22u : 21u);
    gaokun_gpu_log("CB0 dynamic rc=%x tables=%lu leaves=%lu",unsigned(rc),
        (unsigned long)s.pages.pageCount(),(unsigned long)leaves);
    return rc || leaves!=expectedLeaves || s.smmu.observe() ? -208:0;
}
int startDesktop(Platform &,Cp &,NativeAdrenoRingClock,int (*)(void *,uint32_t,uint32_t *));
int startDesktop(Platform &p,Cp &cp,NativeAdrenoRingClock clock,int (*read)(void *,uint32_t,uint32_t *)) {
    if(!desktop || desktop->device!=p.device || p.device->step!=Step::CpVerified ||
       p.zap.stage!=Zap::TrustCleared || faulted(p.events) || !cp.trialFence ||
       cp.ring.completedFence()!=cp.trialFence || cp.seen!=cp.trialFence ||
       cp.check.src_errors || cp.check.dst_errors || cp.check.guard_errors)return -209;
#if GK3_MAIN
    unsigned nmTest=0,bo=0,cache=0;
    const bool legacyCache=PE_parse_boot_argn("gaokun-gpu-cache",&cache,sizeof(cache));
    const bool liveCache=GK_BOOT_ARG("gk-bo",&bo,sizeof(bo));
    bool indexed=false,flexRequest=false,pairedImports=false;
    if (GK_BOOT_ARG("gaokun-nm",&nmTest,sizeof(nmTest))) {
        if (nmTest==4 || nmTest==5 || nmTest==6) {
            constexpr auto base=info.va_start+info.va_size+nm::live::page;
            static_assert(base+nm::live::pairExtent+nm::live::page<nmBase);
            unsigned halfMode=1;
            if (PE_parse_boot_argn("fb-half",&halfMode,sizeof(halfMode)) && halfMode==2) {
                unsigned pair=0,hz=0,irq=0,want=0,boost=0,rate=0,queue=0;
                GK_BOOT_ARG("gk-pair",&pair,sizeof(pair));
                PE_parse_boot_argn("gaokun-dpu-hz",&hz,sizeof(hz));
                PE_parse_boot_argn("gk-coh",&want,sizeof(want));
                GK_BOOT_ARG("gk-fb-irq",&irq,sizeof(irq));
                GK_BOOT_ARG("gk-dcvs",&boost,sizeof(boost));
                PE_parse_boot_argn("vsync",&rate,sizeof(rate));
                if(GaokunPanelMode::pack(pair)) {
                    if(nmTest==6 && liveCache && bo==5 && !legacyCache && !hz && !want &&
                       boost==1 && irq==1 && (rate==60 || rate==120) && PackedBus::console() &&
                       GK_BOOT_ARG("gkq",&queue,sizeof(queue)) && queue==1) {
                        if(const int rc=runPack(p,cp,clock))return rc;
                        unsigned cpus=0;
                        if(pair==6 && packProof && packProof->retired && packProof->result.good() &&
                           GK_BOOT_ARG("gk8",&cpus,sizeof(cpus)) && cpus==2)
                            __atomic_store_n(&trialQualified,1u,__ATOMIC_RELEASE);
                    }
                }
                // Pair 7 leases the existing RGB565 pages. No UBWC trial,
                // deferred mapping, descriptor-walk or console policy change.
                if(GaokunPanelMode::imports(pair)) {
                    unsigned cpuMode=0;
                    pairedImports=nmTest==6 && liveCache && bo==5 && !legacyCache &&
                        !hz && !want && boost==1 && irq==1 && (rate==60 || rate==120) &&
                        GK_BOOT_ARG("gk8",&cpuMode,sizeof(cpuMode)) && cpuMode==2 &&
                        GK_BOOT_ARG("gkq",&queue,sizeof(queue)) && queue==1 &&
                        PackedBus::console();
                    if(!pairedImports)return -233;
                }
                const unsigned pairModeRaw=pair;
                pair=GaokunPanelMode::scanout(pair);
                livePanel=new LivePanel;
                if (livePanel) {
                    livePanel->descriptorRequested=pairedImports && GaokunPanelMode::descriptor(pairModeRaw);
                    livePanel->postFenceRequested=pairedImports && GaokunPanelMode::postFence(pairModeRaw);
                    unsigned fb8=0;
                    livePanel->bgraRequested=livePanel->postFenceRequested &&
                        PE_parse_boot_argn("ca-fb-8bit",&fb8,sizeof(fb8)) && fb8==1;
                    unsigned flow=0;
                    unsigned liveWake=0;
                    const bool adaptive=PE_parse_boot_argn("gkl",&liveWake,sizeof(liveWake)) && liveWake==1;
                    livePanel->flow=livePanel->postFenceRequested && !livePanel->bgraRequested &&
                        PE_parse_boot_argn("gkh",&flow,sizeof(flow)) &&
                        (flow==1 || ((flow>=2 && flow<=8) && adaptive));
                    livePanel->nativeView=livePanel->flow && flow>=2;
                    livePanel->softwareView=livePanel->flow && flow>=3;
                    livePanel->guardStream=livePanel->flow && flow>=4;
                    unsigned postResizeArg=1u;
                    GK_BOOT_ARG("gk-post-resize",&postResizeArg,sizeof(postResizeArg));
                    livePanel->postResize=livePanel->guardStream && postResizeArg!=0u;
                    livePanel->blitRequested=livePanel->flow && flow>=5;
                    livePanel->preserveSeed=livePanel->flow && flow>=6;
                    /* gkh=8 is the M9 flow: GMEM binning + private color UBWC4 in the signed plugin. Keep the full flow ladder and
                     * the tile-mode policy request set for it too; only the plugin knows whether a given allocation is tiled/GMEM. */
                    livePanel->tileMode=livePanel->flow && (flow==7 || flow==8);
                    livePanel->guard120=livePanel->flow && flow==7;
                    livePanel->orderedScan=livePanel->flow && flow==8;
                    gkcache::stats.profileImports=livePanel->flow && adaptive;
                    livePanel->scan.intervals.enabled=livePanel->postFenceRequested;
                    livePanel->clock=clock;
                    livePanel->parallel=nmTest>=5;
                    livePanel->split=nmTest==6;
                    livePanel->timed=livePanel->split && boost==1;
                    // prepareCacheIndex requires an empty BO table. The
                    // panel's two persistent mappings must enter it too.
                    if(livePanel->timed && liveCache && (bo>=1 && bo<=5) && !legacyCache)
                        indexed=desktop->vm.prepareCacheIndex();
                    if(pairedImports && indexed) {
                        if(const int rc=qualifyData(p,cp,clock))return rc;
                    }
                    if(coh::requested(want,nmTest,livePanel->timed,indexed,irq==1)) {
                        cohRequested=1;
                        const int rc=qualifyData(p,cp,clock);
                        if(rc) {
                            p.device->poisoned=1;p.device->detail=rc;
                            return rc;
                        }
                        if(dataProof && dataProof->result.status==coh::Shader) {
                            gaokun_coherent_output=&livePanel->job.rw;
                            __atomic_store_n(&native_adreno_io_coherent,1u,__ATOMIC_RELEASE);
                        }
                    }
                    livePanel->pairRequested=livePanel->timed && indexed && irq==1 &&
                        !want && !hz && (pair>=1 && pair<=4);
                    if(livePanel->pairRequested && pair>=2) {
                        static_assert(base+nm::live::pairExtent+nm::live::page<packed::alias &&
                                      packed::gpu(1)+packed::bytes+nm::live::page<nmBase);
                        livePanel->flipRequested=true;
                        livePanel->asyncFlip=pair>=3;
                        flexRequest=(bo>=2 && bo<=5) && pair==4;
                        unsigned ubwcScan=0;
                        livePanel->ubwcScanRequested=PE_parse_boot_argn("gk-ubwc-scan",&ubwcScan,sizeof(ubwcScan)) && ubwcScan==1;
                        unsigned rotate=0;
                        livePanel->fullUbwcBus.rotateInDpu=livePanel->ubwcScanRequested && livePanel->orderedScan &&
                            PE_parse_boot_argn("gk-dpu-rot",&rotate,sizeof(rotate)) && rotate==1;
                        livePanel->ubwcScan.intervals.enabled=livePanel->ubwcScanRequested;
                        if((rate!=60 && rate!=120) ||
                           !PackedBus::console())livePanel->scan.fail(1);
                        else if(desktop->vm.installScanPair(livePanel->ubwcScanRequested))return -221;
                    }
                    if (!livePanel->job.prepare(desktop->vm,base,livePanel->pairRequested,!livePanel->flipRequested))
                        livePanel->halt(11);
                    else {
                        // Presenter::prepare() already flushed LUT + sentinels via vm.map();
                        // issueWith() flushes ro IB and acquire() invalidates rw/back outputs.
                        (void)desktop->vm.markKernelManaged(livePanel->job.readHandle);
                        (void)desktop->vm.markKernelManaged(livePanel->job.writeHandle);
                        if(livePanel->job.backHandle)
                            (void)desktop->vm.markKernelManaged(livePanel->job.backHandle);
                    }
                    if(cohRequested && native_adreno_io_coherent) {
                        if(livePanel->job.armed && desktop->vm.coherentOutput(livePanel->job.writeHandle)) {
                            livePanel->job.coherent=true;
                            dataProof->result.status=coh::Enabled;
                        } else gaokun_revoke_coherence();
                    }
                }
            }
            gaokun_gpu_log("NML armed=%u",unsigned(livePanel && livePanel->job.armed));
            if (desktop->vm.poisoned() || faulted(p.events))return -227;
        } else if (nmTest==3) {
            if (int rc=runRotation(p,cp,clock)) return rc;
        } else if (nmTest==1 || nmTest==2) {
            if (int rc=runNativeMetal(p,cp,clock,nmTest==2)) return rc;
        }
    }
#endif
    auto &s=*desktop;
    s.ring=&cp.ring;
    s.platform=&p;
    // Under IFPC (gk-ifpc=1), read GMU_ALWAYS_ON_COUNTER (CX/AO domain) for
    // NativeAdrenoMethodGetTimestamp so timestamp queries never wake GX.
    auto readGmuAoTimer = [](void *ctx, uint32_t off, uint32_t *out) -> int {
        auto &plat = *static_cast<Platform *>(ctx);
        if (!out || (off != NativeAdrenoTimer::gmuLowOffset() && off != NativeAdrenoTimer::gmuHighOffset()) ||
            !plat.held || !plat.clocksAllowed || faulted(plat.events) ||
            !plat.device || plat.device->poisoned || plat.device->owner.healthy(&plat))
            return -1;
        auto &gmuIo = plat.io[2];
        if (!gmuIo.read32 || !gmuIo.barrier || gmuIo.read32(gmuIo.cookie, off, out) ||
            gmuIo.barrier(gmuIo.cookie))
            return -1;
        return 0;
    };
    const NativeAdrenoTimeIo time = A690GmuEnableIfpc
        ? NativeAdrenoTimeIo{&p, readGmuAoTimer}
        : NativeAdrenoTimeIo{&p, read};
    const uint32_t timerSource = A690GmuEnableIfpc ? NativeAdrenoTimeGmu : NativeAdrenoTimeCp;
    if(s.submit.attach(&s.vm,s.ring) || s.timer.attach(&time,timerSource))return -210;
    // IOBufferMemoryDescriptor and vm_map_enter_upl_range both allocate in
    // KMEM_RANGE_ID_DATA_SHARED. Its size changes on every physical boot.
    // Bound only the up-front reservation, not the user VA or the CB0 lease.
    size_t poolMiB=768;
#if GK3_WC_BUDGET
    const size_t sharedMiB=kmem_range_id_size(KMEM_RANGE_ID_DATA_SHARED)>>20;
    constexpr size_t nonPoolMiB=512;
    const size_t budget=sharedMiB>nonPoolMiB ? sharedMiB-nonPoolMiB : 0;
    unsigned adaptive=1;
#if GK3_MAIN
    PE_parse_boot_argn("gaokun-wc-budget",&adaptive,sizeof(adaptive));
#endif
    if(adaptive==1 && poolMiB>budget)poolMiB=budget;
    gaokun_gpu_log("WC budget sharedMiB=%lu nonPoolMiB=%lu requestMiB=%lu",
        (unsigned long)sharedMiB,(unsigned long)(adaptive==1?nonPoolMiB:0),(unsigned long)poolMiB);
#endif
    // The ordinary scattered BO allocator also works without a pool.
    auto pool=poolMiB ? NativeAdrenoMemory::reservePool(36,poolMiB<<20) : kIOReturnNoSpace;
    if(!pool)pool=NativeAdrenoMemory::writeCombinePool();
    gaokun_gpu_log("WC pool MiB=%lu rc=%x",(unsigned long)(NativeAdrenoMemory::poolBytes()>>20),unsigned(pool));
    OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily");
    auto *key=OSSymbol::withCString("IOAccelerator");
    auto *base=key?OSMetaClass::getMetaClassWithName(key):nullptr;
    OSSafeReleaseNULL(key);
    if(!base || base->getClassSize()!=136 || native_adreno_accelerator_instance_size()!=136)return -211;
#if GK3_MAIN
    OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily");
    auto *ucKey=OSSymbol::withCString("IOGPUDeviceUserClient");
    auto *ucBase=ucKey?OSMetaClass::getMetaClassWithName(ucKey):nullptr;
    OSSafeReleaseNULL(ucKey);
    if(!ucBase || ucBase->getClassSize()!=304 || native_adreno_userclient_base_size()!=304)return -211;
#endif
    void *token=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!token)return -212;
    publishInit();
    acceleratorInit();
    if(OSMetaClass::postModLoad(token))return -213;
    if(s.vm.poisoned() || s.smmu.observe() || faulted(p.events))return -214;
#if GK3_MAIN
    unsigned prepare=0;
    if(PE_parse_boot_argn("gaokun-gpu-preflight",&prepare,sizeof(prepare)))
        gkpreflight::gate.setRequested(prepare);
    unsigned fast=0;
    if(PE_parse_boot_argn("gaokun-gpu-fence",&fast,sizeof(fast)) && fast==1)
        __atomic_store_n(&gk_fast_enabled,1u,__ATOMIC_RELEASE);
    unsigned roSkipArg=1u;
    GK_BOOT_ARG("gk-ro-unmap-skip",&roSkipArg,sizeof(roSkipArg));
    __atomic_store_n(&gkcache::stats.roSkip,roSkipArg?1u:0u,__ATOMIC_RELEASE);
    if(liveCache && (bo>=1 && bo<=5) && !legacyCache) {
        if(indexed && livePanel && livePanel->job.armed && s.vm.cacheIsolated()) {
            gkcache::stats.liveInputBytes=nm::live::inputBytes;
            const unsigned mode=cohRequested && !native_adreno_io_coherent ?
                gkcache::observe : gkcache::scoped;
            __atomic_store_n(&gkcache::stats.mode,mode,__ATOMIC_RELEASE);
            if(flexRequest && mode==gkcache::scoped && !cohRequested) {
                __atomic_store_n(&gkcache::stats.flex,1u,__ATOMIC_RELEASE);
                if(bo>=3 && !native_adreno_io_coherent && !livePanel->scan.error)
                    __atomic_store_n(&gkcache::stats.wcFrames,bo>=4?2u:1u,__ATOMIC_RELEASE);
                if(pairedImports && dataProof && !gaokun_coherent_output &&
                   coh::importsQualified(dataProof->result,livePanel->flipRequested &&
                       livePanel->job.paired && livePanel->asyncFlip && !livePanel->scan.error,
                       gkcache::stats.flexEnabled(),native_adreno_walk_coherent[0])) {
                    dataProof->result.status=coh::Enabled;
                    __atomic_store_n(&native_adreno_io_coherent,1u,__ATOMIC_RELEASE);
                }
            }
        }
        __atomic_store_n(&gkcache::requested,gkcache::scoped,__ATOMIC_RELEASE);
    } else if(!liveCache && legacyCache &&
       (cache==gkcache::observe || cache==gkcache::scoped)) {
        if(s.vm.prepareCacheIndex())
            __atomic_store_n(&gkcache::stats.mode,cache,__ATOMIC_RELEASE);
        __atomic_store_n(&gkcache::requested,cache,__ATOMIC_RELEASE);
    }
#endif
    gaokun::perproc::initPerProc(s,*p.device,clock);
#if GK3_MAIN
    if(!priority::initialize(s))return -224;
    lifecycle::configure(cp);
#endif
    // gk-pt=1 (diagnostic, M0): make the first framed submission switch the CP explicitly to the kernel's own
    // table (TTBR0 root with the bank ASID), exercising a6xx_set_pagetable Gen6 packets before another table exists.
    unsigned pt=0;
    if(GK_BOOT_ARG("gk-pt",&pt,sizeof(pt)) && pt==1) {
        const uint64_t ttbr=s.smmu.stateHandle()->tables.root_physical|(uint64_t(s.smmu.configuration()->asid)<<48);
        s.ring->useTable(ttbr);
        gaokun_gpu_log("GKPT arm ttbr=%llx asid=%u",(unsigned long long)ttbr,unsigned(s.smmu.configuration()->asid));
    }
    // Arm IFPC strictly before registering NativeAdrenoGpu / AGXAccelerator or
    // publishing `desktop` so CP_SET_MARKER framing, shadow RPTR mode, and
    // gIfpcLock/gIfpcActive are immutable before any client or DCVS worker starts.
    armIfpc(p,cp.ring);
    auto rc=native_adreno_publish(&s.vm,&s.submit,s.ring,&clock,&s.timer,&info,34,36);
    auto *parent=native_adreno_published_service();
    if(rc || !parent || !parent->getRegistryEntryID())return -215;
    gaokun_gpu_log("NativeAdrenoGPU registered chip=%x gmem=%u",info.chip_id,info.gmem_bytes);
    auto *acc=native_adreno_accelerator_allocate();
    if(!acc || !acc->init() || !acc->attach(parent))return -216;
    if(!acc->setProperty("IOClass","AGXAccelerator") ||
       !acc->setProperty("MetalPluginName","NativeAdrenoMetal") ||
       !acc->setProperty("MetalPluginClassName","NativeAdrenoMetalDevice") ||
       !acc->setProperty("model","Qualcomm Adreno 690") ||
       !acc->start(parent) || !acc->metaCast(base) || !acc->getRegistryEntryID())return -217;
    __atomic_store_n(&publishedAcc,acc,__ATOMIC_RELEASE);
#if GK3_MAIN
    if(!priority::publish(acc))return -225;
    if(!lifecycle::publish())return -226;
#endif
    publishPerfStats({},false,0u,0ULL,true);
    acc->registerService(kIOServiceAsynchronous);
#if GK3_MAIN
    {
        uint32_t gkpw = 0u;
        uint32_t bootMask = 0u;
        if (PE_parse_boot_argn("gkpw", &gkpw, sizeof(gkpw)))
            bootMask = rsc::stepMaskFromGkpw(gkpw);
        const int vrc = initRscVoter(p.rsc, *p.device, bootMask, ::gaokun_runtime_hz());
        gaokun_gpu_log("RscVoter init rc=%d mask=%x", vrc, bootMask);
        sweepOrphanGdscs((bootMask & rsc::kStepGdsc) != 0u);
    }
#endif
    __atomic_store_n(&published,&s,__ATOMIC_RELEASE);
#if GK3_MAIN
    gkpreflight::gate.publishReady();
#endif
    gk_metal_stage=6;
    gaokun_gpu_log("AGXAccelerator registered id=%llx plugin=NativeAdrenoMetal",
        (unsigned long long)acc->getRegistryEntryID());
    return 0;
}
}
extern "C" bool gaokun_desktop_live(void) {
    return __atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE)!=nullptr;
}
#if GK3_MAIN
extern "C" bool gaokun_bgra_source(void);
extern "C" bool gaokun_bgra_source(void) {
    return gaokun_desktop_live() && gaokun::livePanel && gaokun::livePanel->bgraRequested;
}
extern "C" bool gaokun_rotation_active(void);
extern "C" bool gaokun_rotation_active(void) {
    if(!gaokun_desktop_live())return false;
    auto *n=gaokun::livePanel;
    return n && n->timed && n->get(n->frames) && !n->get(n->stop);
}
extern "C" unsigned gaokun_idle_frames_sample(char (*rows)[96],bool desktopReady,bool split) {
    using namespace gkcache;
    static_assert(gkFrameBytes==gaokun::nm::live::inputBytes);
    const bool active=stats.armIdle(desktopReady && gaokun_rotation_active());
    auto n=[](Metric k){return unsigned(stats.read(k));};
    snprintf(rows[0],96,"A2O on=%u pub=%u acq=%u ref=%u",unsigned(active),
             n(IdlePublish),n(IdleRetire),n(IdleReferenced));
    if(split) {
        const bool lending=gaokun_parallel_frame_imports(active);
        snprintf(rows[1],96,"A2O busy=%u unknown=%u split=%u",n(IdleBusy),n(IdleUnknown),unsigned(lending));
    } else snprintf(rows[1],96,"A2O busy=%u unknown=%u",n(IdleBusy),n(IdleUnknown));
    return 2;
}
#include "GaokunGpuTelemetry.inc"
namespace {
int gaokun_dcvs_input_lv_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = int(gaokun_dcvs_get_input_floor()), changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
    if (value < int(gaokun::dcvs::floorLevel) ||
        value > int(gaokun::dcvs::kMaxInputFloorLv))
        return EINVAL;
    return gaokun_dcvs_set_input_floor(unsigned(value)) ? 0 : EINVAL;
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_dcvs_input_lv, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, gaokun_dcvs_input_lv_sysctl, "I",
            "A690 DCVS HID input floor OPP level (1=270 MHz default, 2..3=80 ms hold, 4=380 ms legacy)");
} // namespace
#endif
extern "C" void gaokun_gpu_sample(char (*rows)[96]) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    uint32_t seq=0,done=0;
    bool valid=s && native_adreno_fences(&seq,&done);
#if GK3_MAIN
    // A missed try-lock is an unavailable sample, not a GPU reset.
    if(s && !valid) {
        const auto &e=s->platform->events;
        snprintf(rows[0],96,"GPU WS=%u images=%x probeMiss=1 irq=%u raw=%x empty=%u",
            gk_ws_map_pid,gk_ws_map_bits,e.first,__atomic_load_n(&e.fatalStatus,__ATOMIC_ACQUIRE),
            __atomic_load_n(&e.emptyIrqs,__ATOMIC_RELAXED));
    } else
#else
    (void)valid;
#endif
    snprintf(rows[0],96,"GPU WS=%u images=%x submitted=%u completed=%u irq=%u",
        gk_ws_map_pid,gk_ws_map_bits,seq,done,s?s->platform->events.first:0);
    if(!s)return;
    auto &m=native_adreno_method_stats;
    uint32_t submits=m[5][0],errors=m[5][1];
#if GK3_MAIN
    if(gkcache::stats.enabled()) {
        submits+=m[gkcache::method][0];
        errors+=m[gkcache::method][1];
        submits+=uint32_t(gkcache::stats.read(gkcache::FlexCalls));
        errors+=uint32_t(gkcache::stats.read(gkcache::FlexFailed));
    }
#endif
    snprintf(rows[1],96,"GPU alloc=%u/%u map=%u/%u import=%u/%u submit=%u/%u wait=%u/%u",
        m[2][0],m[2][1],m[3][0],m[3][1],unsigned(native_adreno_import_diag[0]),
        unsigned(native_adreno_import_diag[1]),submits,errors,m[6][0],m[6][1]);
    gaokun_client_sample(rows[2],96);
    gaokun_wait_sample(rows[4],96);
    snprintf(rows[5],96,"GPU requests=%llu waitUs=%llu pauses=%llu longestUs=%llu",
        (unsigned long long)native_adreno_wait_outer[0],(unsigned long long)native_adreno_wait_outer[1],
        (unsigned long long)native_adreno_wait_outer[2],(unsigned long long)native_adreno_wait_outer[3]);
    auto counter=[](unsigned at){return __atomic_load_n(&gk_present[at],__ATOMIC_RELAXED);};
    snprintf(rows[6],96,"GPU gate=%u pending=%u checked=%u half=%u peakUs=%u slow=%u",
        counter(0),counter(1),counter(2),counter(3),counter(4),counter(5));
    auto &io=s->platform->io[5];
    uint32_t a=~0u,b=~0u,c=~0u;
    if(!io.read32(io.cookie,0x48,&a) && !io.read32(io.cookie,0x10058,&b) &&
       !io.read32(io.cookie,0x11058,&c) && !io.barrier(io.cookie)) {
#if GK3_WC_BUDGET
        snprintf(rows[3],96,"GPU FSR global=%x CB0=%x CB1=%x poolPeak=%u scattered=%u",
                 a,b,c,native_adreno_pool_stats[4],native_adreno_pool_stats[5]);
#else
        snprintf(rows[3],96,"GPU FSR global=%x CB0=%x CB1=%x",a,b,c);
#endif
#if GK3_MAIN
        // Linux arm-smmu.h CB_FAR / CB_FSYNR0. On a fault the wait timer
        // is unusable. Reuse its row, without logging physical or raw VAs.
        if(b!=~0u && (b & 0xc00001feu) && s->platform->events.first==712) {
            uint32_t lo,hi,sy,lo2,hi2,sy2,fsr;
            auto sample=[&](uint32_t &l,uint32_t &h,uint32_t &y) {
                return !io.read32(io.cookie,0x10060,&l) && !io.read32(io.cookie,0x10064,&h) &&
                       !io.read32(io.cookie,0x10068,&y) && !io.barrier(io.cookie);
            };
            if(sample(lo,hi,sy) && sample(lo2,hi2,sy2) && lo==lo2 && hi==hi2 && sy==sy2 &&
               !io.read32(io.cookie,0x10058,&fsr) && !io.barrier(io.cookie) && b==fsr) {
                const uint64_t va=(uint64_t(hi)<<32)|lo;
                const uint64_t delta=va-gaokun::info.va_start;
                const bool client=delta<gaokun::info.va_size;
                const char *zone=client?"client":va<4096?"null":
                    (va>>12)==0xfffff?"offline":"other";
                snprintf(rows[5],96,"GPU faultCB=0 wr=%u lvl=%u walk=%u zone=%s page=%u",
                         (sy>>4)&1u,sy&3u,(sy>>10)&1u,zone,client?unsigned(delta>>12):0u);
            }
        }
#endif
    }
}

#if GK3_MAIN
extern "C" int gaokun_video_supply_acquire(void);
extern "C" int gaokun_video_supply_acquire(void) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || !s->platform || !s->device || s->device->poisoned ||
       !gaokun::dcvsBudget(s->platform->rsc,*s->device,1))return -90;
    return gaokun::acquireVideoRails(s->platform->rsc,*s->device);
}
extern "C" int gaokun_video_supply_release(void);
extern "C" int gaokun_video_supply_release(void) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || !s->platform || !s->device || s->device->poisoned)return -90;
    return gaokun::releaseVideoRails(s->platform->rsc,*s->device);
}
extern "C" int gaokun_video_supply(void);
extern "C" int gaokun_video_supply(void) {
    return gaokun_video_supply_acquire();
}
extern "C" int gaokun_scm_pas_acquire(void);
extern "C" int gaokun_scm_pas_acquire(void) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || !s->platform || !s->device || s->device->poisoned)return -90;
    return gaokun::acquireScmPasRails(s->platform->rsc,*s->device);
}
extern "C" int gaokun_scm_pas_release(void);
extern "C" int gaokun_scm_pas_release(void) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || !s->platform || !s->device || s->device->poisoned)return -90;
    return gaokun::releaseScmPasRails(s->platform->rsc,*s->device);
}
extern "C" int gaokun_rsc_notify_panel_hz(unsigned hz);
extern "C" int gaokun_rsc_notify_panel_hz(unsigned hz) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || !s->platform || !s->device)return 0;
    if(s->device->poisoned)
        return (hz==120u && (gaokun::getUncoreStepMask() & gaokun::rsc::kStepMc0Sh0)) ? -90 : 0;
    return gaokun::notifyPanelHz(s->platform->rsc,*s->device,hz);
}
extern "C" int gaokun_rsc_read(char *text,size_t capacity);
extern "C" int gaokun_rsc_read(char *text,size_t capacity) {
    return gaokun::formatRscStatus(text,capacity);
}
extern "C" unsigned gaokun_uncore_mask_get(void);
extern "C" unsigned gaokun_uncore_mask_get(void) {
    return gaokun::getUncoreStepMask();
}
extern "C" int gaokun_uncore_mask_set(unsigned mask);
extern "C" int gaokun_uncore_mask_set(unsigned mask) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || !s->platform || !s->device || s->device->poisoned)return -ENODEV;
    if(mask & ~gaokun::rsc::kStepAll)return -EINVAL;
    if(mask & gaokun::rsc::kStepGdsc)gaokun::sweepOrphanGdscs(true);
    // Refresh live software demand atomically with the step-mask update inside
    // one DRV2 lock + sync pass (nowUs=0 bypasses down-hysteresis on explicit step).
    const auto demand = gaokun::sampleUncoreDemand(0ULL);
    return gaokun::setUncoreStepMask(s->platform->rsc,*s->device,mask,&demand);
}
extern "C" int gaokun_gdsc_read(char *text,size_t capacity);
extern "C" int gaokun_gdsc_read(char *text,size_t capacity) {
    if(!text || !capacity)return 0;
    IOLock *lock=__atomic_load_n(&gaokun::gGdscLock,__ATOMIC_ACQUIRE);
    if(!lock) {
        const int n=snprintf(text,capacity,"probed=0");
        return n>0 && size_t(n)<capacity ? n+1 : 0;
    }
    IOLockLock(lock);
    const auto rep=gaokun::gGdscReport;
    IOLockUnlock(lock);
    int n=snprintf(text,capacity,"probed=%u collapsed=%u",
                   rep.probed?1u:0u,rep.collapsedRun?1u:0u);
    if(n<=0 || size_t(n)>=capacity)return 0;
    for(unsigned i=0;i<gaokun::gdsc::kCandidateCount;++i) {
        const auto &c=gaokun::gdsc::kCandidates[i];
        const auto &r=rep.items[i];
        const int add=snprintf(text+n,capacity-size_t(n)," %s=%s(%x/%x->%x)",
                               c.name,gaokun::gdsc::statusName(r.status),
                               r.initialCbcr,r.initialGdscr,r.finalGdscr);
        if(add<=0 || size_t(n+add)>=capacity)return 0;
        n+=add;
    }
    return n+1;
}
extern "C" int gaokun_cover_supply(void);
extern "C" int gaokun_cover_supply(void) {
    static unsigned once;
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || !s->platform || !s->device || s->device->poisoned ||
       __atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL))return -1;
    return gaokun::voteCoverRails(s->platform->rsc,s->device->lease.cmdDb);
}
#endif

#if GK3_MAIN
extern "C" bool gaokun_defer_surface_flush(void) {
    return __atomic_load_n(&native_adreno_io_coherent,__ATOMIC_ACQUIRE)==1 &&
        gaokun::cohRequested &&
        __atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE)!=nullptr;
}
extern "C" bool gaokun_descriptor_source(void) {
    const auto *panel=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE)?gaokun::livePanel:nullptr;
    return panel && panel->descriptorRequested &&
        __atomic_load_n(&native_adreno_io_coherent,__ATOMIC_ACQUIRE)==1;
}
// Default mapping leaves the named entry's WIMG unchanged. gkh=6 requests
// this even before the first full comparisons. The gate in NativeLegacyDisplay
// still requires a checked RGhA producer. Never force a new cache attribute.
extern "C" bool gaokun_native_view(void) {
    if(!gaokun_descriptor_source())return false;
    auto &p=*gaokun::livePanel;
    const auto request=GaokunPanelMode::sourceView(
        p.nativeView && p.split && gkcache::stats.wcEnabled(),
        !p.get(p.stop) && !p.get(p.stopping) && !p.get(p.scan.error),
        p.get(p.delivered[0]) && p.get(p.delivered[1]) && (p.scan.active() || p.ubwcScan.active()),p.preserveSeed);
    if(request==GaokunPanelMode::View::Copyback)return false;
    if(request==GaokunPanelMode::View::Seed)p.bump(p.seedViews);
    p.bump(p.wcViews);
    return true;
}
extern "C" bool gaokun_descriptor_isolated(void) {
    // Caller holds the publication lock. Per-mapping isolation is checked on
    // the specific display scanout mapping in panelWc/panelMapping/convert.
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    return s && s->vm.cacheScopedReady() && gkcache::singleClient(&s->vm);
}
namespace gkcache {
// The publication lock serializes this check with waitOutside() and finish().
// Require the live VM, the pinned source and the exact UBWC rotation at the
// ring tail. The new producer follows that reader on the same ordered ring.
bool rotationReads(const void *vm,uint64_t handle) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || vm!=&s->vm || !handle || !gaokun::livePanel || !s->ring)return false;
    const auto &p=*gaokun::livePanel;
    return p.orderedScan && p.split && p.ubwcScanRequested && p.pendingHandle==handle &&
           !p.job.armed && !p.job.input8 && p.job.seq && s->ring->lastSubmitted()>=p.job.seq &&
           !p.get(p.stop) && !p.get(p.stopping) && p.get(p.ubwcScan.flips) &&
           !p.get(p.ubwcScan.restores) && !p.get(p.ubwcScan.ubwcErrors) &&
           gaokun::gaokun_live_valid() && gaokun_descriptor_isolated() &&
           s->vm.handleIsolated(handle);
}
static gkproof::Lease trial{};
static gkproof::Handoff handoff{};
bool rotationPending() {return handoff.active()!=0;}
static gkproof::Stream stream{};
static unsigned guardLimit=gkproof::Handoff::maxGuardUs;
enum GuardStat { Pauses, Ordered, Different, Missed, RingGap, NewHandle, OldProof, NoProof, GuardCount };
static unsigned guardStats[GuardCount]{};
static uint64_t guardWaitUs;
static void countGuard(GuardStat i) {
    __atomic_add_fetch(&guardStats[i],1u,__ATOMIC_RELAXED);
}
static unsigned guardBudget() {
    return __atomic_load_n(&guardLimit,__ATOMIC_ACQUIRE);
}
static unsigned handoffStats[4]{};
static uint64_t waitedUs;
static unsigned waiting;
extern "C" void gaokun_rotation_wake(uint32_t *);
extern "C" bool gaokun_wait_rotation(uint32_t *,uint32_t,uint32_t);
extern "C" void gaokun_display_gate_released(void);
// Only the serialized display reader may acknowledge this *after* issue().
// No acknowledgement retires a VM job or manufactures a completion.
static void resolveRotation(uint32_t producer,uint64_t handle,uint64_t va,uint64_t timeout) {
    const bool guarded=handoff.guardUs!=0;
    const auto result=handoff.end(producer,handle,va);
    if(result==gkproof::Handoff::Empty)return;
    if(guarded) {
        // The caller received zero and still does its full producer wait.
        // An abandoned delay is neither a failed grant nor a completion.
        countGuard(result==gkproof::Handoff::Queued?Ordered:
                   result==gkproof::Handoff::Different?Different:Missed);
        if(waiting)gaokun_rotation_wake(&handoff.ticket);
        return;
    }
    if(result!=gkproof::Handoff::Queued) {
        auto *p=gaokun::livePanel;
        if(!p || !p->flow || result!=gkproof::Handoff::Expired || !timeout ||
           !trial.open(timeout) || !p->recovery.timeout(timeout)) {
            trial.abort(timeout?timeout:gaokun::NmPort::monotonicUs());
            if(p && p->flow)p->bump(p->aborts);
        }
    }
    __atomic_add_fetch(&handoffStats[result],1u,__ATOMIC_RELAXED);
    if(waiting)gaokun_rotation_wake(&handoff.ticket);
}
void queuedRotation(uint32_t producer,uint64_t handle,uint64_t va) {
    resolveRotation(producer,handle,va,0);
}
void beforeSubmit() {
    using Clock=gaokun::NmPort;
    if(!rotationPending() && (!gaokun::livePanel || !gaokun::livePanel->scanFence.active()))return;
    const auto arrival=Clock::monotonicUs();
    // Let the captured producer's rotation queue before the next render.
    // Only submitters yield, with a single deadline across all wakeups.
    // Poll, unmap and close still run, so the reader revalidates its source.
    if(auto *panel=gaokun::livePanel; panel && panel->orderedScan && !rotationPending()) {
        auto &scan=panel->scanFence;
        const auto token=scan.active();
        while(token && scan.active()==token && gaokun::gaokun_live_valid() &&
              !panel->get(panel->stop) && !panel->get(panel->stopping)) {
            const unsigned left=scan.remaining(Clock::monotonicUs());
            if(!left)break;
            gaokun::gaokun_live_drop();
            gaokun_display_gate_released();
            const bool slept=gaokun_wait_rotation(&scan.ticket,token,left);
            gaokun::gaokun_live_resume();
            if(!slept)break;
        }
    }
    if(!handoff.active())return;
    bool guarded=handoff.guardUs!=0;
    bool canWait=true;
    while(const auto token=handoff.active()) {
        const auto now=Clock::monotonicUs();
        auto left=handoff.waitLeft(arrival,now);
        if(handoff.guardUs) {
            left=handoff.guardLeft(arrival,now,guardBudget());
            if(!canWait || !left || !trial.open(now) || !gaokun::gaokun_live_valid() ||
               gaokun::gaokun_runtime_hz()!=120 || !gaokun_descriptor_isolated()) {
                resolveRotation(0,0,0,0);
                break;
            }
        } else if(guarded) {
            // A real grant replaced the optional wait. Keep the original
            // arrival as the upper bound even when the ticket changed.
            guarded=false;
            canWait=true;
        }
        if(!handoff.guardUs && (!canWait || !left ||
           !gaokun::gaokun_live_valid())) {
            // Only a real elapsed deadline on a healthy queue can requalify.
            // A waiter error, changed client or poisoned ring ends the trial.
            auto *p=gaokun::livePanel;
            const bool elapsed=canWait && p && p->flow && !p->get(p->stop) &&
                !p->get(p->stopping) && now>=handoff.since && !handoff.remaining(now) &&
                gaokun::gaokun_live_valid() && gaokun_descriptor_isolated();
            if(elapsed && p->softwareView) {
                // One read of the DMA word, with no wait or retirement.
                auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
                uint32_t observed=0;
                if(arrival>=handoff.since && !handoff.remaining(arrival))p->bump(p->expiredBefore);
                if(s && s->ring && !s->ring->fenceValue(&observed) && observed==token)
                    p->bump(p->expiredSeen);
            }
            resolveRotation(0,0,0,elapsed?now:0);
            break;
        }
        ++waiting;
        gaokun::gaokun_live_drop();
        gaokun_display_gate_released();
        canWait=gaokun_wait_rotation(&handoff.ticket,token,left);
        gaokun::gaokun_live_resume();
        --waiting;
    }
    if(guarded) {
        countGuard(Pauses);
        __atomic_add_fetch(&guardWaitUs,Clock::monotonicUs()-arrival,__ATOMIC_RELAXED);
        return;
    }
    __atomic_add_fetch(&handoffStats[0],1u,__ATOMIC_RELAXED);
    __atomic_add_fetch(&waitedUs,Clock::monotonicUs()-arrival,__ATOMIC_RELAXED);
}
static unsigned reasons[gkproof::Total]{};
static bool trialPresent() {
    if (!gaokun_descriptor_source())return false;
    auto &p=*gaokun::livePanel;
    const bool ready=p.postFenceRequested && !p.get(p.stop) && !p.get(p.stopping) &&
           p.get(p.descriptorFast)>=2 && gaokun::gaokun_runtime_hz()!=0;
    // gkp=1: keep the post-submit handoff open once the desktop qualifies.
    static unsigned once;
    if(ready && !__atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL)) {
        unsigned keep=0;
        if(GK_BOOT_ARG("gkp",&keep,sizeof(keep)) && keep==1)trial.keep();
    }
    return ready;
}
// The same published g.lock as manifest resolution, surface recognition
// and unmap. Only compare mapped handles belonging to this connection.
uint32_t checkPresent(void *vm,gkproof::Request request,uint64_t last,uint64_t submitted,
                      uint64_t sequence,const Manifest &manifest,const Plan &resolved) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    auto why=gkproof::Off;
    if(s && vm==&s->vm && trialPresent() && gaokun_descriptor_isolated() &&
       !gaokun::livePanel->scanFence.active() &&
       gaokun::gaokun_live_valid() &&
       (gaokun::livePanel->flow || !gaokun::livePanel->pendingHandle)) {
        auto &p=*gaokun::livePanel;
        const uint64_t now=gaokun::NmPort::monotonicUs();
        uint64_t selected=0;
        bool old=false,blocked=false;
        bool sw=false;
        why=gkproof::qualify(request,last,submitted,sequence,manifest,resolved,
            [&](uint64_t handle,uint64_t va) {
                uint64_t stamp=0;
                if(!s->vm.panelMapping(handle,va,gkproof::bytes,&stamp,false,
                       p.nativeView?gaokun::gaokun_wc_pages:nullptr,
                       p.softwareView?gaokun::gaokun_sw_pages:nullptr,&sw))return false;
                if(!gkproof::recent(now,stamp)) {
                    old=true;
                    return false;
                }
                // A previous rotation can still be pending on this same CP
                // ring, strictly before the new producer. No overlapping
                // read of the same BO, no alias and no second live ticket.
                if(p.flow && !p.recovery.permits(p.pendingHandle,handle,stamp)) {
                    blocked=true;
                    p.bump(p.blocked);
                    return false;
                }
                selected=handle;
                return true;
            });
        const auto next=s->vm.nextHandle();
        const bool targetMode=p.postResize && selected!=0;
        if(p.guardStream && why==gkproof::Eligible && stream.last) {
            if(request.fence!=stream.last+2)countGuard(RingGap);
            if(targetMode ? !stream.hasTarget(selected) : (next!=stream.water))
                countGuard(NewHandle);
        }
        const bool steady=!p.guardStream ||
            stream.regular(now,request.fence,next,why==gkproof::Eligible,targetMode?selected:0);
        if(why==gkproof::Stale && !blocked)countGuard(old?OldProof:NoProof);
        if(why==gkproof::Eligible && !steady && trial.open(now)) {
            p.bump(p.guarded);
            // Reuse the one serialized rotation ticket only to pace the
            // next submit. No grant, no bypass of Stream or the user wait.
            const auto us=guardBudget();
            if(us && !sw && p.guard120 && p.ubwcScanRequested && !p.recovery.remaining &&
               gaokun::gaokun_runtime_hz()==120)handoff.begin(request,selected,now,us);
        }
        if(why==gkproof::Eligible && steady && trial.open(now) && handoff.begin(request,selected,now)) {
            why=gkproof::Grant;
            if(sw)p.bump(p.swGrants);
            if(p.pendingHandle)p.bump(p.overlapped);
        }
    }
    __atomic_add_fetch(&reasons[why],1u,__ATOMIC_RELAXED);
    return why==gkproof::Grant?gkproof::granted:0;
}
}
extern "C" int gaokun_present_seconds(void);
extern "C" int gaokun_pace_read(char *text,size_t capacity);
extern "C" int gaokun_pace_read(char *text,size_t capacity) {
    auto *p=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE)?gaokun::livePanel:nullptr;
    if(!p || !text || !capacity)return 0;
    auto get=[](unsigned i){return __atomic_load_n(&gkcache::handoffStats[i],__ATOMIC_RELAXED);};
    int n=snprintf(text,capacity,
        "defer=%u us=%llu issue=%u mismatch=%u expiry=%u pending=%u changed=%u lock=%u fast=%u slow=%u fb8=%u bgra=%u",
        get(0),(unsigned long long)__atomic_load_n(&gkcache::waitedUs,__ATOMIC_RELAXED),
        get(1),get(2),get(3),unsigned(gkcache::handoff.active()!=0),p->get(p->changed),
        p->get(p->busy),p->get(p->descriptorFast),p->get(p->descriptorSlow),
        unsigned(p->bgraRequested),p->get(p->bgraFrames));
    if(p->flow && n>0 && size_t(n)<capacity) {
        const int more=snprintf(text+n,capacity-size_t(n),
            " resume=%u overlap=%u hold=%u abort=%u",p->get(p->resumed),
            p->get(p->overlapped),p->get(p->blocked),p->get(p->aborts));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if(gkcache::stats.profileImports && n>0 && size_t(n)<capacity) {
        using namespace gkcache;
        const auto count=[](Metric m){return unsigned(stats.read(m));};
        const int more=snprintf(text+n,capacity-size_t(n),
            " sampled=%u wb16=%u wc16=%u misc16=%u split16=%u",count(Profiled),
            count(ProfileWb),count(ProfileWc),count(ProfileOther),count(ProfileSplit));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if(p->nativeView && n>0 && size_t(n)<capacity) {
        const int more=snprintf(text+n,capacity-size_t(n)," views=%u kept=%u lost=%u wcrot=%llu",
            p->get(p->wcViews),p->get(p->wcUsed),p->get(p->wcLost),
            (unsigned long long)gkcache::stats.read(gkcache::WcRotation));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if(p->softwareView && n>0 && size_t(n)<capacity) {
        const int more=snprintf(text+n,capacity-size_t(n),
            " sync=%u drift=%u paid=%u old=%u seen=%u",p->get(p->swUsed),
            p->get(p->swLost),p->get(p->swGrants),p->get(p->expiredBefore),p->get(p->expiredSeen));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if(p->guardStream && n>0 && size_t(n)<capacity) {
        const int more=snprintf(text+n,capacity-size_t(n)," guard=%u retry=%u saved=%u",
            p->get(p->guarded),p->get(p->retries),p->get(p->rescued));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if(p->preserveSeed && n>0 && size_t(n)<capacity) {
        const int more=snprintf(text+n,capacity-size_t(n)," firstmap=%u",p->get(p->seedViews));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if(p->tileMode && n>0 && size_t(n)<capacity) {
        // Policy request only. The signed plug-in reports real allocation counts.
        const int more=snprintf(text+n,capacity-size_t(n)," tile=%u",unsigned(p->tileMode));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if((__atomic_load_n(&gkcache::trial.persistent,__ATOMIC_ACQUIRE) || __atomic_load_n(&gkcache::trial.parks,__ATOMIC_ACQUIRE)) &&
       n>0 && size_t(n)<capacity) {
        const int more=snprintf(text+n,capacity-size_t(n)," keep=%u parks=%u",
            __atomic_load_n(&gkcache::trial.persistent,__ATOMIC_ACQUIRE),
            __atomic_load_n(&gkcache::trial.parks,__ATOMIC_ACQUIRE));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if(p->blitRequested && n>0 && size_t(n)<capacity) {
        const int more=snprintf(text+n,capacity-size_t(n),
            " blit=%u test=%u rot=%u quant=%u bad=%u wrong=%u rev=%u swap=%u flat=%u",
            p->get(p->blits),p->get(p->blitTests),p->get(p->blitRot),p->get(p->blitQuant),
            p->get(p->blitBad),p->get(p->blitWrong),p->get(p->blitReverse),p->get(p->blitSwap),p->get(p->blitWaiting));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
    if(n>0 && size_t(n)<capacity) {
        const int more=snprintf(text+n,capacity-size_t(n),
            " catchup=%u swait=%u smiss=%u gpuUs=%u posts=%u drains=%u stallUs=%llu ubwc=%u uflips=%u uerr=%u ue=%x/%x md=%x ud=%x/%x/%x/%x drot=%u",
            p->get(p->caughtUp),p->get(p->scanWaits),p->get(p->scanMisses),
            p->get(p->lastGpuUs),
            p->ubwcScan.active() ? p->ubwcScan.posts : p->get(p->scan.posts),
            p->get(p->scan.drains),
            (unsigned long long)__atomic_load_n(&p->scan.stallUs,__ATOMIC_RELAXED),
            unsigned(p->ubwcScan.active()), p->ubwcScan.flips, unsigned(p->ubwcScan.lastError()),
            p->ubwcScan.lastVig0Err, p->ubwcScan.lastVig1Err, p->ubwcScan.liveMdss144,
            p->ubwcDbg[0], p->ubwcDbg[1], p->ubwcDbg[2], p->ubwcDbg[3],
            unsigned(p->ubwcScan.active() && p->fullUbwcBus.rotateInDpu));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
#if GK3_MAIN
    // The governor owns the hardware reads. Sample its last acknowledged
    // level alongside the display counters for cold/warm frame comparisons.
    if(n>0 && size_t(n)<capacity && gaokun::dcvs::get(gaokun::dcvs::st.enabled)) {
        const auto &s=gaokun::dcvs::st;
        using gaokun::dcvs::get;
        const int more=snprintf(text+n,capacity-size_t(n),
            " dcvs=%u level=%u loadPct=%u temp_dC=%u reason=%u invalid=%u rec=%u",
            get(s.stage),get(s.current),get(s.busy),get(s.temperature),
            get(s.reason),get(s.bad),get(s.recoveries));
        if(more<=0 || size_t(more)>=capacity-size_t(n))return 0;
        n+=more;
    }
#endif
    return n>0 && size_t(n)<capacity?n+1:0;
}
extern "C" int gaokun_cadence_read(char *text, size_t capacity);
extern "C" int gaokun_cadence_read(char *text, size_t capacity) {
    using Hist=gaokun::packed::LatchIntervals;
    unsigned v[Hist::Count]{};
    if(!text || !capacity || !__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE) ||
       !gaokun::livePanel ||
       !(gaokun::livePanel->ubwcScan.active() ? gaokun::livePanel->ubwcScan.intervals.snapshot(v)
                                              : gaokun::livePanel->scan.intervals.snapshot(v)))return 0;
    const auto reasons=[](unsigned i){return __atomic_load_n(&gkcache::reasons[i],__ATOMIC_RELAXED);};
    const auto guard=[](unsigned i){return __atomic_load_n(&gkcache::guardStats[i],__ATOMIC_RELAXED);};
    const auto cache=[](gkcache::Metric k){return unsigned(gkcache::stats.read(k));};
    const int n=snprintf(text,capacity,
        "hz=%u seen=%u gaps=%u late=%u bins=%u/%u/%u/%u/%u/%u/%u ok=%u go=%u"
        " off=%u order=%u access=%u stale=%u pause=%u hit=%u other=%u miss=%u waitUs=%llu gap=%u alloc=%u"
        " aged=%u unknown=%u mbad=%u malias=%u mpeer=%u mpart=%u mcap=%u",
        gaokun::gaokun_runtime_hz(),v[Hist::Seen],v[Hist::Gaps],v[Hist::Late],
        v[0],v[1],v[2],v[3],v[4],v[5],v[6],reasons(gkproof::Eligible),reasons(gkproof::Grant),
        reasons(gkproof::Off),reasons(gkproof::Order),reasons(gkproof::Access),reasons(gkproof::Stale),
        guard(gkcache::Pauses),guard(gkcache::Ordered),guard(gkcache::Different),guard(gkcache::Missed),
        (unsigned long long)__atomic_load_n(&gkcache::guardWaitUs,__ATOMIC_RELAXED),
        guard(gkcache::RingGap),guard(gkcache::NewHandle),guard(gkcache::OldProof),
        guard(gkcache::NoProof),cache(gkcache::Bad),cache(gkcache::Aliased),
        cache(gkcache::Foreign),cache(gkcache::Partial),cache(gkcache::TooMany));
    return n>0 && size_t(n)<capacity?n+1:0;
}
extern "C" int gaokun_present_try(unsigned seconds);
extern "C" unsigned gaokun_guard_us(void);
extern "C" int gaokun_guard_try(unsigned us);
extern "C" unsigned gaokun_guard_us(void) {
    return gkcache::guardBudget();
}
extern "C" int gaokun_guard_try(unsigned us) {
    if(us>gkproof::Handoff::maxGuardUs)return 0;
    __atomic_store_n(&gkcache::guardLimit,us,__ATOMIC_RELEASE);
    return 1;
}
extern "C" int gaokun_present_seconds(void) {
    const auto now=gaokun::NmPort::monotonicUs();
    const auto left=gkcache::trial.left(now);
    // 999 reports an open persistent (gkp=1) window.
    return int(left ? left : gkcache::trial.open(now) ? 999u : 0u);
}
extern "C" int gaokun_present_try(unsigned seconds) {
    return (!seconds || gkcache::trialPresent()) &&
        gkcache::trial.arm(gaokun::NmPort::monotonicUs(),seconds);
}
// Share the rotating survey budget. Never add a full COH block to the
// packed HUD, which also needs room for both DPU counters and touch.
extern "C" void gaokun_gpu_import_sample(char *row,unsigned slot);
extern "C" void gaokun_gpu_import_sample(char *row,unsigned slot) {
    if(!__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE))return;
    using namespace gkcache;
    const auto r=gaokun::dataProof?gaokun::dataProof->result:gaokun::coh::Result{};
    const auto skip=[](unsigned n){return __atomic_load_n(&native_adreno_coherent_skips[n],__ATOMIC_RELAXED);};
    if(slot==5)snprintf(row,96,"COH on=%u rc=%u cp=%u shader=%u read=%u write=%u walk=%u",
        unsigned(__atomic_load_n(&native_adreno_io_coherent,__ATOMIC_ACQUIRE)==1),
        r.status,r.cp,r.shader,r.read,r.write,native_adreno_walk_coherent[0]);
    if(slot==6)snprintf(row,96,"COH map=%u unmap=%u pub=%u acq=%u",skip(0),skip(1),skip(2),skip(3));
    if(slot==7)snprintf(row,96,"CIMP full=%u wb=%u attr=%u deferred=%u",unsigned(stats.read(Full)),
        unsigned(stats.read(Normal)),unsigned(stats.read(Wimg)),unsigned(gaokun_defer_surface_flush()));
    if(slot==8 && gaokun::livePanel) {
        auto &n=*gaokun::livePanel;
        snprintf(row,96,"CSRC fast=%u slow=%u bad=%u race=%u",n.get(n.descriptorFast),
            n.get(n.descriptorSlow),n.get(n.descriptorBad),n.get(n.descriptorRace));
    }
    if(slot==9) {
        auto n=[](unsigned i){return __atomic_load_n(&reasons[i],__ATOMIC_RELAXED);};
        snprintf(row,96,"CPRF off=%u ord=%u a=%u s=%u ok=%u go=%u",
            n(gkproof::Off),n(gkproof::Order),n(gkproof::Access),n(gkproof::Stale),
            n(gkproof::Eligible),n(gkproof::Grant));
    }
}
extern "C" void gaokun_revoke_coherence(void) {
    __atomic_store_n(&gkcache::stats.mode,gkcache::observe,__ATOMIC_RELEASE);
    __atomic_store_n(&native_adreno_io_coherent,0u,__ATOMIC_RELEASE);
}
extern "C" unsigned gaokun_gpu_cost_sample(char (*rows)[96]) {
    auto us=[](uint64_t ticks) {
        uint64_t ns=0;
        absolutetime_to_nanoseconds(ticks,&ns);
        return (unsigned long long)(ns/1000);
    };
    auto &c=native_adreno_cache_stats;
    auto &p=native_adreno_submit_phase;
    // Totals from the pinned Adreno650 driver. Cache operation times may
    // overlap on different cores. Publish and sweep are elapsed times.
    snprintf(rows[0],96,"MEM calls=%llu MiB=%llu cpuUs=%llu maxUs=%llu",
        (unsigned long long)c[3],(unsigned long long)(c[1]>>20),us(c[0]),us(c[2]));
    snprintf(rows[1],96,"PHASE n=%llu publishUs=%llu sweepUs=%llu auditUs=%llu pushUs=%llu",
        (unsigned long long)p[6],us(p[3]),us(p[1]),us(p[2]),us(p[5]));
    unsigned live=0,peak=0,failed=0,code=0,size=0;
    for(unsigned i=0;i<5;++i) {
        auto &r=native_adreno_client_stats[i];
        live+=r[0]; if(r[1]>peak)peak=r[1];
        if(r[2]){failed+=r[2];code=r[3];size=r[4];}
    }
    snprintf(rows[2],96,"BO live=%u peak=%u refused=%u failure=%x bytes=%u impOff=%u/%u",
        live,peak,failed,code,size,
        __atomic_load_n(&gaokun_import_unlock_stats[0],__ATOMIC_RELAXED),
        __atomic_load_n(&gaokun_import_unlock_stats[1],__ATOMIC_RELAXED));
    auto query=[](unsigned n){return __atomic_load_n(&gk_query[n],__ATOMIC_RELAXED);};
    snprintf(rows[3],96,"PROBE lockBusy=%u ready=%u inFlight=%u invalid=%u",
        query(0),query(1),query(2),query(3));
    unsigned count=4;
    if(__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE) && gaokun::cohRequested) {
        const auto r=gaokun::dataProof?gaokun::dataProof->result:gaokun::coh::Result{};
        const auto skip=[](unsigned n){return __atomic_load_n(&native_adreno_coherent_skips[n],__ATOMIC_RELAXED);};
        snprintf(rows[count++],96,"COH on=%u rc=%u cp=%u shader=%u read=%u write=%u walk=%u",
            unsigned(gaokun_defer_surface_flush()),r.status,r.cp,r.shader,r.read,r.write,native_adreno_walk_coherent[0]);
        snprintf(rows[count++],96,"COH map=%u unmap=%u pub=%u acq=%u",skip(0),skip(1),skip(2),skip(3));
        using namespace gkcache;
        const auto val=[](Metric k){return unsigned(stats.read(k));};
        snprintf(rows[count++],96,"COHR full=%u wb=%u wc=%u phys=%u bad=%u",
            val(Full),val(Normal),val(WcFlag),val(Physical),val(InvalidBacking));
        snprintf(rows[count++],96,"COHA attr=%u wimg=%u lastAttr=%u wcomb=%u",
            val(Wimg),val(FirstWimg),val(LastWimg),val(WimgWc));
        snprintf(rows[count++],96,"COHP keep=%u omit=%u held=%u",
            val(FullKeep),val(FullOmit),val(FullHeld));
    }
    if (__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE) && gaokun::livePanel) {
        auto &n=*gaokun::livePanel;
        snprintf(rows[count++],96,"NML ok=%u lock=%u miss=%u late=%u stop=%u us=%u",
            n.get(n.frames),n.get(n.busy),n.get(n.unmatched),n.get(n.changed),n.get(n.stop),n.get(n.us));
        if(n.pairRequested)
            snprintf(rows[count++],96,"NMP pair=%u low=%u a=%u b=%u flip=%u",
                     unsigned(n.job.paired),n.job.linear,n.get(n.delivered[0]),n.get(n.delivered[1]),
                     n.get(n.scan.flips));
        if(n.flipRequested) {
            snprintf(rows[count++],96,"D565 seed=%u copy=%u err=%u rb=%u wait=%u",
                     n.get(n.scan.seeds),n.get(n.scan.copies),n.get(n.scan.error),
                     n.get(n.scan.restores),n.get(n.scan.waits));
            snprintf(rows[count++],96,"D565 left=%u right=%u cpu=%u",
                     n.get(n.scan.left),n.get(n.scan.right),n.get(n.scan.cpu));
            if(n.asyncFlip)
                snprintf(rows[count++],96,"DFQ posts=%u drains=%u stallUs=%llu skip=%u",
                    n.get(n.scan.posts),n.get(n.scan.drains),
                    (unsigned long long)__atomic_load_n(&n.scan.stallUs,__ATOMIC_RELAXED),n.get(n.gateSkips));
        }
        if(gaokun::cohRequested) {
            snprintf(rows[count++],96,"COHS fast=%u sync=%u pa=%u vm=%u race=%u",
                n.get(n.fastSrc),n.get(n.syncSrc),n.get(n.missPa),n.get(n.missVm),n.get(n.raceSrc));
            // paZero/paAlign/paRange partition final misses. ok counts
            // recovered page lists, not successful rotations (NML ok).
            snprintf(rows[count++],96,"COHT paZero=%u paAlign=%u paRange=%u retry=%u ok=%u",
                n.get(n.paZero),n.get(n.paAlign),n.get(n.paRange),n.get(n.paRetry),n.get(n.paRecovered));
        }
        if (n.parallel) {
            unsigned helped=0,total=0;
            gaokun_acquire_sample(&helped,&total);
            snprintf(rows[count++],96,"NMC gpu=%u inv=%u store=%u helped=%u/%u",
                n.get(n.lastGpuUs),n.get(n.lastAcquireUs),n.get(n.lastStoreUs),helped,total);
            if (n.split)
                snprintf(rows[count++],96,"NMW n=%u pass=%u join=%u out=%u held=%u",
                    n.get(n.yields),n.get(n.advanced),n.get(n.joined),
                    n.get(n.lastOutsideUs),n.get(n.lastGateUs));
            uint64_t totals[5];
            unsigned measured;
            if(n.sampleTimes(totals,measured)) {
                snprintf(rows[count++],96,"NMT n=%u issue=%llu wait=%llu",
                    measured,(unsigned long long)totals[0],(unsigned long long)totals[1]);
                snprintf(rows[count++],96,"NMT lock=%llu inv=%llu store=%llu",
                    (unsigned long long)totals[2],(unsigned long long)totals[3],(unsigned long long)totals[4]);
            }
        }
    }
    if(gkpreflight::gate.active()) {
        using namespace gkpreflight;
        auto val=[](Metric k){return unsigned(gkpreflight::gate.read(k));};
        snprintf(rows[count++],96,"PF take=%u adopted=%u back=%u miss=%u closed=%u",
                 val(AllocAttempt),val(AllocAdopted),val(AllocReclaimed),val(AllocPrepFail),val(RaceClosed));
        snprintf(rows[count++],96,"PF KiB=%llu us=%llu wait=%u defer=%u",
                 (unsigned long long)gkpreflight::gate.read(ClearKiB),(unsigned long long)gkpreflight::gate.read(ClearUs),
                 val(WaitAttempt),val(WaitSkipped));
    }
    if(__atomic_load_n(&gk_fast_enabled,__ATOMIC_ACQUIRE)) {
        auto fast=[](unsigned n){return __atomic_load_n(&gk_fast_query[n],__ATOMIC_RELAXED);};
        snprintf(rows[count++],96,"A2 hit=%u wait=%u reject=%u first=%u poll=%u",
                 fast(0),fast(1),fast(2),fast(3),fast(4));
    }
    using namespace gkcache;
    const unsigned req=__atomic_load_n(&requested,__ATOMIC_ACQUIRE);
    if(req) {
        auto n=[](Metric k){return unsigned(stats.read(k));};
        auto kib=[](Metric k){return (unsigned long long)(stats.read(k)>>10);};
        snprintf(rows[count++],96,"A2B req=%u mode=%u wire=%u ok=%u use=%u old=%u",
            req,stats.enabled(),n(Wire),n(Eligible),n(Applied),native_adreno_method_stats[5][0]);
        snprintf(rows[count++],96,"A2B partial=%u empty=%u bad=%u alias=%u cap=%u peer=%u",
            n(Partial),n(NoAccess),n(Bad),n(Aliased),n(TooMany),n(Foreign));
        snprintf(rows[count++],96,"A2B pubKiB=%llu couldKiB=%llu skipKiB=%llu",
            kib(PublishBytes),kib(PotentialBytes),kib(OmittedBytes));
        snprintf(rows[count++],96,"A2B acqKiB=%llu savedKiB=%llu ro=%u/%u/%llu",
            kib(AcquireBytes),kib(RetireOmitted),
            n(RetireReadOnlySkipped),n(UnmapReadOnlySkipped),kib(UnmapReadOnlyBytes));
        if(stats.flexEnabled()) {
            snprintf(rows[count++],96,"A2F m21=%u err=%u wide=%u used=%u",
                n(FlexCalls),n(FlexFailed),n(Wide),n(WideApplied));
            snprintf(rows[count++],96,"A2R lease=%u size=%u both=%u other=%u",
                n(Unresolved),n(Truncated),n(Both),n(OtherReason));
            if(stats.wcEnabled()) {
                snprintf(rows[count++],96,"A2W pub=%u acq=%u attr=%u held=%u deny=%u",
                    n(WcPublish),n(WcRetire),n(WcAttr),n(WcHeld),n(WcDenied));
                auto v=[](Metric k){return unsigned(wcAudit.read(k));};
                snprintf(rows[count++],96,"WCA flag=%u back=%u phys=%u wimg=%u",
                    v(WcFlag),v(InvalidBacking),v(Physical),v(Wimg));
                snprintf(rows[count++],96,"WCA wb=%u first=%u last=%u",
                    v(WcDefault),v(FirstWimg),v(LastWimg));
            }
        }
    }
    return count;
}
#endif

#if GK3_MAIN
extern "C" void gaokun_gpu_trial_sample(char *row,bool arm,bool preflight);
extern "C" void gaokun_gpu_trial_sample(char *row,bool arm,bool preflight) {
    using namespace gaokun;
    auto *n=gaokun_desktop_live() ? livePanel : nullptr;
    if(!n)return;
    if(arm && !n->get(n->trialState)) {
        if(preflight && __atomic_load_n(&trialQualified,__ATOMIC_ACQUIRE) &&
           n->asyncFlip && !n->get(n->scan.error) && n->trialMdss.map(
                GaokunDpuProbe::kMdss0Base,GaokunDpuProbe::kMdss0Len))
            __atomic_store_n(&n->trialState,1u,__ATOMIC_RELEASE);
        else n->endTrial({26});
    }
    const auto state=n->get(n->trialState);
    if(state==3)n->trialResult.format(row);
    else snprintf(row,96,"DUBT pending=%u",state);
}
extern "C" void gaokun_gpu_pack_sample(char *row) {
    if(__atomic_load_n(&gaokun::packDone,__ATOMIC_ACQUIRE))
        __builtin_memcpy(row,gaokun::packRow,sizeof(gaokun::packRow));
}
#else
extern "C" void gaokun_gpu_pack_sample(char *) {}
#endif

// M0 runtime diagnostic: write 1 to kern.gaokun_pt once desktop is steady. The switch is applied by the next
// NativeAdrenoSubmit on this kernel table, under the publish lock, so startup never carries it.
static uint64_t gkPtTtbr;
static unsigned gkPtPending;
extern "C" bool gaokun_pt_take(uint64_t *ttbr) {
    if(!ttbr)return false;
    unsigned expect=1;
    if(!__atomic_compare_exchange_n(&gkPtPending,&expect,0u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return false;
    *ttbr=gkPtTtbr;
    return true;
}
extern "C" int gaokun_pt_request(int value) {
    if(value!=1)return EINVAL;
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    if(!s || !s->ring || s->ring->poisoned())return ENODEV;
    const uint64_t ttbr=s->smmu.stateHandle()->tables.root_physical|(uint64_t(s->smmu.configuration()->asid)<<48);
    if(s->ring->table()==ttbr)s->ring->tableInstalled(0);
    gkPtTtbr=ttbr;
    __atomic_store_n(&gkPtPending,1u,__ATOMIC_RELEASE);
    gaokun_gpu_log("GKPT requested ttbr=%llx",(unsigned long long)ttbr);
    return 0;
}
