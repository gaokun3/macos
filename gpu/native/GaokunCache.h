// SPDX-License-Identifier: MIT
// Legacy submit manifest from Adreno740 fabdf173, Flex from 0bd6c5e45288.
// No seed, coherence or generation capability is advertised on Gaokun3.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "GaokunPresentProof.h"

extern "C" bool gaokun_defer_surface_flush(void);
extern "C" void gaokun_revoke_coherence(void);

class NativeAdrenoVm;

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
constexpr size_t jobWriteWords=(flexEntries+63u)/64u;
inline void setJobWrite(uint64_t (&mask)[jobWriteWords],size_t index) {
    if(index<flexEntries)mask[index>>6]|=(1ull<<(index&63u));
}
inline bool jobWroteHandle(const uint64_t *handles,size_t count,
                           const uint64_t *writeMask,uint64_t handle) {
    if(!handles || !count || !writeMask || !handle)return true;
    for(size_t i=0;i<count && i<flexEntries;++i) {
        if(handles[i]==handle)
            return (writeMask[i>>6]&(1ull<<(i&63u)))!=0ull;
    }
    return false;
}
struct RetireScope {
    const uint64_t *handles=nullptr;
    const uint64_t *writeMask=nullptr;
    size_t count=0;
    uint64_t vmNext=0;
    bool scoped=false;
    bool jobScoped=false;
    bool scopedOnlyActive=false;
    bool wroteHandle(uint64_t handle) const {
        if(!handle)return false;
        if(jobScoped)return jobWroteHandle(handles,count,writeMask,handle);
        return vmNext!=0 && handle<vmNext;
    }
};
enum Cause : unsigned { Complete, Incomplete, Empty, Invalid, Alias, Capacity, Shared };
struct Plan {
    uint64_t handles[flexLimit];
    uint64_t writeMask[jobWriteWords];
    unsigned count;

    bool isWrite(unsigned i) const {
        return i<count && (writeMask[i>>6]&(1ull<<(i&63u)))!=0ull;
    }

    template<uint32_t N,class Resolve> Cause resolve(const List<N> &tail,Resolve entry) {
        static_assert(N<=flexLimit);
        count=0;
        for(auto &w:writeMask)w=0;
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
            if(access&2u)writeMask[i>>6]|=(1ull<<(i&63u));
        }
        count=tail.count;
        return Complete;
    }
};
// Enter and leave holding the publication lock. The wait drops it.
void beforeSubmit();
bool rotationPending();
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
    Profiled, ProfileWb, ProfileWc, ProfileOther, ProfileSplit, WcRotation,
    RetireReadOnlySkipped, UnmapReadOnlySkipped, UnmapReadOnlyBytes, Metrics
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
    unsigned roSkip=1u;
    bool profileImports; // Set before publication. Never used by wcAudit.
    bool roSkipEnabled() const {return __atomic_load_n(&roSkip,__ATOMIC_ACQUIRE)!=0u;}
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
// A nonzero blocker is a peer slot plus one, or UINT32_MAX for a
// conservative failure. The caller has removed the retiring mapping and
// its ranges under the publication lock. Only recheck dependent slots.
template<class Mapping, class Check>
void retireAliases(uint32_t *blockers, unsigned &count, size_t retired,
                   const Mapping *mappings, size_t high, Check check) {
    if (blockers[retired]) {
        blockers[retired] = 0;
        --count;
    }
    if (!count) return;
    for (size_t i = 0; i < high; ++i) {
        if (!mappings[i].memory || blockers[i] != retired + 1) continue;
        blockers[i] = check(mappings[i]);
        if (!blockers[i]) --count;
    }
}

