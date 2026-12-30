// SPDX-License-Identifier: BSD-2-Clause-Patent
// A690 single-writer GMU policy. Adapt the runtime HFI vote in
// UniXNU-sheng 969ce47b GpuPowerProbe.cpp, not its A740 levels or OOB.
#include "GaokunDcvs.h"
#include "GaokunGpuPerfStats.h"
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/cpu_data.h>
#include <pexpert/pexpert.h>

extern "C" uint32_t gk_display_submit;
extern "C" void gaokun_dcvs_retire(char *,size_t);
extern "C" void gaokun_dcvs_notify_input(void);
extern "C" void gaokun_dcvs_notify_submit(void);
extern "C" void gaokun_dcvs_observe_fence_complete(uint32_t us);
extern "C" void gaokun_dcvs_set_low_power(bool);
extern "C" void gaokun_dcvs_set_panel_off(bool);
extern "C" void gaokun_dcvs_notify_policy(void);
extern "C" unsigned gaokun_dcvs_get_input_floor(void);
extern "C" bool gaokun_dcvs_set_input_floor(unsigned lv);
extern "C" bool gaokun_ifpc_active(void);
extern "C" void gaokun_ifpc_idle_tick(bool panelOff);
extern "C" uint32_t gaokun_ifpc_sleep_cap_ms(bool panelOff);

extern "C" int gaokun_dcvs_read(char *,size_t);
extern "C" void gaokun_dcvs_thermal_state(unsigned *,unsigned *);

namespace gaokun::dcvs {
enum Stage : unsigned { Sampling, Running, Retired, Failed };
struct State {
    unsigned enabled, stop, stage, current, reason, changes, high, bad, error, fwError;
    unsigned cooling, hottest, polls, busy, demand, recoveries, temperature, invalidReason;
    unsigned inputSeq, wakeArmed, wakePending, wakes, lowPower, lpmEnabled, panelOff;
    unsigned frameBudgetOn, frameBoosts, lastFrameUs, deafCount;
    unsigned inputFloorLv, policySeq, lastSleepMs;
};
static State st{};
static FenceCompleteCounter gFenceComplete{};
static unsigned get(const unsigned &n) {return __atomic_load_n(&n,__ATOMIC_ACQUIRE);}
static void put(unsigned &n,unsigned value) {__atomic_store_n(&n,value,__ATOMIC_RELEASE);}
static unsigned effectiveInputFloor() {
    const unsigned lv = get(st.inputFloorLv);
    return (lv >= floorLevel && lv <= kMaxInputFloorLv) ? lv : kInteractiveFloorLv;
}
static uint64_t nowUs() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000;
}
enum WakeBit : unsigned { WakeInput = 1u, WakeSubmit = 2u, WakeLpm = 4u, WakePanel = 8u, WakePolicy = 16u };
static void wakeWorker(unsigned bit) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&st.wakeArmed, __ATOMIC_ACQUIRE) & bit) {
        if (!__atomic_exchange_n(&st.wakePending, 1u, __ATOMIC_ACQ_REL))
            thread_wakeup(event_t(&st.wakePending));
    }
}
static void sleepOrWake(unsigned ms, unsigned wakeMask, uint32_t expectedSubmit, uint32_t expectedInput, unsigned expectedLpm, unsigned expectedPanelOff, unsigned expectedPolicy) {
    if (!wakeMask) {
        if (get(st.stop)) return;
        if (assert_wait_timeout(event_t(&st.wakePending), THREAD_UNINT, ms, kMillisecondScale) != THREAD_WAITING)
            return;
        if (get(st.stop)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            return;
        }
        thread_block(THREAD_CONTINUE_NULL);
        return;
    }
    auto changed = [&]() {
        return ((wakeMask & WakeSubmit) && get(gk_display_submit) != expectedSubmit) ||
               ((wakeMask & WakeInput) && get(st.inputSeq) != expectedInput) ||
               ((wakeMask & WakeLpm) && get(st.lowPower) != expectedLpm) ||
               ((wakeMask & WakePanel) && get(st.panelOff) != expectedPanelOff) ||
               ((wakeMask & WakePolicy) && get(st.policySeq) != expectedPolicy);
    };
    __atomic_store_n(&st.wakePending, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&st.wakeArmed, wakeMask, __ATOMIC_SEQ_CST);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (get(st.stop) || changed()) {
        put(st.wakeArmed, 0u);
        if (!get(st.stop)) put(st.wakes, get(st.wakes) + 1);
        return;
    }
    if (assert_wait_timeout(event_t(&st.wakePending), THREAD_UNINT, ms, kMillisecondScale) != THREAD_WAITING) {
        put(st.wakeArmed, 0u);
        return;
    }
    if (get(st.stop) || __atomic_exchange_n(&st.wakePending, 0u, __ATOMIC_ACQ_REL) || changed()) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        put(st.wakeArmed, 0u);
        if (!get(st.stop)) put(st.wakes, get(st.wakes) + 1);
        return;
    }
    const auto rc = thread_block(THREAD_CONTINUE_NULL);
    put(st.wakeArmed, 0u);
    (void)__atomic_exchange_n(&st.wakePending, 0u, __ATOMIC_ACQ_REL);
    if (rc == THREAD_AWAKENED && !get(st.stop))
        put(st.wakes, get(st.wakes) + 1);
}

