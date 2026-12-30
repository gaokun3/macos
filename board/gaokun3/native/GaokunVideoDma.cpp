// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP adaptation of UniXNU-sheng's VideoProbe.cpp. The kit owns all
// table programming and exact stream transactions. No global SMMU reset.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>
#include <mach/vm_param.h>
#include <sys/errno.h>
#include "GaokunUsb.h"
#include "GaokunReadBus.h"
#include "GaokunPinnedDma.h"
#include "GaokunVideoDma.h"
#include "GaokunMediaRoutes.h"
#include "GaokunVideoDomain.h"
#include "GaokunVideoPower.h"
#include "IrisStreams.h"
#if (defined(GK3_IRIS_ARP_TRIAL) || defined(GK3_IRIS_AVC)) && GK3_IRIS_VT
#include "iris/GaokunVideoCpBank.h"
#endif
#include "GaokunAdspDma.h"
#include "GaokunSlpiDma.h"
#include "GaokunCdspSmmu.h"
#include "QcomIrisMmu.h"
#include "IrisQueues.h"

extern "C" uint64_t vm_first_phys;
extern "C" unsigned long gPhysBase;
extern "C" boolean_t pmap_valid_page(ppnum_t);

#if GK3_IRIS_VT
#include "iris/GaokunIrisRuntime.h"
#endif
namespace gaokun {MediaRoutes mediaRoutes{};}
namespace gaokun::video {
namespace {
#include "IrisPages.inc"

// A 16 KiB kernel can supply separate, wired 4 KiB pages. Only the first
// table granule of each allocation is ever published to the SMMU.
struct VideoDomain {
    qcom_iris_mmu mmu;
    TablePages pages;
    IOBufferMemoryDescriptor *queues, *frames;
    FrameArena frame;
    uint32_t iova;
};
VideoDomain v{};
#include "IrisMap.inc"

// Scope the kit callbacks to the two register pages for globals and
// one verified free bank. Never map the other clients' context pages.
template<unsigned Bank>
struct DomainIo {
    static_assert(
#if (defined(GK3_IRIS_ARP_TRIAL) || defined(GK3_IRIS_AVC)) && GK3_IRIS_VT
        Bank==kArpBank ||
#endif
        Bank==kVideoBank || Bank==kVideoFwCandidate ||
        Bank==adsp_board::AudioDma::bank || Bank==slpi::SlpiDma::bank);
    static constexpr unsigned context=kAperture/2+Bank*kPage;
    static constexpr unsigned attrOff=kPage+4*Bank;
    unsigned fwSlot=kSmmuGroups;
    gkusb::Window gr, cb;
    ArmSmmu4KStream routes[2]{};
    uint32_t prior[2]{};
    unsigned reservedSlots = 0;
    ArmSmmu4KStreamState state{};
    ArmSmmu4KIo kit{this, kAperture, read32, read64, write32, write64, sync};
    static int sync(void *) { barrier(); return 0; }
    static int read32(void *p, size_t off, uint32_t *val) {
        auto &d = *static_cast<DomainIo *>(p);
        if (off & 3) return 1;
        if (off < kAppsSmmuGrSize) *val = d.gr.read(unsigned(off));
        else if (off >= context && off < context+kPage)
            *val = d.cb.read(unsigned(off-context));
        else return 1;
        return 0;
    }
    static int write32(void *p, size_t off, uint32_t val) {
        auto &d = *static_cast<DomainIo *>(p);
        if (off & 3) return 1;
#if (defined(GK3_IRIS_ARP_TRIAL) || defined(GK3_IRIS_AVC)) && GK3_IRIS_VT
        if constexpr (Bank==kArpBank) {
            if (!cp::allows(d.routes,d.prior,d.reservedSlots,off,val)) return 1;
        }
#endif
        if (off >= context && off < context+kPage) {
            d.cb.ptr[(off-context)/4] = val;
        } else {
            if (off != attrOff && off != attrOff+0x800) {
                if constexpr (Bank==kVideoBank || Bank==kArpBank) {
                    if (!ownsDmaSlot(d.routes,d.reservedSlots,off)) return 1;
                } else if constexpr (Bank==adsp_board::AudioDma::bank) {
                    if (d.reservedSlots!=1 || !adsp_board::AudioDma::allows(
                            d.routes[0].slot,d.prior[0],off,val)) return 1;
                } else if constexpr (Bank==slpi::SlpiDma::bank) {
                    if (d.reservedSlots!=1 || !slpi::SlpiDma::allows(
                            d.routes[0].slot,d.prior[0],off,val)) return 1;
                } else if (!firmwareRouteWrite(d.fwSlot,off,val)) return 1;
            }
            d.gr.ptr[off/4] = val;
        }
        barrier();
        return 0;
    }
    static volatile uint64_t *ttbr(void *p, size_t off) {
        auto &d = *static_cast<DomainIo *>(p);
        if (off != context+0x20 && off != context+0x28) return nullptr;
        return reinterpret_cast<volatile uint64_t *>(d.cb.ptr+(off-context)/4);
    }
    static int read64(void *p, size_t off, uint64_t *val) {
        // Inspect both TTBRs before selecting a slot. The reservation
        // requirement applies to writes only.
        auto *reg = ttbr(p, off);
        if (!reg) return 1;
        *val = *reg;
        return 0;
    }
    static int write64(void *p, size_t off, uint64_t val) {
        if constexpr (Bank==kArpBank) {
            if (static_cast<DomainIo *>(p)->reservedSlots!=2) return 1;
        }
        auto *reg = ttbr(p, off);
        if (ownsVideoTlbival(Bank, off, val)) {
            auto &d = *static_cast<DomainIo *>(p);
            reg = reinterpret_cast<volatile uint64_t *>(d.cb.ptr+(off-context)/4);
        }
        if (!reg) return 1;
        *reg = val;
        barrier();
        return 0;
    }
    bool put(uint32_t off, uint32_t val) {
        return !write32(this,off,val) && gr.read(off) == val;
    }
    void sample(DmaReport &r) {
        r.ctl = cb.read(0); r.fsr = cb.read(0x58); r.tcr2 = cb.read(0x10);
        r.attr = gr.read(kVideoAttr); r.attr2 = gr.read(kVideoAttr2); r.gfsr = gr.read(0x48);
        r.tcr = cb.read(0x30); r.mair = cb.read(0x38); r.mair1 = cb.read(0x3c);
        if (reservedSlots==2) {
            r.slot0 = gr.read(0xc00+4*routes[0].slot);
            r.slot1 = gr.read(0xc00+4*routes[1].slot);
        }
    }
    bool choose(DmaReport &r) {
        // These two exact aliases have the same coverage as the DT's
        // <0x2a00 0x400>. Do not create a wildcard or consume a valid SMR.
        for (unsigned i = 0; i < kSmmuGroups && r.slots < 2; ++i) {
            if (gr.read(0x800+4*i)) continue;
            const uint32_t old = gr.read(0xc00+4*i);
            if (!r.slots) r.unused = old;
            if (old && old != kFault) continue;
            const unsigned n = r.slots++;
            routes[n] = {i, uint16_t(kSmmuSidDma | n*kSmmuSidMask)};
            prior[n] = old;
        }
        return r.slots == 2;
    }
    bool claim(DmaReport &r) {
        for (unsigned i=0; i<2; ++i) {
            const unsigned index = 4*routes[i].slot;
            if (gr.read(0x800+index) || gr.read(0xc00+index) != prior[i]) return false;
            ++reservedSlots;
            if (!put(0xc00+index,kFault)) return false;
        }
        ArmSmmu4KStreamResult result{};
        r.streams = ArmSmmu4KCheckFaultedStreams(&kit,routes,2,kVideoBank,&result);
        return !r.streams;
    }
    bool detach() {
        if (state.poisoned) return false;
        ArmSmmu4KStreamResult result{};
        if (state.attached && ArmSmmu4KFaultStreams(&kit,&state,&result)) return false;
        while (reservedSlots) {
            const unsigned i=reservedSlots-1, index=4*routes[i].slot;
            const auto smr = gr.read(0x800+index);
            if (gr.read(0xc00+index)!=kFault ||
                (smr && (smr!=(0x80000000u|routes[i].sid) || !put(0x800+index,0))) ||
                !put(0xc00+index,prior[i])) return false;
            --reservedSlots;
        }
        return true;
    }
};

bool firmwareReserved() {
    const uint64_t end = kFwRegionPa+kFwRegionSize;
    if (end <= gPhysBase && end <= vm_first_phys) return true;
    for (uint64_t at = kFwRegionPa; at < end; at += PAGE_SIZE)
        if (pmap_valid_page(ppnum_t(atop(at)))) return false;
    return true;
}

int makeQueues(DmaReport &r) {
    const unsigned size = qcom_iris_uc_region_size();
    if (size != 0x400000 || size % PAGE_SIZE) return -121;
    // VPU polls these without CPU cache snooping. Map only this 4 MiB
    // descriptor, never an arbitrary physical or user-supplied address.
    const auto options = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone |
                         IOOptionBits(kIOMapWriteCombineCache);
    auto *mem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,options,size,PAGE_SIZE);
    if (!mem) return -122;
    if (mem->prepare() != kIOReturnSuccess) { mem->release(); return -123; }
    v.queues = mem;
    auto *base = static_cast<uint8_t *>(mem->getBytesNoCopy());
    if (!base || mem->getLength()!=size) return -124;
    if (!PinnedDma::verifyPages(mem,size,0,true,r.checked,r.cache)) return -127;
    bzero(base,size);
    const int error = mapPrepared(mem,0,size,1u<<20,&v.iova);
    if (error) return error;
    if (v.iova != QCOM_IRIS_IOVA_BASE) return -125;
    const qcom_iris_queues q{base,v.iova};
    auto *sfr = reinterpret_cast<volatile uint32_t *>(base+QCOM_IRIS_QUEUE_BYTES);
    qcom_iris_queues_init(&q,sfr);
    auto *tbl = reinterpret_cast<volatile qcom_iris_queue_table *>(base);
    if (sfr[0]!=4096 || tbl->num_q!=3 || tbl->q_hdr[0].start_addr!=v.iova+sizeof(*tbl)) return -126;
    return 0;
}

int makeFrames() {
    constexpr auto bytes=FrameArena::limit;
    const auto options=IOOptionBits(kIODirectionInOut)|kIOMemoryMapperNone|
                       IOOptionBits(kIOMapWriteCombineCache);
    auto *mem=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,options,bytes,PAGE_SIZE);
    if (!mem) return -220;
    if (mem->prepare()!=kIOReturnSuccess) {mem->release(); return -221;}
    v.frames=mem;
    auto *base=static_cast<uint8_t *>(mem->getBytesNoCopy());
    unsigned checked=0, cache=0;
    if (!base || mem->getLength()!=bytes || !PinnedDma::verifyPages(mem,bytes,0,true,checked,cache))
        return -222;
    bzero(base,bytes);
    barrier();
    if (const int rc=mapPrepared(mem,0,bytes,1u<<20,&v.frame.iova)) return rc;
    if (v.frame.iova<QCOM_IRIS_IOVA_BASE+qcom_iris_uc_region_size() ||
        v.frame.iova>kDmaMaskMax-(bytes-1)) return -223;
    v.frame.cpu=base;
    v.frame.sync=cleanToPoc;
    return 0;
}

