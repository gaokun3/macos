// SPDX-License-Identifier: BSD-2-Clause-Patent
// A single live image, no new DMA mapping. GPU and display addresses name the
// same retired 500-page GOP half in their respective, unrelated address spaces.
#pragma once
#include "../display/GaokunUbwc4Commands.h"
#include "../../board/gaokun3/display/GaokunDpuUbwcRot.h"

namespace gaokun::ubwc_trial {
using dpu_ubwc_rot::trialPad;
using dpu_ubwc_rot::trialLayout;
constexpr unsigned pitch=2560*8, crop=32, poison=0x5a93bc17U;
constexpr unsigned rows=trialLayout.height;
constexpr unsigned guardWords=trialPad/4;
constexpr unsigned endWord=(trialPad+trialLayout.totalBytes4K)/4;
static_assert(crop+rows*2+crop==1600 && endWord+guardWords<=packed::bytes/4);
static_assert(trialLayout.flagBytes==192*rows/4 && trialLayout.pixelBytes==10240*rows);

// Uniformly spaced source rows [32, 1566]. Do not change the desktop mode,
// touch transform, panel clock or allocator for this diagnostic.
inline unsigned encode(unsigned slot,uint64_t target,uint64_t src,uint64_t base,uint64_t marker,
                       uint32_t serial,const ubwc4_pack::Program &program,ubwc4_pack::Commands &cmd) {
    if(slot>1 || target!=packed::gpu(slot) || src<0x20000000 || (src&4095) ||
       src>0x60000000-pitch*1600 || !base || !marker || ((base|marker)&16383))return 0;
    using C=ubwc4_pack::Commands;
    const ubwc4_pack::Job j{true,2560,rows,2*pitch,15,src+crop*pitch,target+trialPad,
                            base+offsetof(C,code),base+offsetof(C,table),marker};
    return ubwc4_pack::encode(j,program,cmd,serial);
}
inline void prepare(volatile uint32_t *dst) {
    for(unsigned i=0;i<guardWords;i++) {dst[i]=poison; dst[endWord+i]=poison;}
    // Fill only flags. The active 160 of 192 bytes per row must be replaced
    // by the GPU, with a known-safe uncompressed value in the right padding.
    for(unsigned i=0;i<trialLayout.flagBytes/4;++i)
        dst[guardWords+i]=i%48<40 ? 0U : ubwc4::kUncompressedFlagU32;
}
constexpr unsigned samples=72;
constexpr unsigned sampleX(unsigned i) {return (i%8)*2559/7;}
constexpr unsigned sampleY(unsigned i) {
    constexpr unsigned ys[]={0,1,191,382,383,384,385,576,767};
    return ys[i/8];
}
constexpr unsigned pixelWord(unsigned i) {
    return (trialPad+trialLayout.pixelOffset+ubwc4::pixelByteOffsetRgb32(
            sampleX(i),sampleY(i),trialLayout,ubwc4::kSc8280xpUefiBootConfig))/4;
}
inline unsigned verify(const volatile uint32_t *dst,const uint32_t (&expected)[samples]) {
    for(unsigned i=0;i<guardWords;i++)if(dst[i]!=poison || dst[endWord+i]!=poison)return 21;
    for(unsigned i=0;i<trialLayout.flagBytes/4;++i)
        if(dst[guardWords+i]!=ubwc4::kUncompressedFlagU32)return 22;
    for(unsigned i=0;i<samples;++i) {
        const auto off=pixelWord(i);
        if(off>=endWord || ((dst[off]^expected[i])&0xffffffU))return 23; // XBGR
    }
    return 0;
}

struct Result {
    unsigned rc=0,entered=0,restored=0,left=0,right=0,e0=0,e1=0;
    bool unsafe=false;
    dpu_ubwc_rot::LatchTrace trace{};
    unsigned blend[2]{4,4};
    void format(char *out) const {
        const auto n=snprintf(out,96,"DUBT rc=%u on=%u fc=%u/%u ue=%x/%x rs=%u pin=%u q=%u%u",
                 rc,entered,left,right,e0,e1,restored,unsigned(unsafe),blend[0],blend[1]);
        using dpu_ubwc_rot::Error;
        if((rc==unsigned(Error::LatchTimeout) || rc==unsigned(Error::Readback) ||
            rc==unsigned(Error::UbwcDecodeErr)) && n>0 && n<96)
            snprintf(out+n,96-n," w=%x l=%x r=%x x=%x",
                     trace.wait,trace.mask[0],trace.mask[1],trace.firstXor);
    }
};

// Caller holds the presenter lease across the entire transaction, but no
// GPU lock. A failed latch must not give the page back to the CPU or GPU.
template<class Mdss,class Bus>
Result show(Mdss &mdss,Bus &bus,unsigned slot) {
    using namespace dpu_ubwc_rot;
    Result r{};
    Scanout<Mdss,Bus,true> scan(mdss,bus);
    const auto surface=trialSurface(slot);
    if(slot>1 || !scan.template preflight<false>(15,false)) {
        r.rc=slot>1 ? 24 : unsigned(scan.lastError());
        return r;
    }
    if(scan.enter(&surface,1)) {
        r.entered=1;
        const auto a=scan.leftFrame,b=scan.rightFrame;
        if(scan.observeFrame()) {
            r.left=scan.leftFrame-a;
            r.right=scan.rightFrame-b;
        }
        if(!scan.restore() && (scan.active() || scan.held()))scan.restore();
    }
    r.rc=unsigned(scan.lastError());
    r.trace=scan.failedLatch;
    r.blend[0]=scan.blend[0];
    r.blend[1]=scan.blend[1];
    r.e0=scan.lastVig0Err;
    r.e1=scan.lastVig1Err;
    r.restored=scan.restores;
    r.unsafe=scan.active() || scan.held() || (r.entered && !r.restored);
    if(!r.rc && (!r.entered || !r.left || r.left!=r.right || r.left>4 || r.unsafe ||
       r.blend[0]!=r.blend[1] || (r.blend[0]!=0 && r.blend[0]!=3)))r.rc=25;
    return r;
}
} // namespace gaokun::ubwc_trial