// Only the worker owns the live HFI queue, including the last floor vote.
// A timeout/uncertain notify poisons it. Never recreate or resend a command.
static uint64_t deadline;
static int waitAck(void *cookie) {
    auto *gmu=static_cast<A690GmuDevice *>(cookie);
    if(!gmu || gmu->poisoned || nowUs()>=deadline)return -1;
    IOSleep(1);
    return nowUs()>=deadline ? -1 : 0;
}
static bool send(Platform &p,unsigned level) {
    auto &d=*p.device;
    auto &gmu=d.gmu;
    auto &h=gmu.hfi;
    uint32_t rpmh=0,ready=0,reset=0,fault=0;
    if(gmu.poisoned || h.poisoned || h.pending_header || h.cookie!=&gmu ||
       !gmu.startup.completed || !d.gx.gx_on || d.gx.vote_status || d.gx.vote_error ||
       !telemetry::accessible(p, !gaokun_ifpc_active()) || !telemetry::word(p.io[2],0x5000,reset) || reset ||
       !telemetry::word(p.io[2],0x5180,ready) || !(ready&1) ||
       !telemetry::word(p.io[2],0x5192,fault) || (fault&0x800000) ||
       !telemetry::word(p.io[2],0x50e8,rpmh) || (rpmh&0xf11)!=0xf11 ||
       d.hfi.gpu_count!=9 || d.hfi.gpu[1].hz!=270000000) {
        put(st.error,101);
        return false;
    }
    if(level!=floorLevel && !dcvsBudget(p.rsc,d,level)) {
        put(st.error,102);
        return false;
    }
    if(level!=floorLevel && get(st.stop))return true;
    // Linux a6xx_hfi_set_freq: blocking command 30. The A690 HFI table
    // contains only DDR index 0. The HLOS interconnect votes stay intact.
    const uint32_t request[3]={1,level,0};
    uint32_t reply[16]{},error=0;
    size_t count=0;
    deadline=nowUs()+100000;
    const auto rc=AdrenoHfiExchange(&h,30,request,3,100,waitAck,reply,16,&count,&error);
    if(rc!=AdrenoHfiSuccess || error || h.poisoned || h.pending_header) {
        put(st.fwError,error);
        put(st.error,rc ? unsigned(rc) : 103);
        return false;
    }
    put(st.current,level);
    if(level>get(st.high))put(st.high,level);
    put(st.changes,get(st.changes)+1);
    return true;
}