void dropMemory() {
    if (v.frames) {
        v.frames->complete();
        OSSafeReleaseNULL(v.frames);
    }
    v.frame={};
    if (v.queues) {
        v.queues->complete();
        OSSafeReleaseNULL(v.queues);
    }
    qcom_iris_mmu_free(&v.mmu);
    for (size_t i=0; i<v.pages.count; ++i) {
        auto *mem = v.pages.pages[i].memory;
        mem->complete();
        mem->release();
    }
    if (v.pages.pages) IODeleteData(v.pages.pages,TablePages::Page,v.pages.capacity);
    v.pages = {};
    v.iova = 0;
}
} // anonymous namespace

#if GK3_IRIS_VT
int runtime::map(IOMemoryDescriptor *m,uint64_t first,uint64_t end,uint32_t *iova) {
    if (!v.mmu.programmed || v.mmu.poisoned || !m || !iova || end<=first || end>m->getLength()) return -EINVAL;
    const int rc=mapPrepared(m,first,end,4096,iova);
    // On a partial map failure keep the descriptor wired for reboot.
    if (rc && v.mmu.poisoned) *iova=UINT32_MAX;
    return rc;
}
int runtime::unmap(uint32_t iova,uint64_t bytes) {
    if (!v.mmu.programmed || v.mmu.poisoned || !bytes || bytes>UINT32_MAX ||
        iova<0x25c00000u || bytes>0xe0000000u-iova || iova>=0xe0000000u) return -EINVAL;
    return qcom_iris_mmu_unmap(&v.mmu,iova,uint32_t(bytes));
}
#endif

int testDma(MediaLease &routes,unsigned stage, const SmmuAudit &audit, DmaReport &r, const VideoShutdown &shutdown, PowerStart powerOn) {
    const unsigned initialFree=routes.capacity(audit.freeSmrs);
    r.phase = 1;
    if (!firmwareRoute(audit) || !globalPolicy(audit.cr0) || audit.videoUsed ||
        audit.videoAttr!=kFault || audit.videoAttr2 || audit.arp.hits ||
        v.queues || v.frames || v.pages.count || v.mmu.programmed) return -131;
    r.reserved = firmwareReserved();
    if (stage >= 5 && !r.reserved) return -138;
    DomainIo<kVideoBank> dev;
    if (!dev.gr.open(kAppsSmmuBasePa,kAppsSmmuGrSize) ||
        !dev.cb.open(kAppsSmmuBasePa+kVideoContext,kPage)) return -132;
    dev.sample(r);
    if (dev.gr.read(0)!=audit.cr0 || r.attr!=kFault || r.attr2 || r.gfsr ||
        (r.ctl&1) || (r.fsr&kContextFaults) || !dev.choose(r)) return -133;

    bool powered=false;
    const auto run = [&]() -> int {
        r.phase = 2;
        v.pages.limit = 1ull<<36; // ID2.OAS == 1, from auditSmmu
        v.pages.provider = {&v.pages,TablePages::allocate,TablePages::find,TablePages::overlaps};
        const qcom_iris_mmu_memory mem{nullptr,hostAllocate,hostRelease};
        const ArmSmmu4KLiveVisibility visibility{nullptr,publishTable};
        int rc = qcom_iris_mmu_prepare(&v.mmu,&mem,&v.pages.provider,&visibility,36);
        if (rc) return rc;
        r.phase = 3;
        if (!dev.claim(r)) return -134;
        r.phase = 4;
        rc = qcom_iris_mmu_program(&v.mmu,&dev.kit,kVideoBank,kVideoAsid,100000);
        if (rc) return rc;
        r.phase = 5;
        if ((dev.cb.read(0x38)&255U) != 0x44) return -128;
        if ((rc = makeQueues(r))) return rc;
        if (stage>=7 && stage<=15 && (rc=makeFrames())) return rc;
        r.phase = 6;
        ArmSmmu4KStreamResult result{};
        r.streams = ArmSmmu4KAttachStreams(&dev.kit,&dev.state,dev.routes,2,kVideoBank,&v.mmu.context,&result);
        if (r.streams) return -135;
        r.phase = 7;
        r.streams = ArmSmmu4KObserveStreams(&dev.kit,&dev.state,&v.mmu.context,&result);
        if (r.streams) return -136;
        // A valid translation and only our zeroed buffers exist at the
        // first AXI clock. Before publishing data, recheck the device
        // and reject a startup transfer into the freshly prepared rings.
        powered=true;
        const int start=powerOn();
        dev.sample(r);
        r.early=r.fsr;
        if (start) return start;
        if ((r.fsr&kContextFaults) || r.gfsr) return -259;
        const auto *q=static_cast<const volatile qcom_iris_queue_table *>(v.queues->getBytesNoCopy());
        if (q->num_q!=3) return -260;
        for (unsigned i=0;i<3;++i) {
            const auto &h=q->q_hdr[i];
            if (h.read_idx || h.write_idx) return -260;
        }
        if (stage < 5) return 0;
        if ((r.fsr&kContextFaults) || r.gfsr || dev.gr.read(0)!=audit.cr0) return -139;
        r.phase = 8;
        auto *uc=v.queues->getBytesNoCopy();
        if (!r.boot.separate) return testBoot(stage,uc,v.iova,r.boot,nullptr,shutdown,nullptr);
        DomainIo<kVideoFwCandidate> fw;
        if (!fw.gr.open(kAppsSmmuBasePa,kAppsSmmuGrSize) ||
            !fw.cb.open(kAppsSmmuBasePa+FirmwareDomain::cb,kPage)) return -197;
        PinnedDma tables;
        struct { void *cpu; uint64_t pa; size_t bytes; } pool{};
        if (!tables.take(pool,FirmwareDomain::poolBytes,true) ||
            !tables.verify(pool,true)) return -198;
        fw.fwSlot=audit.fw.index;
        FirmwareDomain child{fw.kit,audit,r.boot,static_cast<uint64_t *>(pool.cpu),pool.pa};
        const int error=routes.video(dev.routes[0].slot,dev.routes[1].slot,[&] {
            return testBoot(stage,uc,v.iova,r.boot,&child,shutdown,stage>=7 && stage<=15 ? &v.frame : nullptr);
        });
        if (!r.boot.canRelease()) tables.retainForReboot();
        return error;
    };
    int rc = run();
    // Retain the translation until both GDSCs, the PLL and all clock
    // gates have reported off. The primary IRQ never touches these maps.
    if (powered && r.boot.canRelease() && !shutdown.run.finish(shutdown.io)) {
        r.boot.retained=true;
        if (!rc) rc=-261;
    }
    r.tables = unsigned(v.pages.count);
    r.mmu = v.mmu.last_status;
    dev.sample(r);
    if (r.gfsr) r.sid=dev.gr.read(0x54)&0x7fff;
    if (r.fsr&kContextFaults) r.faultPage=dev.cb.read(0x60)>>12;
    // No client is running. Disconnect both SIDs, unmap the UC region and
    // stop table walks before returning a single wired page to the allocator.
    const auto close = [&]() -> bool {
        if ((r.fsr&kContextFaults) || r.gfsr || v.mmu.poisoned) return false;
#if GK3_IRIS_VT
        if (stage==runtime::serviceStage && !runtime::reclaim()) return false;
#endif
        if (!dev.detach()) return false;
        if (v.mmu.programmed) {
            if (v.frame.iova && qcom_iris_mmu_unmap(&v.mmu,v.frame.iova,FrameArena::limit)) return false;
            if (v.iova && qcom_iris_mmu_unmap(&v.mmu,v.iova,qcom_iris_uc_region_size())) return false;
            if (qcom_iris_mmu_disable(&v.mmu)) return false;
            if (dev.cb.read(0)&1 || !dev.put(kVideoAttr,audit.videoAttr) ||
                !dev.put(kVideoAttr2,audit.videoAttr2)) return false;
        }
        gaokun::ReadBus bus;
        SmmuAudit after{};
        auditSmmu(bus,after);
        if (!firmwareRoute(after) || audit.cr0!=after.cr0 || after.videoUsed || routes.capacity(after.freeSmrs)!=initialFree ||
            after.videoAttr!=audit.videoAttr || after.videoAttr2!=audit.videoAttr2 ||
            (r.boot.separate && (after.fw.index!=audit.fw.index ||
             after.candidateUsed || after.candidateAttr!=audit.candidateAttr))) return false;
        dropMemory();
        return true;
    };
    r.released = r.boot.canRelease() && close();
    r.pinned = !r.released;
#ifdef GK3_IRIS_AVC
    // If CB15 is quarantined the boot owner also pins CB101. Its
    // streaming() discount has ended, account for any remaining aliases.
    if (r.pinned && r.phase>=6 && dev.reservedSlots)
        retainIrisSlots<kVideoBank>(routes,dev.gr,dev.routes[0].slot,
                                    dev.reservedSlots==2?dev.routes[1].slot:~0u,false);
#endif
    return rc ? rc : (r.pinned ? -137 : 0);
}

