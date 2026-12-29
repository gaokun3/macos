// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP EPSS. Adapted from Gaokun3-UniXNU's GaokunCpuFreq.cpp, with
// p12 OPP bounds, TSENS-v2 gating and separate L3 and CPU policies.
#include "GaokunBootArgs.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/host_info.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include "GaokunTouchStats.h"
#include "GaokunCpu8.h"
#include "GaokunEpss.h"
#include "GaokunEpssPolicy.h"

extern "C" {
void gaokun_perf_start(void);
void gaokun_input_activity(void);
void gaokun_perf_set_panel_off(bool);
void gaokun_perf_notify_media_burst(unsigned);
void gaokun_frame_timing(uint64_t,uint64_t,uint64_t);
void gaokun_perf_sample(char (*)[96]);
unsigned gaokun_cpu_temperatures(int outDeciC[10]);
__attribute__((weak)) void gaokun_dcvs_thermal_state(unsigned *level,unsigned *tempDeciC) {
    if (level) *level=0u;
    if (tempDeciC) *tempDeciC=0u;
}
__attribute__((weak)) bool gaokun_cpu_usage_mach(int,uint64_t *,uint64_t *) {
    return false;
}
__attribute__((weak)) void gaokun_sched_set_pcluster_throttled(bool) {}
#if GK3_MAIN
unsigned gaokun_gpuss_temperature(int *);
unsigned gaokun_gpuss_temperature_stats(int *, int *);
int gaokun_cpu8_online(void);
void gaokun_dcvs_notify_input(void);
#endif
host_t host_self(void);
kern_return_t host_statistics(host_t,host_flavor_t,host_info_t,mach_msg_type_number_t *);
extern volatile uint32_t native_legacy_swap_accepted_count;
extern volatile uint32_t gk_ws_jit_seen;
}

