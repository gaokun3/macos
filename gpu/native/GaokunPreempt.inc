// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included at global scope after Desktop. All selection and record updates
// run under the publisher lock. The primary IRQ only acknowledges CP_SW.
namespace gaokun::priority {
struct Scheduler {
    NativeAdrenoRing low;
    NativeAdrenoSubmit submit;
    NativeAdrenoRing *rings[2]{};
    uint8_t *base=nullptr;
    uint64_t switches=0;
    bool failed=false;

    uint8_t *record(unsigned i) { return base+records+i*stride; }
    uint8_t *infoPage(unsigned i) { return base+smmu+i*4096; }
    static bool pending(NativeAdrenoRing &q) {
        uint32_t done=0;
        return q.fenceValue(&done) || done!=q.lastSubmitted();
    }
    void report() {
        auto *acc=__atomic_load_n(&publishedAcc,__ATOMIC_ACQUIRE);
        if(!acc)return;
        acc->setProperty("GaokunPreemptSwitches",switches,64);
        acc->setProperty("GaokunPreemptActive",uint64_t(!failed),32);
        acc->setProperty("GaokunPreemptRing",uint64_t(low.current()),32);
    }
    bool switchTo(unsigned i) {
        auto &p=*desktop->platform;
        auto &q=*rings[i];
        auto ops=runtimeCp(p);
        auto &io=ops.io;
        auto &o=p.device->owner;
        if(failed || faulted(p.events) || q.poisoned())return false;
        if(q.current())return true;
        // Do not preempt display work for a background job. A normal submit
        // can arrive before the previous high-priority flush interrupt.
        auto &out=*rings[1-i];
        if(i && pending(out) && out.wait(out.lastSubmitted(),&ops.clock,200000,nullptr)
                !=NativeAdrenoRingFenceComplete)return false;
        uint64_t ttbr=0;
        if(q.executedTable(&ttbr) || q.writePreemptWptr(record(i)) ||
           !NativeAdrenoPreempt::writeSmmuInfo(infoPage(i),ttbr,0xdecafbadu,0))return false;
        auto write=[&](uint32_t reg,uint32_t v) {
            return !io.write32(io.cookie,reg,v) && !io.barrier(io.cookie);
        };
        auto addr=[&](uint32_t reg,uint64_t va) {
            return write(reg,uint32_t(va)) && write(reg+1,uint32_t(va>>32));
        };
        // GMU offsets here are relative to its window (0x1f8c4 - 0x1a800).
        auto keep=[&](unsigned on) {
            return !o.write32(o.cookie,Window::Gmu,0x50c4*4,on) && !o.barrier(o.cookie);
        };
        auto epoch=[&](){return __atomic_load_n(&p.events.preemptIrqs,__ATOMIC_ACQUIRE);};
        const auto before=epoch();
        if(io.barrier(io.cookie) || !keep(1))return false;
        out.setCurrent(false);
        // STOP | LEVEL(1) | USES_GMEM | SKIP_SAVE_RESTORE, like the pinned
        // A690 SQE path. Never ring a doorbell during the transition.
        bool ok=addr(0x8a1,q.smmuInfoIova()) && addr(0x8a3,q.recordIova()) &&
                write(0x8a0,1u|(1u<<6)|(1u<<8)|(1u<<9));
        uint32_t ctl=1;
        for(unsigned tries=0;ok && tries<20000 && epoch()==before;++tries)
            ok=!faulted(p.events) && !ops.clock.idle(ops.clock.cookie);
        ok=ok && epoch()!=before && !io.read32(io.cookie,0x8a0,&ctl) && !(ctl&1);
        if(!keep(0) || !ok)return false;
        q.setCurrent(true);
        ++switches;
        return true;
    }
    bool select(unsigned i) {
        if(switchTo(i))return true;
        failed=true;
        report();
        return false;
    }
    bool start(Desktop &s) {
        auto &p=*s.platform;
        auto ops=runtimeCp(p);
        base=static_cast<uint8_t *>(s.device->in.command.cpu);
        rings[0]=s.ring;
        rings[1]=&low;
        if(low.attachSecondary(&ops.io,&ops.cache,base+ring,32768,ringVa+ring,
                  base+fence,4096,ringVa+fence) || submit.attach(&s.vm,&low))return false;
        const auto root=s.vm.ttbr0();
        for(unsigned i=0;i<2;++i) {
            auto &q=*rings[i];
            if(q.setPreempt(ringVa+records+i*stride,ringVa+smmu+4096*i,0) ||
               q.resetExecutedTable(root) || q.writePreemptRecord(record(i)) ||
               !NativeAdrenoPreempt::writeSmmuInfo(infoPage(i),root,0xdecafbadu,0))return false;
            q.tableInstalled(root);
        }
        __atomic_store_n(&p.events.preemptEnabled,1u,__ATOMIC_RELEASE);
        auto &io=ops.io;
        if(io.write32(io.cookie,0x8a1,0) || io.write32(io.cookie,0x8a2,0) ||
           io.write32(io.cookie,0x8e50,1) || io.write32(io.cookie,0x38,0x03d0e342u) ||
           io.barrier(io.cookie))return false;
        // Seed ring zero's save address before allowing the first switch.
        uint32_t nop=0x70108000u, f=0;
        return !s.ring->submitFramed(&nop,1,&f) &&
               s.ring->wait(f,&ops.clock,200000,nullptr)==NativeAdrenoRingFenceComplete;
    }
};
static Scheduler *scheduler;

// If a background IB was interrupted and no client submits again, service
// the return switch after the compositor's last DMA fence.
static void service(void *,wait_result_t) {
    uint64_t reported=0;
    for(;;) {
        IOSleep(1);
        gaokun_live_resume();
        auto &s=*scheduler;
        if(!s.failed && !s.low.current() && s.pending(s.low) && !s.pending(*s.rings[0]))
            s.select(1);
        if(s.switches!=reported) {reported=s.switches;s.report();}
        const bool stop=s.failed;
        gaokun_live_drop();
        if(stop)break;
    }
    thread_terminate(current_thread());
}
static bool initialize(Desktop &s) {
    unsigned ifpc=1;
    const bool explicitOff = PE_parse_boot_argn("gk-ifpc",&ifpc,sizeof(ifpc)) && ifpc==0;
    if(A690GmuEnableIfpc || !explicitOff || s.device->in.command.bytes!=bytes || gaokun_ttbr_mode()!=2)return true;
    scheduler=new Scheduler;
    return scheduler && scheduler->start(s);
}
static bool publish(IOService *acc) {
    if(!scheduler) {
        acc->setProperty("GaokunPreemptActive",uint64_t(0),32);
        return true;
    }
    scheduler->report();
    thread_t t=nullptr;
    if(kernel_thread_start(service,nullptr,&t)!=KERN_SUCCESS)return false;
    thread_deallocate(t);
    return true;
}
} // namespace gaokun::priority
bool gaokun_select_ring(NativeAdrenoRing *);
bool gaokun_select_ring(NativeAdrenoRing *q) {
    auto *s=gaokun::priority::scheduler;
    return s && (q==s->rings[0] || q==s->rings[1]) && s->select(q==s->rings[1]);
}
bool gaokun_normal_queue(NativeAdrenoSubmit **,NativeAdrenoRing **);
bool gaokun_normal_queue(NativeAdrenoSubmit **submit,NativeAdrenoRing **ring) {
    auto *s=gaokun::priority::scheduler;
    if(!s)return false;
    *submit=&s->submit;
    *ring=&s->low;
    return true;
}
