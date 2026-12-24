// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeMetal scanout AIR on A690, using only an already imported, retired
// compositor surface. Packed mode uses the fixed, validated boot aperture only.
#pragma once
#include "GaokunRotateProbe.h"
#include "GaokunPanelBlit.h"
#include "GaokunParallel.h"

namespace gaokun::nm::live {
using rotate::width;
using rotate::height;
using rotate::page;
constexpr uint32_t pitch=width*8, inputBytes=pitch*height, pixels=width*height;
constexpr uint32_t bgraPitch=width*4, bgraBytes=bgraPitch*height;
static_assert(bgraBytes==1000*page && inputBytes==2000*page);
constexpr uint32_t commandBytes=page+rotate::lutBytes, outputBytes=pixels*4+page;
constexpr unsigned pageCount=inputBytes/page;
constexpr uint64_t extent=commandBytes+page+outputBytes;
// CB0 only. Keep a 16 KiB unmapped guard between the two complete
// allocations. The first page of each allocation belongs to the fence.
constexpr uint64_t pairExtent=extent+page+outputBytes;
static_assert(!(inputBytes%page) && !(outputBytes%page));
static_assert(inputBytes==blit::sourceBytes && 2*pixels==blit::plane &&
              blit::ib+commandBytes+page==blit::marker(0) &&
              blit::ib+extent+page==blit::marker(1));

// GopFramebuffer 53f49cd5, NativeLegacyDisplay directSlots. The caller
// keeps the exact descriptor prepared until the transfer returns. Here an
// imported view must cover all 1,000 or 2,000 CPU pages without a partial tail.
using Segment = uint64_t (*)(void *,uint64_t,uint64_t *);
inline bool sourcePages(uint64_t *pages,Segment segment,void *memory,uint64_t bytesNeeded=inputBytes) {
    if(bytesNeeded!=inputBytes && bytesNeeded!=bgraBytes)return false;
    if(!pages || !segment || !memory)return false;
    constexpr uint64_t top=1ull<<36;
    for(uint64_t pos=0;pos<bytesNeeded;) {
        uint64_t n=0;
        const auto pa=segment(memory,pos,&n);
        if(!pa || !n || ((pa|n)&(page-1)) || pa>=top ||
           n>top-pa || n>bytesNeeded-pos)return false;
        for(uint64_t at=0;at<n;at+=page)pages[(pos+at)/page]=pa+at;
        pos+=n;
    }
    return true;
}

// NativeAdrenoMemory coalesces physically consecutive pages. Compare every
// page, including spans crossing CPU-page boundaries. No 3-address heuristic.
template<class Span>
bool samePages(const uint64_t *pages,const Span *spans,size_t count,uint64_t bytesNeeded=inputBytes) {
    if(bytesNeeded!=inputBytes && bytesNeeded!=bgraBytes)return false;
    if (!pages || !spans || !count || count>bytesNeeded/4096) return false;
    uint64_t at=0;
    for (size_t i=0; i<count && at<bytesNeeded; ++i) {
        const auto &s=spans[i];
        if (s.offset!=at || !s.physical || !s.bytes || ((s.bytes|s.physical)&4095) ||
            s.physical>=(1ull<<36) || s.bytes>(1ull<<36)-s.physical) return false;
        uint64_t end=at+s.bytes;
        if (end>bytesNeeded) end=bytesNeeded;
        while(at<end) {
            if (pages[at/page]+at%page!=s.physical+(at-s.offset)) return false;
            const auto next=(at/page+1)*page;
            at=next<end?next:end;
        }
    }
    return at==bytesNeeded;
}

template<class Memory> struct Presenter {
    Memory ro,rw,back;
    rotate::Commands commands{};
    uint64_t pages[pageCount]{};
    uint64_t base=0,target=0,readHandle=0,writeHandle=0;
    uint32_t seq=0;
    bool armed=false, coherent=false;
    uint64_t backHandle=0;
    unsigned slot=0, linear=0;
    bool paired=false, pack565=false, input8=false;
    unsigned a2d=0; // 0 keeps the tiled compute program
    uint64_t scanTarget=0; // only after packed seed and both INTFs latched
    Memory &output() {return slot?back:rw;}
    uint64_t targetAt(unsigned n) const {return target+n*(page+outputBytes);}
    uint64_t pixelsAt(unsigned n) const {return targetAt(n)+page;}

    // MDSS CB4 has S1 off on #49028. Ask the pinned NativeAdreno allocator
    // for contiguous low memory. A low physical span is NOT proof of S2
    // translation or permission to program either VIG.
    bool allocateOutput(Memory &m,bool low,unsigned mask) {
        if(low && !m.allocate(outputBytes,32,true,outputBytes)) {
            const auto *s=m.spans();
            if(!s || m.spanCount()!=1 || s->offset || s->bytes!=outputBytes ||
               !s->physical || s->physical%page || s->physical>(1ULL<<32)-outputBytes)
                return false;
            linear|=mask;
        } else if(m.quarantined() || m.allocate(outputBytes,36,false,outputBytes)) return false;
        return m.bytes()==outputBytes && m.mapping() && !(uintptr_t(m.mapping())%page) &&
            !a690::arena::arenaByteRangesOverlap(ro.mapping(),commandBytes,m.mapping(),outputBytes);
    }
    static void initMarker(Memory &m) {
        auto *out=static_cast<uint32_t *>(m.mapping());
        for(unsigned n=0;n<page/4;++n)out[n]=screen::sentinel;
    }
    // Allocated once before publishing the device. Both buffers (and any
    // partially mapped resources on failure) live for the whole boot.
    template<class Vm> bool prepare(Vm &vm,uint64_t va,bool pair=false,bool preferLow=true) {
        if (base || !va || va%page || va>(1ull<<34)-(pair?pairExtent:extent)) return false;
        base=va; target=base+commandBytes+page;
        if (ro.allocate(commandBytes,36,false,commandBytes) ||
            ro.bytes()!=commandBytes || !ro.mapping() || uintptr_t(ro.mapping())%page ||
            !allocateOutput(rw,pair && preferLow,1))
            return false;
        auto *lut=static_cast<uint32_t *>(ro.mapping())+page/4;
        for (unsigned n=0;n<65536;++n) lut[n]=native_half::code(uint16_t(n),true);
        initMarker(rw);
        armed=!vm.map(&ro,0,base,ArmSmmu4KRead,0,2,&readHandle) && readHandle &&
            !vm.map(&rw,0,target,ArmSmmu4KRead|ArmSmmu4KWrite,0,2,&writeHandle) &&
            writeHandle && writeHandle!=readHandle;
        if (armed && pair && allocateOutput(back,preferLow,2)) {
            if(a690::arena::arenaByteRangesOverlap(rw.mapping(),outputBytes,back.mapping(),outputBytes))
                return armed=false;
            if(linear==3) {
                const auto a=rw.spans()[0].physical,b=back.spans()[0].physical;
                if(a<b+outputBytes && b<a+outputBytes)return armed=false;
            }
            initMarker(back);
            paired=!vm.map(&back,0,targetAt(1),ArmSmmu4KRead|ArmSmmu4KWrite,0,2,&backHandle)
                && backHandle && backHandle!=readHandle && backHandle!=writeHandle;
            if(!paired)return armed=false;
        }
        return armed;
    }
    // Under the same dispatch gate as the renderer. No waiting behind a
    // producer. If a command might be live, retain all of its resources.
    template<class Vm,class Ring>
    unsigned issue(Vm &vm,Ring &ring,uint32_t fence,uint64_t va,uint64_t handle) {
        return issueWith(vm,ring,fence,va,handle,[&] {
            if(a2d) {
                if(input8 || !pack565 || base!=blit::ib)return 0u;
                const unsigned words=blit::encode(commands.ib,256,va,
                    scanTarget?scanTarget:pixelsAt(slot),targetAt(slot),fence+1,slot,a2d,scanTarget!=0);
                if(words!=67 || commands.ib[words-1]!=fence+1)return 0u;
                __builtin_memcpy(ro.mapping(),commands.ib,words*4);
                return words;
            }
            const rotate::Job job{!input8,1,input8?bgraPitch:pitch,pack565?height*2:height*4,va,scanTarget?scanTarget:pixelsAt(slot),base+page,
                base+offsetof(rotate::Commands,code),base+offsetof(rotate::Commands,table),targetAt(slot)};
            const auto words=rotate::encode(job,commands,fence+1,pack565);
            if(words!=130)return 0u;
            __builtin_memcpy(ro.mapping(),&commands,sizeof(commands));
            return unsigned(words);
        });
    }
    template<class Vm,class Ring,class Encode>
    unsigned issueWith(Vm &vm,Ring &ring,uint32_t fence,uint64_t va,uint64_t handle,Encode encode) {
        if(pack565 && (!paired || coherent || slot>1))return 1;
        if(!pack565 && scanTarget)return 1;
        if (!armed || !fence || fence==UINT32_MAX || !handle || va<0x20000000 ||
            va>0x60000000-(input8?bgraBytes:inputBytes) || va%4096 || ring.lastSubmitted()!=fence) return 1;
        uint32_t seen=0;
        if (ring.wait(fence,nullptr,0,&seen)!=NativeAdrenoRingFenceComplete ||
            seen!=fence || ring.outstanding()) return 1;
        armed=false;
        const unsigned words=encode();
        if (!words || words>256) return 2;
        if (ro.publishForDevice(0,page,false) || vm.holdJob(handle)) return 3;
        const uint32_t ib[]={compute::kCanaryRingHeader,uint32_t(base),uint32_t(base>>32),words};
        if (ring.submitFramed(ib,4,&seq) || seq!=fence+1) return 4;
        return 0;
    }
    template<class Vm,class Ring,class Clock>
    unsigned transform(Vm &vm,Ring &ring,Clock &clock,uint32_t fence,uint64_t va,uint64_t handle) {
        if (unsigned rc=issue(vm,ring,fence,va,handle)) return rc;
        uint32_t seen=0;
        if (ring.wait(seq,&clock,25000,&seen)!=NativeAdrenoRingFenceComplete ||
            seen!=seq || ring.completedFence()!=seq || ring.poisoned()) return 5;
        if (vm.retireJobAfterCompletion(handle)) return 6;
        return 0;
    }
    const uint32_t *acquire(bool parallel) {
        if (armed || !seq) return nullptr;
        auto &destination=output();
        // Identical invalidate, including completion and guard. Split only
        // owned pages, never the source descriptor, target or GOP copy.
        constexpr size_t chunk=32u*page;
        static_assert(outputBytes%page==0);
        unsigned failed=0;
        auto invalidate=[&](unsigned i) {
            const size_t at=i*chunk, left=outputBytes-at;
            if (destination.acquireDeviceWrites(at,left<chunk?left:chunk))
                __atomic_store_n(&failed,1u,__ATOMIC_RELEASE);
        };
        if(scanTarget) {
            // Only the private marker was written here. The two scanout
            // pages are entirely WC, not the cacheable scratch allocation.
            if(!pack565 || coherent || destination.acquireDeviceWrites(0,page)) return nullptr;
        } else if (coherent) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
        } else if (parallel && gaokunParallel(GkAcquire,(outputBytes+chunk-1)/chunk,invalidate)) {
            if (__atomic_load_n(&failed,__ATOMIC_ACQUIRE)) return nullptr;
        } else if (destination.acquireDeviceWrites(0,outputBytes)) return nullptr;
        const auto *out=static_cast<const uint32_t *>(destination.mapping());
        if (out[0]!=seq) return nullptr;
        for (unsigned n=1;n<page/4;++n) if (out[n]!=screen::sentinel) return nullptr;
        return out+page/4;
    }
};

// Check every pixel on the first real swap. Subsequent frames check the
// corners and a changing grid. This code never emits or persists pixel data.
template<class Visit>
bool grid(unsigned accepted,Visit visit) {
    for (unsigned i=0;i<68;++i) {
        const unsigned x=i<4?(i&1)*(width-1):(i%8)*(width/8)+accepted%(width/8);
        const unsigned y=i<4?(i>>1)*(height-1):((i-4)/8)*(height/8)+(accepted*37u)%(height/8);
        if (!visit(i,x,y)) return false;
    }
    return true;
}
template<class Reference>
bool matches(const uint32_t *out,uint32_t accepted,Reference reference) {
    if (!out) return false;
    if (!accepted) {
        for (unsigned x=0;x<width;++x)
            for (unsigned y=0;y<height;++y)
                if (out[x*height+height-1-y]!=reference(x,y)) return false;
        return true;
    }
    return grid(accepted,[&](unsigned,unsigned x,unsigned y) {
        return out[x*height+height-1-y]==reference(x,y);
    });
}
} // namespace gaokun::nm::live
