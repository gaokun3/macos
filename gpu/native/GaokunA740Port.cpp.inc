
/* gk A690 live-proof extensions ported onto the A740 VM model (experiment only).
 * Coherence is the A740 predicate coherentMapping(writeback); the per-surface proof state lives in Mapping. */
bool NativeAdrenoVm::panelWc(uint64_t h,uint64_t va,uint64_t bytes,PanelCheck check) {
    if(!check || !attached_ || poisoned_ || !h || !writeCombinedTrusted() ||
       bytes!=2560u*1600*8 || va<0x20000000 || va>0x60000000-bytes || (va&4095))return false;
    const Mapping *m=find(h);
    if(!m || m->handle!=h || m->iova!=va || m->permissions!=3 || coherentMapping(m->writeback) ||
       m->writeback || m->shareability!=2 || !m->spans || m->spans!=m->mapped_spans ||
       m->jobs>1 || !m->memory)return false;
    const NativeAdrenoMemory *mem=m->memory;
    return mem->imported() && !mem->readOnly() && !mem->quarantined() && mem->bytes()==bytes &&
           mem->spanCount()==m->spans && mem->deviceReferences()==1u+m->jobs && check(mem);
}
bool NativeAdrenoVm::panelMapping(uint64_t h,uint64_t va,uint64_t bytes,uint64_t *stamp,bool publish,
                                  PanelCheck check,PanelCheck software,bool *usesSoftware) {
    if(!attached_ || poisoned_ || !stamp || !h || !va)return false;
    Mapping *m=find(h);
    if(!m || !m->memory || m->handle!=h || m->iova!=va || (m->permissions&3u)!=3u ||
       !m->memory->imported() || m->memory->quarantined() || m->memory->bytes()!=bytes)return false;
    const bool synced=publish ? software!=nullptr : m->panelSoftware;
    if(coherentMapping(m->writeback) ? synced : !panelWc(h,va,bytes,synced?software:check))return false;
    if(publish) {
        m->panelSoftware=synced;
        m->panelUs=*stamp;
    }
    else *stamp=m->panelUs;
    if(usesSoftware)*usesSoftware=synced && m->panelUs!=0;
    return m->panelUs!=0;
}
/* gk fixed CP ranges: each becomes a read-only fixed-span Memory mapped through the A740 map() path so
 * preflight, alias tracking, care_ and phys_index_ stay consistent. Handles stay internal (never returned to clients). */
IOReturn NativeAdrenoVm::installCp(const ArmSmmu4KRange *fixed,size_t n) {
    if(!fixed || n!=4 || n>4 || !attached_ || poisoned_ || objects_ || fixedMemories_)return kIOReturnBadArgument;
    if(!regions_[0].arena || regions_[1].arena)return kIOReturnBadArgument;
    for(size_t i=0;i<n;++i)if(!fixed[i].iova || !fixed[i].physical || !fixed[i].bytes || ((fixed[i].iova|fixed[i].physical|fixed[i].bytes)&4095))return kIOReturnBadArgument;
    NativeAdrenoMemory *mems=IONewData(NativeAdrenoMemory,n);
    if(!mems)return kIOReturnNoMemory;
    bzero(mems,sizeof(NativeAdrenoMemory)*n);
    uint32_t made=0;
    IOReturn status=kIOReturnSuccess;
    for(size_t i=0;i<n && !status;++i) {
        status=mems[i].adoptFixed(fixed[i].physical,(size_t)fixed[i].bytes);
        if(!status) {
            uint64_t handle=0;
            status=map(&mems[i],0,fixed[i].iova,fixed[i].permissions,fixed[i].writeback,fixed[i].shareability,&handle);
            if(!status) {fixedHandles_[i]=handle;++made;}
        }
    }
    if(status) {
        for(unsigned j=made;j>0;--j) {uint32_t slot=j-1;unmap(fixedHandles_[slot]);fixedHandles_[slot]=0;mems[slot].release();}
        IOFreeData(mems,sizeof(NativeAdrenoMemory)*n);
        return status;
    }
    fixedMemories_=mems;fixedCount_=(unsigned)n;
    return kIOReturnSuccess;
}

#if GK3_MAIN
#pragma push_macro("fail")
#undef fail
#include "../../board/gaokun3/display/GaokunDpuPacked.h"
#pragma pop_macro("fail")
/* gk packed scan pairs: two more pinned read-only-span memories mapped through the A740 map() path. */
IOReturn NativeAdrenoVm::installScanPair() {
    namespace rgb=gaokun::packed;
    if(!attached_ || poisoned_ || objects_!=fixedCount_ || fixedCount_!=4 || !fixedMemories_ || scanMemories_)return kIOReturnBadArgument; /* CP fixed ranges are live map() objects */
    NativeAdrenoMemory *mems=IONewData(NativeAdrenoMemory,2);
    if(!mems)return kIOReturnNoMemory;
    bzero(mems,sizeof(NativeAdrenoMemory)*2);
    unsigned made=0;
    IOReturn status=kIOReturnSuccess;
    for(unsigned i=0;i<2 && !status;++i) {
        const ArmSmmu4KRange r={rgb::gpu(i),rgb::plane(i),rgb::bytes,ArmSmmu4KRead|ArmSmmu4KWrite,0,2};
        status=mems[i].adoptFixed(r.physical,(size_t)r.bytes);
        if(!status) {
            uint64_t handle=0;
            status=map(&mems[i],0,r.iova,r.permissions,r.writeback,r.shareability,&handle);
            if(!status) {scanHandles_[i]=handle;++made;}
        }
    }
    if(status) {
        for(unsigned j=made;j>0;--j) {uint32_t slot=j-1;unmap(scanHandles_[slot]);scanHandles_[slot]=0;mems[slot].release();}
        IOFreeData(mems,sizeof(NativeAdrenoMemory)*2);
        return status;
    }
    scanMemories_=mems;
    return kIOReturnSuccess;
}
#endif