#ifdef GK3_IRIS_AVC
namespace cp {
namespace {
struct Live {
    cp::Job job{};
    cp::Allocation *memory=nullptr;
    DomainIo<kArpBank> dev{};
    cp::Bank map{dev.kit,job.bank};
    EncoderSlots slots{};
    bool attach() {
        MediaLease lease(mediaRoutes);
        if (!job.cpu || !dev.gr.open(kAppsSmmuBasePa,kAppsSmmuGrSize) ||
            !dev.cb.open(kAppsSmmuBasePa+cp::context,kPage)) return false;
        gaokun::ReadBus gr;
        SmmuAudit before{};
        StreamSurvey survey{kSmmuSidArp,kArpBank};
        const IrisSlots streams{lease.first(),lease.second()};
        if (!streams.active() || lease.state.arpFirst!=~0u || lease.state.arpSecond!=~0u) return false;
        auditSmmu(gr,before,&survey,streams);
        if (!before.ok || !survey.complete || before.arp.hits || before.arpUsed ||
            before.arpAttr!=kFault || survey.attr2 || before.dma.hits!=3 || before.fw.hits!=3 ||
            before.fw.smr!=0x84002a02 || before.fw.s2cr!=(0x03000000u|kVideoFwCandidate) ||
            before.fwNested || !globalPolicy(before.cr0) || !map.survey() ||
            !map.build(job.cpu,job.table,job.data,gk_enc_slots)) return false;
        for (unsigned n=0;n<2;n++) {
            dev.routes[n]=map.route[n];
            dev.prior[n]=map.original[n];
        }
        dev.reservedSlots=2;
        if (!map.start()) {
            if (!map.finish()) {
                job.bank.held=true;
                if (job.bank.step>=6 && map.claimed)
                    retainIrisSlots<kArpBank>(lease,dev.gr,map.route[0].slot,
                                              map.claimed==2?map.route[1].slot:~0u,false);
            }
            return false;
        }
        lease.state.arpFirst=map.route[0].slot;
        lease.state.arpSecond=map.route[1].slot;
        lease.claimPersistent(2);
        job.ready=true;
        return true;
    }
    bool detach(bool stopped) {
        MediaLease lease(mediaRoutes);
        if (!stopped || !job.ready || lease.state.arpFirst!=map.route[0].slot ||
            lease.state.arpSecond!=map.route[1].slot || !contextClean(dev.cb.read(0x58)) ||
            !map.finish()) {
            retainIrisSlots<kArpBank>(lease,dev.gr,map.route[0].slot,map.route[1].slot,true);
            job.bank.held=true;
            return false;
        }
        lease.state.arpFirst=lease.state.arpSecond=~0u;
        lease.releasePersistent(2);
        job.bank.restored=true;
        return true;
    }
};
Live *active=nullptr;
bool poison=false;
}
bool releaseAfterReset(bool stopped) {
    auto *entry=active;
    if (!entry) return !poison;
    active=nullptr;
    const bool detached=entry->detach(stopped);
    const bool returned=relinquish(entry->memory,entry->job);
    poison|=!detached || !returned;
    delete entry;
    return !poison;
}
}
extern "C" int gk_avc_acquire(uint32_t sid,uint32_t *address);
extern "C" bool gk_avc_release(uint32_t sid);
extern "C" int gk_avc_acquire(uint32_t sid,uint32_t *address) {
    if (!sid || !address || !runtime::mayEncode() || cp::poison) return -EBUSY;
    // Serialized by the device lock. No live page table edits.
    if (cp::active) return cp::active->slots.take(sid,*address) ? 0 : -EBUSY;
    auto *entry=new cp::Live{};
    if (!entry) return -ENOMEM;
    entry->memory=cp::acquire(entry->job);
    if (!entry->memory || !entry->attach()) {
        if (entry->memory) (void)cp::relinquish(entry->memory,entry->job);
        cp::poison|=entry->job.held || entry->job.bank.held;
        delete entry;
        return cp::poison ? -EIO : -ENXIO;
    }
    cp::active=entry;
    if (entry->slots.take(sid,*address)) return 0;
    return cp::releaseAfterReset(true) ? -EBUSY : -EIO;
}
extern "C" bool gk_avc_release(uint32_t sid) {
    // Only after the matching END. On lost END keep the entire pool
    // until the owner proves a hardware reset and full bus drain.
    if (!runtime::mayEncode() || !cp::active || !cp::active->slots.drop(sid)) return false;
    return cp::active->slots.used || cp::releaseAfterReset(true);
}
#endif

