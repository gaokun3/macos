// SPDX-License-Identifier: BSD-2-Clause-Patent
// Called on a worker or the opt-in diagnostic client, never from an ISR.
// A short wait, compositor deadline or empty poll is not evidence of a hang.
namespace gaokun::lifecycle {
enum Reason : unsigned { NoReset, Stalled, Fatal, Poison, Diagnostic };
static bool probeUsed;
static unsigned pendingFault;
extern "C" void gaokun_global_fault();

static bool recover(NativeAdrenoVm *owner,Reason why) {
    auto &s=*desktop;
    auto &p=*s.platform;
    if(!owner || owner==&s.vm || blocked() || !resetMode || owner->resetLost() ||
       !p.held || p.healthy(p.cookie) || !p.gpuAllowed || !p.clocksAllowed ||
       (livePanel && (livePanel->scanFence.active() || livePanel->pendingHandle)))return false;
    uint64_t ttbr=0;
    uint32_t faults[4]{}, rptr=0,wptr=0,busy=0;
    if(gaokun_read_ttbr0(&ttbr) || s.vm.faultState(faults) ||
       !poll(p.io[2],0x50d0,0xc0,0) || !poll(p.io[2],0x9310,~0u,0) ||
       !word(p.io[7],0x806,rptr) || !word(p.io[7],0x807,wptr) || !word(p.io[7],0x210,busy))
        return false;
    // A lost commit can race the last writeback. Recheck the NC DMA
    // timestamp at the point of decision, even when Ring::wait is poisoned.
    auto *pool=static_cast<volatile uint32_t *>(s.device->in.command.cpu);
    __asm__ volatile("dsb sy" ::: "memory");
    const auto done=pool[(fenceVa-ringVa)/4+1];
    if(why!=Diagnostic && (owner!=s.submit.resetOwner() || ttbr!=owner->ttbr0() ||
       (why==Stalled && done>=s.ring->lastSubmitted())))return false;
    reason=why;
    gaokun_gpu_log("GX reset why=%u seq=%u done=%u rptr=%x wptr=%x status=%x irq=%x ttbr=%llx fsr=%x far=%x:%x syn=%x",
        unsigned(why),s.ring->lastSubmitted(),done,rptr,wptr,busy,
        __atomic_load_n(&p.events.fatalStatus,__ATOMIC_ACQUIRE),(unsigned long long)ttbr,
        faults[0],faults[2],faults[1],faults[3]);
    if(!down(s,true) || !up(s,owner))return false;
    // The backend drops its cached IBs on a suspend epoch, without losing
    // the VM. Only the failed owner's GET_STATUS reports device loss.
    gaokun_gpu_power_note(false);
    gaokun_gpu_power_note(true);
    ++resets;
    report();
    return true;
}

static void watch(void *,wait_result_t) {
    unsigned stagnant=0;
    uint32_t previous=0,lastRptr=0;
    for(;;) {
        IOSleep(100);
        if(blocked())continue;
        gaokun_live_resume();
        auto &s=*desktop;
        auto *owner=s.submit.resetOwner();
        const bool notified=__atomic_exchange_n(&pendingFault,0u,__ATOMIC_ACQ_REL);
        bool recovered=false;
        if(!blocked() && owner && !s.vm.poisoned()) {
            auto &p=*s.platform;
            auto &q=*s.ring;
            uint32_t done=0,rptr=0;
            if(faulted(p.events) || q.poisoned() || s.submit.poisoned()) {
                recovered=recover(owner,faulted(p.events)?Fatal:Poison);
                stagnant=0;
            } else if(!q.fenceValue(&done) && done<q.lastSubmitted() &&
                      word(p.io[7],0x806,rptr)) {
                if(done!=previous || rptr!=lastRptr)stagnant=0;
                previous=done;lastRptr=rptr;
                if(++stagnant>=51) {
                    recovered=recover(owner,Stalled);
                    stagnant=0;
                }
            } else stagnant=0;
        } else stagnant=0;
        if(notified && !recovered)gaokun_global_fault();
        gaokun_live_drop();
    }
}
} // namespace gaokun::lifecycle

bool gaokun_defer_fault();
bool gaokun_defer_fault() {
    using namespace gaokun::lifecycle;
    if(!resetMode || blocked())return false;
    __atomic_store_n(&pendingFault,1u,__ATOMIC_RELEASE);
    return true;
}
bool gaokun_gpu_blocked();
bool gaokun_gpu_blocked() {
    using namespace gaokun::lifecycle;
    return blocked() || __atomic_load_n(&pendingFault,__ATOMIC_ACQUIRE);
}
bool gaokun_gpu_recovery();
bool gaokun_gpu_recovery() {return gaokun::lifecycle::resetMode!=0;}
bool gaokun_reset_probe(NativeAdrenoVm *,const char *);
bool gaokun_reset_probe(NativeAdrenoVm *vm,const char *name) {
    using namespace gaokun;
    using namespace gaokun::lifecycle;
    if(resetMode!=2 || !vm || !name || strcmp(name,"nmw4reset") || probeUsed || blocked())return false;
    auto &s=*desktop;
    const auto ops=runtimeCp(*s.platform);
    if(s.submit.waitAll(&ops.clock,200000) || s.ring->idle(&ops.clock,200000))return false;
    if(!recover(vm,Diagnostic) && !blocked())return false;
    probeUsed=true;
    return true;
}
