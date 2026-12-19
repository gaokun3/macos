// SPDX-License-Identifier: BSD-2-Clause-Patent
// One boot, one CB0 lease, one compositor. Neither the register windows nor
// the CP-private pages are BO handles. CB1 remains owned by GaokunPlan.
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
#include <libkern/c++/OSSymbol.h>
#if GK3_MAIN
#include "GaokunCache.h"
#include "GaokunPreflight.h"
namespace gkpreflight { Gate gate{}; }
namespace gkcache {
Counters stats{};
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
IOService *native_adreno_published_service();
IOReturn native_adreno_publish(NativeAdrenoVm *,NativeAdrenoSubmit *,NativeAdrenoRing *,
    const NativeAdrenoRingClock *,const NativeAdrenoTimer *,const NativeAdrenoAbiDeviceInfo *,uint32_t,uint32_t);
uint32_t gk_metal_stage;
extern uint32_t gk_ws_map_bits, gk_ws_map_pid;
extern volatile uint32_t native_adreno_method_stats[20][4];
extern volatile uint64_t native_adreno_import_diag[10];
extern volatile uint64_t native_adreno_wait_outer[4];
void gaokun_wait_sample(char *,size_t);
bool gaokun_desktop_live(void);
extern uint32_t gk_present[6];
#if GK3_MAIN
extern volatile uint32_t native_adreno_client_stats[5][6];
extern volatile uint64_t native_adreno_submit_phase[7],native_adreno_cache_stats[5];
extern uint32_t gk_query[4];
extern uint32_t gk_fast_query[5], gk_fast_enabled;
unsigned gaokun_gpu_cost_sample(char (*)[96]);
#endif
void gaokun_gpu_sample(char (*)[96]);
void gaokun_client_sample(char *,size_t);
bool native_adreno_fences(uint32_t *,uint32_t *);
}

namespace gaokun {
namespace {
constexpr uint64_t limit=sqeVa+0xb000;
// SC8280XP, as recorded by MSM_GET_PARAM in board/a690-msm.json.
constexpr NativeAdrenoAbiDeviceInfo info={0x06090000,0x400000,0,0x1fffffffff000ULL,
    0x20000000,0x60000000,16,6,1,4,NativeAdrenoDeviceClientIova,0};
static_assert(info.va_start+info.va_size<ringVa && limit<(1ULL<<34));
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
}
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
    auto rc=s.vm.attach(&d.lease.io,&b.ctx,&b.state,&lower,nullptr,131072,262144);
    if(!rc)rc=s.vm.installCp(fixed,count);
    const size_t leaves=s.smmu.stateHandle()->tables.leaf_pages;
    gaokun_gpu_log("CB0 dynamic rc=%x tables=%lu leaves=%lu",unsigned(rc),
        (unsigned long)s.pages.pageCount(),(unsigned long)leaves);
    return rc || leaves!=21 || s.smmu.observe() ? -208:0;
}
int startDesktop(Platform &,Cp &,NativeAdrenoRingClock,int (*)(void *,uint32_t,uint32_t *));
int startDesktop(Platform &p,Cp &cp,NativeAdrenoRingClock clock,int (*read)(void *,uint32_t,uint32_t *)) {
    if(!desktop || desktop->device!=p.device || p.device->step!=Step::CpVerified ||
       p.zap.stage!=Zap::TrustCleared || faulted(p.events) || !cp.trialFence ||
       cp.ring.completedFence()!=cp.trialFence || cp.seen!=cp.trialFence ||
       cp.check.src_errors || cp.check.dst_errors || cp.check.guard_errors)return -209;
    auto &s=*desktop;
    s.ring=&cp.ring;
    s.platform=&p;
    const NativeAdrenoTimeIo time{&p,read};
    if(s.submit.attach(&s.vm,s.ring) || s.timer.attach(&time,NativeAdrenoTimeCp))return -210;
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
    unsigned cache=0;
    if(PE_parse_boot_argn("gaokun-gpu-cache",&cache,sizeof(cache)) &&
       (cache==gkcache::observe || cache==gkcache::scoped)) {
        if(s.vm.prepareCacheIndex())
            __atomic_store_n(&gkcache::stats.mode,cache,__ATOMIC_RELEASE);
        __atomic_store_n(&gkcache::requested,cache,__ATOMIC_RELEASE);
    }
#endif
    auto rc=native_adreno_publish(&s.vm,&s.submit,s.ring,&clock,&s.timer,&info,34,36);
    auto *parent=native_adreno_published_service();
    if(rc || !parent || !parent->getRegistryEntryID())return -215;
    gaokun_gpu_log("NativeAdrenoGPU registered chip=%x gmem=%u",info.chip_id,info.gmem_bytes);
    auto *acc=native_adreno_accelerator_allocate();
    if(!acc || !acc->init() || !acc->attach(parent))return -216;
    if(!acc->setProperty("MetalPluginName","NativeAdrenoMetal") ||
       !acc->setProperty("MetalPluginClassName","NativeAdrenoMetalDevice") ||
       !acc->setProperty("model","Qualcomm Adreno 690") ||
       !acc->start(parent) || !acc->metaCast(base) || !acc->getRegistryEntryID())return -217;
    acc->registerService(kIOServiceAsynchronous);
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
#include "GaokunGpuTelemetry.inc"
#endif
extern "C" void gaokun_gpu_sample(char (*rows)[96]) {
    auto *s=__atomic_load_n(&gaokun::published,__ATOMIC_ACQUIRE);
    uint32_t seq=0,done=0;
    bool valid=s && native_adreno_fences(&seq,&done);
#if GK3_MAIN
    // A missed try-lock is an unavailable sample, not a GPU reset.
    if(s && !valid) {
        snprintf(rows[0],96,"GPU WS=%u images=%x probeMiss=1 irq=%u",
            gk_ws_map_pid,gk_ws_map_bits,s->platform->events.first);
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
    }
}

#if GK3_MAIN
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
    snprintf(rows[2],96,"BO live=%u peak=%u refused=%u failure=%x bytes=%u",
        live,peak,failed,code,size);
    auto query=[](unsigned n){return __atomic_load_n(&gk_query[n],__ATOMIC_RELAXED);};
    snprintf(rows[3],96,"PROBE lockBusy=%u ready=%u inFlight=%u invalid=%u",
        query(0),query(1),query(2),query(3));
    unsigned count=4;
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
        snprintf(rows[count++],96,"A2B acqKiB=%llu savedKiB=%llu",kib(AcquireBytes),kib(RetireOmitted));
    }
    return count;
}
#endif