#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
// testDma released its lease for the firmware call with both ordinary
// DMA routes installed. Serialize this one diagnostic over the entire
// interval with extra ARP routes, so no audio/SLPI audit can see half a pair.
int cp::duringBoot(cp::Job &job,void *context,int (*run)(void *,bool)) {
    MediaLease lease(mediaRoutes);
    auto &r=job.bank;
    DomainIo<kArpBank> dev;
    if (lease.state.owned!=2 || !job.cpu || job.ready || r.step ||
        !dev.gr.open(kAppsSmmuBasePa,kAppsSmmuGrSize) ||
        !dev.cb.open(kAppsSmmuBasePa+cp::context,kPage))
        return run(context,false);
    // Require exactly the owned CB101 pair and the active firmware child.
    gaokun::ReadBus bus;
    SmmuAudit before{};
    StreamSurvey survey{kSmmuSidArp,kArpBank};
    auditSmmu(bus,before,&survey,{lease.first(),lease.second()});
    if (!before.ok || !survey.complete || before.gfsr || before.arp.hits || before.arpUsed ||
        before.arpAttr!=kFault || survey.attr2 || before.dma.hits!=3 || before.fw.hits!=3 ||
        before.fw.smr!=0x84002a02 || before.fw.s2cr!=(0x03000000u|kVideoFwCandidate) ||
        before.fwNested || !globalPolicy(before.cr0)) return run(context,false);
    cp::Bank binding{dev.kit,r};
    if (!binding.survey() || !binding.build(job.cpu,job.table,job.data))
        return run(context,false);
    for (unsigned i=0;i<2;i++) {
        dev.routes[i]=binding.route[i];
        dev.prior[i]=binding.original[i];
    }
    dev.reservedSlots=2;
    job.ready=binding.start();
    const int rc=run(context,job.ready);
    job.ready=false;
    r.fsr=dev.cb.read(0x58);
    if (!job.drained || !cp::contextClean(r.fsr) || !binding.finish()) {
        r.held=true;
        return rc ? rc : -334;
    }
    r.restored=true;
    if (!rc && r.attached==2) r.step=8;
    return rc;
}
bool cp::exercise(cp::Report &r,bool inspect,uint64_t *cpu,uint64_t pt,uint64_t data) {
    MediaLease lock(mediaRoutes);
    gaokun::ReadBus gr;
    SmmuAudit before{};
    auditSmmu(gr,before);
    if (!firmwareRoute(before) || before.arp.hits || before.arpUsed || before.arpAttr!=kFault ||
        before.videoUsed || before.videoAttr!=kFault || before.fwNested ||
        !globalPolicy(before.cr0) || before.gfsr || before.freeSmrs<2) return false;
    DomainIo<kArpBank> dev;
    if (!dev.gr.open(kAppsSmmuBasePa,kAppsSmmuGrSize) ||
        !dev.cb.open(kAppsSmmuBasePa+cp::context,kPage)) return false;
    // gVideoBusy serializes the one-shot trial. Never expose either
    // opaque firmware TTBR to sysctl, the journal or a table walker.
    static ArmSmmu4KContextImage surveyed{};
    static bool valid=false;
    const bool previous=valid;
    valid=false;
    cp::Bank binding{dev.kit,r};
    if (!binding.survey()) return false;
    if (inspect) {
        surveyed=binding.initial;
        valid=true;
        return true;
    }
    if (!previous || !binding.unchanged(surveyed)) {
        r.code=106;
        return false;
    }
    for (unsigned i=0;i<2;++i) {
        dev.routes[i]=binding.route[i];
        dev.prior[i]=binding.original[i];
    }
    dev.reservedSlots=2;
    const bool ok=binding.execute(cpu,pt,data);
    r.fsr=dev.cb.read(0x58);
    if (!r.restored) return false;
    gaokun::ReadBus end;
    SmmuAudit after{};
    auditSmmu(end,after);
    if (!firmwareRoute(after) || after.arp.hits || after.arpUsed || after.arpAttr!=kFault ||
        before.freeSmrs!=after.freeSmrs || before.cr0!=after.cr0 || before.fw.index!=after.fw.index ||
        after.gfsr || !cp::contextClean(r.fsr)) {
        r.restored=false;
        r.held=true;
        return false;
    }
    return ok;
}
#endif

void cdspBarrier() { barrier(); }
void cdspCleanToPoc(const volatile void *start, size_t length) { cleanToPoc(start, length); }
} // namespace gaokun::video


namespace gaokun::adsp_board {
// Reuse the same bank-scoped register filter and pinned WC page checks
// as video. Revalidate the read-only survey under the media lease before
// opening a single context page. Neither region contains client data.
int withPcmDma(const video::StreamSurvey &survey,AudioMapResult &r,MapProbe probe,AudioAccess access) {
    using namespace gaokun::video;
    if (!probe || r.phase || r.retained || !AudioDma::available(survey)) return -EINVAL;
    MediaLease routes(mediaRoutes);
    gaokun::ReadBus bus;
    SmmuAudit audit{};
    StreamSurvey now{AudioDma::sid,AudioDma::bank};
    auditSmmu(bus,audit,&now,mediaSlots(routes));
    const unsigned initialFree=routes.capacity(audit.freeSmrs);
    if (!audit.ok || !globalPolicy(audit.cr0) || !now.same(survey)) return -EBUSY;
    DomainIo<AudioDma::bank> dev;
    if (!dev.gr.open(kAppsSmmuBasePa,kAppsSmmuGrSize)) return -ENOMEM;
    unsigned slot=kSmmuGroups;
    for (unsigned i=kSmmuGroups;i>0;--i) {
        if (dev.gr.read(0x800+4*(i-1))) continue;
        const auto old=dev.gr.read(0xc00+4*(i-1));
        if (old && old!=kFault) continue;
        slot=i-1;
        dev.prior[0]=old;
        break;
    }
    if (slot>=kSmmuGroups) return -EBUSY;
    if (!dev.cb.open(kAppsSmmuBasePa+AudioDma::context,kPage)) return -ENOMEM;
    PinnedDma data,tables;
    struct Span {void *cpu;uint64_t pa;size_t bytes;} pcm{},pt{};
    const auto span=access==AudioAccess::Duplex?DuplexDma::bytes:AudioDma::bytes;
    if (!data.take(pcm,span,true) || !data.verify(pcm,true) ||
        !tables.take(pt,AudioDma::pool,true) || !tables.verify(pt,true)) return -ENOMEM;
    bzero(pcm.cpu,pcm.bytes);
    bzero(pt.cpu,pt.bytes);
    dev.routes[0]={slot,AudioDma::sid};
    if (dev.gr.read(0x800+4*slot) || dev.gr.read(0xc00+4*slot)!=dev.prior[0]) return -EBUSY;
    dev.reservedSlots=1;
    AudioDma binding{dev.kit,r,static_cast<uint64_t *>(pt.cpu),pt.pa,pcm.pa,access};
    const auto rc=binding.probe(now,audit.cr0,slot,dev.prior[0],[&](AudioMapResult &status) {
        return routes.streaming(1,[&]{ return probe(status,pcm.cpu); });
    });
    if (access!=AudioAccess::Playback) {
        // WCOMB pages. Never send microphone data to logs or a diagnostic client.
        bzero(pcm.cpu,pcm.bytes);
        __asm__ volatile("dsb sy":::"memory");
    }
    if (r.retained) {
        tables.retainForReboot();
        data.retainForReboot();
        return -EIO;
    }
    if (rc || !r.restored) return -EIO;
    StreamSurvey after{AudioDma::sid,AudioDma::bank};
    SmmuAudit check{};
    auditSmmu(bus,check,&after,mediaSlots(routes));
    if (!check.ok || !after.same(survey) || routes.capacity(check.freeSmrs)!=initialFree ||
        check.cr0!=audit.cr0) {
        r.restored=false;
        r.retained=true;
        tables.retainForReboot();
        data.retainForReboot();
        return -EIO;
    }
    return 0;
}
} // namespace gaokun::adsp_board


