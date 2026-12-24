// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP SMCCC transport adapted from GaokunR3Support/GaokunQcomBus.cpp.
// Private to the single cold-start worker. No user client or raw SCM endpoint.
Board *coldBoard;
thread_t coldThread;
bool gpuPasCall(uint32_t op,uint32_t args,uint64_t pas,uint64_t b,uint64_t c,
                int64_t *monitor,uint64_t *service) {
    if (!monitor || !service || current_thread()!=coldThread || !coldBoard || pas!=13)
        return false;
    *monitor=-1;
    *service=UINT64_MAX;
    auto &owner=*coldBoard;
    auto &p=owner.p;
    const auto *dev=p.device;
    if (!dev || !dev->claimed || !dev->retain || dev->poisoned ||
        dev->step!=Step::CpZap || !p.held || !p.clocksAllowed ||
        p.rsc.stage!=Rsc::Ready || p.rsc.confirmed!=9 ||
        !owner.g.provider->isOpen(owner.g.client) || health(&owner) || faulted(p.events))
        return false;
    const auto &meta=p.zap.metadata;
    switch(op) {
        case QCOM_SCM_PAS_INIT_IMAGE:
            if (p.zap.stage!=Zap::Metadata || args!=qcom_scm_args(2,QCOM_SCM_VAL,QCOM_SCM_RW,0) ||
                !meta.pa || meta.bytes!=0x4000 || b!=meta.pa || (b&0x3fff) ||
                c || !meta.cpu || dev->metadataBytes!=6708 ||
                __builtin_memcmp(meta.cpu,
                                 dev->metadata,dev->metadataBytes)) return false;
            break;
        case QCOM_SCM_PAS_MEM_SETUP:
            if (p.zap.stage!=Zap::Setup || args!=qcom_scm_args(3,0,0,0) ||
                b!=zapRegion.pa || c!=zapRegion.visible) return false;
            break;
        case QCOM_SCM_PAS_AUTH_AND_RESET:
            if (p.zap.stage!=Zap::Auth || args!=qcom_scm_args(1,0,0,0) || b || c)
                return false;
            break;
        default: return false;
    }
    // An interrupted call is the same invocation, resumed using the secure
    // monitor's x6 token. A busy or failed call is never issued a second time.
    uint64_t fn=qcom_scm_fn(QCOM_SCM_SVC_PIL,op),token=0;
    for (unsigned resume=0;resume<1024;++resume) {
        register uint64_t x0 __asm__("x0")=fn,x1 __asm__("x1")=args,
            x2 __asm__("x2")=pas,x3 __asm__("x3")=b,x4 __asm__("x4")=c,
            x5 __asm__("x5")=0,x6 __asm__("x6")=token,x7 __asm__("x7")=0;
        __asm__ volatile("dsb sy\n\tsmc #0\n\tisb"
            : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3),"+r"(x4),"+r"(x5),"+r"(x6),"+r"(x7)
            : : "x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","cc","memory");
        *monitor=static_cast<int64_t>(x0);
        *service=x1;
        if (x0!=QCOM_SCM_INTERRUPTED) {
            gaokun_gpu_log("PAS op=%x smc=%lld x1=%llx resume=%u",op,(long long)*monitor,
                           (unsigned long long)x1,resume);
            return x0==0 && x1==0 && !health(&owner) && !faulted(p.events);
        }
        fn=QCOM_SCM_INTERRUPTED;
        token=x6;
    }
    return false;
}