// Dispatch validated hardware counter interval to GaokunDesktop::publishPerfStats;
// retains compatibility with DCVS-only unit test harnesses that stub the 5-arg form.
template <typename Iv,typename Busy>
static auto dispatchPerfStats(int,const Iv &iv,Busy,bool valid,uint32_t rec,uint64_t us)
    -> decltype(gaokun::publishPerfStats(iv,valid,rec,us,false),void()) {
    gaokun::publishPerfStats(iv,valid,rec,us,false);
}
template <typename Iv,typename Busy>
static auto dispatchPerfStats(long,const Iv &,Busy busy,bool valid,uint32_t rec,uint64_t us)
    -> decltype(gaokun::publishPerfStats(busy,valid,rec,us,false),void()) {
    gaokun::publishPerfStats(busy,valid,rec,us,false);
}

static void run(void *cookie,wait_result_t) {
    auto &p=*static_cast<Platform *>(cookie);
    thread_set_thread_name(current_thread(),"gaokun-gpu-dcvs");
    Policy policy{};
    ReadingWindow window{};
    unsigned fbArg=1u;
    PE_parse_boot_argn("gk-dcvs-frame",&fbArg,sizeof(fbArg));
    const bool frameBudgetOn=(fbArg!=0u);
    put(st.frameBudgetOn,unsigned(frameBudgetOn));
    FenceTracker fenceTracker{};
    fenceTracker.seed(gFenceComplete);
    unsigned lpmArg=1u;
    PE_parse_boot_argn("gk-lpm-gpu",&lpmArg,sizeof(lpmArg));
    const bool lpmEnabled=(lpmArg!=0u);
    put(st.lpmEnabled,lpmEnabled?1u:0u);
    uint32_t submitted=get(gk_display_submit);
    uint32_t inputSeen=get(st.inputSeq);
    unsigned misses=0, faults=0;
    Qualification recovery{};
    bool recheck=false;
    // Keep the qualified GMU-only cadence on the SYSMEM profile.
    // CP table-switch validation applies to the ordered M9 path when IFPC is off;
    // ordered cadence (36 ms active / 200 ms quiet) is preserved when IFPC is on.
    const bool ifpcOn=gaokun_ifpc_active();
    const bool ordered=livePanel && livePanel->orderedScan;
    const bool checkCp=ordered && !ifpcOn;
    const bool rotationGuard=livePanel && livePanel->timed;
    while(!get(st.stop)) {
        if(rotationGuard && !gaokun_rotation_active()) {
            put(st.reason,Shutdown);
            break; // normal floor request below, never replay a failed vote
        }
        const unsigned curPanelOff=get(st.panelOff);
        const unsigned curPolicySeq=get(st.policySeq);
        const unsigned curInputFloor=effectiveInputFloor();
        policy.setInputFloorLevel(curInputFloor);
        if(ifpcOn && !get(st.stop))
            gaokun_ifpc_idle_tick(curPanelOff!=0u);
        Reading sample{};
        int peak=0;
        const unsigned mask=gaokun_gpuss_temperature(&peak);
        const auto start=nowUs();
        const unsigned rc=telemetry::readCounters(p,sample.c,checkCp);
        const auto end=nowUs();
        sample.us=start+(end-start)/2;
        const auto seq=get(gk_display_submit);
        const auto inSeq=get(st.inputSeq);
        const unsigned curLowPower=get(st.lowPower);
        const bool inputWake=(inSeq!=inputSeen);
        const bool inputDemands=!frameBudgetOn || (curInputFloor>floorLevel);
        const bool demand=(seq!=submitted) || (inputWake && inputDemands);
        submitted=seq;
        inputSeen=inSeq;
        unsigned busy=0;
        const bool ok=!rc && end>=start && end-start<=1000;
        if(!window.cur.us && ok) {
            window.record(sample,checkCp);
            const unsigned seedMs=checkCp?50u:20u;
            put(st.lastSleepMs,seedMs);
            sleepOrWake(seedMs,0u,submitted,inputSeen,curLowPower,curPanelOff,curPolicySeq);
            continue;
        }
        const Reading *ref=ok ? window.reference(sample.us,checkCp) : nullptr;
        const bool valid=ok && ref!=nullptr && loadPct(*ref,sample,busy,checkCp);
        // A run of unreliable deltas during heavy context switching must
        // return to the floor. Requalify here, with the same owner and HFI
        // queue, before allowing another demand vote. Never retry an HFI
        // error or keep polling a device that has become inaccessible.
        const bool sensors=mask==255 && peak>0 && peak<=1250;
        const bool fault=rc>=1 && rc<=3;
        faults=fault ? faults+1 : 0;
        if(recheck && recovery.observe(valid && sensors && peak<=cool,
                                        ref!=nullptr && sample.c.busy>ref->c.busy)) {
            recheck=false;
            recovery={};
            put(st.recoveries,get(st.recoveries)+1);
        }
        // Snapshot validated [ref, sample] counters before window.record() mutates cur/prev.
        const perfstats::Interval perfIv=valid
            ? perfstats::Interval{ref->us,sample.us,ref->c.xo,sample.c.xo,ref->c.busy,sample.c.busy}
            : perfstats::Interval{};
        if(ok)window.record(sample,checkCp);
        else window.reset();
        const unsigned cur=get(st.current);
        const FrameSample frame=fenceTracker.sample(
            gFenceComplete,gaokun::gaokun_runtime_hz(),frameBudgetOn && !recheck);
        const bool prevDeaf=(policy.deafUntilUs!=0ULL && sample.us<policy.deafUntilUs);
        const bool lpmActive=lpmEnabled && (curLowPower!=0u);
        auto decision=policy.step(cur,sample.us,demand && !recheck,busy,mask,peak,valid,
                                  inputWake && !recheck,frame,
                                  lpmActive ? kLowPowerMaxLevel : kMaxLevel);
        decision=clampDecisionForLowPower(decision,lpmActive);
        if(get(st.stop))break;
        const bool nowDeaf=(policy.deafUntilUs!=0ULL && sample.us<policy.deafUntilUs);
        if(policy.frameBoosted)put(st.frameBoosts,get(st.frameBoosts)+1u);
        put(st.lastFrameUs,policy.lastFrameUs);
        if(!prevDeaf && nowDeaf)put(st.deafCount,get(st.deafCount)+1u);
        put(st.reason,decision.reason);
        put(st.polls,get(st.polls)+1);
        put(st.demand,get(st.demand)+unsigned(demand));
        put(st.busy,valid ? busy : 101);
        dispatchPerfStats(0,perfIv,busy,valid,get(st.recoveries),sample.us);
        put(st.cooling,policy.cooling);
        put(st.temperature,sensors ? unsigned(peak) : 0);
        if(mask==255 && peak>0 && unsigned(peak)>get(st.hottest))put(st.hottest,unsigned(peak));
        if(decision.reason==Invalid) {
            put(st.bad,get(st.bad)+1);
            put(st.invalidReason,rc ? rc : !ok ? 5u : !valid ? 6u : 7u);
            if(++misses>=3)recheck=true;
        } else misses=0;
        if(decision.level!=cur && !send(p,decision.level))break;
        if(faults>=3) {put(st.error,104);break;}
        if(get(st.stop))break;
        const bool quietIdle=(decision.reason==Quiet);
        unsigned sleepMs=pollIntervalMs(checkCp,decision.level,misses,quietIdle,ordered);
        if(ifpcOn && !recheck) {
            const uint32_t ifpcCap=gaokun_ifpc_sleep_cap_ms(curPanelOff!=0u);
            if(ifpcCap>0u && ifpcCap<sleepMs)sleepMs=ifpcCap;
        }
        put(st.lastSleepMs,sleepMs);
        const bool canEarlyWindow=misses==0 && !recheck && !policy.cooling &&
                                  window.canEarlyWake(uint64_t(sleepMs)*1000u,checkCp);
        unsigned wakeMask=0u;
        if(canEarlyWindow) {
            const bool wantInputWake=!frameBudgetOn || (curInputFloor>floorLevel);
            if(decision.level==floorLevel) {
                if(policy.settledLow)
                    wakeMask=wantInputWake ? WakeInput : 0u;
                else
                    wakeMask=wantInputWake ? (WakeInput|WakeSubmit) : WakeSubmit;
            }
            if(lpmEnabled) wakeMask|=WakeLpm;
            if(ifpcOn) wakeMask|=WakePanel;
            wakeMask|=WakePolicy;
        }
        sleepOrWake(sleepMs,wakeMask,submitted,inputSeen,curLowPower,curPanelOff,curPolicySeq);
    }
    // No new request after a failed HFI transaction. Report the last ACK
    // and uncertainty explicitly. A failed budget check sent no command.
    if(get(st.stop))put(st.reason,Shutdown);
    if(get(st.current)!=floorLevel && (!get(st.error) || get(st.error)==102))
        (void)send(p,floorLevel);
    put(st.stage,get(st.error)?Failed:Retired);
    thread_terminate(current_thread());
}