namespace gaokun::slpi {
namespace {
// Trivial global slot (zero __mod_init_func / __cxa_atexit) holding active
// CB104 Stage-1 FastRPC DMA state across the long-lived SLPI reverse tunnel.
struct SlpiDmaSlot {
    bool active = false;
    bool retained = false;
    uint32_t slot = video::kSmmuGroups;
    uint32_t saved = 0U;
    uint32_t policy = 0U;
    ArmSmmu4KConfig lower{};
    ArmSmmu4KResult result{};
    ArmSmmu4KContextConfig config{};
    ArmSmmu4KStreamState streams{};
    IOBufferMemoryDescriptor *dataMem = nullptr;
    IOMemoryMap *dataMap = nullptr;
    IOBufferMemoryDescriptor *tablesMem = nullptr;
    IOMemoryMap *tablesMap = nullptr;
    uint8_t *dataVa = nullptr;
    uint64_t *tablesVa = nullptr;
    uint64_t dataPa = 0ULL;
    uint64_t tablesPa = 0ULL;
};
SlpiDmaSlot gSlpiDma{};

void freeDetachedDma(IOBufferMemoryDescriptor *&mem, IOMemoryMap *&map) {
    OSSafeReleaseNULL(map);
    if (mem) {
        mem->complete();
        mem->release();
        mem = nullptr;
    }
}
} // namespace

int acquireSlpiDma(uint8_t **outVa, uint64_t *outDspAddr, SlpiMapResult &r) {
    using namespace gaokun::video;
    if (!outVa || !outDspAddr) return -EINVAL;
    *outVa = nullptr;
    *outDspAddr = 0ULL;
    r = {};

    MediaLease routes(mediaRoutes);
    if (gSlpiDma.active || gSlpiDma.retained) return -EBUSY;

    gaokun::ReadBus bus;
    SmmuAudit audit{};
    StreamSurvey survey{SlpiDma::sid, SlpiDma::bank};
    auditSmmu(bus, audit, &survey, mediaSlots(routes));
    const bool polOk = globalPolicy(audit.cr0);
    const bool availOk = SlpiDma::available(survey);
    r.diagFlags = (audit.ok ? 1U : 0U) | (polOk ? 2U : 0U) |
                  (survey.complete ? 4U : 0U) | (availOk ? 8U : 0U);
    r.diagMatches = survey.matches;
    r.diagUsers = survey.users;
    r.diagNested = survey.nested;
    r.diagAttr = survey.attr;
    r.diagAttr2 = survey.attr2;
    r.diagMatchSmr = survey.match;
    r.diagMatchS2cr = survey.route;
    if (!audit.ok || !polOk || !availOk) return -EBUSY;

    DomainIo<SlpiDma::bank> dev;
    if (!dev.gr.open(kAppsSmmuBasePa, kAppsSmmuGrSize)) return -ENOMEM;
    unsigned slot = kSmmuGroups;
    for (unsigned i = kSmmuGroups; i > 0U; --i) {
        if (dev.gr.read(0x800U + 4U * (i - 1U))) continue;
        const uint32_t old = dev.gr.read(0xc00U + 4U * (i - 1U));
        if (old && old != kFault) continue;
        slot = i - 1U;
        dev.prior[0] = old;
        break;
    }
    if (slot >= kSmmuGroups) return -EBUSY;
    if (!dev.cb.open(kAppsSmmuBasePa + SlpiDma::context, kPage)) return -ENOMEM;

    PinnedDma data, tables;
    struct Span { void *cpu; uint64_t pa; size_t bytes; } dma{}, pt{};
    if (!data.take(dma, SlpiDma::bytes, true) || !data.verify(dma, true) ||
        !tables.take(pt, SlpiDma::pool, true) || !tables.verify(pt, true)) {
        return -ENOMEM;
    }
    bzero(dma.cpu, dma.bytes);
    bzero(pt.cpu, pt.bytes);
    __asm__ volatile("dsb sy" ::: "memory");

    dev.routes[0] = {slot, SlpiDma::sid};
    if (dev.gr.read(0x800U + 4U * slot) || dev.gr.read(0xc00U + 4U * slot) != dev.prior[0]) {
        return -EBUSY;
    }
    dev.reservedSlots = 1U;

    SlpiDma binding{dev.kit, r, static_cast<uint64_t *>(pt.cpu), pt.pa, dma.pa};
    const int rc = binding.open(survey, audit.cr0, slot, dev.prior[0]);
    if (rc != 0) {
        if (r.retained) {
            data.retainForReboot();
            tables.retainForReboot();
            gSlpiDma.retained = true;
            if ((dev.gr.read(0x800U + 4U * slot) >> 31) != 0U) {
                routes.claimPersistent(1U);
            }
        }
        return rc;
    }

    gSlpiDma = {};
    gSlpiDma.active = true;
    gSlpiDma.slot = slot;
    gSlpiDma.saved = binding.saved;
    gSlpiDma.policy = binding.policy;
    gSlpiDma.lower = binding.lower;
    gSlpiDma.result = binding.result;
    gSlpiDma.config = binding.config;
    gSlpiDma.config.lower = &gSlpiDma.lower;
    gSlpiDma.config.lower_tables = &gSlpiDma.result;
    gSlpiDma.streams = binding.streams;
    gSlpiDma.dataVa = static_cast<uint8_t *>(dma.cpu);
    gSlpiDma.tablesVa = static_cast<uint64_t *>(pt.cpu);
    gSlpiDma.dataPa = dma.pa;
    gSlpiDma.tablesPa = pt.pa;
    data.detach(gSlpiDma.dataMem, gSlpiDma.dataMap);
    tables.detach(gSlpiDma.tablesMem, gSlpiDma.tablesMap);
    routes.claimPersistent(1U);

    *outVa = gSlpiDma.dataVa;
    *outDspAddr = SlpiDma::address;
    return 0;
}

bool releaseSlpiDma(SlpiMapResult &r) {
    using namespace gaokun::video;
    MediaLease routes(mediaRoutes);
    if (!gSlpiDma.active) return !gSlpiDma.retained;

    if (gSlpiDma.dataVa) {
        bzero(gSlpiDma.dataVa, SlpiDma::bytes);
        __asm__ volatile("dsb sy" ::: "memory");
    }

    DomainIo<SlpiDma::bank> dev;
    bool ok = false;
    if (dev.gr.open(kAppsSmmuBasePa, kAppsSmmuGrSize) &&
        dev.cb.open(kAppsSmmuBasePa + SlpiDma::context, kPage)) {
        dev.routes[0] = {gSlpiDma.slot, SlpiDma::sid};
        dev.prior[0] = gSlpiDma.saved;
        dev.reservedSlots = 1U;
        SlpiDma binding{dev.kit, r, gSlpiDma.tablesVa, gSlpiDma.tablesPa, gSlpiDma.dataPa};
        binding.lower = gSlpiDma.lower;
        binding.result = gSlpiDma.result;
        binding.config = gSlpiDma.config;
        binding.config.lower = &binding.lower;
        binding.config.lower_tables = &binding.result;
        binding.streams = gSlpiDma.streams;
        binding.saved = gSlpiDma.saved;
        binding.policy = gSlpiDma.policy;
        binding.armed = true;
        binding.programmed = true;
        r.slot = gSlpiDma.slot;
        ok = binding.close();
    } else {
        r.restored = false;
        r.retained = true;
    }

    if (!ok || r.retained) {
        // Retain DMA & table memory for reboot; keep persistent SMR accounting
        // ONLY if the hardware SMR entry still has Valid (bit 31) set so
        // MediaRoutes::capacity(freeSmrs) stays exact for Iris and ADSP.
        if (dev.gr.ptr && (dev.gr.read(0x800U + 4U * gSlpiDma.slot) >> 31) == 0U) {
            routes.releasePersistent(1U);
        }
        gSlpiDma.active = false;
        gSlpiDma.retained = true;
        gSlpiDma.dataMem = nullptr;
        gSlpiDma.dataMap = nullptr;
        gSlpiDma.tablesMem = nullptr;
        gSlpiDma.tablesMap = nullptr;
        gSlpiDma.dataVa = nullptr;
        gSlpiDma.tablesVa = nullptr;
        return false;
    }

    routes.releasePersistent(1U);
    gaokun::ReadBus bus;
    SmmuAudit after{};
    StreamSurvey check{SlpiDma::sid, SlpiDma::bank};
    auditSmmu(bus, after, &check, mediaSlots(routes));
    if (!after.ok || after.cr0 != gSlpiDma.policy || !SlpiDma::available(check)) {
        r.restored = false;
        r.retained = true;
        gSlpiDma.active = false;
        gSlpiDma.retained = true;
        return false;
    }

    freeDetachedDma(gSlpiDma.dataMem, gSlpiDma.dataMap);
    freeDetachedDma(gSlpiDma.tablesMem, gSlpiDma.tablesMap);
    gSlpiDma = {};
    return true;
}
} // namespace gaokun::slpi


namespace gaokun::cdsp {
namespace {

struct CdspTablePages {
    struct Page {
        uint64_t physical;
        volatile uint64_t *mapping;
        IOBufferMemoryDescriptor *memory;
    };
    Page  *pages    = nullptr;
    size_t count    = 0U;
    size_t capacity = 0U;
    uint64_t limit  = UINT64_C(1) << kSmmuOutputBits;
    ArmSmmu4KTablePages provider{};

    size_t lowerBound(uint64_t pa) const {
        size_t lo = 0U, hi = count;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2U;
            if (pages[mid].physical < pa) lo = mid + 1U;
            else hi = mid;
        }
        return lo;
    }

    static int allocate(void *cookie, uint64_t *physical, volatile uint64_t **mapping) {
        auto *self = static_cast<CdspTablePages *>(cookie);
        if (self->count == self->capacity) {
            const size_t next = self->capacity ? self->capacity * 2U : 64U;
            Page *made = IONewData(Page, next);
            if (!made) return 1;
            if (self->count) memcpy(made, self->pages, sizeof(Page) * self->count);
            if (self->pages) IODeleteData(self->pages, Page, self->capacity);
            self->pages = made;
            self->capacity = next;
        }
        const auto opts = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous);
        IOBufferMemoryDescriptor *page = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, opts, 4096U, (self->limit - 1ULL) & ~UINT64_C(4095));
        if (!page) return 1;
        if (page->prepare() != kIOReturnSuccess) {
            page->release();
            return 1;
        }
        IOByteCount len = 0U;
        const addr64_t pa = page->getPhysicalSegment(0U, &len, kIOMemoryMapperNone);
        void *va = page->getBytesNoCopy();
        if (!pa || (pa & 4095ULL) || pa >= self->limit || len < 4096U || !va ||
            !pmap_valid_address(pa)) {
            page->complete();
            page->release();
            return 1;
        }
        memset(va, 0, 4096U);
        video::cdspCleanToPoc(va, 4096U);
        const size_t pos = self->lowerBound(pa);
        if (pos < self->count) {
            memmove(self->pages + pos + 1U, self->pages + pos, sizeof(Page) * (self->count - pos));
        }
        self->pages[pos] = {pa, static_cast<volatile uint64_t *>(va), page};
        ++self->count;
        *physical = pa;
        *mapping = static_cast<volatile uint64_t *>(va);
        return 0;
    }

    static volatile uint64_t *find(void *cookie, uint64_t pa) {
        auto *self = static_cast<CdspTablePages *>(cookie);
        const size_t i = self->lowerBound(pa);
        return (i < self->count && self->pages[i].physical == pa) ? self->pages[i].mapping : nullptr;
    }

    static int overlaps(void *cookie, uint64_t pa, uint64_t bytes) {
        auto *self = static_cast<CdspTablePages *>(cookie);
        if (!bytes || !self->count) return 0;
        const size_t i = self->lowerBound(pa > 4095ULL ? pa - 4095ULL : 0ULL);
        return (i < self->count && self->pages[i].physical < pa + bytes) ? 1 : 0;
    }

    void releaseAll() {
        for (size_t i = 0U; i < count; ++i) {
            if (pages[i].memory) {
                pages[i].memory->complete();
                pages[i].memory->release();
            }
        }
        if (pages) IODeleteData(pages, Page, capacity);
        pages = nullptr;
        count = 0U;
        capacity = 0U;
    }
};

