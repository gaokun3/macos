// SPDX-License-Identifier: MIT
// Legacy submit manifest wire layout from UniXNU/Adreno740 fabdf173.
// No seed, coherence or generation capability is advertised on Gaokun3.
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace gkcache {
constexpr uint32_t capability=8, method=19, limit=60;
constexpr unsigned observe=1, scoped=2;
struct Access {
    uint64_t handle;
    uint32_t offsetPages, pagesAndFlags;
};
struct Tail {
    uint32_t flags, count;
    uint64_t sequence;
    Access entries[limit];
};
static_assert(sizeof(Access)==16 && offsetof(Tail,entries)==16 && sizeof(Tail)==976);

// Never derive a manifest from the IB list. 4 KiB wire ranges are checked
// even though this initial opt-in pass maintains each selected BO in full.
enum Cause : unsigned { Complete, Incomplete, Empty, Invalid, Alias, Capacity, Shared };
struct Plan {
    uint64_t handles[limit];
    unsigned count;

    template<class Resolve> Cause resolve(const Tail &tail,Resolve entry) {
        count=0;
        // HAS | COMPLETE only. Any reason (including a split batch), unknown
        // flag, mixed record layout or truncation falls back to a full pass.
        if(tail.flags!=3)return Incomplete;
        if(!tail.count)return Empty;
        if(tail.count>limit || !tail.sequence)return Invalid;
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
enum Metric : unsigned {
    Wire, Eligible, Applied, Partial, NoAccess, Bad, Aliased, TooMany, Foreign,
    PublishBytes, PotentialBytes, OmittedBytes, AcquireBytes, RetireOmitted, Metrics
};
struct Counters {
    unsigned mode;
    uint64_t totals[Metrics];
    unsigned enabled() const {return __atomic_load_n(&mode,__ATOMIC_ACQUIRE);}
    void add(Metric k,uint64_t n=1) {__atomic_fetch_add(&totals[k],n,__ATOMIC_RELAXED);}
    uint64_t read(Metric k) const {return __atomic_load_n(&totals[k],__ATOMIC_RELAXED);}
    void reject(Cause cause) {
        switch(cause) {
            case Complete: break;
            case Incomplete: add(Partial);break;
            case Empty: add(NoAccess);break;
            case Invalid: add(Bad);break;
            case Alias: add(Aliased);break;
            case Capacity: add(TooMany);break;
            case Shared: add(Foreign);break;
        }
    }
};
extern Counters stats;
bool singleClient(); // caller holds the NativeAdreno publication lock
// Only an explicitly validated, non-empty selection may omit an import.
inline bool absent(const uint64_t *set,size_t count,uint64_t handle) {
    if(!set || !count || !handle)return false;
    for(size_t i=0;i<count;i++)if(set[i]==handle)return false;
    return true;
}
} // namespace gkcache