// Journal thread only: require three consecutive usable pairs, including
// actual CP progress at least once, before publishing the runtime worker.
static unsigned sample(Platform &p,char (*rows)[96],unsigned rc,unsigned mask,
                       int peak,const telemetry::Counters &v,uint64_t us) {
    static Reading last{};
    static Qualification start;
    put(st.enabled,1);
    if(get(st.stage)==Sampling && !get(st.stop)) {
        unsigned busy=0;
        const Reading cur{v,us};
        const bool usable=!rc && mask==255 && peak>0 && peak<=cool;
        const bool checkCp=livePanel && livePanel->orderedScan && !gaokun_ifpc_active();
        const bool ready=start.observe(usable && loadPct(last,cur,busy,checkCp),cur.c.busy>last.c.busy);
        last=usable?cur:Reading{};
        if(ready && !get(st.stop)) {
            bool budgetOk=true;
            for(unsigned lv=floorLevel;lv<=6u;++lv) {
                if(!dcvsBudget(p.rsc,*p.device,lv)) {budgetOk=false;break;}
            }
            if(!budgetOk) {
                put(st.error,102);put(st.stage,Failed);
            } else {
                put(st.current,floorLevel);put(st.high,floorLevel);
                put(st.stage,Running);
                thread_t thread=nullptr;
                if(kernel_thread_start(run,&p,&thread)==KERN_SUCCESS)thread_deallocate(thread);
                else {put(st.error,105);put(st.stage,Failed);}
            }
        }
    }
    snprintf(rows[0],96,"DCVS state=%u good=%u ack=%u high=%u votes=%u reason=%u err=%u fw=%u",
        get(st.stage),start.good,get(st.current),get(st.high),get(st.changes),get(st.reason),
        get(st.error),get(st.fwError));
    snprintf(rows[1],96,"DCVS polls=%u active=%u busy=%u bad=%u cooling=%u max_dC=%u rec=%u",
        get(st.polls),get(st.demand),get(st.busy),get(st.bad),get(st.cooling),get(st.hottest),
        get(st.recoveries));
    return 2;
}
} // namespace gaokun::dcvs

