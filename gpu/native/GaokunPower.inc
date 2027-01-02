// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP GPU domain only. Hold the publisher gate throughout. All mappings,
// rails, CX clocks, firmware, IRQ routes and both SMMU banks remain owned.
#include "GaokunGpuGate.h"
namespace gaokun {
bool restartGmu(Device &);
namespace lifecycle {
static uint64_t resets, suspends, resumes;
static unsigned reason;
static Cp *cp;
static IONotifier *powerInterest;
extern "C" void gaokun_gpu_power_note(bool);
extern "C" uint32_t gaokun_table_fences[16];

static void report() {
    auto *a=__atomic_load_n(&publishedAcc,__ATOMIC_ACQUIRE);
    if(!a)return;
    a->setProperty("GaokunGpuResetCount",resets,64);
    a->setProperty("GaokunGpuResetLastReason",uint64_t(reason),32);
    a->setProperty("GaokunGpuPowerPhase",uint64_t(__atomic_load_n(&phase,__ATOMIC_ACQUIRE)),32);
    a->setProperty("GaokunGpuSuspends",suspends,64);
    a->setProperty("GaokunGpuResumes",resumes,64);
    a->setProperty("GaokunGpuResetMode",uint64_t(resetMode),32);
    a->setProperty("GaokunGpuSleepMode",uint64_t(sleepMode),32);
}
static bool fail(unsigned stage) {
    enter(Failed);
    gaokun_gpu_log("GX lifecycle failed stage=%u reason=%u; retaining DMA",stage,reason);
    report();
    return false;
}

static bool word(const ArmSmmu4KIo &io,unsigned reg,uint32_t &value) {
    return io.read32 && !io.read32(io.cookie,size_t(reg)*4,&value) &&
           !io.barrier(io.cookie) && value!=UINT32_MAX;
}
static bool put(const ArmSmmu4KIo &io,unsigned reg,uint32_t value) {
    return io.write32 && !io.write32(io.cookie,size_t(reg)*4,value) && !io.barrier(io.cookie);
}
static bool poll(const ArmSmmu4KIo &io,unsigned reg,uint32_t mask,uint32_t want) {
    for(unsigned n=0;n<1000;++n) {
        uint32_t v=0;
        if(!word(io,reg,v))return false;
        if((v&mask)==want)return true;
        IODelay(10);
    }
    return false;
}

static bool maskRoutes(Events &e,bool mask) {
    if(mask)__atomic_store_n(&e.paused,1u,__ATOMIC_SEQ_CST);
    else __atomic_store_n(&e.paused,0u,__ATOMIC_SEQ_CST);
    for(unsigned i=0;i<lineCount;++i) {
        if(!(e.installed&(1u<<i)) || e.mask(gicIds[i],mask))return false;
    }
    for(unsigned i=0;i<1000 && __atomic_load_n(&e.handlers,__ATOMIC_ACQUIRE);++i)IODelay(10);
    return !__atomic_load_n(&e.handlers,__ATOMIC_ACQUIRE);
}

// HFI_H2F_MSG_PREPARE_SLUMBER (33), two zero payload words, as in the
// pinned a6xx_hfi_send_prep_slumber. The normal boot OOB is held until here.
static bool slumber(Device &d,Platform &p) {
    const auto &gmu=p.io[2];
    if(!put(gmu,0x5040,0) || A690GmuOobGpuClear(&d.gmu))return false;
    uint32_t request[2]{},out[16]{},error=0;
    size_t count=0;
    auto delay=[](void *) -> int {IODelay(100);return 0;};
    return AdrenoHfiExchange(&d.gmu.hfi,33,request,2,1000,delay,out,16,&count,&error)
        ==AdrenoHfiSuccess && !error && put(gmu,0x9310,0) &&
        poll(gmu,0x930c,1u<<30,0);
}

// No ownership changes on a failed halt. In particular, never retire user
// references just because SQE was told to stop.
static bool down(Desktop &s,bool hung) {
    auto &d=*s.device;
    auto &p=*s.platform;
    auto &e=p.events;
    auto &gx=p.io[7];
    auto &gmu=p.io[2];
    if(blocked() || d.poisoned || !p.held || !p.clocksAllowed || !p.gpuAllowed ||
       p.healthy(p.cookie) || d.step!=Step::CpVerified || s.vm.poisoned() ||
       d.gmu.poisoned || A690GmuEnableIfpc)return false;
    enter(Quiescing);
    for(unsigned i=0;i<200 && __atomic_load_n(&readers,__ATOMIC_ACQUIRE);++i)IOSleep(1);
    if(__atomic_load_n(&readers,__ATOMIC_ACQUIRE) || d.gmu.hfi.pending_header ||
       !maskRoutes(e,true))return fail(1);
    const unsigned owned=(1u<<unsigned(Line::Gpu))|(1u<<unsigned(Line::Cb0));
    if(e.stopping || (e.failed&~owned) || (e.masked&~owned) || (!hung && e.failed) ||
       !poll(gmu,0x50d0,0xc0,0) || !poll(gmu,0x9310,~0u,0))return fail(2);
    if(!put(gx,0x38,0) || !put(gx,0x808,3))return fail(3);
    if(hung) {
        // Only the two assigned sources above may be rearmed. Clear CB0
        // W1C after the CP halt. Never clear global or GMU bank faults.
        uint32_t fault[4]{};
        auto &mmu=d.lease.io;
        size_t offset=s.smmu.stateHandle()->context_offset;
        if(!offset || s.vm.faultState(fault) ||
           (fault[0] && (mmu.write32(mmu.cookie,offset+0x58,fault[0]) ||
                         mmu.barrier(mmu.cookie))))return fail(4);
        __atomic_store_n(&e.failed,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&e.first,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&e.masked,0u,__ATOMIC_RELEASE);
        if(!put(gmu,0x50c3,0))return fail(5);
        // a6xx_gmu_rpmh_off, RSCC_TCS{0..3}_DRV0_STATUS.
        constexpr unsigned tcs[]={0x346,0x3ee,0x496,0x53e};
        for(auto reg:tcs)if(!poll(p.io[3],reg,1,1))return fail(5);
        if(!put(gmu,0x9314,7) || !put(gmu,0x9310,0))return fail(5);
    } else if(s.ring->busHalt(false,10000) || !slumber(d,p))return fail(6);
    if(!put(gmu,0x5193,~0u) || !put(gmu,0x9306,~0u) ||
       !put(gmu,0x5000,1) || !poll(gmu,0x5000,1,1))return fail(7);
    if(hung) {
        // Like Linux a6xx_gpu_sw_reset(), read this command register only
        // to drain the posted write. Its data is not an ACK. Preserve MMIO
        // and barrier errors, and require fresh HFI replies and CP readback.
        const auto resetLine=[&](uint32_t value) {
            uint32_t posted=0;
            if(!put(gx,0x43,value) || !gx.read32 ||
               gx.read32(gx.cookie,0x43*4,&posted) || gx.barrier(gx.cookie))return false;
            IODelay(value?101:1);
            return true;
        };
        if(s.ring->busHalt(true,10000) || !resetLine(1))return fail(8);
        if(!resetLine(0))return fail(12);
        // Keep the command processor quiesced until up() installs its
        // ring and page table again.
        if(!put(gx,0x808,3) || !poll(gmu,0x5000,1,1))return fail(121);
    }
    // RPMh stop. Watch the RSCC window, not a similarly numbered GX word.
    if(!put(gmu,0x9307,1))return fail(9);
    const bool stopped=poll(p.io[3],0x004,1u<<16,1u<<16);
    if(!put(gmu,0x9307,0) || !stopped)return fail(10);
    d.gx.gx_on=0;
    d.step=Step::Gmu;
    enter(Asleep);
    return true;
}

static bool up(Desktop &s,NativeAdrenoVm *lost) {
    auto &p=*s.platform;
    auto &d=*s.device;
    if(__atomic_load_n(&phase,__ATOMIC_ACQUIRE)!=Asleep)return false;
    enter(Restoring);
    const auto root=s.vm.ttbr0();
    uint64_t actual=0;
    if(!root || gaokun_write_ttbr0(root))return fail(111);
    if(gaokun_read_ttbr0(&actual) || actual!=root)return fail(112);
    if(s.vm.invalidateTlb())return fail(113);
    if(!restartGmu(d))return fail(114);
    auto ops=runtimeCp(p);
    auto &gx=p.io[7];
    d.step=Step::CpPrepare;
    auto &q=*s.ring;
    const uint32_t previous=q.lastSubmitted();
    if(previous>UINT32_MAX-3 || configureGx(d,ops.io) ||
       !put(gx,0x830,uint32_t(sqeVa)) || !put(gx,0x831,uint32_t(sqeVa>>32)) ||
       q.restart(previous) || !put(gx,0x808,1))return fail(13);
    q.tableInstalled(root);
    d.step=Step::CpInit;
    NativeAdrenoCpInit init;
    NativeAdrenoCpInitConfig cfg{sqeVa,0,1,6};
    uint32_t fence=0;
    auto wait=[&](){return q.wait(fence,&ops.clock,200000,nullptr)==NativeAdrenoRingFenceComplete;};
    if(init.run(&ops.io,&q,&cfg,&fence) || !wait())return fail(14);
    d.step=Step::CpZap;
    if(ops.authenticateZap(&p,d,q))return fail(15);
    auto *scratch=reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(d.in.command.cpu)+(scratchVa-ringVa));
    gk_seed(scratch);
    if(ops.cache.publish(ops.cache.cookie,scratch,4096) ||
       q.submit(cp->batch.words,GkWords,&fence) || !wait() ||
       ops.cache.acquire(ops.cache.cookie,scratch,4096) ||
       gk_verify(scratch,&cp->check) || s.smmu.observe())return fail(16);
    d.step=Step::CpVerified;
    d.cpSubmissions=q.submissions();
    d.cpCompleted=q.completedFence();
    for(auto &f:gaokun_table_fences)__atomic_store_n(&f,0u,__ATOMIC_RELEASE);
    if(!maskRoutes(p.events,false) || faulted(p.events) || !s.submit.afterRestart(lost))return fail(17);
    enter(Running);
    return true;
}

static bool suspend() {
    auto &s=*desktop;
    auto ops=runtimeCp(*s.platform);
    if(blocked() || s.submit.waitAll(&ops.clock,200000) || s.ring->idle(&ops.clock,200000) ||
       (livePanel && (livePanel->pendingHandle || livePanel->scanFence.active())) ||
       !down(s,false))return false;
    gaokun_gpu_power_note(false);
    ++suspends;
    report();
    return true;
}
static bool resume() {
    if(!up(*desktop,nullptr))return false;
    gaokun_gpu_power_note(true);
    ++resumes;
    report();
    return true;
}

static IOReturn notify(void *,void *,UInt32 message,IOService *,void *,vm_size_t) {
    if(message!=kIOMessageSystemWillSleep && message!=kIOMessageSystemHasPoweredOn &&
       message!=kIOMessageSystemWillNotSleep)return kIOReturnSuccess;
    gaokun_live_resume();
    const auto state=__atomic_load_n(&phase,__ATOMIC_ACQUIRE);
    bool ok=true;
    if(message==kIOMessageSystemWillSleep) {
        if(state==Running)ok=suspend();
    } else if(state==Asleep)ok=resume();
    gaokun_live_drop();
    return ok?kIOReturnSuccess:kIOReturnBusy;
}

static void configure(Cp &engine) {
    cp=&engine;
    // Independent bring-up profiles. Keep the burst lease and dual-ring
    // scheduler out of an unqualified full-domain transition.
    if(A690GmuEnableIfpc || engine.ring.preemption() || gaokun_ttbr_mode()!=2)return;
    PE_parse_boot_argn("gk-rst",&resetMode,sizeof(resetMode));
    PE_parse_boot_argn("gk-pm",&sleepMode,sizeof(sleepMode));
    if(resetMode>2)resetMode=0;
    if(sleepMode>2)sleepMode=0;
}
static void watch(void *,wait_result_t);
static bool publish() {
    if(sleepMode) {
        powerInterest=registerPrioritySleepWakeInterest(notify,cp);
        if(!powerInterest)return false;
        if(sleepMode==2) {
            gaokun_live_resume();
            bool ok=suspend() && resume();
            gaokun_live_drop();
            if(!ok)return false;
        }
    }
    if(resetMode) {
        thread_t t=nullptr;
        if(kernel_thread_start(watch,nullptr,&t)!=KERN_SUCCESS)return false;
        thread_deallocate(t);
    }
    report();
    return true;
}
} // namespace lifecycle
} // namespace gaokun