/* gk release of pinned CP/scan mappings before detach. Normal path only: a poisoned VM is being torn down by its owner. */
void NativeAdrenoVm::releaseFixed() {
    for(unsigned j=fixedCount_;j>0;--j) {
        const unsigned s=j-1;
        if(fixedMemories_ && fixedHandles_[s]) {unmap(fixedHandles_[s]);fixedHandles_[s]=0;}
    }
    if(scanMemories_) for(unsigned j=2;j>0;--j) {
        const unsigned s=j-1;
        if(scanHandles_[s]) {unmap(scanHandles_[s]);scanHandles_[s]=0;}
    }
    if(fixedMemories_) {
        for(unsigned i=0;i<fixedCount_;++i)fixedMemories_[i].release();
        IODeleteData(fixedMemories_,NativeAdrenoMemory,4);
        fixedMemories_=nullptr;
    }
    if(scanMemories_) {
        for(unsigned i=0;i<2;++i)scanMemories_[i].release();
        IODeleteData(scanMemories_,NativeAdrenoMemory,2);
        scanMemories_=nullptr;
    }
    fixedCount_=0;
    if(cacheOrder_){IODeleteData(cacheOrder_,uint32_t,cacheWords);cacheOrder_=nullptr;cacheAliases_=0;}
}

/* gk cache-scope (conservative A740 port): the index buffer proves the scoped path may be considered,
 * while publish/acquire stay on the A740 whole-object maintenance. Alias detection below is a literal
 * physical-span overlap scan over every live mapping, independent of the A740 perf indexes. */
bool NativeAdrenoVm::prepareCacheIndex() {
    if(!attached_ || poisoned_ || cacheOrder_)return false;
    cacheOrder_=IONewData(uint32_t,cacheWords);
    if(!cacheOrder_)return false;
    cacheAliases_=0;
    return true;
}
bool NativeAdrenoVm::cacheIsolated() const {
    static volatile uint32_t lastState=0xffffffffu;
    const uint32_t coherent=__atomic_load_n(&native_adreno_io_coherent,__ATOMIC_ACQUIRE);
    const uint32_t state=(cacheOrder_?1u:0u)|(cacheAliases_?2u:0u)|(alias_degraded_?4u:0u)|(imported_aliases_owned_?8u:0u)|(coherent?16u:0u);
    if(__atomic_exchange_n(&lastState,state,__ATOMIC_RELAXED)!=state)
        IOLog("GK3GPU A2C state=%u aliases=%u degraded=%u owned=%u coh=%u imports=%u edges=%u high=%u\n",
            state,cacheAliases_,alias_degraded_?1u:0u,imported_aliases_owned_,coherent,imported_count_,(unsigned)alias_edges_count_,(unsigned)high_);
    if(!cacheOrder_ || cacheAliases_ || alias_degraded_ || imported_aliases_owned_)return false;
    return coherent==0;
}
bool NativeAdrenoVm::cacheAlias(const NativeAdrenoMemory *memory, uint32_t self) const {
    if(!cacheOrder_ || !memory)return true;
    const size_t n=memory->spanCount();
    if(!n)return false;
    if(n>cacheOrderCount)return true;   /* same capacity rejection as the A650 order array */
    if(!memory->imported()) {
        /* Owned-to-owned overlaps never matter: whole objects are maintained. Only an owned BO that
         * physically overlaps an imported one blocks the narrowed path (as on A650). */
        size_t imports=0;for(auto v:import_spans_)imports+=v;
        if(!imports)return false;
    }
    const auto *spans=memory->spans();
    for(size_t k=0;k<high_;++k) {
        if(k==(size_t)self)continue;   /* the mapping being classified is not its own alias */
        const Mapping &m=mappings_[k];
        if(!m.memory)continue;
        if(!memory->imported() && !m.memory->imported())continue;
        const size_t pn=m.memory->spanCount();
        if(!pn)continue;
        const auto *ps=m.memory->spans();
        for(size_t j=0;j<n;++j) {
            const uint64_t lo=spans[j].physical,hi=lo+spans[j].bytes;
            if(!spans[j].bytes)continue;
            for(size_t i=0;i<pn;++i) {
                const uint64_t po=ps[i].physical,ph=po+ps[i].bytes;
                if(!ps[i].bytes)continue;
                if(lo<ph && po<hi) {
                    static volatile uint32_t hits=0;
                    if(__atomic_fetch_add(&hits,1,__ATOMIC_RELAXED)<8)
                        IOLog("GK3GPU A2D memImp=%u peerImp=%u n=%u pn=%u bytes=%u pbytes=%u slot=%u high=%u\n",
                            memory->imported()?1u:0u,m.memory->imported()?1u:0u,(unsigned)n,(unsigned)pn,(unsigned)memory->bytes(),(unsigned)m.memory->bytes(),(unsigned)k,(unsigned)high_);
                    return true;
                }
            }
        }
    }
    return false;
}