int cdspPublishTable(void *, volatile uint64_t *page, size_t bytes) {
    video::cdspCleanToPoc(page, bytes);
    return 0;
}

void *cdspMetaAlloc(void *, size_t bytes) { return IOMallocData(bytes); }
void cdspMetaFree(void *, void *ptr, size_t bytes) { IOFreeData(ptr, bytes); }

bool mapMmioWindow(uint64_t pa, uint32_t len, IOMemoryMap *&mapOut, volatile uint32_t *&ptrOut) {
    mapOut = nullptr;
    ptrOut = nullptr;
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, len);
    IOMemoryMap *m = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!m || !m->getVirtualAddress() || m->getLength() != len ||
        m->getPhysicalAddress() != pa ||
        (m->getMapOptions() & kIOMapCacheMask) != kIOMapInhibitCache) {
        OSSafeReleaseNULL(m);
        return false;
    }
    mapOut = m;
    ptrOut = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
    return true;
}

void closeMmioWindow(IOMemoryMap *&map, volatile uint32_t *&ptr) {
    OSSafeReleaseNULL(map);
    ptr = nullptr;
}

// Trivial POD bank slot (zero __mod_init_func / __cxa_atexit).
struct CdspBankSlot {
    bool     active    = false;
    bool     retained  = false;
    uint32_t cbReg     = 0U;
    uint32_t bank      = kSmmuBanks;
    uint32_t smrSlot   = kSmmuGroups;
    uint32_t priorS2cr = 0U;
    uint32_t ctxOff    = 0U;
    uint32_t attrOff   = 0U;

    IOMemoryMap       *grMap = nullptr;
    volatile uint32_t *grPtr = nullptr;
    IOMemoryMap       *cbMap = nullptr;
    volatile uint32_t *cbPtr = nullptr;

    CdspTablePages *tables = nullptr;
    CdspSmmuDomain *domain = nullptr;
    ArmSmmu4KIo     kit{};

    static int sync(void *) {
        video::cdspBarrier();
        return 0;
    }

    static int read32(void *p, size_t off, uint32_t *val) {
        auto &s = *static_cast<CdspBankSlot *>(p);
        if ((off & 3U) || !val) return 1;
        if (off < video::kAppsSmmuGrSize && s.grPtr) {
            *val = s.grPtr[off / 4U];
            video::cdspBarrier();
            return 0;
        }
        if (off >= s.ctxOff && off < s.ctxOff + kSmmuPage && s.cbPtr) {
            *val = s.cbPtr[(off - s.ctxOff) / 4U];
            video::cdspBarrier();
            return 0;
        }
        return 1;
    }

    static int write32(void *p, size_t off, uint32_t val) {
        auto &s = *static_cast<CdspBankSlot *>(p);
        if (off & 3U) return 1;
        if (off >= s.ctxOff && off < s.ctxOff + kSmmuPage && s.cbPtr) {
            s.cbPtr[(off - s.ctxOff) / 4U] = val;
            video::cdspBarrier();
            return 0;
        }
        if (off < video::kAppsSmmuGrSize && s.grPtr) {
            const bool isAttr = (off == s.attrOff || off == s.attrOff + 0x800U);
            const bool isSmr = allowsSmrWrite(s.smrSlot, s.priorS2cr, s.cbReg, s.bank, off, val);
            if (!isAttr && !isSmr) return 1;
            s.grPtr[off / 4U] = val;
            video::cdspBarrier();
            return 0;
        }
        return 1;
    }

    static volatile uint64_t *ttbrPtr(CdspBankSlot &s, size_t off) {
        if (!s.cbPtr) return nullptr;
        if (off != s.ctxOff + 0x20U && off != s.ctxOff + 0x28U) return nullptr;
        return reinterpret_cast<volatile uint64_t *>(s.cbPtr + (off - s.ctxOff) / 4U);
    }

    static int read64(void *p, size_t off, uint64_t *val) {
        auto &s = *static_cast<CdspBankSlot *>(p);
        auto *reg = ttbrPtr(s, off);
        if (!reg || !val) return 1;
        *val = *reg;
        video::cdspBarrier();
        return 0;
    }

    static int write64(void *p, size_t off, uint64_t val) {
        auto &s = *static_cast<CdspBankSlot *>(p);
        auto *reg = ttbrPtr(s, off);
        if (!reg && s.cbPtr && ownsCdspTlbival(s.bank, off, val)) {
            reg = reinterpret_cast<volatile uint64_t *>(s.cbPtr + (off - s.ctxOff) / 4U);
        }
        if (!reg) return 1;
        *reg = val;
        video::cdspBarrier();
        return 0;
    }
};

CdspBankSlot gCdspBanks[kMaxCdspBanks]{};

