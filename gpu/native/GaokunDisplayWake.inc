// SPDX-License-Identifier: BSD-2-Clause-Patent
// One physical FIFO, one panel. Like NativeAdrenoSubmit's display watch,
// the notification only schedules the display work loop. It never retires
// the frame. gpuWrote() must re-read the CP timestamp on that work loop.
#include <IOKit/IOLocks.h>
extern "C" {
bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *);
void native_adreno_register_display_wake(void (*)(void *),void *);
void native_adreno_arm_display_watch(uint32_t,uint32_t,uint32_t,bool);
void native_adreno_disarm_display_watch(void);
unsigned gaokun_display_sample(char (*)[96]);
bool gaokun_display_arm_gate(void);
#if GK3_MAIN
bool gaokun_display_gate_available(void);
void gaokun_display_gate_released(void);
extern uint32_t gaokun_scan_waiter;
void gaokun_rotation_wake(uint32_t *);
#endif
bool gaokun_display_watch_ready(void);
extern uint32_t gk_display_tick[2];
}
namespace {
struct DisplayWatch {
    IOSimpleLock *lock;
    void (*wake)(void *);
    void *context;
    unsigned registered,armed,arms,signals,raced,gateArms,gateWakes;
};
DisplayWatch watch{};
enum WaitFor : unsigned { Completion=1, Dispatch=2 };
void signalPanel(bool recheck,WaitFor kind=Completion) {
    if(__atomic_load_n(&watch.armed,__ATOMIC_ACQUIRE)!=kind)return;
    auto *lock=__atomic_load_n(&watch.lock,__ATOMIC_ACQUIRE);
    if(!lock)return;
    auto irq=IOSimpleLockLockDisableInterrupt(lock);
    unsigned expected=kind;
    if(watch.wake && __atomic_compare_exchange_n(&watch.armed,&expected,0u,false,
                                                  __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        // The registered IOInterruptEventSource queues work and returns.
        // Unregister cannot release its target until this call returns.
        auto *counter=kind==Dispatch?&watch.gateWakes:(recheck?&watch.raced:&watch.signals);
        __atomic_add_fetch(counter,1u,__ATOMIC_RELAXED);
        watch.wake(watch.context);
    }
    IOSimpleLockUnlockEnableInterrupt(lock,irq);
}
bool armPanel(WaitFor kind) {
    if(!gaokun_display_watch_ready())return false;
    auto *lock=__atomic_load_n(&watch.lock,__ATOMIC_ACQUIRE);
    auto irq=IOSimpleLockLockDisableInterrupt(lock);
    const bool registered=watch.wake!=nullptr;
    if(registered) {
        __atomic_add_fetch(kind==Dispatch?&watch.gateArms:&watch.arms,1u,__ATOMIC_RELAXED);
        __atomic_store_n(&watch.armed,unsigned(kind),__ATOMIC_SEQ_CST);
    }
    IOSimpleLockUnlockEnableInterrupt(lock,irq);
    return registered;
}
}
extern "C" void native_adreno_register_display_wake(void (*callback)(void *),void *ctx) {
    auto *lock=__atomic_load_n(&watch.lock,__ATOMIC_ACQUIRE);
    if(!lock && callback) {
        auto *allocated=IOSimpleLockAlloc();
        if(!allocated)return;
        if(__atomic_compare_exchange_n(&watch.lock,&lock,allocated,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))lock=allocated;
        else IOSimpleLockFree(allocated);
    }
    if(!lock)return;
    auto irq=IOSimpleLockLockDisableInterrupt(lock);
    __atomic_store_n(&watch.armed,0u,__ATOMIC_RELEASE);
    watch.wake=callback;watch.context=callback?ctx:nullptr;
    __atomic_store_n(&watch.registered,callback?1u:0u,__ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(lock,irq);
}
extern "C" bool gaokun_display_watch_ready(void) {
    return __atomic_load_n(&watch.registered,__ATOMIC_ACQUIRE)!=0;
}
extern "C" void native_adreno_disarm_display_watch(void) {
    __atomic_store_n(&watch.armed,0u,__ATOMIC_RELEASE);
}
extern "C" void native_adreno_arm_display_watch(uint32_t,uint32_t,uint32_t target,bool surface) {
    // This variant uses the global CP timeline only, never a second ring.
    if(!target || surface || !armPanel(Completion))return;
    uint32_t issued=0,done=0;
    // Close the window between the first check and arming, outside the
    // IRQ lock. A busy driver gate leaves the bounded timer in place.
    if(native_adreno_fences_detail(&issued,&done,nullptr) && int32_t(done-target)>=0)signalPanel(true);
}
// A failed try-lock has no trusted target yet. Wait for runCore to drop
// the dispatch lock and re-enter gpuWrote(), never fabricate a fence value.
extern "C" bool gaokun_display_arm_gate(void) {
#if GK3_MAIN
    if(!armPanel(Dispatch))return false;
    // The unlock could have preceded the arm. Never take g.lock under watch.lock.
    if(gaokun_display_gate_available())signalPanel(false,Dispatch);
    return true;
#else
    return false;
#endif
}
#if GK3_MAIN
extern "C" void gaokun_display_gate_released(void) {
    if(__atomic_load_n(&gaokun_scan_waiter,__ATOMIC_ACQUIRE) &&
       __atomic_exchange_n(&gaokun_scan_waiter,0u,__ATOMIC_ACQ_REL))
        gaokun_rotation_wake(&gaokun_scan_waiter);
    signalPanel(false,Dispatch);
}
#endif
extern "C" unsigned gaokun_display_sample(char (*rows)[96]) {
    if(!gaokun_display_watch_ready())return 0;
    auto value=[](unsigned *v){return __atomic_load_n(v,__ATOMIC_RELAXED);};
    snprintf(rows[0],96,"GPU panelArms=%u panelIRQ=%u panelRace=%u",
        value(&watch.arms),value(&watch.signals),value(&watch.raced));
    snprintf(rows[1],96,"GPU panelGate=%u panelOpen=%u panelWake=%u panelTimer=%u",
        value(&watch.gateArms),value(&watch.gateWakes),value(&gk_display_tick[0]),value(&gk_display_tick[1]));
    return 2;
}