namespace {
template<class T> T load(const T &n) {return __atomic_load_n(&n,__ATOMIC_ACQUIRE);}
template<class T> void store(T &n,T value) {__atomic_store_n(&n,value,__ATOMIC_RELEASE);}
uint64_t toUs(uint64_t ticks) {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(ticks,&ns);
    return ns/1000;
}
uint64_t lastInput,pendingInput,frameCount,flushSum,copySum,lastFrame;
uint64_t lastFlush,lastCopy,lastGap,inputGap,inputWindows,mediaBoostUntilMs;
uint32_t mode,temperature,requested[2],observed[2],cacheKHz,perCpu;
int32_t tsens0DeciC[10];
uint32_t tsens0Mask;
#if GK3_MAIN
int32_t gpussPeakDeciC,gpussAvgDeciC;
uint32_t gpussMask;
#endif
uint32_t inputSeq,epssWakeArmed,epssWakePending,epssWakes,epssSwitches,epssPolicyMode,panelOffState,activeGear;
uint64_t nowMs() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000000ULL;
}
void wakeEpss() {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&epssWakeArmed,__ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&epssWakePending,1u,__ATOMIC_ACQ_REL))
            thread_wakeup(event_t(&epssWakePending));
    }
}
void sleepOrWake(unsigned ms,bool allowEarly,uint32_t expectedInput,uint64_t expectedFrame,bool expectedPanelOff) {
    if (!allowEarly) {
        IOSleep(ms);
        return;
    }
    auto wakeNeeded=[expectedInput,expectedFrame,expectedPanelOff]() -> bool {
        const bool curOff=load(panelOffState)!=0u;
        if (curOff!=expectedPanelOff) return true;
        if (!curOff && load(inputSeq)!=expectedInput) return true;
        if (!curOff && load(frameCount)!=expectedFrame &&
            gkepss::Governor::isHeavyFrame(uint32_t(toUs(load(lastFlush)+load(lastCopy))),uint32_t(toUs(load(lastGap)))))
            return true;
        return __atomic_load_n(&epssWakePending,__ATOMIC_ACQUIRE)!=0u;
    };
    __atomic_store_n(&epssWakePending,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&epssWakeArmed,1u,__ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (wakeNeeded()) {
        __atomic_store_n(&epssWakeArmed,0u,__ATOMIC_RELEASE);
        __atomic_fetch_add(&epssWakes,1u,__ATOMIC_RELAXED);
        return;
    }
    if (assert_wait_timeout(event_t(&epssWakePending),THREAD_UNINT,ms,kMillisecondScale)==THREAD_WAITING) {
        if (wakeNeeded()) {
            clear_wait(current_thread(),THREAD_AWAKENED);
            __atomic_store_n(&epssWakeArmed,0u,__ATOMIC_RELEASE);
            __atomic_fetch_add(&epssWakes,1u,__ATOMIC_RELAXED);
            return;
        }
        const wait_result_t wr=thread_block(THREAD_CONTINUE_NULL);
        __atomic_store_n(&epssWakeArmed,0u,__ATOMIC_RELEASE);
        if (wr==THREAD_AWAKENED) __atomic_fetch_add(&epssWakes,1u,__ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&epssWakeArmed,0u,__ATOMIC_RELEASE);
}
// Only the EPSS worker owns this bit. Do not trust cpus=8 or the ADT:
// the firmware can still decline CPU_ON. The shared-domain vote is unchanged.
bool cpu8Online;
struct Region {
    IOMemoryMap *map;
    volatile uint32_t *base;
    bool init(unsigned pa,unsigned bytes,bool readOnly=false) {
        auto *desc=IODeviceMemory::withRange(pa,bytes);
        if (!desc) return false;
        map=desc->map(kIOMapAnywhere|kIOMapInhibitCache|(readOnly?kIOMapReadOnly:0));
        desc->release();
        if (!map || map->getPhysicalAddress()!=pa || map->getLength()!=bytes) return false;
        if (readOnly && (!(map->getMapOptions()&kIOMapReadOnly) ||
            (map->getMapOptions()&kIOMapCacheMask)!=kIOMapInhibitCache)) return false;
        base=reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return base!=nullptr;
    }
    uint32_t read(unsigned off) const {
        uint32_t value=base[off/4];
        __asm__ volatile("dsb ld" ::: "memory");
        return value;
    }
    bool vote(unsigned off,unsigned index) const {
        if (read(off)==index) return true;
        base[off/4]=index;
        __asm__ volatile("dsb sy" ::: "memory");
        return read(off)==index;
    }
};
// One mapping of the containing native page, never alias the 4 KiB domains.
Region epss{},sensors{};
struct Domain : gkepss::Table {
    bool set(unsigned n) const {
        if (n>=count || !level[n]) return false;
        for (unsigned i=0;i<lanes;++i) {
            if (!gk8_lane(base,i,cpu8Online)) continue;
            if (!epss.vote(base+(base?0x320+4*i:0x90),n)) return false;
        }
        return true;
    }
    void restore() const {
        for (unsigned i=0;i<lanes;++i) {
            if (!gk8_lane(base,i,cpu8Online)) continue;
            (void)epss.vote(base+(base?0x320+4*i:0x90),original[i]);
        }
    }
};
Domain little{},big{},l3{};
bool apply(const gkepss::GearTarget &t) {
    // Preserve the firmware's L3 floor. Raise L3 before changing the
    // domains, and lower our own request only after both CPUs acknowledge.
    const unsigned next=t.lSlot>l3.original[0]?t.lSlot:l3.original[0];
    const unsigned old=epss.read(0x90);
    if (old>=l3.count || (next>old && !l3.set(next))) return false;
    if (!little.set(t.eSlot) || !big.set(t.pSlot)) return false;
    if (next<old && !l3.set(next)) return false;
    store(requested[0],t.eKHz);
    store(requested[1],t.pKHz);
    store(cacheKHz,l3.level[next]);
    return true;
}
void run(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-epss");
    unsigned retry=0;
#if GK3_MAIN
    GK_BOOT_ARG("gke",&retry,sizeof(retry));
#endif
    gkepss::Discovery discovery{};
    const bool mapped=epss.init(0x18590000,0x4000) && sensors.init(0x0c263000,0x200);
    bool ready=mapped && discovery.probe(epss,little,big,l3,retry==1,[](unsigned ms){IOSleep(ms);});
    unsigned totalTries=discovery.tries;
    // On SC8280XP, EPSS domain 2 (P-cluster) enables only once PSCI brings up
    // the first big core (CPU 4); if gaokun-epss starts while GK3SMP is still
    // bringing up secondary cores, wait up to 5 s (50 x 100 ms) for Enable.
    for (unsigned extra=0; mapped && !ready && discovery.failure==gkepss::Enable && extra<50u; ++extra) {
        IOSleep(100u);
        ready=discovery.probe(epss,little,big,l3,false,[](unsigned ms){IOSleep(ms);});
        totalTries+=discovery.tries;
    }
    if(retry==1 || totalTries>1u)IOLog("GK3EPSS: probe=%u tries=%u domain=%u reason=%u row=%u\n",
        unsigned(ready),totalTries,discovery.block,discovery.failure,discovery.where);
    if (!ready) {
        store(mode,8u);
        IOLog("GK3EPSS: unusable registers/LUT counts=%u/%u/%u\n",little.count,big.count,l3.count);
        thread_terminate(current_thread());
        return;
    }
    store(perCpu,(little.lanes==4?1u:0u)|(big.lanes==4?2u:0u));
    gkepss::PerfLadder ladder{};
    if (!ladder.build(little,big,l3)) {
        store(mode,9u);
        IOLog("GK3EPSS: unable to build 6-gear ladder counts=%u/%u/%u\n",little.count,big.count,l3.count);
        thread_terminate(current_thread());
        return;
    }
    IOLog("GK3EPSS: original kHz=%u/%u L3=%u per-core=%x G0=%u/%u G3=%u/%u G4=%u/%u G5=%u/%u\n",
        little.level[little.original[0]],big.level[big.original[0]],l3.level[l3.original[0]],load(perCpu),
        ladder.gear[0].eKHz,ladder.gear[0].pKHz,ladder.gear[3].eKHz,ladder.gear[3].pKHz,
        ladder.gear[4].eKHz,ladder.gear[4].pKHz,ladder.gear[5].eKHz,ladder.gear[5].pKHz);
    bool changed=false;
    unsigned selectedE=UINT32_MAX,selectedP=UINT32_MAX,selectedL=UINT32_MAX;
    const bool staticPin=(load(epssPolicyMode)==2u);
    unsigned splitArg=1u;
    PE_parse_boot_argn("gkfq-split",&splitArg,sizeof(splitArg));
    const bool splitWanted=(splitArg!=0u);
    gkepss::Governor gov{};
    gkepss::CpuSampler cpuSampler{};
    gkepss::ClusterBusySampler clusterSampler{};
    uint64_t prevRawFrames=load(frameCount);
    uint64_t prevFrames=prevRawFrames+__atomic_load_n(&native_legacy_swap_accepted_count,__ATOMIC_ACQUIRE);
    uint64_t nextPropMs=0;
    bool publishPending=false;
    bool pThrottledState=false;
    for (;;) {
#if GK3_MAIN
        if (!cpu8Online && gaokun_cpu8_online()) {
            cpu8Online=true;
            selectedE=selectedP=selectedL=UINT32_MAX; // reapply even if the target rate didn't change
            IOLog("GK3C8: epss=1 lanes=%u\n",little.lanes);
        }
#endif
        const uint64_t tMs=nowMs();
        const unsigned temp=gkepss::peak(sensors,retry==1);
        store(temperature,temp);
        {
            uint32_t mask=0u;
            for (unsigned i=0;i<10u;++i) {
                uint32_t v=0;
                for (unsigned n=0;n<(retry==1?3u:1u);++n) {
                    v=sensors.read(0xa0+4u*i);
                    if (v==UINT32_MAX || (v&(1u<<21))) break;
                }
                if (v==UINT32_MAX || !(v&(1u<<21))) continue;
                const int32_t dC=int32_t((v&0xfffu)^0x800u)-0x800;
                if (dC < -2040 || dC > 1250) continue;
                store(tsens0DeciC[i],dC);
                mask|=1u<<i;
            }
            store(tsens0Mask,mask);
        }
        for (unsigned i=0;i<2;++i) {
            const unsigned v=epss.read(4096*(i+1)+0x20);
            store(observed[i],v==UINT32_MAX?0u:(v&255)*19200u);
        }
        const uint32_t curInput=load(inputSeq);
        const uint64_t rawFrameSeq=load(frameCount);
        const bool freshTiming=(rawFrameSeq!=prevRawFrames);
        prevRawFrames=rawFrameSeq;
        const uint64_t curFrames=rawFrameSeq+__atomic_load_n(&native_legacy_swap_accepted_count,__ATOMIC_ACQUIRE);
        const uint32_t frameDelta=curFrames>=prevFrames?uint32_t(curFrames-prevFrames):0u;
        prevFrames=curFrames;
        const uint32_t flushUs=freshTiming?uint32_t(toUs(load(lastFlush))):0u;
        const uint32_t copyUs=freshTiming?uint32_t(toUs(load(lastCopy))):0u;
        const uint32_t gapUs=uint32_t(toUs(load(lastGap)));
        unsigned gpuLevel=0u,gpuTemp=0u;
        gaokun_dcvs_thermal_state(&gpuLevel,&gpuTemp);
        bool splitActive=false;
        bool splitFresh=false;
        gkepss::ClusterBusySample cSample{};
        if (splitWanted) {
            uint64_t busyArr[gkepss::kMaxLogicalCpus]{};
            uint64_t idleArr[gkepss::kMaxLogicalCpus]{};
            uint8_t validMask=0;
            for (unsigned c=0;c<gkepss::kMaxLogicalCpus;++c) {
                if (gaokun_cpu_usage_mach(int(c),&busyArr[c],&idleArr[c]))
                    validMask|=uint8_t(1u<<c);
            }
            cSample=clusterSampler.update(busyArr,idleArr,validMask,tMs);
            splitActive=cSample.valid;
            splitFresh=cSample.fresh;
        }
        uint32_t curBusy=splitActive?cSample.totalAvgPermille:cpuSampler.lastBusyPermille;
        if (splitActive) {
            // Re-seed HOST_CPU_LOAD_INFO if we later fall back so it never diffs across stale boot ticks.
            if (cpuSampler.initialized) cpuSampler={};
        } else {
            host_cpu_load_info_data_t cpuInfo{};
            mach_msg_type_number_t cpuCnt=HOST_CPU_LOAD_INFO_COUNT;
            if (host_statistics(host_self(),HOST_CPU_LOAD_INFO,reinterpret_cast<host_info_t>(&cpuInfo),&cpuCnt)==KERN_SUCCESS) {
                curBusy=cpuSampler.update({
                    cpuInfo.cpu_ticks[CPU_STATE_USER],
                    cpuInfo.cpu_ticks[CPU_STATE_SYSTEM],
                    cpuInfo.cpu_ticks[CPU_STATE_IDLE],
                    cpuInfo.cpu_ticks[CPU_STATE_NICE]
                });
            }
        }
        const bool panelOff=load(panelOffState)!=0u;
        const bool mediaBoost=(tMs<load(mediaBoostUntilMs));
        const gkepss::Sample sample{
            tMs,temp,curInput,frameDelta,curBusy,panelOff,staticPin,
            flushUs+copyUs,flushUs,gapUs,gpuTemp,gpuLevel,
            load(observed[1]),load(requested[1]),mediaBoost,
            splitActive,splitFresh,cSample.eAvgPermille,cSample.eMaxCorePermille,
            cSample.pAvgPermille,cSample.pMaxCorePermille,
            load(observed[0])
        };
        const gkepss::Decision dec=gov.step(sample);
        if (dec.pClusterThrottled!=pThrottledState) {
            pThrottledState=dec.pClusterThrottled;
            gaokun_sched_set_pcluster_throttled(pThrottledState);
        }
        store(activeGear,dec.pTier);
        bool switched=false;
        if ((dec.eTier!=selectedE || dec.pTier!=selectedP || dec.lTier!=selectedL) && (temp || changed)) {
            const gkepss::GearTarget target{
                ladder.gear[dec.eTier].eSlot,ladder.gear[dec.pTier].pSlot,ladder.gear[dec.lTier].lSlot,
                ladder.gear[dec.eTier].eKHz,ladder.gear[dec.pTier].pKHz,ladder.gear[dec.lTier].lKHz
            };
            if (!apply(target)) {
                little.restore(); big.restore(); l3.restore();
                if (pThrottledState) {
                    pThrottledState=false;
                    gaokun_sched_set_pcluster_throttled(false);
                }
                store(mode,10u);
                IOLog("GK3EPSS: vote readback failed, restored previous requests\n");
                break;
            }
            changed=true;
            switched=true;
            selectedE=dec.eTier;
            selectedP=dec.pTier;
            selectedL=dec.lTier;
            __atomic_fetch_add(&epssSwitches,1u,__ATOMIC_RELAXED);
            // Publish on the next tick once EPSS hardware updates observed[0..1].
            publishPending=true;
        }
        store(mode,dec.mode);
        if (!switched && (publishPending || tMs>=nextPropMs)) {
            publishPending=false;
            nextPropMs=tMs+2000ULL;
            if (auto *plat=IOService::getPlatform()) {
                char info[224];
                snprintf(info,sizeof info,
                         "mode=%u tier=%u ep=%u/%u cap=%u yld=%u lmh=%u pth=%u req=%u/%u obs=%u/%u L3=%u temp=%u/%u busy=%u epb=%u/%u off=%u sw=%u wakes=%u",
                         dec.mode,dec.tier,dec.eTier,dec.pTier,dec.thermalCap,dec.gpuYield?1u:0u,dec.lmhLimited?1u:0u,
                         dec.pClusterThrottled?1u:0u,
                         load(requested[0]),load(requested[1]),
                         load(observed[0]),load(observed[1]),load(cacheKHz),
                         temp,gpuTemp,curBusy,cSample.eAvgPermille,cSample.pMaxCorePermille,
                         panelOff?1u:0u,load(epssSwitches),load(epssWakes));
                if (auto *s=OSString::withCString(info)) {
                    plat->setProperty("GaokunEpss",s);
                    s->release();
                }
            }
        }
        sleepOrWake(gov.pollIntervalMs(staticPin,panelOff),gov.allowEarlyWake(staticPin,panelOff),
                    curInput,rawFrameSeq,panelOff);
    }
    thread_terminate(current_thread());
}
}
#if GK3_MAIN
// Sole caller is the opt-in journal worker. TSENS2/3 share a native
// 16 KiB page. Map the TM page once read-only. No SROT or IRQ writes.
extern "C" unsigned gaokun_gpuss_temperature(int *peak) {
    static Region tm{};
    static bool attempted;
    if (!attempted) {
        attempted=true;
        if (!tm.init(0x0c250000,0x4000,true)) return 0;
    }
    if (!tm.base) return 0;
    unsigned mask=0;
    int64_t sum=0;
    unsigned count=0;
    // Linux sc8280xp.dtsi gpuss-0..7 (<&tsens2 1..4>, <&tsens3 1..4>) and
    // tsens-v2.c/tsens.c: TSENS v2 does not gate on v0 TRDY (0xe4); each
    // TM_Sn_STATUS carries its own VALID bit (21), retried up to 5 times.
    // Fail-closed: never accept a sample without VALID (bit 21) set.
    for (unsigned bank=0;bank<2;bank++) {
        const unsigned off=0x1000*(bank+1);
        for (unsigned id=1;id<=4;id++) {
            uint32_t status=UINT32_MAX;
            for (unsigned attempt=0;attempt<5;attempt++) {
                status=tm.read(off+0xa0+id*4);
                if (status==UINT32_MAX || (status&(1u<<21))) break;
            }
            if (status==UINT32_MAX || !(status&(1u<<21))) continue;
            const int deciC=int((status&0xfff)^0x800)-0x800;
            if (deciC < -2040 || deciC > 2040) continue;
            if (!mask || deciC>*peak) *peak=deciC;
            sum+=deciC;
            ++count;
            mask|=1u<<(4*bank+id-1);
        }
    }
    if (mask && count) {
        store(gpussPeakDeciC,int32_t(*peak));
        store(gpussAvgDeciC,int32_t(sum/int64_t(count)));
        store(gpussMask,mask);
    }
    return mask;
}
extern "C" unsigned gaokun_gpuss_temperature_stats(int *peakDeciC, int *avgDeciC) {
    unsigned mask=load(gpussMask);
    if (!mask) {
        int pk=0;
        mask=gaokun_gpuss_temperature(&pk);
    }
    if (!mask) return 0u;
    if (peakDeciC) *peakDeciC=load(gpussPeakDeciC);
    if (avgDeciC) *avgDeciC=load(gpussAvgDeciC);
    return mask;
}
#endif
extern "C" unsigned gaokun_cpu_temperatures(int outDeciC[10]) {
    const uint32_t mask=load(tsens0Mask);
    if (outDeciC) {
        for (unsigned i=0;i<10u;++i) outDeciC[i]=load(tsens0DeciC[i]);
    }
    return mask;
}
extern "C" void gaokun_perf_start(void) {
    unsigned enable=0;
    if (!PE_parse_boot_argn("gaokun3-cpufreq",&enable,sizeof(enable)))
        GK_BOOT_ARG("gkfq",&enable,sizeof(enable));
    if (enable!=1 && enable!=2) return;
    store(epssPolicyMode,enable);
    thread_t t=nullptr;
    if (kernel_thread_start(run,nullptr,&t)==KERN_SUCCESS) thread_deallocate(t);
}
extern "C" void gaokun_perf_set_panel_off(bool off) {
    const uint32_t next=off?1u:0u;
    if (__atomic_exchange_n(&panelOffState,next,__ATOMIC_ACQ_REL)!=next)
        wakeEpss();
}
extern "C" void gaokun_perf_notify_media_burst(unsigned durationMs) {
    const uint64_t until=nowMs()+(durationMs>2000u?2000u:durationMs);
    uint64_t cur=load(mediaBoostUntilMs);
    while (until>cur && !__atomic_compare_exchange_n(&mediaBoostUntilMs,&cur,until,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {}
    if (!load(panelOffState) && load(activeGear)<gkepss::kForegroundGear) wakeEpss();
}
extern "C" void gaokun_input_activity(void) {
    uint64_t now=mach_absolute_time(),none=0;
    store(lastInput,now);
    __atomic_fetch_add(&inputSeq,1u,__ATOMIC_RELEASE);
    __atomic_compare_exchange_n(&pendingInput,&none,now,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
    if (!load(panelOffState) && load(activeGear)<gkepss::kForegroundGear) wakeEpss();
#if GK3_MAIN
    gaokun_dcvs_notify_input();
#endif
}
extern "C" void gaokun_frame_timing(uint64_t start,uint64_t before,uint64_t done) {
    if (done<before || before<start) return;
    auto prior=__atomic_exchange_n(&lastFrame,done,__ATOMIC_ACQ_REL);
    const uint64_t gap=(prior && done>=prior)?(done-prior):0ULL;
    if (gap) store(lastGap,gap);
    store(lastFlush,before-start);
    store(lastCopy,done-before);
    __atomic_fetch_add(&copySum,done-before,__ATOMIC_RELAXED);
    __atomic_fetch_add(&flushSum,before-start,__ATOMIC_RELAXED);
    __atomic_fetch_add(&frameCount,1ULL,__ATOMIC_RELEASE);
    if (!load(panelOffState) && load(activeGear)<gkepss::kForegroundGear &&
        gkepss::Governor::isHeavyFrame(uint32_t(toUs(done-start)),uint32_t(toUs(gap)))) {
        wakeEpss();
    }
    // A subsequent present is an upper-level cadence measurement only.
    // Do not associate input with a frame that was already being copied.
    uint64_t pending=load(pendingInput);
    if (pending && pending<=start && __atomic_compare_exchange_n(&pendingInput,&pending,0ULL,false,
        __ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
        store(inputGap,done-pending);
        __atomic_add_fetch(&inputWindows,1ULL,__ATOMIC_RELAXED);
    }
}
extern "C" void gaokun_perf_sample(char (*rows)[96]) {
    const uint64_t n=load(frameCount);
    snprintf(rows[0],96,"EPSS mode=%u per=%x req=%u/%u state=%u/%u L3=%u temp_dC=%u",load(mode),load(perCpu),
        load(requested[0]),load(requested[1]),load(observed[0]),load(observed[1]),load(cacheKHz),load(temperature));
    snprintf(rows[1],96,"FRAME n=%llu flushUs=%llu copyUs=%llu gapUs=%llu",n,toUs(load(lastFlush)),toUs(load(lastCopy)),toUs(load(lastGap)));
    snprintf(rows[2],96,"COST flushSumUs=%llu copySumUs=%llu inputN=%llu nextUs=%llu",toUs(load(flushSum)),toUs(load(copySum)),
        load(inputWindows),toUs(load(inputGap)));
    const auto get=GaokunTouchStats::get;
    snprintf(rows[3],96,"TP ready=%u match=%u irq=%u pkt=%u tip=%u hid=%u down=%u up=%u",get(gTouch.ready),get(gTouch.matched),
        get(gTouch.low),get(gTouch.packets),get(gTouch.contacts),get(gTouch.reports),get(gTouch.down),get(gTouch.up));
    snprintf(rows[5],96,"CONTACT press=%u tap=%u drag=%u cancel=%u two=%u lastMs=%u",get(gTouch.direct),
        get(gTouch.taps),get(gTouch.drags),get(gTouch.cancel),get(gTouch.two),get(gTouch.heldMs));
    snprintf(rows[4],96,"TPERR bus=%u len=%u id=%u hid=%u last=%x",get(gTouch.ioErrors),get(gTouch.badLength),
        get(gTouch.otherId),get(gTouch.hidErrors),get(gTouch.lastError));
}