extern "C" void gaokun_dcvs_notify_input(void) {
    using namespace gaokun::dcvs;
    __atomic_add_fetch(&st.inputSeq, 1u, __ATOMIC_SEQ_CST);
    wakeWorker(WakeInput);
}

extern "C" void gaokun_dcvs_notify_submit(void) {
    using namespace gaokun::dcvs;
    wakeWorker(WakeSubmit);
}

extern "C" void gaokun_dcvs_observe_fence_complete(uint32_t us) {
    gaokun::dcvs::gFenceComplete.record(us);
}

extern "C" void gaokun_dcvs_set_low_power(bool enabled) {
    using namespace gaokun::dcvs;
    const unsigned next=enabled?1u:0u;
    if(__atomic_exchange_n(&st.lowPower,next,__ATOMIC_SEQ_CST)!=next)
        wakeWorker(WakeLpm);
}

extern "C" void gaokun_dcvs_set_panel_off(bool off) {
    using namespace gaokun::dcvs;
    const unsigned next=off?1u:0u;
    if(__atomic_exchange_n(&st.panelOff,next,__ATOMIC_SEQ_CST)!=next)
        wakeWorker(WakePanel);
}

extern "C" void gaokun_dcvs_notify_policy(void) {
    using namespace gaokun::dcvs;
    __atomic_add_fetch(&st.policySeq, 1u, __ATOMIC_SEQ_CST);
    wakeWorker(WakePolicy);
}

