// SPDX-License-Identifier: GPL-2.0-only
// Isolated kernel trial for SC8280XP. No global bridge-enable call,
// VPU execution, caller-supplied addresses or persistent mapping.
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <mach/vm_param.h>
#include <libkern/libkern.h>
#include "GaokunPinnedDma.h"
#include "IrisInfo.h"
#include "GaokunVideoArpTrial.h"
#include "GaokunVideoCpReport.h"
namespace gaokun::video::arp {
namespace {
#include "IrisArpScm.inc"
static_assert(PAGE_SIZE==page && GK_SCM_MP_ASSIGN==QCOM_SCM_MP_ASSIGN);
constexpr uint32_t fn(unsigned svc,unsigned cmd) {return 0x42000000u|(svc<<8)|cmd;}
static bool available(unsigned op) {
    const auto res=scmCall(fn(GK_SCM_SVC_INFO,GK_SCM_INFO_IS_CALL_AVAIL),1,fn(QCOM_SCM_SVC_MP,op)&~(1u<<30));
    return res.x0==0 && res.x1==1;
}
struct Scratch {
    PinnedDma owner;
    struct Span {void *cpu;uint64_t pa;size_t bytes;} buf{};
    Block mem()const{return {buf.pa,buf.bytes};}
    bool take(size_t bytes) {
        const uint64_t mask=pasMetadataMask() & ~(2*page-1);
        if (!owner.take(buf,bytes,true,mask) || !owner.verify(buf,true) ||
            !mem().valid(bytes) || (buf.pa&~mask)) return false;
        bzero(buf.cpu,bytes);
        __asm__ volatile("dsb sy":::"memory");
        return true;
    }
};
struct Bus {
    Scratch ctrl,pt,arp;
    Block control()const{return ctrl.mem();}
    Block tables()const{return pt.mem();}
    Block payload()const{return arp.mem();}
    unsigned char *commands() {return static_cast<unsigned char *>(ctrl.buf.cpu);}
    static Reply call(unsigned op,u32 info,const u64 *v) {
        auto res=scmCall(fn(QCOM_SCM_SVC_MP,op),info,v[0],v[1],v[2],v[3]);
        return {res.x0,res.x1,res.x2};
    }
    Reply create(const u64 *args) {return call(GK_SCM_MP_SHM_BRIDGE_CREATE,4,args);}
    Reply remove(u64 handle) {
        const u64 args[4]={handle,0,0,0};
        return call(GK_SCM_MP_SHM_BRIDGE_DELETE,1,args);
    }
    Reply assign(const u64 *args,u32 info) {return call(GK_SCM_MP_ASSIGN,info,args);}
};
}
} // namespace gaokun::video::arp
#ifdef GK3_IRIS_AVC
namespace gaokun::video::cp {
struct Allocation {
    arp::Bus bus{};
    arp::Outcome result{};
    arp::Grant<arp::Bus> grant{bus,result};
    void quarantine() {
        if (result.held&arp::kControl) bus.ctrl.owner.retainForReboot();
        if (result.held&arp::kTable) bus.pt.owner.retainForReboot();
        if (result.held&arp::kPayload) bus.arp.owner.retainForReboot();
    }
};
Allocation *acquire(Job &job) {
    using namespace gaokun::video::arp;
    if (!available(GK_SCM_MP_ASSIGN) || !available(GK_SCM_MP_SHM_BRIDGE_CREATE) ||
        !available(GK_SCM_MP_SHM_BRIDGE_DELETE)) return nullptr;
    auto *a=new Allocation{};
    if (!a) return nullptr;
    if (!a->bus.ctrl.take(page) || !a->bus.pt.take(page) || !a->bus.arp.take(arpBytes)) {
        delete a;return nullptr;
    }
    if (!a->grant.begin()) {
        a->grant.end(Mapping::rejected);
        job.held=a->result.held;
        a->quarantine();
        delete a;return nullptr;
    }
    job.cpu=static_cast<uint64_t *>(a->bus.pt.buf.cpu);
    job.table=a->bus.pt.buf.pa;
    job.data=a->bus.arp.buf.pa;
    job.grants=a->result.grants;
    return a;
}
bool relinquish(Allocation *a,Job &job) {
    if (!a) return false;
    const bool ok=a->grant.end(job.bank.held ? arp::Mapping::retain : arp::Mapping::passed);
    job.returned=a->result.returns;
    job.held=a->result.held;
    a->quarantine();
    delete a;
    return ok && !job.held;
}
}
#else
extern "C" int gaokun_arp_exercise(char *out,size_t size,unsigned mode);
extern "C" int gaokun_arp_exercise(char *out,size_t size,unsigned mode) {
    using namespace gaokun::video::arp;
    Outcome r{};
    Bus transport{};
    gaokun::video::cp::Report bank{};
    int rc=-1;
    if (mode==2) {
        // Never issue SCM commands or allocate DMA for the survey.
        if (gaokun::video::cp::exercise(bank,true,nullptr,0,0)) rc=0;
    } else if (!available(GK_SCM_MP_ASSIGN) || !available(GK_SCM_MP_SHM_BRIDGE_CREATE) ||
               !available(GK_SCM_MP_SHM_BRIDGE_DELETE)) r.step=-1;
    else if (!transport.ctrl.take(page) || !transport.pt.take(page) || !transport.arp.take(arpBytes)) r.step=-2;
    else if (trial(transport,r,[&] {
        if (mode==1) return Mapping::passed;
        // The payload now belongs solely to CP. Only the shared page
        // table is accessible. Recheck the routing under MediaLease.
        const bool ok=gaokun::video::cp::exercise(bank,false,
            static_cast<uint64_t *>(transport.pt.buf.cpu),transport.pt.buf.pa,transport.arp.buf.pa);
        if (bank.held) return Mapping::retain;
        return ok ? Mapping::passed : Mapping::rejected;
    })) rc=0;
    if (r.held&kControl) transport.ctrl.owner.retainForReboot();
    if (r.held&kTable) transport.pt.owner.retainForReboot();
    if (r.held&kPayload) transport.arp.owner.retainForReboot();
    snprintf(out,size,"GK3ARP st=%d grant=%x back=%x hold=%x bridge=%u/%u rc=%llx/%llx "
        "mode=%u cb=%u/%u ctl=%x a2=%x tt=%x fsr=%x seen=%u/%u attached=%u restored=%u result=%d",
        r.step,r.grants,r.returns,r.held,unsigned(r.created),unsigned(r.deleted),
        static_cast<unsigned long long>(r.error.status),static_cast<unsigned long long>(r.error.result),
        mode,bank.step,bank.code,bank.ctl,bank.attr2,bank.ttbr,bank.fsr,bank.seen,bank.leaves,
        bank.attached,unsigned(bank.restored),rc);
    return rc;
}

