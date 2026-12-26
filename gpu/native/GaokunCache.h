// SPDX-License-Identifier: MIT
// Legacy submit manifest from Adreno740 fabdf173, Flex from 0bd6c5e45288.
// No seed, coherence or generation capability is advertised on Gaokun3.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "GaokunPresentProof.h"

extern "C" bool gaokun_defer_surface_flush(void);
extern "C" void gaokun_revoke_coherence(void);

namespace gkcache {
constexpr uint32_t capability=8, method=19, limit=60;
constexpr uint32_t flexCapability=64, flexMethod=21, flexBuffers=32;
static_assert(gkproof::method == flexMethod + 1 && gkproof::method < 0x7000);
constexpr uint32_t flexLimit=160, flexEntries=168, flexBytes=4080;
constexpr unsigned observe=1, scoped=2;
struct Access {
    uint64_t handle;
    uint32_t offsetPages, pagesAndFlags;
};
template<uint32_t N> struct List {
    static constexpr uint32_t capacity=N;
    uint32_t flags, count;
    uint64_t sequence;
    Access entries[N];
};
using Tail=List<limit>;
using Manifest=List<flexLimit>;
static_assert(sizeof(Access)==16 && offsetof(Tail,entries)==16 && sizeof(Tail)==976);
static_assert(offsetof(Manifest,entries)==offsetof(Tail,entries));

// NativeAdrenoAbiSubmitManifestFlexHdr followed by the used IBs, then
// 24-byte accesses. Keep the large decoded objects on the client, not the
// kernel stack. Do not infer CPU ownership or skip work from cpu_tag.
struct FlexHeader {
    uint32_t buffers, accesses, flags, reserved;
    uint64_t queue, waitFence, waitTimeoutNs, sequence;
};
struct FlexAccess { Access access; uint64_t cpuTag; };
static_assert(sizeof(FlexHeader)==48 && sizeof(FlexAccess)==24);
static_assert(sizeof(FlexHeader)+sizeof(FlexAccess)*flexEntries==flexBytes);
static_assert(flexBytes+8<=4096); // existing IOKit framing

inline void decodeLegacy(const void *input,Manifest &out) {
    __builtin_memcpy(&out,input,sizeof(Tail));
    // A legacy count must never expose entries left by a previous flex call.
    if(out.count>limit)out.count=UINT32_MAX;
}

template<class Submit>
bool decodeFlex(const void *input,size_t size,Submit &sub,Manifest &out) {
    static_assert(sizeof(sub.buffers[0])==sizeof(FlexAccess));
    static_assert(sizeof(sub.buffers)>=flexBuffers*sizeof(FlexAccess));
    out.count=0;
    sub.buffer_count=0;
    if(!input || size<sizeof(FlexHeader) || size>flexBytes)return false;
    FlexHeader h{};
    __builtin_memcpy(&h,input,sizeof(h));
    if(!h.buffers || h.buffers>flexBuffers || h.accesses>flexLimit ||
       h.buffers+h.accesses>flexEntries || h.reserved || (h.flags&~0xff07u) ||
       !(h.flags&4u) || size!=sizeof(h)+(h.buffers+h.accesses)*sizeof(FlexAccess))
        return false;
    const auto *p=static_cast<const uint8_t *>(input)+sizeof(h);
    sub.reserved=0;
    sub.queue=h.queue;
    sub.wait_fence=h.waitFence;
    sub.wait_timeout_ns=h.waitTimeoutNs;
    __builtin_memcpy(sub.buffers,p,h.buffers*sizeof(sub.buffers[0]));
    p+=h.buffers*sizeof(sub.buffers[0]);
    out.flags=h.flags&~4u; // normalized to the Method 19 admission check
    out.sequence=h.sequence;
    for(unsigned i=0;i<h.accesses;++i,p+=sizeof(FlexAccess))
        __builtin_memcpy(&out.entries[i],p,sizeof(Access));
    out.count=h.accesses;
    sub.buffer_count=h.buffers;
    return true;
}

// Legacy submissions keep the original job capacity. Wider lists share the
// flex payload budget with the IBs, including repeated IB references.
constexpr bool fitsJob(size_t ibs,size_t distinct,size_t accesses,size_t legacy) {
    if(!ibs || ibs>legacy || !distinct || distinct>ibs || !accesses || accesses>flexLimit)
        return false;
    if(accesses<=limit)return accesses<=legacy-distinct;
    return ibs<=flexBuffers && accesses<=flexEntries-ibs;
}

// Never derive a manifest from the IB list. 4 KiB wire ranges are checked
// even though this initial opt-in pass maintains each selected BO in full.
enum Cause : unsigned { Complete, Incomplete, Empty, Invalid, Alias, Capacity, Shared };
struct Plan {
    uint64_t handles[flexLimit];
    unsigned count;

