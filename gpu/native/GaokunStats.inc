// SPDX-License-Identifier: BSD-2-Clause-Patent
// A display read must never block a submit or take a second lock.
#if GK3_MAIN
#include "GaokunFence.h"
extern "C" {
uint32_t gk_query[4], gk_fast_query[5], gk_fast_enabled;
void gaokun_publish_window(bool);
void gaokun_capture_scan(uint32_t);
bool gaokun_display_query(uint32_t, uint32_t *, uint32_t *, uint32_t *);
}
static GaokunFenceWindow gkWindow{};
// Live rotation is a separate submitter, never a fence query. Only enter on
// an idle, healthy renderer. The caller already holds the IOSurface mapping.
extern "C" bool gaokun_live_take(void);
extern "C" void gaokun_live_drop(void);
extern "C" bool gaokun_live_valid(void);
extern "C" void gaokun_live_resume(void);
// Only a submitted rotation with a retained source may resume. Like
// NativeAdrenoPublish::runCore, always inspect the FIFO under g.lock.
extern "C" void gaokun_live_resume(void) { IOLockLock(g.lock); }
extern "C" bool gaokun_live_valid(void) {
    return !gaokun_gpu_blocked() && __atomic_load_n(&g.published,__ATOMIC_ACQUIRE) &&
           !g.ring->poisoned() && !g.submit->poisoned() && !g.vm->poisoned();
}
extern "C" bool gaokun_live_take(void) {
    if (!__atomic_load_n(&g.published,__ATOMIC_ACQUIRE) || !IOLockTryLock(g.lock)) return false;
    if (gaokun_live_valid()) return true;
    IOLockUnlock(g.lock);
    return false;
}
extern "C" void gaokun_live_drop(void) { IOLockUnlock(g.lock); }
#if GK3_DISPLAY_IRQ
// Only close the check/arm race. No BO, timestamp, or target crosses this probe.
extern "C" bool gaokun_display_gate_available(void);
extern "C" bool gaokun_display_gate_available(void) {
    if (!__atomic_load_n(&g.published, __ATOMIC_ACQUIRE) || !IOLockTryLock(g.lock)) return false;
    IOLockUnlock(g.lock);
    return true;
}
#endif

// Called under g.lock. Only the pre-doorbell cache pass can be overlapped.
// No mapping, IB or job pointer escapes the submitter. VM fail() closes the
// window before quarantine. A failed/poisoned ring cannot open another one.
extern "C" void gaokun_publish_window(bool enter) {
    if (!__atomic_load_n(&gk_fast_enabled, __ATOMIC_ACQUIRE)) return;
    if (!enter) { gkWindow.end(); return; }
    if (!__atomic_load_n(&g.published, __ATOMIC_ACQUIRE) ||
        g.ring->poisoned() || g.submit->poisoned() || g.vm->poisoned()) return;
    gkWindow.begin(g.ring->lastSubmitted());
}
#endif
extern "C" bool native_adreno_fences(uint32_t *,uint32_t *);
extern "C" bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *);
static bool readGaokunFences(uint32_t *issued,uint32_t *done,uint32_t *detail,
                            [[maybe_unused]] bool capture) {
    if(detail){detail[0]=detail[1]=0;detail[2]=1;}
    if(!issued || !done || !__atomic_load_n(&g.published,__ATOMIC_ACQUIRE))return false;
    if(!IOLockTryLock(g.lock)) {
#if GK3_MAIN
        __atomic_add_fetch(&gk_query[0],1u,__ATOMIC_RELAXED);
#endif
        return false;
    }
    *issued=g.ring->lastSubmitted();
    // This board has exactly one FIFO ring. Observe its DMA timestamp even
    // while userspace has not yet waited, without retiring userspace jobs.
    uint32_t observed=0;
    bool ok=!g.ring->poisoned() && !g.submit->poisoned() && !g.vm->poisoned() &&
            !g.ring->fenceValue(&observed) && observed<=*issued;
    if(ok)*done=observed;
#if GK3_MAIN
    // Only the first successful query for this swap can reserve the FIFO.
    // Do it under the lock that supplied the real target, before a second
    // submitter can ring the doorbell. IRQ rechecks never reserve a turn.
    if(capture && ok && observed<*issued)gaokun_capture_scan(*issued);
    __atomic_add_fetch(&gk_query[ok?(observed==*issued?1:2):3],1u,__ATOMIC_RELAXED);
#endif
    if(detail){detail[0]=observed;detail[2]=ok?2:3;}
    IOLockUnlock(g.lock);
    return ok;
}
extern "C" bool native_adreno_fences_detail(uint32_t *issued,uint32_t *done,uint32_t *detail) {
    return readGaokunFences(issued,done,detail,false);
}
extern "C" bool native_adreno_fences(uint32_t *issued,uint32_t *done) {
    return native_adreno_fences_detail(issued,done,nullptr);
}
#if GK3_MAIN
// GopFramebuffer e8cb5e12 permits progress on an already captured target.
// Gaokun has no surface timeline or second ring. The immutable, pinned ring
// reads its WC timestamp through the original cache.acquire/health checks.
// A timestamp never retires a job or supplies the first target for a swap.
extern "C" bool gaokun_display_query(uint32_t target, uint32_t *issued,
                                     uint32_t *done, uint32_t *detail) {
    if (!__atomic_load_n(&gk_fast_enabled, __ATOMIC_ACQUIRE))
        return readGaokunFences(issued, done, detail, !target);
    if (!issued || !done || !detail || !__atomic_load_n(&g.published, __ATOMIC_ACQUIRE))
        return false;
    auto note = [](unsigned index) {
        __atomic_add_fetch(&gk_fast_query[index], 1u, __ATOMIC_RELAXED);
    };
    if (target) {
        uint32_t observed = 0;
        auto result = gkWindow.observe(target, observed, [](uint32_t *word) {
            return g.ring->fenceValue(word) == kIOReturnSuccess;
        });
        if (result == GaokunFenceWindow::Complete || result == GaokunFenceWindow::Pending) {
            *issued = target;
            *done = detail[0] = observed;
            detail[1] = 0;
            detail[2] = 2;
            note(result == GaokunFenceWindow::Complete ? 0 : 1);
            return true;
        }
        if (result == GaokunFenceWindow::Changed) note(2);
    }
    const bool ok = readGaokunFences(issued, done, detail, !target);
    if (!ok && detail[2] == 1) note(target ? 4 : 3);
    return ok;
}
#endif
extern "C" void gaokun_client_sample(char *,size_t);
extern "C" void gaokun_client_sample(char *text,size_t length) {
    auto &d=native_adreno_metal_diag;
    snprintf(text,length,"GPU opens=%u closes=%u selectors=%u op=%u rc=%x call=%u mark=%x",
        d.opens,d.closes,d.ext_entries,d.ext_selector,d.ext_status,d.inflight,__atomic_load_n(&gkPluginStep,__ATOMIC_RELAXED));
}