// Transfer ownership before clocks start. Do not touch the payload while
// CP owns it. The command page is independent of both protected spans.
int gaokun::video::cp::withGrant(Job &job,int (*start)(Job &)) {
    using namespace gaokun::video::arp;
    if (!start || job.cpu || job.grants || !available(GK_SCM_MP_ASSIGN) ||
        !available(GK_SCM_MP_SHM_BRIDGE_CREATE) || !available(GK_SCM_MP_SHM_BRIDGE_DELETE))
        return -330;
    Bus b{};
    if (!b.ctrl.take(page) || !b.pt.take(page) || !b.arp.take(arpBytes)) return -331;
    Outcome out{};
    int result=-332;
    const bool ok=trial(b,out,[&] {
        job.cpu=static_cast<uint64_t *>(b.pt.buf.cpu);
        job.table=b.pt.buf.pa;
        job.data=b.arp.buf.pa;
        result=start(job);
        job.cpu=nullptr;
        if (job.bank.held) return Mapping::retain;
        if (!result && job.bank.restored && job.drained) return Mapping::passed;
        return Mapping::rejected;
    });
    if (out.held&kControl) b.ctrl.owner.retainForReboot();
    if (out.held&kTable) b.pt.owner.retainForReboot();
    if (out.held&kPayload) b.arp.owner.retainForReboot();
    job.grants=out.grants;
    job.returned=out.returns;
    job.held=out.held;
    return ok ? 0 : (result ? result : -333);
}
#endif