// Read-only hardware audit of apps_smmu@15000000 GR0/GR1 and candidate banks CB105..112.
// Caller must hold MediaLease. Never maps CB104 (SLPI), CB103 (ADSP), CB101/102 (Iris),
// or CB120..126 (firmware).
CdspSmmuSelection auditHardwareForCbReg(uint32_t cbReg, uint32_t &savedS2crOut) {
    savedS2crOut = 0U;
    CdspSmmuSelection sel{};
    sel.cbReg = cbReg;
    if (!gaokun_cdsp_valid_cb_reg(cbReg)) {
        sel.status = SmmuAuditStatus::ForbiddenCbReg;
        return sel;
    }

    gaokun::ReadBus gr{};
    if (!gr.map(video::kAppsSmmuBasePa, video::kAppsSmmuGrSize)) {
        sel.status = SmmuAuditStatus::BusReadFault;
        return sel;
    }
    const uint32_t cr0 = gr.read(0x000U);
    const uint32_t id0 = gr.read(0x020U);
    const uint32_t id1 = gr.read(0x024U);
    const uint32_t id2 = gr.read(0x028U);
    const uint32_t gfsr = gr.read(0x048U);
    if (!smmuGlobalPolicy(cr0) || id0 != kSmmuExpectedId0 ||
        id1 != kSmmuExpectedId1 || id2 != kSmmuExpectedId2 || gfsr != 0U) {
        sel.status = SmmuAuditStatus::BusReadFault;
        return sel;
    }

    auto *smr = IONewData(uint32_t, kSmmuGroups);
    auto *s2cr = IONewData(uint32_t, kSmmuGroups);
    auto *cbar = IONewData(uint32_t, kSmmuBanks);
    auto *sctlr = IONewData(uint32_t, kSmmuBanks);
    auto *fsr = IONewData(uint32_t, kSmmuBanks);
    if (!smr || !s2cr || !cbar || !sctlr || !fsr) {
        if (smr) IODeleteData(smr, uint32_t, kSmmuGroups);
        if (s2cr) IODeleteData(s2cr, uint32_t, kSmmuGroups);
        if (cbar) IODeleteData(cbar, uint32_t, kSmmuBanks);
        if (sctlr) IODeleteData(sctlr, uint32_t, kSmmuBanks);
        if (fsr) IODeleteData(fsr, uint32_t, kSmmuBanks);
        sel.status = SmmuAuditStatus::BadArgs;
        return sel;
    }
    memset(smr, 0, sizeof(uint32_t) * kSmmuGroups);
    memset(s2cr, 0, sizeof(uint32_t) * kSmmuGroups);
    memset(cbar, 0, sizeof(uint32_t) * kSmmuBanks);
    memset(sctlr, 0, sizeof(uint32_t) * kSmmuBanks);
    memset(fsr, 0, sizeof(uint32_t) * kSmmuBanks);

    bool bankBusy[kSmmuBanks]{};
    for (uint32_t i = 0U; i < kSmmuGroups; ++i) {
        smr[i] = gr.read(0x800U + 4U * i);
        s2cr[i] = gr.read(0xc00U + 4U * i);
        if ((smr[i] & kSmrValidBit) && (((s2cr[i] >> 16) & 3U) == 0U)) {
            const uint32_t idx = s2cr[i] & 0xffU;
            if (idx < kSmmuBanks) bankBusy[idx] = true;
        }
    }
    for (uint32_t b = 0U; b < kSmmuBanks; ++b) {
        cbar[b] = gr.read(0x1000U + 4U * b);
        if (((cbar[b] >> 16) & 3U) == 3U) {
            const uint32_t nested = (cbar[b] >> 8) & 0xffU;
            if (nested < kSmmuBanks) bankBusy[nested] = true;
        }
    }
    for (uint32_t s = 0U; s < kMaxCdspBanks; ++s) {
        if ((gCdspBanks[s].active || __atomic_load_n(&gCdspBanks[s].retained, __ATOMIC_ACQUIRE)) &&
            gCdspBanks[s].bank < kSmmuBanks) {
            bankBusy[gCdspBanks[s].bank] = true;
        }
    }

    // Only map idle, non-busy candidate banks inside [CB105..112].
    for (uint32_t b = kCdspBankFirst; b <= kCdspBankLast; ++b) {
        if (bankBusy[b]) {
            cbar[b] = 0U;
            continue;
        }
        if (cbar[b] != kSmmuFaultAttr) continue;
        if (gr.read(0x1800U + 4U * b) != 0U) {
            cbar[b] = 0U; // exclude non-zero CBA2R bank
            continue;
        }
        gaokun::ReadBus cb{};
        if (!cb.map(video::kAppsSmmuBasePa + cdspContextOffset(b), kSmmuPage)) {
            sctlr[b] = UINT32_MAX;
            fsr[b] = UINT32_MAX;
            continue;
        }
        sctlr[b] = cb.read(0x000U);
        fsr[b] = cb.read(0x058U);
    }

    sel = auditCdspStream(kSmmuBanks, kSmmuGroups, smr, s2cr, cbar, sctlr, fsr, cbReg);
    if (sel.status == SmmuAuditStatus::Ok) {
        // Also ensure the selected SMRG slot has prior S2CR in {0, kFault}; scan if needed.
        if (s2cr[sel.smrSlot] != 0U && s2cr[sel.smrSlot] != kSmmuFaultAttr) {
            uint32_t cleanSlot = kSmmuGroups;
            for (uint32_t i = kSmmuGroups; i > 0U; --i) {
                const uint32_t idx = i - 1U;
                if (smr[idx] != 0U) continue;
                if (s2cr[idx] == 0U || s2cr[idx] == kSmmuFaultAttr) {
                    cleanSlot = idx;
                    break;
                }
            }
            if (cleanSlot >= kSmmuGroups) {
                sel.status = SmmuAuditStatus::NoFreeSmrSlot;
            } else {
                sel.smrSlot = cleanSlot;
                savedS2crOut = s2cr[cleanSlot];
            }
        } else {
            savedS2crOut = s2cr[sel.smrSlot];
        }
    }

    IODeleteData(smr, uint32_t, kSmmuGroups);
    IODeleteData(s2cr, uint32_t, kSmmuGroups);
    IODeleteData(cbar, uint32_t, kSmmuBanks);
    IODeleteData(sctlr, uint32_t, kSmmuBanks);
    IODeleteData(fsr, uint32_t, kSmmuBanks);
    return sel;
}

} // namespace

int surveyCdspPool(uint32_t cbReg, CdspPoolSurvey &out) {
    out = {};
    MediaLease routes(mediaRoutes);
    uint32_t saved = 0U;
    const CdspSmmuSelection sel = auditHardwareForCbReg(cbReg, saved);
    out.ok = (sel.status == SmmuAuditStatus::Ok);
    out.freeSmrCount = sel.freeSmrCount;
    out.freeBankCount = sel.freeBankCount;
    out.firstFreeBank = sel.bank;
    out.overlapSmr = sel.overlapSmr;
    out.status = static_cast<uint32_t>(sel.status);
    return out.ok ? 0 : -EBUSY;
}

int acquireComputeBank(uint32_t cbReg, CdspBankInfo &out, CdspBankReport &rep) {
    out = {};
    rep = {};
    if (!gaokun_cdsp_valid_cb_reg(cbReg)) return -EINVAL;

    MediaLease routes(mediaRoutes);

    // Reject duplicate cb_reg (active or quarantined until reboot).
    size_t slotIdx = kMaxCdspBanks;
    for (size_t i = 0U; i < kMaxCdspBanks; ++i) {
        const bool isRet = __atomic_load_n(&gCdspBanks[i].retained, __ATOMIC_ACQUIRE);
        if ((gCdspBanks[i].active || isRet) &&
            gCdspBanks[i].cbReg == cbReg) {
            return -EBUSY;
        }
        if (!gCdspBanks[i].active && !isRet && slotIdx == kMaxCdspBanks) {
            slotIdx = i;
        }
    }
    if (slotIdx >= kMaxCdspBanks) return -ENOSPC;

    uint32_t savedS2cr = 0U;
    const CdspSmmuSelection sel = auditHardwareForCbReg(cbReg, savedS2cr);
    if (sel.status != SmmuAuditStatus::Ok) {
        rep.cbReg = cbReg;
        rep.lastStatus = static_cast<uint32_t>(sel.status);
        return -EBUSY;
    }

    auto *tables = static_cast<CdspTablePages *>(IOMallocData(sizeof(CdspTablePages)));
    auto *domain = static_cast<CdspSmmuDomain *>(IOMallocData(sizeof(CdspSmmuDomain)));
    if (!tables || !domain) {
        if (tables) IOFreeData(tables, sizeof(CdspTablePages));
        if (domain) IOFreeData(domain, sizeof(CdspSmmuDomain));
        return -ENOMEM;
    }
    memset(tables, 0, sizeof(*tables));
    memset(domain, 0, sizeof(*domain));
    tables->limit = UINT64_C(1) << kSmmuOutputBits;
    tables->provider = {tables, CdspTablePages::allocate, CdspTablePages::find, CdspTablePages::overlaps};

    CdspBankSlot &s = gCdspBanks[slotIdx];
    s = {};
    s.cbReg = cbReg;
    s.bank = sel.bank;
    s.smrSlot = sel.smrSlot;
    s.priorS2cr = savedS2cr;
    s.ctxOff = cdspContextOffset(sel.bank);
    s.attrOff = cdspAttrOffset(sel.bank);
    s.tables = tables;
    s.domain = domain;

    if (!mapMmioWindow(video::kAppsSmmuBasePa, video::kAppsSmmuGrSize, s.grMap, s.grPtr) ||
        !mapMmioWindow(video::kAppsSmmuBasePa + s.ctxOff, kSmmuPage, s.cbMap, s.cbPtr)) {
        closeMmioWindow(s.cbMap, s.cbPtr);
        closeMmioWindow(s.grMap, s.grPtr);
        tables->releaseAll();
        IOFreeData(tables, sizeof(CdspTablePages));
        IOFreeData(domain, sizeof(CdspSmmuDomain));
        s = {};
        return -ENOMEM;
    }

    s.kit = {&s, kSmmuAperture, CdspBankSlot::read32, CdspBankSlot::read64,
             CdspBankSlot::write32, CdspBankSlot::write64, CdspBankSlot::sync};

    const CdspDomainMemory memOps{nullptr, cdspMetaAlloc, cdspMetaFree};
    const ArmSmmu4KLiveVisibility vis{nullptr, cdspPublishTable};
    int rc = domain->prepare(memOps, &tables->provider, vis, cbReg);
    if (rc == 0) {
        rc = domain->open(s.kit, sel.bank, sel.smrSlot, savedS2cr, rep);
    }
    if (rc != 0) {
        if (rep.retained || domain->retained) {
            __atomic_store_n(&s.retained, true, __ATOMIC_RELEASE);
            if (s.grPtr && (s.grPtr[(0x800U + 4U * sel.smrSlot) / 4U] >> 31) != 0U) {
                routes.claimPersistent(1U);
            }
        } else {
            domain->freeHostMeta();
            closeMmioWindow(s.cbMap, s.cbPtr);
            closeMmioWindow(s.grMap, s.grPtr);
            tables->releaseAll();
            IOFreeData(tables, sizeof(CdspTablePages));
            IOFreeData(domain, sizeof(CdspSmmuDomain));
            s = {};
        }
        return rc;
    }

    s.active = true;
    routes.claimPersistent(1U);

    out.handle = static_cast<uint32_t>(slotIdx + 1U);
    out.cbReg = cbReg;
    out.bank = sel.bank;
    out.slot = sel.smrSlot;
    out.sid = gaokun_cdsp_cb_reg_sid(cbReg);
    out.coherent = true;
    return 0;
}

