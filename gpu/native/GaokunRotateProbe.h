// SPDX-License-Identifier: BSD-2-Clause-Patent
// A single compiler-generated scanout conversion before desktop publication.
// Same A6xx command builder as NativePair. No live framebuffer or user input.
#pragma once
#include "GaokunNativeMetal.h"
#include "../display/GaokunRotateCommands.h"

namespace gaokun::nm {
namespace screen {
using rotate::width;
using rotate::height;
using rotate::page;
using rotate::lutBytes;
constexpr uint32_t srcPitch=width*8+128, dstPitch=height*4+128;
constexpr uint32_t srcOffset=page+lutBytes;
constexpr uint32_t roSize=(srcOffset+srcPitch*height+page-1)&~(page-1);
constexpr uint32_t rwSize=page+dstPitch*width;
constexpr uint32_t sentinel=0x5a5a5a5a, marker=0xA690F23D;
constexpr uint64_t extent=roSize+page+rwSize;
static_assert(!(rwSize%page) && extent<64u*1024*1024 && width<4096 && height<4096);

// All 4,096,000 source coordinates are distinct. The 8-bit reference is
// independent of both the shader and the LUT lookup used by the GPU.
inline uint32_t color(uint32_t x,uint32_t y) {
    return 0xff000000u | ((x&255)<<16) | ((y&255)<<8) | (x>>8) | ((y>>8)<<4);
}
inline uint16_t halfBits(unsigned code) {
    return code ? native_half::kEncoded[code-1] : 0;
}
inline void populate(uint32_t *src, uint32_t *lut, uint32_t *out) {
    for (unsigned i=0;i<65536;++i) lut[i]=native_half::code(uint16_t(i),true);
    for (unsigned y=0;y<height;++y) {
        auto *row=src+y*(srcPitch/4);
        for (unsigned x=0;x<width;++x) {
            const auto c=color(x,y);
            row[2*x]=halfBits((c>>16)&255) | (uint32_t(halfBits((c>>8)&255))<<16);
            row[2*x+1]=halfBits(c&255); // zero source alpha, scanout must be opaque
        }
        for (unsigned n=width*2;n<srcPitch/4;++n) row[n]=sentinel;
    }
    for (unsigned n=0;n<rwSize/4;++n) out[n]=sentinel;
    out[0]=0;
}

struct Result {
    uint32_t pixels=0, bad=0, guard=0, fence=0;
    void inspect(const uint32_t *out) {
        fence=out[0];
        for (unsigned n=1;n<page/4;++n) guard+=out[n]!=sentinel;
        for (unsigned y=0;y<width;++y) {
            auto *row=out+page/4+y*(dstPitch/4);
            for (unsigned x=0;x<height;++x) {
                bad+=row[x]!=color(y,height-1-x);
                ++pixels;
            }
            for (unsigned n=height;n<dstPitch/4;++n) guard+=row[n]!=sentinel;
        }
    }
    bool good() const { return fence==marker && pixels==width*height && !bad && !guard; }
};

struct Frame {
    static constexpr uint32_t inputBytes=roSize, outputBytes=rwSize;
    rotate::Commands commands{};
    Result result{};
    uint32_t prepare(uint32_t *input,uint32_t *output,uint64_t base,uint64_t target) {
        const rotate::Job job{true,1,srcPitch,dstPitch,base+srcOffset,target+page,base+page,
            base+offsetof(rotate::Commands,code),base+offsetof(rotate::Commands,table),target};
        const auto words=rotate::encode(job,commands,marker);
        if (words!=130) return 0;
        __builtin_memcpy(input,&commands,sizeof(commands));
        populate(input+srcOffset/4,input+page/4,output);
        return words;
    }
};
} // namespace screen

// Owner outlives all failures. Never unmap uncertain DMA, read from a timed-out
// submission, or resubmit. Only a fully retired job can hand the ring back.
template<class Memory,class Work=screen::Frame> struct RotateProbe : Work {
    Memory ro, rw;
    uint64_t readHandle=0, writeHandle=0, elapsedUs=0;
    uint32_t seq=0, seen=0, words=0;
    bool started=false, retired=false;

    template<class Port> int execute(Port &port, uint64_t base, uint32_t trial) {
        constexpr auto page=screen::page, roSize=Work::inputBytes, rwSize=Work::outputBytes;
        constexpr uint64_t extent=uint64_t(roSize)+page+rwSize;
        static_assert(!(roSize%page) && !(rwSize%page) && extent<64ULL*1024*1024);
        auto &q=port.ring;
        if (started || !trial || trial==UINT32_MAX || !base || base%page ||
            base>(1ull<<34)-extent || !port.clock.now_us ||
            !port.ready() || q.completedFence()!=trial) return -1;
        started=true;
        if (ro.allocate(roSize,36,false,roSize) || rw.allocate(rwSize,36,false,rwSize) ||
            ro.bytes()!=roSize || rw.bytes()!=rwSize || !ro.mapping() || !rw.mapping() ||
            (uintptr_t(ro.mapping())|uintptr_t(rw.mapping()))%page ||
            a690::arena::arenaByteRangesOverlap(ro.mapping(),roSize,rw.mapping(),rwSize))
            return -2;
        auto *input=static_cast<uint32_t *>(ro.mapping());
        auto *output=static_cast<uint32_t *>(rw.mapping());
        const auto target=base+roSize+page; // one unmapped CPU page between mappings
        words=this->prepare(input,output,base,target);
        if (!words || words>256) return -3;
        // NativeAdrenoVm::map publishes each complete buffer after initialization.
        // No CPU writes are made after the corresponding cache maintenance.
        if (!port.ready() || port.vm.map(&ro,0,base,ArmSmmu4KRead,0,2,&readHandle) ||
            !readHandle || !port.ready() ||
            port.vm.map(&rw,0,target,ArmSmmu4KRead|ArmSmmu4KWrite,0,2,&writeHandle) ||
            !writeHandle || writeHandle==readHandle) return -4;
        const uint32_t ib[compute::kCanaryRingDwords]={
            compute::kCanaryRingHeader,uint32_t(base),uint32_t(base>>32),words};
        if (!port.ready() || q.completedFence()!=trial) return -5;
        const auto begin=port.monotonicUs();
        if (q.submitFramed(ib,compute::kCanaryRingDwords,&seq) || seq!=trial+1) return -6;
        auto rc=q.wait(seq,&port.clock,200000,&seen);
        const auto end=port.monotonicUs();
        if (end>=begin) elapsedUs=end-begin;
        if (rc==NativeAdrenoRingFenceTimeout) return -7;
        if (rc!=NativeAdrenoRingFenceComplete || seen!=seq || q.completedFence()!=seq ||
            !port.ready()) return -8;
        if (end<begin || !port.ready() || rw.acquireDeviceWrites(0,rwSize) || !port.ready()) return -9;
        this->result.inspect(output);
        if (!port.ready() || port.vm.unmap(writeHandle) || !port.ready() ||
            port.vm.unmap(readHandle) || !port.ready()) return -10;
        if (rw.release() || ro.release()) return -11;
        retired=true;
        return this->result.good() ? 0 : -12;
    }
};
} // namespace gaokun::nm
