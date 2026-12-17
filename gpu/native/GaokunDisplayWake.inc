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
void gaokun_display_sample(char *,size_t);
extern uint32_t gk_display_tick[2];
}
namespace {
struct DisplayWatch {
    IOSimpleLock *lock;
    void (*wake)(void *);
    void *context;
    unsigned armed,arms,signals,raced;
};
DisplayWatch watch{};
void signalPanel(bool recheck) {
    if(!__atomic_load_n(&watch.armed,__ATOMIC_ACQUIRE))return;
    auto *lock=__atomic_load_n(&watch.lock,__ATOMIC_ACQUIRE);
    if(!lock)return;
    auto irq=IOSimpleLockLockDisableInterrupt(lock);
    if(watch.wake && __atomic_exchange_n(&watch.armed,0u,__ATOMIC_ACQ_REL)) {
        // The registered IOInterruptEventSource queues work and returns.
        // Unregister cannot release its target until this call returns.
        __atomic_add_fetch(recheck?&watch.raced:&watch.signals,1u,__ATOMIC_RELAXED);
        watch.wake(watch.context);
    }
    IOSimpleLockUnlockEnableInterrupt(lock,irq);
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
    IOSimpleLockUnlockEnableInterrupt(lock,irq);
}
extern "C" void native_adreno_disarm_display_watch(void) {
    __atomic_store_n(&watch.armed,0u,__ATOMIC_RELEASE);
}
extern "C" void native_adreno_arm_display_watch(uint32_t,uint32_t,uint32_t target,bool surface) {
    // This variant uses the global CP timeline only, never a second ring.
    if(!target || surface || !__atomic_load_n(&watch.lock,__ATOMIC_ACQUIRE))return;
    __atomic_add_fetch(&watch.arms,1u,__ATOMIC_RELAXED);
    __atomic_store_n(&watch.armed,1u,__ATOMIC_SEQ_CST);
    uint32_t issued=0,done=0;
    // Close the window between the first check and arming, outside the
    // IRQ lock. A busy driver gate leaves the bounded timer in place.
    if(native_adreno_fences_detail(&issued,&done,nullptr) && int32_t(done-target)>=0)signalPanel(true);
}
extern "C" void gaokun_display_sample(char *row,size_t size) {
    auto value=[](unsigned *v){return __atomic_load_n(v,__ATOMIC_RELAXED);};
    snprintf(row,size,"GPU panelArms=%u panelIRQ=%u panelRace=%u panelWake=%u panelTimer=%u",
        value(&watch.arms),value(&watch.signals),value(&watch.raced),value(&gk_display_tick[0]),value(&gk_display_tick[1]));
}