// Per-mapping physical alias bitmask helpers. When overflow == 0, every live
// overlapping pair (at least one imported) has BOTH slots marked in aliased[],
// so any unmarked slot is proven physically disjoint from all other mappings.
inline bool aliasBit(const uint32_t *bits, size_t slot) {
    return (bits[slot >> 5] & (1u << (slot & 31u))) != 0u;
}
inline void setAliasBit(uint32_t *bits, size_t slot) {
    bits[slot >> 5] |= (1u << (slot & 31u));
}
inline void clearAliasBit(uint32_t *bits, size_t slot) {
    bits[slot >> 5] &= ~(1u << (slot & 31u));
}
inline void recordAlias(uint32_t *blockers, uint32_t *aliased,
                        unsigned &count, unsigned &overflow,
                        size_t slot, uint32_t blocker) {
    blockers[slot] = blocker;
    if (!blocker) return;
    ++count;
    if (blocker == UINT32_MAX) ++overflow;
    setAliasBit(aliased, slot);
}
template<class Mapping, class Check>
void retireAliases(uint32_t *blockers, uint32_t *aliased,
                   unsigned &count, unsigned &overflow,
                   size_t retired, const Mapping *mappings,
                   size_t high, size_t maxObjects, Check check) {
    const bool wasAliased = aliasBit(aliased, retired);
    clearAliasBit(aliased, retired);
    if (blockers[retired]) {
        if (blockers[retired] == UINT32_MAX && overflow) --overflow;
        blockers[retired] = 0;
        --count;
    }
    if (!count) {
        overflow = 0;
        const size_t words = (maxObjects + 31u) / 32u;
        __builtin_memset(aliased, 0, words * sizeof(uint32_t));
        return;
    }
    for (size_t i = 0; i < high; ++i) {
        if (!mappings[i].memory || blockers[i] != retired + 1) continue;
        const uint32_t next = check(mappings[i], aliased);
        blockers[i] = next;
        if (!next) {
            --count;
            clearAliasBit(aliased, i);
        } else {
            if (next == UINT32_MAX) ++overflow;
            setAliasBit(aliased, i);
        }
    }
    if (!count) {
        overflow = 0;
        const size_t words = (maxObjects + 31u) / 32u;
        __builtin_memset(aliased, 0, words * sizeof(uint32_t));
        return;
    }
    // If the retired mapping was aliased and no overflow obscures peer
    // visibility, re-verify earlier peers (aliased && blockers == 0) so
    // unmapping a transient alias restores per-mapping isolation immediately.
    if (wasAliased && !overflow) {
        const size_t words = (high + 31u) / 32u;
        for (size_t w = 0; w < words; ++w) {
            uint32_t bits = aliased[w];
            while (bits) {
                const unsigned bit = unsigned(__builtin_ctz(bits));
                bits &= bits - 1u;
                const size_t j = (w << 5) + bit;
                if (j >= high || !mappings[j].memory) {
                    clearAliasBit(aliased, j);
                    continue;
                }
                if (blockers[j]) continue;
                if (!check(mappings[j], nullptr)) clearAliasBit(aliased, j);
            }
        }
    }
}

