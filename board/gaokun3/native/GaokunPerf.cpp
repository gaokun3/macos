// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP EPSS. Adapted from Gaokun3-UniXNU's GaokunCpuFreq.cpp, with
// p12 OPP bounds, TSENS-v2 gating and separate L3 and CPU policies.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include "GaokunTouchStats.h"

extern "C" {
void gaokun_perf_start(void);
void gaokun_input_activity(void);
void gaokun_frame_timing(uint64_t,uint64_t,uint64_t);
void gaokun_perf_sample(char (*)[96]);
#if GK3_MAIN
unsigned gaokun_gpuss_temperature(int *);
#endif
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
uint64_t lastFlush,lastCopy,lastGap,inputGap,inputWindows;
uint32_t mode,temperature,requested[2],observed[2],cacheKHz,perCpu;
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
struct Domain {
    unsigned base,level[40],count,original[4],lanes;
    bool init(unsigned index) {
        base=index*4096;
        if ((epss.read(base)&1)==0 || epss.read(base)==UINT32_MAX) return false;
        const unsigned control=index?epss.read(base+0xb0):0u;
        if (control==UINT32_MAX) return false;
        lanes=index && (control&1) ? 4u : 1u;
        unsigned prev=0;
        for (unsigned i=0;i<40;++i) {
            const unsigned row=epss.read(base+0x100+i*4);
            if (row==UINT32_MAX) return false;
            const unsigned rate=(row>>30)?(row&255)*19200u:300000u;
            if (rate==prev) break;
            if (rate<prev || !rate) return false;
            prev=rate;
            count=i+1;
            // One-core turbo rows are never requested by the shared policy.
            level[i]=(index && ((row>>16)&7)==1)?0:rate;
        }
        if (count<2 || count>=40) return false;
        for (unsigned i=0;i<lanes;++i) {
            original[i]=epss.read(base+(index?0x320+4*i:0x90));
            if (original[i]>=count) return false;
        }
        return true;
    }
    int slot(unsigned rate) const {
        for (unsigned i=0;i<count;++i) if (level[i]==rate) return int(i);
        return -1;
    }
    bool set(unsigned n) const {
        if (n>=count || !level[n]) return false;
        for (unsigned i=0;i<lanes;++i) {
            if (base==4096 && i==1) continue; // MPIDR 0x100 belongs to firmware
            if (!epss.vote(base+(base?0x320+4*i:0x90),n)) return false;
        }
        return true;
    }
    void restore() const {
        for (unsigned i=0;i<lanes;++i) {
            if (base==4096 && i==1) continue;
            (void)epss.vote(base+(base?0x320+4*i:0x90),original[i]);
        }
    }
};
Domain little{},big{},l3{};
struct Target {unsigned e,p,l;};
constexpr Target policy[]={
    {1113600,1286400,1267200}, // idle / temperature limit
    {1670400,1747200,1689600}, // normal
    {2112000,2400000,1689600}  // foreground
};
unsigned hottest() {
    unsigned peak=0;
    // CPU0..7 and CPUSS0 on TSENS0, status in tenths of a degree C.
    for (unsigned i=1;i<=9;++i) {
        const auto v=sensors.read(0xa0+4*i);
        if (v==UINT32_MAX || !(v&(1u<<21)) || (v&0xfff)>1250) return 0;
        if ((v&0xfff)>peak) peak=v&0xfff;
    }
    return peak;
}
bool apply(const Target &t) {
    const int e=little.slot(t.e),p=big.slot(t.p),l=l3.slot(t.l);
    if (e<0 || p<0 || l<0) return false;
    // Preserve the firmware's L3 floor. Raise L3 before changing the
    // domains, and lower our own request only after both CPUs acknowledge.
    const unsigned next=unsigned(l)>l3.original[0]?unsigned(l):l3.original[0];
    const unsigned old=epss.read(0x90);
    if (old>=l3.count || (next>old && !l3.set(next))) return false;
    if (!little.set(unsigned(e)) || !big.set(unsigned(p))) return false;
    if (next<old && !l3.set(next)) return false;
    store(requested[0],t.e);
    store(requested[1],t.p);
    store(cacheKHz,l3.level[next]);
    return true;
}
void run(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-epss");
    if (!epss.init(0x18590000,0x4000) || !sensors.init(0x0c263000,0x200) ||
        !little.init(1) || !big.init(2) || !l3.init(0)) {
        store(mode,8u);
        IOLog("GK3EPSS: unusable registers/LUT counts=%u/%u/%u\n",little.count,big.count,l3.count);
        thread_terminate(current_thread());
        return;
    }
    store(perCpu,(little.lanes==4?1u:0u)|(big.lanes==4?2u:0u));
    IOLog("GK3EPSS: original kHz=%u/%u L3=%u per-core=%x\n",
        little.level[little.original[0]],big.level[big.original[0]],l3.level[l3.original[0]],load(perCpu));
    for (const auto &t:policy) {
        if (little.slot(t.e)<0 || big.slot(t.p)<0 || l3.slot(t.l)<0) {
            store(mode,9u);
            IOLog("GK3EPSS: requested OPP missing %u/%u/%u\n",t.e,t.p,t.l);
            thread_terminate(current_thread());
            return;
        }
    }
    bool hot=false,changed=false;
    unsigned selected=UINT32_MAX;
    for (;;) {
        const unsigned temp=hottest();
        store(temperature,temp);
        for (unsigned i=0;i<2;++i) {
            const unsigned v=epss.read(4096*(i+1)+0x20);
            store(observed[i],v==UINT32_MAX?0u:(v&255)*19200u);
        }
        if (temp>=720) hot=true;
        if (temp && temp<=630) hot=false;
        // Keep full multi-core performance OPP whenever thermals are healthy;
        // throttling to 1.11/1.28 GHz while WindowServer renders in software
        // creates a feedback loop where frames take >1.2s and stall indefinitely.
        const unsigned want=(!temp || hot)?0u:2u;
        if (want!=selected && (temp || changed)) {
            if (!apply(policy[want])) {
                little.restore(); big.restore(); l3.restore();
                store(mode,10u);
                IOLog("GK3EPSS: vote readback failed, restored previous requests\n");
                break;
            }
            changed=true;
            selected=want;
        }
        store(mode,!temp?7u:hot?4u:want+1);
        IOSleep(100);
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
            mask|=1u<<(4*bank+id-1);
        }
    }
    return mask;
}
#endif
extern "C" void gaokun_perf_start(void) {
    unsigned enable=0;
    if (!PE_parse_boot_argn("gaokun3-cpufreq",&enable,sizeof(enable)) || enable!=1) return;
    thread_t t=nullptr;
    if (kernel_thread_start(run,nullptr,&t)==KERN_SUCCESS) thread_deallocate(t);
}
extern "C" void gaokun_input_activity(void) {
    uint64_t now=mach_absolute_time(),none=0;
    store(lastInput,now);
    __atomic_compare_exchange_n(&pendingInput,&none,now,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
}
extern "C" void gaokun_frame_timing(uint64_t start,uint64_t before,uint64_t done) {
    if (done<before || before<start) return;
    auto prior=__atomic_exchange_n(&lastFrame,done,__ATOMIC_ACQ_REL);
    if (prior && done>=prior) store(lastGap,done-prior);
    store(lastFlush,before-start);
    store(lastCopy,done-before);
    __atomic_fetch_add(&copySum,done-before,__ATOMIC_RELAXED);
    __atomic_fetch_add(&flushSum,before-start,__ATOMIC_RELAXED);
    __atomic_fetch_add(&frameCount,1ULL,__ATOMIC_RELEASE);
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