    template<uint32_t N,class Resolve> Cause resolve(const List<N> &tail,Resolve entry) {
        static_assert(N<=flexLimit);
        count=0;
        // HAS | COMPLETE only. Any reason (including a split batch), unknown
        // flag, mixed record layout or truncation falls back to a full pass.
        if(tail.flags!=3)return Incomplete;
        if(!tail.count)return Empty;
        if(tail.count>N || !tail.sequence)return Invalid;
        for(unsigned i=0;i<tail.count;i++) {
            const Access &a=tail.entries[i];
            const unsigned access=a.pagesAndFlags>>30;
            const uint64_t begin=uint64_t(a.offsetPages)<<12;
            const uint64_t bytes=uint64_t(a.pagesAndFlags&0x3fffffffu)<<12;
            uint64_t mapped=0,extent=0;
            unsigned allowed=0;
            if(!a.handle || !access || !bytes ||
               !entry(a.handle,mapped,extent,allowed) || !mapped ||
               (access&~allowed) || begin>=extent || bytes>extent-begin)return Invalid;
            // Turnip merges ranges for each BO before crossing this ABI.
            for(unsigned j=0;j<i;j++)if(handles[j]==mapped)return Invalid;
            handles[i]=mapped;
        }
        count=tail.count;
        return Complete;
    }
};
// Enter and leave holding the publication lock. The wait drops it.
void beforeSubmit();
void queuedRotation(uint32_t producer,uint64_t handle,uint64_t va);
uint32_t checkPresent(void *vm,gkproof::Request request,uint64_t last,uint64_t submitted,
                      uint64_t sequence,const Manifest &manifest,const Plan &resolved);
enum Metric : unsigned {
    Wire, Eligible, Applied, Partial, NoAccess, Bad, Aliased, TooMany, Foreign,
    PublishBytes, PotentialBytes, OmittedBytes, AcquireBytes, RetireOmitted,
    Full, Normal, WcFlag, Physical, Wimg, WimgWc, FirstWimg, LastWimg, InvalidBacking,
    FullKeep, FullOmit, FullHeld, FlexCalls, FlexFailed, Wide, WideApplied,
    Unresolved, Truncated, Both, OtherReason, WcPublish, WcRetire, WcAttr, WcHeld, WcDenied,
    WcDefault, IdlePublish, IdleRetire, IdleReferenced, IdleBusy, IdleUnknown,
    Profiled, ProfileWb, ProfileWc, ProfileOther, ProfileSplit, Metrics
};
// M5 backend-xnu-adreno/abi.rs. Count *exclusive* reasons. Unknown or
// contradictory flags must never turn an incomplete list into a trusted one.
inline Metric reason(uint32_t flags) {
    switch(flags) {
        case 0x0101u:return Unresolved;
        case 0x1001u:return Truncated;
        case 0x1101u:return Both;
        default:return OtherReason;
    }
}
struct Counters {
    unsigned mode;
    unsigned flex;
    bool flexEnabled() const {return __atomic_load_n(&flex,__ATOMIC_ACQUIRE)!=0;}
    unsigned wcFrames;
    bool wcEnabled() const {return __atomic_load_n(&wcFrames,__ATOMIC_ACQUIRE)!=0;}
    unsigned idleFrames;
    bool profileImports; // Set before publication. Never used by wcAudit.
    bool idleEnabled() const {return __atomic_load_n(&idleFrames,__ATOMIC_ACQUIRE)==1;}
    bool armIdle(bool ready) {
        const bool allow=ready && __atomic_load_n(&wcFrames,__ATOMIC_ACQUIRE)==2 &&
            flexEnabled() && enabled()==scoped;
        __atomic_store_n(&idleFrames,unsigned(allow),__ATOMIC_RELEASE);
        return allow;
    }
    // Set once before publishing the service. Zero keeps legacy A2b.
    size_t liveInputBytes;
    uint64_t totals[Metrics];
    unsigned enabled() const {return __atomic_load_n(&mode,__ATOMIC_ACQUIRE);}
    void add(Metric k,uint64_t n=1) {__atomic_fetch_add(&totals[k],n,__ATOMIC_RELAXED);}
    uint64_t read(Metric k) const {return __atomic_load_n(&totals[k],__ATOMIC_RELAXED);}
    void reject(Cause cause,uint32_t flags=0) {
        switch(cause) {
            case Complete: break;
            case Incomplete: add(Partial);add(reason(flags));break;
            case Empty: add(NoAccess);break;
            case Invalid: add(Bad);break;
            case Alias: add(Aliased);break;
            case Capacity: add(TooMany);break;
            case Shared: add(Foreign);break;
        }
    }
};
extern Counters stats;
extern Counters wcAudit;
// Like Adreno740 0bd6c5e4 NativeAdrenoPagesUncached, inspect the actual PTE
// attributes of the entire import. Here only normal WB pages can use WB-IS.
// Record one reason per full-sized import, never an address or buffer ID.
template<class Memory,class Attribute>
bool normalDram(const Memory *m,uint64_t base,uint64_t size,unsigned normal,
                unsigned wcomb,Attribute attribute,Counters *diag,
                unsigned alignmentMask=4095) {
    if(diag)diag->add(Full);
    auto reject=[&](Metric why){if(diag)diag->add(why);return false;};
    if(!m || !m->bytes() || !m->spanCount() || !m->spans() || m->quarantined())
        return reject(InvalidBacking);
    if(m->writeCombined())return reject(WcFlag);
    // M7 counts full failed imports, not just the first mismatch. This is
    // observation only: a single non-WB page still vetoes the entire import.
    const bool profile=diag && diag->profileImports && diag->read(Full)<=32;
    bool mismatch=false,split=false;
    unsigned wb=0,wc=0,other=0;
    uint64_t cursor=0;
    for(size_t n=0;n<m->spanCount();n++) {
        const auto &s=m->spans()[n];
        if(s.offset!=cursor || !s.bytes || s.bytes>m->bytes()-cursor ||
           ((s.physical|s.bytes)&alignmentMask))return reject(InvalidBacking);
        if(s.physical>UINT64_MAX-s.bytes)return reject(Physical);
        if(size && (s.physical<base || s.bytes>size || s.physical-base>size-s.bytes))return reject(Physical);
        if(profile && ((s.physical|s.bytes)&16383))split=true;
        const uint64_t last=(s.physical+s.bytes-1)>>14;
        for(uint64_t pn=s.physical>>14;pn<=last;pn++) {
            const unsigned attr=attribute(pn);
            if(attr==normal){if(profile)++wb;continue;}
            if(profile){if(attr==wcomb)++wc;else ++other;}
            if(mismatch)continue;
            if(diag) {
                if(!diag->read(Wimg))diag->add(FirstWimg,attr);
                __atomic_store_n(&diag->totals[LastWimg],uint64_t(attr),__ATOMIC_RELAXED);
                if(attr==wcomb)diag->add(WimgWc);
            }
            if(!profile)return reject(Wimg);
            mismatch=true;
        }
        cursor+=s.bytes;
    }
    if(cursor!=m->bytes())return reject(InvalidBacking);
    if(mismatch) {
        if(split)diag->add(ProfileSplit); // partial CPU page, don't double-count
        else {
            diag->add(ProfileWb,wb);
            diag->add(ProfileWc,wc);
            diag->add(ProfileOther,other);
            diag->add(Profiled);
        }
        return reject(Wimg);
    }
    if(diag)diag->add(Normal);
    return true;
}
// Keep per-pass diagnostics independent of the import-time WB-IS results.
// Count only the first failing page. No extra pmap queries or address logging.
template<class Memory,class Attribute>
bool wcPages(const Memory *m,uint64_t base,uint64_t size,unsigned wc,unsigned wb,
             Attribute attribute,Counters &audit) {
    return normalDram(m,base,size,wc,wc,[&](uint64_t pn) {
        const unsigned attr=attribute(pn);
        if(attr==wb && attr!=wc)audit.add(WcDefault);
        return attr;
    },&audit,16383);
}
bool singleClient(); // caller holds the NativeAdreno publication lock
// Only an explicitly validated, non-empty selection may omit an import.
inline bool absent(const uint64_t *set,size_t count,uint64_t handle) {
    if(!set || !count || !handle)return false;
    for(size_t i=0;i<count;i++)if(set[i]==handle)return false;
    return true;
}
// Unscoped jobs only hold their IBs. Until they retire, a zero import pin
// count cannot prove the GPU has no pending access. Called with g.lock held.
template<class Job,size_t N>
bool knownOwners(const Counters &c,const Job (&jobs)[N]) {
    if(!c.idleEnabled())return false;
    for(const auto &j:jobs)if(j.active && !j.scoped)return false;
    return true;
}
// Adreno740 0bd6c5e45288 NativeAdrenoPagesUncached / holdsCpuLines, adapted
// for 16 KiB CPU pages. Never change WIMG, never rely on an import-time flag.
// The VM gate covers pin accounting, validation and the caller's barrier.
template<class Mapping,class Check>
bool skipFrame(Counters &c,const Mapping &m,const uint64_t *refs,size_t count,
               bool publish,bool trusted,Check allPagesWc,bool known) {
    constexpr size_t frame=2560u*1600*8;
    const auto *mem=m.memory;
    if(!c.wcEnabled() || c.enabled()!=scoped || !refs || !count || !mem ||
       c.liveInputBytes!=frame || mem->bytes()!=frame || !mem->imported())return false;
    if(!trusted || !m.handle || m.coherent || m.writeback || m.shareability!=2 ||
       m.permissions!=3 || m.iova<0x20000000ull || m.iova>0x60000000ull-frame ||
       (m.iova&4095) || !m.spans || m.spans!=m.mapped_spans ||
       m.spans!=mem->spanCount() || mem->readOnly() || mem->quarantined()) {
        c.add(WcDenied);return false;
    }
    // Submit has already held the unique manifest references. Completion
    // has released them. Any other job (including rotation) keeps maintenance.
    const bool unused=absent(refs,count,m.handle);
    const unsigned current=publish && !unused ? 1u : 0u;
    if(m.jobs!=current || mem->deviceReferences()!=1u+current) {
        if(c.idleEnabled())c.add(IdleBusy);
        c.add(WcHeld);return false;
    }
    // Adreno740 0bd6c5e4 publishMappedScoped/acquireImportedScoped, restricted
    // to an entire *absent* BO. Missing entries are meaningful only for the
    // validated sole-client plan. The display does its own flush before
    // rotation and holds a job pin across CP execution. WB is never WC.
    if(c.idleEnabled()) {
        if(known && unused && !mem->writeCombined()) {
            c.add(publish?IdlePublish:IdleRetire);
            return true;
        }
        c.add(known && !unused?IdleReferenced:IdleUnknown);
    }
    if(!allPagesWc(mem)) {c.add(WcAttr);return false;}
    c.add(publish?WcPublish:WcRetire);
    return true;
}
// Mode 6 has a second, ordered CP producer outside the Turnip manifest.
// In mixed mode the presenter maintains its own NC source immediately before
// use. A live CP reader is protected by holdJob even outside the submit lock.
// Do not extend the exception to padded, oversized or unclassified buffers.
inline bool mayOmit(const uint64_t *set,size_t count,uint64_t handle,
                    size_t bytes,unsigned jobs,size_t liveInputBytes,bool mixed=false) {
    if(liveInputBytes && (!bytes || jobs || bytes>liveInputBytes ||
                          (bytes==liveInputBytes && !mixed)))return false;
    return absent(set,count,handle);
}
} // namespace gkcache