extern "C" unsigned gaokun_dcvs_get_input_floor(void) {
    return gaokun::dcvs::effectiveInputFloor();
}

extern "C" bool gaokun_dcvs_set_input_floor(unsigned lv) {
    using namespace gaokun::dcvs;
    if(lv<floorLevel || lv>kMaxInputFloorLv)return false;
    put(st.inputFloorLv,lv);
    gaokun_dcvs_notify_policy();
    return true;
}

extern "C" void gaokun_dcvs_thermal_state(unsigned *level,unsigned *tempDeciC) {
    using namespace gaokun::dcvs;
    const bool running=(get(st.stage)==Running);
    if(level)*level=running?get(st.current):0u;
    if(tempDeciC)*tempDeciC=running?get(st.temperature):0u;
}

extern "C" int gaokun_dcvs_read(char *text,size_t bytes) {
    using namespace gaokun::dcvs;
    if(!text || !bytes)return 0;
    const unsigned lpmActive=(get(st.lpmEnabled) && get(st.lowPower))?1u:0u;
    const int n=snprintf(text,bytes,
        "state=%u ack=%u high=%u votes=%u reason=%u err=%u fw=%u polls=%u active=%u "
        "busy=%u bad=%u lastBad=%u cooling=%u max_dC=%u wakes=%u fb=%u fhit=%u fus=%u "
        "deaf=%u lpm=%u inlv=%u poll=%u",
        get(st.stage),get(st.current),get(st.high),get(st.changes),get(st.reason),
        get(st.error),get(st.fwError),get(st.polls),get(st.demand),get(st.busy),
        get(st.bad),get(st.invalidReason),get(st.cooling),get(st.hottest),get(st.wakes),
        get(st.frameBudgetOn),get(st.frameBoosts),get(st.lastFrameUs),get(st.deafCount),
        lpmActive,effectiveInputFloor(),get(st.lastSleepMs));
    return n>0 && size_t(n)<bytes?n+1:0;
}

extern "C" void gaokun_dcvs_retire(char *text,size_t bytes) {
    using namespace gaokun::dcvs;
    // Called before the normal IOPM shutdown notification, before the
    // journal lock. Never run GMU commands in the shutdown or panic path.
    put(st.stop,1);
    if(!get(st.enabled))return;
    if(preemption_enabled() && ml_get_interrupts_enabled()) {
        if(!__atomic_exchange_n(&st.wakePending,1u,__ATOMIC_ACQ_REL))
            thread_wakeup(event_t(&st.wakePending));
        const auto limit=nowUs()+350000;
        while(get(st.stage)==Running && nowUs()<limit)IOSleep(1);
    }
    snprintf(text,bytes,"DCVS retire=%u ack=%u err=%u votes=%u\n",
        get(st.stage),get(st.current),get(st.error),get(st.changes));
}
