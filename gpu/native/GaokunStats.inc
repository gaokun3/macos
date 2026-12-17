// SPDX-License-Identifier: BSD-2-Clause-Patent
// A display read must never block a submit or take a second lock.
extern "C" bool native_adreno_fences(uint32_t *,uint32_t *);
extern "C" bool native_adreno_fences(uint32_t *issued,uint32_t *done) {
    if(!issued || !done || !g.published || !IOLockTryLock(g.lock))return false;
    *issued=g.ring->lastSubmitted();
    *done=g.ring->completedFence();
    IOLockUnlock(g.lock);
    return true;
}
extern "C" void gaokun_client_sample(char *,size_t);
extern "C" void gaokun_client_sample(char *text,size_t length) {
    auto &d=native_adreno_metal_diag;
    snprintf(text,length,"GPU opens=%u closes=%u selectors=%u op=%u rc=%x call=%u mark=%x",
        d.opens,d.closes,d.ext_entries,d.ext_selector,d.ext_status,d.inflight,__atomic_load_n(&gkPluginStep,__ATOMIC_RELAXED));
}
