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
#include "GaokunPmPolicy.h"
#include "GaokunPowerPolicy.h"
#include "GaokunThermalMap.h"

extern "C" {
void gaokun_perf_start(void);
void gaokun_input_activity(void);
void gaokun_perf_set_panel_off(bool);
void gaokun_perf_set_low_power(bool);
void gaokun_perf_notify_media_burst(unsigned);
void gaokun_frame_timing(uint64_t,uint64_t,uint64_t);
void gaokun_perf_sample(char (*)[96]);
unsigned gaokun_cpu_temperatures(int outDeciC[10]);
unsigned gaokun_tsens_ext_temperatures(int outDeciC[8]);
bool gaokun_tsens_snapshot_raw(gaokun::thermal::TsensRaw46 *out);
void gaokun_tsens_set_skin(int deciC,bool valid);
void gaokun_tsens_poll_all(void);
bool gaokun_perf_power_telemetry(uint32_t *eKHz,uint32_t *pKHz,uint32_t *l3KHz,
                                 uint32_t *eBusyPermille,uint32_t *pBusyPermille);
__attribute__((weak)) void gaokun_dcvs_thermal_state(unsigned *level,unsigned *tempDeciC) {
    if (level) *level=0u;
    if (tempDeciC) *tempDeciC=0u;
}
__attribute__((weak)) bool gaokun_cpu_usage_mach(int,uint64_t *,uint64_t *) {
    return false;
}
__attribute__((weak)) void gaokun_sched_set_pcluster_throttled(bool) {}
__attribute__((weak)) uint32_t gaokun_pm_p0_mask(void) {
    return gaokun::power_p0::kPmAllP0;
}
void gaokun_perf_notify_pm_policy(void);
#if GK3_MAIN
unsigned gaokun_gpuss_temperature(int *);
unsigned gaokun_gpuss_temperature_cached(int *, int *);
unsigned gaokun_gpuss_temperature_stats(int *, int *);
int gaokun_cpu8_online(void);
void gaokun_dcvs_notify_input(void);
void gaokun_dcvs_set_panel_off(bool);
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
uint32_t perfPowerReady,clusterBusyPermille[2];
constexpr uint64_t kMaxThermalSampleAgeMs=10000ULL;
int32_t tsensSkinDeciC;
uint32_t tsensSkinValid;
uint64_t tsensSkinUpdatedMs;
int16_t rawT0[gaokun::thermal::kTsens0Channels];
int16_t rawT1[gaokun::thermal::kTsens1Channels];
int16_t rawT2[gaokun::thermal::kTsens2Channels];
int16_t rawT3[gaokun::thermal::kTsens3Channels];
uint32_t rawM0,rawM1,rawM2,rawM3;
uint64_t raw01UpdatedMs,raw23UpdatedMs;
#if GK3_MAIN
int32_t gpussPeakDeciC,gpussAvgDeciC;
uint32_t gpussMask;
uint64_t gpussUpdatedMs;
#endif
uint32_t inputSeq,mediaBurstSeq,pmPolicySeq,epssWakeArmed,epssWakePending,epssWakes,epssSwitches,epssPolicyMode,panelOffState,lowPowerState,activeGear;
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
void sleepOrWake(unsigned ms,bool allowEarly,uint32_t expectedInput,uint32_t expectedMediaBurst,uint64_t expectedFrame,bool expectedPanelOff,bool expectedLowPower,uint32_t expectedPmSeq) {
    if (!allowEarly) {
        IOSleep(ms);
        return;
    }
    auto wakeNeeded=[expectedInput,expectedMediaBurst,expectedFrame,expectedPanelOff,expectedLowPower,expectedPmSeq]() -> bool {
        const bool curOff=load(panelOffState)!=0u;
        if (curOff!=expectedPanelOff) return true;
        if ((load(lowPowerState)!=0u)!=expectedLowPower) return true;
        if (load(pmPolicySeq)!=expectedPmSeq) return true;
        if (!curOff && load(inputSeq)!=expectedInput) return true;
        if (!curOff && load(mediaBurstSeq)!=expectedMediaBurst) return true;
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
Region epss{},sensors{},sensors1{};
// Read freshness-gated 46-channel atomic TSENS snapshot without touching MMIO.
// Each bank stores valid decoded int16_t values BEFORE publishing its mask bit (RELEASE),
// and never overwrites valid slots with invalid sentinels — eliminating cross-thread
// clobbering and torn -32768 reads between gaokun-epss, gaokun-dcvs, and gaokun-session.
gaokun::thermal::TsensRaw46 readRawSnapshot(uint64_t curMs) {
    auto isFresh=[curMs](uint64_t updMs) -> bool {
        return curMs<updMs || (curMs-updMs)<=kMaxThermalSampleAgeMs;
    };
    gaokun::thermal::TsensRaw46 raw{};
    // Acquire masks before reading timestamps and slot values to match RELEASE publish order.
    const uint32_t m0=load(rawM0);
    const uint32_t m1=load(rawM1);
    const bool f01=(m0 || m1) && isFresh(load(raw01UpdatedMs));
    const uint32_t m2=load(rawM2);
    const uint32_t m3=load(rawM3);
    const bool f23=(m2 || m3) && isFresh(load(raw23UpdatedMs));
    raw.m0=f01?m0:0u;
    raw.m1=f01?m1:0u;
    raw.m2=f23?m2:0u;
    raw.m3=f23?m3:0u;
    for (unsigned i=0;i<gaokun::thermal::kTsens0Channels;++i) raw.t0[i]=load(rawT0[i]);
    for (unsigned i=0;i<gaokun::thermal::kTsens1Channels;++i) raw.t1[i]=load(rawT1[i]);
    for (unsigned i=0;i<gaokun::thermal::kTsens2Channels;++i) raw.t2[i]=load(rawT2[i]);
    for (unsigned i=0;i<gaokun::thermal::kTsens3Channels;++i) raw.t3[i]=load(rawT3[i]);
    return raw;
}
gaokun::thermal::ThermalZones readAggregatedZones() {
    const uint64_t curMs=nowMs();
    auto isFresh=[curMs](uint64_t updMs) -> bool {
        return curMs<updMs || (curMs-updMs)<=kMaxThermalSampleAgeMs;
    };
    const gaokun::thermal::TsensRaw46 raw=readRawSnapshot(curMs);
    const bool skinValid=load(tsensSkinValid)!=0u;
    const bool skinOk=skinValid && isFresh(load(tsensSkinUpdatedMs));
    const int32_t skinVal=load(tsensSkinDeciC);
    return gaokun::thermal::aggregateZones(raw,skinVal,skinOk);
}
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
bool apply(const gkepss::GearTarget &t, bool allowBelowBootL3) {
    // Raise L3 before changing the CPU domains, and lower L3 only after both
    // CPU clusters acknowledge. When P0-A4 quietFloor is enabled, allow L3 to
    // step down to hardware LUT row 0 (l3.restore() still restores original[0]).
    const unsigned next=allowBelowBootL3
        ? t.lSlot
        : (t.lSlot>l3.original[0]?t.lSlot:l3.original[0]);
    const unsigned old=epss.read(0x90);
    if (old>=l3.count || (next>old && !l3.set(next))) return false;
    if (!little.set(t.eSlot) || !big.set(t.pSlot)) return false;
    if (next<old && !l3.set(next)) return false;
    store(requested[0],t.eKHz);
    store(requested[1],t.pKHz);
    store(cacheKHz,l3.level[next]);
    return true;
}
void restoreAll() {
    // Preserve L3-before-CPU-up / CPU-before-L3-down ordering on failure rollback too.
    const unsigned curL3=epss.read(0x90);
    if (curL3>=l3.count || l3.original[0]>curL3) {
        l3.restore();
        little.restore();
        big.restore();
    } else {
        little.restore();
        big.restore();
        l3.restore();
    }
}
void run(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-epss");
    unsigned retry=0;
#if GK3_MAIN
    GK_BOOT_ARG("gke",&retry,sizeof(retry));
#endif
    gkepss::Discovery discovery{};
    const bool mapped=epss.init(0x18590000,0x4000) && sensors.init(0x0c263000,0x200,true);
    // Optional read-only tsens1 TM mapping (0x0c265000, never SROT at 0x0c264000).
    // Fail-open when unavailable so host tests and single-bank boots stay unaffected.
    const bool mapped1=mapped && sensors1.init(gaokun::thermal::kTsens1TmBase,gaokun::thermal::kTsensTmMapBytes,true);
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
    gkepss::PerfLadder legacyLadder{};
    gkepss::PerfLadder quietLadder{};
    if (!legacyLadder.build(little,big,l3,false) || !quietLadder.build(little,big,l3,true)) {
        store(mode,9u);
        IOLog("GK3EPSS: unable to build 6-gear ladder counts=%u/%u/%u\n",little.count,big.count,l3.count);
        thread_terminate(current_thread());
        return;
    }
    unsigned fastRampArg=1u;
    GK_BOOT_ARG("gk-epss-fast",&fastRampArg,sizeof(fastRampArg));
    const bool fastRamp=(fastRampArg!=0u);
    bool lastQuietOn=(gaokun_pm_p0_mask() & gaokun::power_p0::kPmEpssQuietFloor)!=0u;
    const auto &bootLadder=lastQuietOn?quietLadder:legacyLadder;
    IOLog("GK3EPSS: original kHz=%u/%u L3=%u per-core=%x G0=%u/%u/%u G3=%u/%u G4=%u/%u G5=%u/%u fast=%u pmq=%u sboost=%u@%u/%u@%u\n",
        little.level[little.original[0]],big.level[big.original[0]],l3.level[l3.original[0]],load(perCpu),
        bootLadder.gear[0].eKHz,bootLadder.gear[0].pKHz,bootLadder.gear[0].lKHz,
        bootLadder.gear[3].eKHz,bootLadder.gear[3].pKHz,
        bootLadder.gear[4].eKHz,bootLadder.gear[4].pKHz,bootLadder.gear[5].eKHz,bootLadder.gear[5].pKHz,
        fastRamp?1u:0u,lastQuietOn?1u:0u,little.singleBoostKHz,little.singleBoostSlot,big.singleBoostKHz,big.singleBoostSlot);
    bool changed=false;
    unsigned selectedE=UINT32_MAX,selectedP=UINT32_MAX,selectedL=UINT32_MAX;
    const bool staticPin=(load(epssPolicyMode)==2u);
    unsigned splitArg=1u;
    PE_parse_boot_argn("gkfq-split",&splitArg,sizeof(splitArg));
    const bool splitWanted=(splitArg!=0u);
    gkepss::Governor gov{};
    gov.fastInteractiveRamp=fastRamp;
    gov.quietInputBoost=lastQuietOn;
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
            const unsigned tries=(retry==1)?3u:1u;
            uint32_t m0=0u;
            for (unsigned i=0;i<gaokun::thermal::kTsens0Channels;++i) {
                uint32_t v=0;
                for (unsigned n=0;n<tries;++n) {
                    v=sensors.read(gaokun::thermal::kTsensStatusBase+4u*i);
                    if (v==UINT32_MAX || (v&gaokun::thermal::kTsensValidBit)) break;
                }
                int16_t dC=0;
                if (!gaokun::thermal::decodeTsensStatus(v,dC)) continue;
                store(rawT0[i],dC);
                m0|=1u<<i;
            }
            store(raw01UpdatedMs,tMs);
            store(rawM0,m0);
            if (mapped1) {
                uint32_t m1=0u;
                for (unsigned i=0;i<gaokun::thermal::kTsens1Channels;++i) {
                    uint32_t v=0;
                    for (unsigned n=0;n<tries;++n) {
                        v=sensors1.read(gaokun::thermal::kTsensStatusBase+4u*i);
                        if (v==UINT32_MAX || (v&gaokun::thermal::kTsensValidBit)) break;
                    }
                    int16_t dC=0;
                    if (!gaokun::thermal::decodeTsensStatus(v,dC)) continue;
                    store(rawT1[i],dC);
                    m1|=1u<<i;
                }
                store(rawM1,m1);
            }
        }
        for (unsigned i=0;i<2;++i) {
            const unsigned v=epss.read(4096*(i+1)+0x20);
            store(observed[i],v==UINT32_MAX?0u:(v&255)*19200u);
        }
        const uint32_t curInput=load(inputSeq);
        const uint32_t curMediaBurst=load(mediaBurstSeq);
        const uint32_t curPmSeq=load(pmPolicySeq);
        const bool quietOn=(gaokun_pm_p0_mask() & gaokun::power_p0::kPmEpssQuietFloor)!=0u;
        if (quietOn!=lastQuietOn) {
            lastQuietOn=quietOn;
            gov.quietInputBoost=quietOn;
            selectedE=selectedP=selectedL=UINT32_MAX;
            publishPending=true;
        }
        const auto &activeLadder=quietOn?quietLadder:legacyLadder;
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
        store(clusterBusyPermille[0],splitActive?cSample.eAvgPermille:curBusy);
        store(clusterBusyPermille[1],splitActive?cSample.pAvgPermille:curBusy);
        store(perfPowerReady,1u);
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
        const bool rawLowPower=load(lowPowerState)!=0u;
        const bool lowPower=!staticPin && rawLowPower;
        const unsigned effTier=gaokun::pm::clampGearForLowPower(dec.tier,lowPower,gkepss::kNormalGear);
        const unsigned effE=gaokun::pm::clampGearForLowPower(dec.eTier,lowPower,gkepss::kNormalGear);
        const unsigned effP=gaokun::pm::clampGearForLowPower(dec.pTier,lowPower,gkepss::kNormalGear);
        const unsigned effL=gaokun::pm::clampGearForLowPower(dec.lTier,lowPower,gkepss::kNormalGear);
        store(activeGear,effP);
        bool switched=false;
        if ((effE!=selectedE || effP!=selectedP || effL!=selectedL) && (temp || changed)) {
            const gkepss::GearTarget target{
                activeLadder.gear[effE].eSlot,activeLadder.gear[effP].pSlot,activeLadder.gear[effL].lSlot,
                activeLadder.gear[effE].eKHz,activeLadder.gear[effP].pKHz,activeLadder.gear[effL].lKHz
            };
            if (!apply(target,quietOn)) {
                restoreAll();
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
            selectedE=effE;
            selectedP=effP;
            selectedL=effL;
            __atomic_fetch_add(&epssSwitches,1u,__ATOMIC_RELAXED);
            // Publish on the next tick once EPSS hardware updates observed[0..1].
            publishPending=true;
        }
        store(mode,dec.mode);
        if (!switched && (publishPending || tMs>=nextPropMs)) {
            publishPending=false;
            nextPropMs=tMs+2000ULL;
            if (auto *plat=IOService::getPlatform()) {
                char info[288];
                snprintf(info,sizeof info,
                         "mode=%u tier=%u ep=%u/%u cap=%u yld=%u lmh=%u pth=%u req=%u/%u obs=%u/%u L3=%u temp=%u/%u busy=%u epb=%u/%u off=%u lpm=%u sw=%u wakes=%u fast=%u pmq=%u sb=%u@%u",
                         dec.mode,effTier,effE,effP,dec.thermalCap,dec.gpuYield?1u:0u,dec.lmhLimited?1u:0u,
                         dec.pClusterThrottled?1u:0u,
                         load(requested[0]),load(requested[1]),
                         load(observed[0]),load(observed[1]),load(cacheKHz),
                         temp,gpuTemp,curBusy,cSample.eAvgPermille,cSample.pMaxCorePermille,
                         panelOff?1u:0u,lowPower?1u:0u,load(epssSwitches),load(epssWakes),
                         fastRamp?1u:0u,quietOn?1u:0u,big.singleBoostKHz,big.singleBoostSlot);
                if (auto *s=OSString::withCString(info)) {
                    plat->setProperty("GaokunEpss",s);
                    s->release();
                }
            }
        }
        sleepOrWake(gov.pollIntervalMs(staticPin,panelOff),gov.allowEarlyWake(staticPin,panelOff),
                    curInput,curMediaBurst,rawFrameSeq,panelOff,rawLowPower,curPmSeq);
    }
    thread_terminate(current_thread());
}
}
#if GK3_MAIN
// TSENS2/3 share a native 16 KiB page (0x0c250000, +0x1000 tsens2 11ch, +0x2000 tsens3 5ch).
// Map the TM page once read-only (thread-safe one-time init). No SROT or IRQ writes.
extern "C" unsigned gaokun_gpuss_temperature(int *peak) {
    if (peak) *peak=0;
    static Region tm{};
    static uint32_t initState; // 0=uninit, 1=initializing, 2=done
    uint32_t expected=0u;
    if (__atomic_compare_exchange_n(&initState,&expected,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        (void)tm.init(gaokun::thermal::kTsens23TmBase,gaokun::thermal::kTsens23MapBytes,true);
        store(initState,2u);
    } else if (load(initState)!=2u) {
        return 0u;
    }
    if (!tm.base) return 0u;
    unsigned mask=0;
    int localPeak=0;
    int64_t sum=0;
    unsigned count=0;
    uint32_t m2=0u,m3=0u;
    // Linux sc8280xp.dtsi: tsens2 (0..10: aoss2, gpuss0..3, pcie1, ddrss1, audio, video, nsp0/1-1)
    // and tsens3 (0..4: aoss3, gpuss4..7). Fail-closed on VALID (bit 21).
    for (unsigned id=0;id<gaokun::thermal::kTsens2Channels;++id) {
        uint32_t status=UINT32_MAX;
        for (unsigned attempt=0;attempt<5;++attempt) {
            status=tm.read(0x1000u+gaokun::thermal::kTsensStatusBase+id*4u);
            if (status==UINT32_MAX || (status&gaokun::thermal::kTsensValidBit)) break;
        }
        int16_t deciC=0;
        if (!gaokun::thermal::decodeTsensStatus(status,deciC)) continue;
        store(rawT2[id],deciC);
        m2|=1u<<id;
        if (id>=1u && id<=4u) {
            if (!mask || deciC>localPeak) localPeak=deciC;
            sum+=deciC;
            ++count;
            mask|=1u<<(id-1u);
        }
    }
    for (unsigned id=0;id<gaokun::thermal::kTsens3Channels;++id) {
        uint32_t status=UINT32_MAX;
        for (unsigned attempt=0;attempt<5;++attempt) {
            status=tm.read(0x2000u+gaokun::thermal::kTsensStatusBase+id*4u);
            if (status==UINT32_MAX || (status&gaokun::thermal::kTsensValidBit)) break;
        }
        int16_t deciC=0;
        if (!gaokun::thermal::decodeTsensStatus(status,deciC)) continue;
        store(rawT3[id],deciC);
        m3|=1u<<id;
        if (id>=1u && id<=4u) {
            if (!mask || deciC>localPeak) localPeak=deciC;
            sum+=deciC;
            ++count;
            mask|=1u<<(4u+id-1u);
        }
    }
    const uint64_t pollMs=nowMs();
    store(raw23UpdatedMs,pollMs);
    store(rawM2,m2);
    store(rawM3,m3);
    if (mask && count) {
        if (peak) *peak=localPeak;
        store(gpussPeakDeciC,int32_t(localPeak));
        store(gpussAvgDeciC,int32_t(sum/int64_t(count)));
        store(gpussUpdatedMs,pollMs);
        store(gpussMask,mask);
    } else {
        store(gpussMask,0u);
    }
    return mask;
}
// Strictly cache-only, zero-MMIO reader for AppleSMC / sysctl / post-poll callers.
extern "C" unsigned gaokun_gpuss_temperature_cached(int *peakDeciC, int *avgDeciC) {
    if (peakDeciC) *peakDeciC=0;
    if (avgDeciC) *avgDeciC=0;
    const unsigned mask=load(gpussMask);
    if (!mask) return 0u;
    const uint64_t tMs=nowMs();
    const uint64_t upd=load(gpussUpdatedMs);
    if (tMs>=upd && (tMs-upd)>kMaxThermalSampleAgeMs) return 0u;
    if (peakDeciC) *peakDeciC=load(gpussPeakDeciC);
    if (avgDeciC) *avgDeciC=load(gpussAvgDeciC);
    return mask;
}
extern "C" unsigned gaokun_gpuss_temperature_stats(int *peakDeciC, int *avgDeciC) {
    unsigned mask=gaokun_gpuss_temperature_cached(peakDeciC,avgDeciC);
    if (!mask) {
        int pk=0;
        mask=gaokun_gpuss_temperature(&pk);
        if (!mask) return 0u;
        if (peakDeciC) *peakDeciC=load(gpussPeakDeciC);
        if (avgDeciC) *avgDeciC=load(gpussAvgDeciC);
    }
    return mask;
}
extern "C" void gaokun_tsens_poll_all(void) {
    int pk=0;
    (void)gaokun_gpuss_temperature(&pk);
}
#else
extern "C" void gaokun_tsens_poll_all(void) {}
#endif
extern "C" unsigned gaokun_cpu_temperatures(int outDeciC[10]) {
    const auto z=readAggregatedZones();
    if (outDeciC) {
        for (unsigned i=0;i<10u;++i) outDeciC[i]=z.cpu10[i];
    }
    return z.cpu10Mask;
}
extern "C" unsigned gaokun_tsens_ext_temperatures(int outDeciC[8]) {
    const auto z=readAggregatedZones();
    if (outDeciC) {
        for (unsigned i=0;i<gaokun::thermal::kExtCount;++i) outDeciC[i]=z.ext[i];
    }
    return z.extMask;
}
extern "C" bool gaokun_tsens_snapshot_raw(gaokun::thermal::TsensRaw46 *out) {
    if (!out) return false;
    *out=readRawSnapshot(nowMs());
    return (out->m0 | out->m1 | out->m2 | out->m3)!=0u;
}
extern "C" void gaokun_tsens_set_skin(int deciC,bool valid) {
    if (valid) {
        store(tsensSkinDeciC,int32_t(deciC));
        store(tsensSkinUpdatedMs,nowMs());
        store(tsensSkinValid,1u);
    } else {
        store(tsensSkinValid,0u);
    }
}
extern "C" bool gaokun_perf_power_telemetry(uint32_t *eKHz,uint32_t *pKHz,uint32_t *l3KHz,
                                            uint32_t *eBusyPermille,uint32_t *pBusyPermille) {
    if (!load(perfPowerReady)) return false;
    const uint32_t ek=load(observed[0])?load(observed[0]):load(requested[0]);
    const uint32_t pk=load(observed[1])?load(observed[1]):load(requested[1]);
    if (eKHz) *eKHz=ek;
    if (pKHz) *pKHz=pk;
    if (l3KHz) *l3KHz=load(cacheKHz);
    if (eBusyPermille) *eBusyPermille=load(clusterBusyPermille[0]);
    if (pBusyPermille) *pBusyPermille=load(clusterBusyPermille[1]);
    return true;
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
#if GK3_MAIN
    gaokun_dcvs_set_panel_off(off);
#endif
}
extern "C" void gaokun_perf_set_low_power(bool enabled) {
    const uint32_t next=enabled?1u:0u;
    if (__atomic_exchange_n(&lowPowerState,next,__ATOMIC_ACQ_REL)!=next)
        wakeEpss();
}
extern "C" void gaokun_perf_notify_pm_policy(void) {
    __atomic_fetch_add(&pmPolicySeq,1u,__ATOMIC_RELEASE);
    wakeEpss();
}
extern "C" void gaokun_perf_notify_media_burst(unsigned durationMs) {
    if (!durationMs) return;
    const uint64_t until=nowMs()+(durationMs>2000u?2000u:durationMs);
    uint64_t cur=load(mediaBoostUntilMs);
    while (until>cur && !__atomic_compare_exchange_n(&mediaBoostUntilMs,&cur,until,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {}
    __atomic_fetch_add(&mediaBurstSeq,1u,__ATOMIC_RELEASE);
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
