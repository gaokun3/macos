// SPDX-License-Identifier: BSD-2-Clause-Patent
// A690 single-writer GMU policy. Adapt the runtime HFI vote in
// UniXNU-sheng 969ce47b GpuPowerProbe.cpp, not its A740 levels or OOB.
#include "GaokunDcvs.h"
#include <kern/thread.h>
#include <kern/cpu_data.h>

extern "C" uint32_t gk_display_submit;
extern "C" void gaokun_dcvs_retire(char *,size_t);

namespace gaokun::dcvs {
enum Stage : unsigned { Sampling, Running, Retired, Failed };
struct State {
    unsigned enabled, stop, stage, current, reason, changes, high, bad, error, fwError;
    unsigned cooling, hottest, polls, busy, demand;
};
static State st{};
static unsigned get(const unsigned &n) {return __atomic_load_n(&n,__ATOMIC_ACQUIRE);}
static void put(unsigned &n,unsigned value) {__atomic_store_n(&n,value,__ATOMIC_RELEASE);}
static uint64_t nowUs() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000;
}

// Feed the independently sampled busy and CP counters through the same
// bounds as the host decoder. No division until the reference is credible.
struct Reading { telemetry::Counters c; uint64_t us; };
static bool loadPct(const Reading &a,const Reading &b,unsigned &pct) {
    if(!a.us || b.us<=a.us || b.c.xo<=a.c.xo || b.c.cp<a.c.cp ||
       b.c.busy<a.c.busy)return false;
    const uint64_t dt=b.us-a.us, ticks=b.c.xo-a.c.xo;
    if(dt<30000 || dt>10000000 || ticks>200000000 ||
       ticks*1000<dt*192*98 || ticks*1000>dt*192*102)return false;
    const uint64_t active=b.c.busy-a.c.busy, cycles=b.c.cp-a.c.cp;
    if(active>ticks || (active && !cycles) || cycles>ticks*696900/19200)return false;
    pct=unsigned(active*100/ticks);
    return true;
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
       !telemetry::accessible(p) || !telemetry::word(p.io[2],0x5000,reset) || reset ||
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

static void run(void *cookie,wait_result_t) {
    auto &p=*static_cast<Platform *>(cookie);
    thread_set_thread_name(current_thread(),"gaokun-gpu-dcvs");
    Policy policy{};
    Reading last{};
    uint32_t submitted=get(gk_display_submit);
    unsigned misses=0;
    const bool rotationGuard=livePanel && livePanel->timed;
    while(!get(st.stop)) {
        if(rotationGuard && !gaokun_rotation_active()) {
            put(st.reason,Shutdown);
            break; // normal floor request below, never replay a failed vote
        }
        Reading sample{};
        int peak=0;
        const unsigned mask=gaokun_gpuss_temperature(&peak);
        const auto start=nowUs();
        const unsigned rc=telemetry::readCounters(p,sample.c);
        sample.us=nowUs();
        const auto seq=get(gk_display_submit);
        const bool demand=seq!=submitted;
        submitted=seq;
        unsigned busy=0;
        const bool ok=!rc && sample.us-start<=1000;
        if(!last.us && ok) {
            last=sample;
            IOSleep(50);
            continue;
        }
        const bool valid=ok && sample.us-last.us<=500000 && loadPct(last,sample,busy);
        last=ok ? sample : Reading{};
        const unsigned cur=get(st.current);
        auto decision=policy.step(cur,sample.us,demand,busy,mask,peak,valid);
        if(get(st.stop))break;
        put(st.reason,decision.reason);
        put(st.polls,get(st.polls)+1);
        put(st.demand,get(st.demand)+unsigned(demand));
        put(st.busy,valid ? busy : 101);
        put(st.cooling,policy.cooling);
        if(mask==255 && peak>0 && unsigned(peak)>get(st.hottest))put(st.hottest,unsigned(peak));
        if(decision.reason==Invalid) {
            put(st.bad,get(st.bad)+1);
            ++misses;
        } else misses=0;
        if(decision.level!=cur && !send(p,decision.level))break;
        if(misses>=3) {put(st.error,104);break;}
        if(get(st.stop))break;
        IOSleep(50);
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
    static unsigned good;
    static bool progress;
    put(st.enabled,1);
    if(get(st.stage)==Sampling && !get(st.stop)) {
        unsigned busy=0;
        const Reading cur{v,us};
        const bool usable=!rc && mask==255 && peak>0 && peak<=cool;
        if(usable && loadPct(last,cur,busy)) {
            if(good<3)++good;
            progress|=cur.c.cp>last.c.cp && cur.c.busy>last.c.busy;
        } else {good=0; progress=false;}
        last=usable?cur:Reading{};
        if(good>=3 && progress && !get(st.stop)) {
            if(!dcvsBudget(p.rsc,*p.device,6)) {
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
        get(st.stage),good,get(st.current),get(st.high),get(st.changes),get(st.reason),
        get(st.error),get(st.fwError));
    snprintf(rows[1],96,"DCVS polls=%u active=%u busy=%u bad=%u cooling=%u max_dC=%u",
        get(st.polls),get(st.demand),get(st.busy),get(st.bad),get(st.cooling),get(st.hottest));
    return 2;
}
} // namespace gaokun::dcvs

extern "C" void gaokun_dcvs_retire(char *text,size_t bytes) {
    using namespace gaokun::dcvs;
    // Called before the normal IOPM shutdown notification, before the
    // journal lock. Never run GMU commands in the shutdown or panic path.
    put(st.stop,1);
    if(!get(st.enabled))return;
    if(preemption_enabled() && ml_get_interrupts_enabled()) {
        const auto limit=nowUs()+350000;
        while(get(st.stage)==Running && nowUs()<limit)IOSleep(1);
    }
    snprintf(text,bytes,"DCVS retire=%u ack=%u err=%u votes=%u\n",
        get(st.stage),get(st.current),get(st.error),get(st.changes));
}