bool singleClient(const NativeAdrenoVm *vm); // caller holds the NativeAdreno publication lock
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
    // An ordered reader still needs a complete job list when idle-frame
    // omission is disabled, for example with a keyboard cover attached.
    if(!c.wcEnabled())return false;
    for(const auto &j:jobs)if(j.active && !j.scoped)return false;
    return true;
}
// Type-erased exact pin lookup for other active scoped jobs under g.lock.
struct PinLookup {
    const void *ctx=nullptr;
    unsigned (*count)(const void *ctx,uint64_t handle)=nullptr;
    unsigned operator()(uint64_t handle) const {
        return count ? count(ctx,handle) : 0u;
    }
};
template<class Job,size_t N>
inline unsigned countJobPins(const Job (&jobs)[N],uint64_t handle,const Job *retiring=nullptr) {
    if(!handle)return 0u;
    unsigned pins=0u;
    for(const auto &j:jobs) {
        if(&j==retiring || !j.active || !j.scoped)continue;
        for(size_t i=0;i<j.count;++i)
            if(j.handles[i]==handle)++pins;
    }
    return pins;
}
template<class Job,size_t N,class Vm>
inline unsigned countVmJobPins(const Job (&jobs)[N],const Vm *vm,uint64_t handle,const Job *retiring=nullptr) {
    if(!handle || !vm)return 0u;
    unsigned pins=0u;
    for(const auto &j:jobs) {
        if(&j==retiring || !j.active || !j.scoped || j.vm!=vm)continue;
        for(size_t i=0;i<j.count;++i)
            if(j.handles[i]==handle)++pins;
    }
    return pins;
}
bool rotationReads(const void *vm, uint64_t handle);
// Adreno740 0bd6c5e45288 NativeAdrenoPagesUncached / holdsCpuLines, adapted
// for 16 KiB CPU pages. Never change WIMG, never rely on an import-time flag.
// The VM gate covers pin accounting, validation and the caller's barrier.
template<class Mapping,class Check>
bool skipFrame(Counters &c,const Mapping &m,const uint64_t *refs,size_t count,
               bool publish,bool trusted,Check allPagesWc,bool known,
               const void *publisher=nullptr,unsigned otherJobPins=0) {
    constexpr size_t frame=2560u*1600*8;
    const auto *mem=m.memory;
    if(!c.wcEnabled() || c.enabled()!=scoped || !refs || !count || !mem ||
       c.liveInputBytes!=frame || mem->bytes()!=frame || !mem->imported())return false;
    if(!trusted || !m.handle || m.coherent || m.writeback || m.shareability!=2 ||
       m.permissions!=3 || !gkproof::frameAddress(m.iova,frame) ||
       !m.spans || m.spans!=m.mapped_spans ||
       m.spans!=mem->spanCount() || mem->readOnly() || mem->quarantined()) {
        c.add(WcDenied);return false;
    }
    // Submit has already held the unique manifest references. Completion
    // has released them. When every active job is scoped (known) and every
    // pin on this mapping is accounted for by active scoped jobs and/or the
    // live ordered rotation reader, a proven all-WC frame needs no CPU
    // cache maintenance while retaining every job pin until retirement.
    const bool unused=absent(refs,count,m.handle);
    const unsigned current=publish && !unused ? 1u : 0u;
    if(m.jobs!=current || mem->deviceReferences()!=1u+current) {
        const unsigned rot=(known && publisher && rotationReads(publisher,m.handle)) ? 1u : 0u;
        const unsigned extra=(known && publisher) ? otherJobPins : 0u;
        const unsigned accounted=current + extra + rot;
        if(known && publisher && (extra || rot) &&
           m.jobs==accounted && mem->deviceReferences()==1u+accounted) {
            if(!allPagesWc(mem)) {c.add(WcAttr);return false;}
            c.add(rot ? WcRotation : (publish ? WcPublish : WcRetire));
            return true;
        }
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
template<class Job,size_t N,class Vm>
inline bool allVmJobsScoped(const Job (&jobs)[N],const Vm *vm,const Job *retiring=nullptr) {
    if(!vm)return false;
    for(const auto &j:jobs) {
        if(&j==retiring || !j.active || j.vm!=vm)continue;
        if(!j.scoped)return false;
    }
    return true;
}
// Wrap-safe 32-bit fence ordering on the single in-order Adreno ring.
// fenceAtOrBefore(a, b) holds iff a == b or a strictly precedes b (< 2^31 steps).
inline constexpr bool fenceAtOrBefore(uint32_t a,uint32_t b) {
    return static_cast<uint32_t>(b-a)<0x80000000u;
}
inline constexpr bool fenceBefore(uint32_t a,uint32_t b) {
    return a!=b && fenceAtOrBefore(a,b);
}
// Pick the oldest active job with a nonzero fence (optionally <= limit) across
// all VMs so retirement always executes in strict ascending fence order.
template<class Job,size_t N>
inline Job *oldestActiveJob(Job (&jobs)[N],bool bounded=false,uint32_t limit=0) {
    Job *oldest=nullptr;
    for(auto &j:jobs) {
        if(!j.active || !j.fence)continue;
        if(bounded && !fenceAtOrBefore(j.fence,limit))continue;
        if(!oldest || fenceBefore(j.fence,oldest->fence))oldest=&j;
    }
    return oldest;
}
// On scoped job retirement (acquireImported): an isolated, non-aliased RW
// import with zero unacquired GPU writes on this VM (gpuWriteJobs==0) that
// this job did NOT declare with ArmSmmu4KWrite (0x80000000) — including
// client window textures that were only sampled — had zero GPU writes from
// this job and no unretired prior write on this VM. Keep liveInputBytes
// (32 MiB scanout) on the existing skipFrame/mayOmit path and fail closed if
// any unscoped job is active on VM.
inline bool mayOmitRetireReadOnly(bool roSkipEnabled,bool isolated,
                                  const RetireScope &retire,uint64_t handle,
                                  size_t bytes,size_t liveInputBytes,
                                  uint32_t gpuWriteJobs) {
    if(!roSkipEnabled || !isolated || !retire.scoped || !retire.scopedOnlyActive ||
       !retire.handles || !retire.count || !retire.writeMask || !handle || !bytes)return false;
    if(liveInputBytes && bytes>=liveInputBytes)return false;
    if(gpuWriteJobs!=0u)return false;
    return !jobWroteHandle(retire.handles,retire.count,retire.writeMask,handle);
}
// On unmap(): an isolated, never-aliased, non-coherent imported RW mapping
// smaller than liveInputBytes (keeping 32 MiB live-frame unmap unchanged per
// wc-frames.patch) with zero unacquired GPU writes (gpuWriteJobs==0 — every
// prior GPU write was followed by an actual acquireDeviceWrites) needs no
// redundant dc civac. Matches Adreno740 M4.8 R1-2.
inline bool mayOmitUnmapReadOnly(bool roSkipEnabled,bool scopedMode,
                                 bool imported,bool coherent,bool writable,
                                 bool isolated,bool aliasTainted,
                                 uint32_t gpuWriteJobs,uint64_t panelUs,
                                 size_t bytes,size_t liveInputBytes) {
    return roSkipEnabled && scopedMode && imported && !coherent && writable &&
           isolated && !aliasTainted && gpuWriteJobs==0u && panelUs==0u &&
           bytes>0u && (!liveInputBytes || bytes<liveInputBytes);
}
inline bool mayOmit(const uint64_t *set,size_t count,uint64_t handle,
                    size_t bytes,unsigned jobs,size_t liveInputBytes,bool mixed=false) {
    if(liveInputBytes && (!bytes || jobs || bytes>liveInputBytes ||
                          (bytes==liveInputBytes && !mixed)))return false;
    return absent(set,count,handle);
}
} // namespace gkcache
