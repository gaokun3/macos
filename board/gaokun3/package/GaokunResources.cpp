// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include "GaokunResources.h"
#if GK3_DEVICE
#include "QcomScm.h"
#include <kern/thread.h>
#endif

extern "C" unsigned int pmap_cache_attributes(ppnum_t);
extern "C" boolean_t pmap_valid_address(uint64_t);

namespace gaokun {
namespace {
constexpr size_t granule = 16384;
bool exact(const Span &alloc, const Span &s, size_t off, size_t n) {
    return alloc.cpu && alloc.pa && off <= alloc.bytes && n <= alloc.bytes-off &&
           s.bytes==n && s.pa==alloc.pa+off &&
           s.cpu==static_cast<uint8_t *>(alloc.cpu)+off;
}
bool attributes(const Span &s, unsigned expected) {
    if (!s.cpu || !s.pa || !s.bytes || s.pa >= (1ULL<<40) || s.bytes > (1ULL<<40)-s.pa ||
        ((uintptr_t(s.cpu)|s.pa|s.bytes)&4095) || PAGE_SHIFT!=14) return false;
    const uint64_t last = s.pa+s.bytes;
    for (uint64_t pa=s.pa & ~uint64_t(granule-1);pa<last;pa+=granule) {
        if (!pmap_valid_address(pa) ||
            (pmap_cache_attributes(ppnum_t(pa>>14)) & VM_WIMG_MASK)!=expected) return false;
    }
    return true;
}
bool matches(IOMemoryDescriptor *mem, const WindowInfo &w) {
    if (!mem || mem->getLength()!=w.size || w.visible>w.size) return false;
    IOByteCount length=0;
    if (mem->getPhysicalSegment(0,&length,kIOMemoryMapperNone)!=w.pa || length<w.size) return false;
    // Reject an alias of managed RAM, including a partial first/last CPU page.
    for (uint64_t pa=w.pa & ~uint64_t(granule-1); pa<w.pa+w.visible; pa+=granule)
        if (pmap_valid_address(pa)) return false;
    return true;
}

IOMemoryMap *map(IOMemoryDescriptor *mem,const WindowInfo &w,IOOptionBits options) {
    if (!matches(mem,w)) return nullptr;
    IOMemoryMap *m=mem->createMappingInTask(kernel_task,0,kIOMapAnywhere | options,0,w.visible);
    if (!m) return nullptr;
    if (!m->getVirtualAddress() || m->getPhysicalAddress()!=w.pa ||
        m->getLength()!=w.visible || (m->getMapOptions() & kIOMapCacheMask)!=(options & kIOMapCacheMask) ||
        ((options & kIOMapReadOnly) && !(m->getMapOptions() & kIOMapReadOnly))) {
        m->release();
        return nullptr;
    }
    return m;
}

struct Board {
    Platform p{};
    BoardGrant g{};
    uint8_t *db = nullptr;
    bool held = false;
    ~Board() {
        for (auto &window : p.map) OSSafeReleaseNULL(window);
        if (db) IOFree(db,commandDb.size);
        if (held) {
            g.zap->release();
            g.client->release();
            g.provider->release();
        }
    }
};
Board *active;
unsigned attempt;
int health(void *cookie) {
    auto &b=*static_cast<Board *>(cookie);
    return !b.held || b.g.health(b.g.provider);
}
int quiet(void *cookie) {
    auto &b=*static_cast<Board *>(cookie);
    return health(cookie) || b.g.quiescent(b.g.provider);
}
int reserve(void *cookie,const Inputs *in,Lease *out,RscLease *rails) {
    auto &b=*static_cast<Board *>(cookie);
    if (!b.p.device || in!=&b.p.device->in || !b.db || quiet(cookie) ||
        !b.g.provider->isOpen(b.g.client) || !b.g.rails.exclusive || !b.g.rails.known) return -110;
    for (unsigned i=0;i<12;++i) out->slots[i]=b.g.slots[i];
    out->asids[0]=b.g.asids[0]; out->asids[1]=b.g.asids[1];
    out->cmdDb={b.db,commandDb.size};
    *rails=b.g.rails;
    return 0;
}
int move(void *cookie,const Span *s,bool cpu) {
    auto &b=*static_cast<Board *>(cookie);
    if (!s || !b.p.device || health(cookie) || faulted(b.p.events)) return -1;
    return syncOwned(b.p.device->in,*s,cpu);
}
int publish(void *cookie,const Span *s) { return move(cookie,s,false); }
int acquire(void *cookie,const Span *s) { return move(cookie,s,true); }

int stage(void *cookie,uint64_t pa,Image code,size_t extent) {
    auto &b=*static_cast<Board *>(cookie);
    const auto *dev=b.p.device;
    if (health(cookie) || faulted(b.p.events) || !dev || dev->step!=Step::CpZap ||
        b.p.zap.stage!=Zap::StageImage || pa!=zapRegion.pa || extent!=zapRegion.visible ||
        !dev->in.zap.data || dev->in.zap.bytes!=14392 ||
        code.data!=dev->in.zap.data+0x3000 || code.bytes!=0x838) return -1;
    auto *m=map(b.g.zap,zapRegion,kIOMapWriteCombineCache | kIOMapUnique);
    if (!m) return -2;
    auto *dst=reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
    // Exactly one 4 KiB image. The CPU page and even the reserved region
    // are larger. No memset or vectorized store may cross the image boundary.
    for (size_t off=0;off<extent;off+=4) {
        uint32_t word=0;
        if (off<code.bytes) __builtin_memcpy(&word,code.data+off,4);
        dst[off/4]=word;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    int rc=0;
    for (size_t off=0;off<extent;off+=4) {
        uint32_t word=0;
        if (off<code.bytes) __builtin_memcpy(&word,code.data+off,4);
        if (dst[off/4]!=word) { rc=-3; break; }
    }
    m->release();
    return rc;
}
#if GK3_DEVICE
#include "../native/GaokunPas.inc"
#endif
bool mapBoard(Board &b) {
    auto &g=b.g;
    if (!g.provider || !g.client || !g.pas || !g.quiescent || !g.health ||
        !g.rails.known || !g.rails.exclusive || g.rails.tcs>1 ||
        !g.provider->isOpen(g.client) || g.health(g.provider) || g.quiescent(g.provider) ||
        !matches(g.db,commandDb) || !matches(g.zap,zapRegion)) return false;
    for (unsigned i=0;i<8;++i)
        if (!matches(g.regions[i],windows[i])) return false;
    g.provider->retain(); g.client->retain(); g.zap->retain();
    b.held=true;
    for (unsigned i=0;i<8;++i) {
        b.p.map[i]=map(g.regions[i],windows[i],kIOMapInhibitCache);
        if (!b.p.map[i]) return false;
    }
    // Copy the always-on, read-only command database before any RSC access.
    b.db=static_cast<uint8_t *>(IOMalloc(commandDb.size));
    if (!b.db) return false;
    auto *m=map(g.db,commandDb,kIOMapInhibitCache | kIOMapReadOnly);
    if (!m) return false;
    auto *src=reinterpret_cast<const volatile uint32_t *>(m->getVirtualAddress());
    for (unsigned i=0;i<commandDb.size/4;++i) {
        uint32_t word=src[i];
        __builtin_memcpy(b.db+4*i,&word,4);
    }
    m->release();
    if (!verifyCmdDb(b.db,commandDb.size)) return false;
    b.p.cookie=&b;
    b.p.reserve=reserve;
    b.p.healthy=health;
    b.p.confirmIdle=quiet;
    b.p.publish=publish;
    b.p.acquireCpu=acquire;
    b.p.zap.pas=g.pas;
    b.p.zap.cookie=&b;
    b.p.zap.stageAndUnmap=stage;
    return true;
}
} // namespace

int syncOwned(const Inputs &in,const Span &s,bool cpu) {
    const auto &c=in.command;
    const bool shared=exact(c,s,fenceVa-ringVa,4096) || exact(c,s,scratchVa-ringVa,4096);
    const bool tables=exact(in.pt[0],s,0,tableBytes) || exact(in.pt[1],s,0,tableBytes);
    if (!shared && (cpu || !(tables || exact(in.heap,s,0,heapBytes) ||
        exact(c,s,0,commandBytes) || exact(c,s,0,32768) || exact(c,s,sqeVa-ringVa,0xb000) ||
        exact(c,s,0x10000,0x4000)))) return -1;
    // Only NC data and coherent WB table walks. A barrier alone is not
    // valid for streaming cached data. Never change the caller's cache mode.
    if (!attributes(s,tables ? VM_WIMG_COPYBACK : VM_WIMG_WCOMB)) return -2;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
Failure attachBoard(const BoardGrant &g, bool &pinned) {
    pinned=false;
    // A missing contract cannot consume the one-shot hardware startup.
    if (!g.provider || !g.client || !g.pas || !g.health || !g.quiescent ||
        !g.rails.exclusive || !g.rails.known || g.rails.tcs>1 ||
        !validLease(g.slots,g.asids)) return Failure::NoOwner;
    if (__atomic_exchange_n(&attempt,1u,__ATOMIC_ACQ_REL)) return Failure::State;
    Board *b=new Board;
    if (!b) return Failure::InvalidMemory;
    b->g=g;
    if (!mapBoard(*b)) { delete b; return Failure::NoOwner; }
#if GK3_DEVICE
    const bool cold = g.pas==gpuPasCall;
    if (cold) {
        coldBoard=b;
        coldThread=current_thread();
    }
#endif
    const auto result=attachResident(b->p);
#if GK3_DEVICE
    if (cold) {
        coldThread=nullptr;
        coldBoard=nullptr;
        IOLog("GaokunA690: DRV2 id=%x ack=%u err=%d PAS stage=%u monitor=%lld service=%llu\n",
              b->p.rsc.drvId,b->p.rsc.confirmed,b->p.rsc.error,unsigned(b->p.zap.stage),
              (long long)b->p.zap.monitor,(unsigned long long)b->p.zap.service);
    }
#endif
    // ArmCpu retains IRQ contexts until shutdown. Never unmap after the
    // first claim attempt, including partial errors.
    pinned=b->p.device != nullptr;
    if (pinned) __atomic_store_n(&active,b,__ATOMIC_RELEASE);
    else delete b;
    return result;
}
#if GK3_DEVICE
Failure startColdProvider(IOService &service,const ColdHandoff &handoff) {
    if (!handoff.acquire || !handoff.health || !handoff.quiescent ||
        service.isInactive() || service.isOpen()) return Failure::NoOwner;
    static unsigned started;
    if (__atomic_exchange_n(&started,1u,__ATOMIC_ACQ_REL)) return Failure::State;
    BoardAuthority authority{};
    if (handoff.acquire(&service,authority.slots,authority.asids,authority.rails) ||
        !validLease(authority.slots,authority.asids) ||
        !authority.rails.exclusive || !authority.rails.known || authority.rails.tcs>1 ||
        handoff.health(&service) || handoff.quiescent(&service)) return Failure::Ownership;
    authority.health=handoff.health;
    authority.quiescent=handoff.quiescent;
    authority.pas=gpuPasCall;
    return startProvider(service,authority);
}
#endif
} // namespace gaokun
