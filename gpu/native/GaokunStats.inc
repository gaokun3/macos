// SPDX-License-Identifier: BSD-2-Clause-Patent
// A display read must never block a submit or take a second lock.
#if GK3_MAIN
extern "C" { uint32_t gk_query[4]; }
#endif
extern "C" bool native_adreno_fences(uint32_t *,uint32_t *);
extern "C" bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *);
extern "C" bool native_adreno_fences_detail(uint32_t *issued,uint32_t *done,uint32_t *detail) {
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
    __atomic_add_fetch(&gk_query[ok?(observed==*issued?1:2):3],1u,__ATOMIC_RELAXED);
#endif
    if(detail){detail[0]=observed;detail[2]=ok?2:3;}
    IOLockUnlock(g.lock);
    return ok;
}
extern "C" bool native_adreno_fences(uint32_t *issued,uint32_t *done) {
    return native_adreno_fences_detail(issued,done,nullptr);
}
extern "C" void gaokun_client_sample(char *,size_t);
extern "C" void gaokun_client_sample(char *text,size_t length) {
    auto &d=native_adreno_metal_diag;
    snprintf(text,length,"GPU opens=%u closes=%u selectors=%u op=%u rc=%x call=%u mark=%x",
        d.opens,d.closes,d.ext_entries,d.ext_selector,d.ext_status,d.inflight,__atomic_load_n(&gkPluginStep,__ATOMIC_RELAXED));
}