int mapComputeDescriptor(uint32_t handle, IOMemoryDescriptor *mem,
                         uint64_t offset, uint64_t length,
                         bool readOnly, bool forceNonCoherent,
                         uint32_t align,
                         uint32_t &iovaOut, uint64_t &dspAddrOut,
                         uint32_t &mappedSizeOut, bool &coherentOut,
                         bool executable) {
    iovaOut = 0U;
    dspAddrOut = 0ULL;
    mappedSizeOut = 0U;
    coherentOut = false;

    if (handle == 0U || handle > kMaxCdspBanks || !mem) return -EINVAL;
    CdspBankSlot &s = gCdspBanks[handle - 1U];
    if (!s.active || __atomic_load_n(&s.retained, __ATOMIC_ACQUIRE) ||
        !s.domain || s.domain->poisoned) return -EIO;
    if (length == 0U || ((offset | length) & (GAOKUN_CDSP_PAGE_ALIGN - 1U)) != 0U ||
        length > GAOKUN_CDSP_IOVA_SPAN) {
        return -EINVAL;
    }
    const uint64_t totalLen = mem->getLength();
    if (offset > totalLen || length > totalLen - offset) return -EINVAL;

    // Inspect physical segments and verify uniform, valid ARM64 cache attributes
    // on every 16 KiB host page so SMMU PTE attributes never alias CPU pmap.
    size_t segCount = 0U;
    uint32_t firstWimg = UINT32_MAX;
    const uint64_t physLimit = UINT64_C(1) << kSmmuOutputBits;
    for (uint64_t off = offset; off < offset + length;) {
        IOByteCount segLen = 0U;
        const addr64_t pa = mem->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || (pa & 4095ULL) || segLen == 0U) return -EFAULT;
        const uint64_t rem = (offset + length) - off;
        const uint64_t take = (segLen > rem) ? rem : segLen;
        if ((take & 4095ULL) != 0U || pa >= physLimit || take > physLimit - pa) return -EFAULT;
        for (uint64_t p = 0ULL; p < take; p += PAGE_SIZE) {
            const uint64_t pagePa = (pa + p) & ~uint64_t(PAGE_MASK);
            if (!pmap_valid_address(pagePa)) return -EFAULT;
            const uint32_t wimg = pmap_cache_attributes(ppnum_t(pagePa >> PAGE_SHIFT)) & VM_WIMG_MASK;
            if (wimg != VM_WIMG_COPYBACK && wimg != VM_WIMG_WCOMB) return -ENOTSUP;
            if (firstWimg == UINT32_MAX) firstWimg = wimg;
            else if (wimg != firstWimg) return -ENOTSUP;
        }
        off += take;
        ++segCount;
    }
    if (segCount == 0U || firstWimg == UINT32_MAX) return -EINVAL;

    // Match SMMU PTE cacheability to CPU pmap attributes (WB-WA for COPYBACK,
    // NC for WCOMB). Only permit forceNonCoherent on WCOMB pages so we never
    // create mismatched WB-vs-NC hardware aliases on ARM64.
    const bool coherent = (firstWimg == VM_WIMG_COPYBACK) && !forceNonCoherent;
    if (forceNonCoherent && firstWimg != VM_WIMG_WCOMB) return -EINVAL;

    auto *segs = IONewData(CdspPhysSegment, segCount);
    if (!segs) return -ENOMEM;
    size_t idx = 0U;
    for (uint64_t off = offset; off < offset + length && idx < segCount; ++idx) {
        IOByteCount segLen = 0U;
        const addr64_t pa = mem->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        const uint64_t rem = (offset + length) - off;
        const uint64_t take = (segLen > rem) ? rem : segLen;
        segs[idx] = {pa, take};
        off += take;
    }

    const int rc = s.domain->mapSegments(segs, idx, readOnly, coherent, align,
                                         iovaOut, dspAddrOut, mappedSizeOut, executable);
    IODeleteData(segs, CdspPhysSegment, segCount);
    if (rc != 0) {
        if (s.domain->poisoned || s.domain->retained) {
            __atomic_store_n(&s.retained, true, __ATOMIC_RELEASE);
        }
        return rc;
    }
    coherentOut = coherent;
    return 0;
}

int unmapComputeIova(uint32_t handle, uint32_t iova, uint32_t mappedSize) {
    if (handle == 0U || handle > kMaxCdspBanks) return -EINVAL;
    CdspBankSlot &s = gCdspBanks[handle - 1U];
    if (!s.active || __atomic_load_n(&s.retained, __ATOMIC_ACQUIRE) || !s.domain) return -EIO;
    const int rc = s.domain->unmapIova(iova, mappedSize);
    if (rc != 0 && (s.domain->poisoned || s.domain->retained)) {
        __atomic_store_n(&s.retained, true, __ATOMIC_RELEASE);
    }
    return rc;
}

void quarantineComputeBank(uint32_t handle, CdspBankReport &rep) {
    if (handle == 0U || handle > kMaxCdspBanks) return;
    CdspBankSlot &s = gCdspBanks[handle - 1U];
    __atomic_store_n(&s.retained, true, __ATOMIC_RELEASE);
    if (s.domain) s.domain->markQuarantined(rep);
}

uint32_t readComputeBankFsr(uint32_t handle) {
    CdspBankFault f{};
    return readComputeBankFault(handle, f) ? f.fsr : 0U;
}

bool readComputeBankFault(uint32_t handle, CdspBankFault &out) {
    out = {};
    if (handle == 0U || handle > kMaxCdspBanks) return false;
    CdspBankSlot &s = gCdspBanks[handle - 1U];
    if ((!s.active && !__atomic_load_n(&s.retained, __ATOMIC_ACQUIRE)) || !s.cbPtr) {
        return false;
    }
    out.bank = s.bank;
    out.fsr = s.cbPtr[0x58U / 4U];
    const uint32_t farLo = s.cbPtr[0x60U / 4U];
    const uint32_t farHi = s.cbPtr[0x64U / 4U];
    out.far = uint64_t(farLo) | (uint64_t(farHi) << 32);
    out.fsynr0 = s.cbPtr[0x68U / 4U];
    out.gfsr = s.grPtr ? s.grPtr[0x48U / 4U] : 0U;
    video::cdspBarrier();
    return true;
}

bool snapshotAnyCdspFault(CdspBankFault &out) {
    out = {};
    MediaLease routes(mediaRoutes);
    bool haveAny = false;
    for (uint32_t h = 1U; h <= kMaxCdspBanks; ++h) {
        CdspBankFault cur{};
        if (!readComputeBankFault(h, cur)) continue;
        if (!haveAny || (cur.fsr & kSmmuFaultBits) != 0U || cur.gfsr != 0U) {
            out = cur;
            haveAny = true;
            if ((cur.fsr & kSmmuFaultBits) != 0U || cur.gfsr != 0U) break;
        }
    }
    return haveAny;
}

bool releaseComputeBank(uint32_t handle, CdspBankReport &rep) {
    if (handle == 0U || handle > kMaxCdspBanks) return false;
    MediaLease routes(mediaRoutes);
    CdspBankSlot &s = gCdspBanks[handle - 1U];
    if (!s.active) return !s.retained;

    bool ok = false;
    if (!__atomic_load_n(&s.retained, __ATOMIC_ACQUIRE) && s.domain) {
        ok = s.domain->close(rep);
    } else {
        rep.retained = true;
        rep.restored = false;
    }

    if (!ok || rep.retained || (s.domain && s.domain->retained)) {
        // Keep SMMU tables & bank slot quarantined until reboot.
        // Only release persistent SMR count if hardware SMR Valid bit is 0.
        if (s.grPtr && (s.grPtr[(0x800U + 4U * s.smrSlot) / 4U] >> 31) == 0U) {
            routes.releasePersistent(1U);
        }
        s.active = false;
        __atomic_store_n(&s.retained, true, __ATOMIC_RELEASE);
        closeMmioWindow(s.cbMap, s.cbPtr);
        closeMmioWindow(s.grMap, s.grPtr);
        return false;
    }

    routes.releasePersistent(1U);
    s.domain->freeHostMeta();
    closeMmioWindow(s.cbMap, s.cbPtr);
    closeMmioWindow(s.grMap, s.grPtr);
    if (s.tables) {
        s.tables->releaseAll();
        IOFreeData(s.tables, sizeof(CdspTablePages));
    }
    IOFreeData(s.domain, sizeof(CdspSmmuDomain));
    s = {};
    return true;
}

} // namespace gaokun::cdsp
