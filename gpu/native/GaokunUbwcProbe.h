// SPDX-License-Identifier: BSD-2-Clause-Patent
// One NM14 submission to private CB0 pages. No MDSS address is derived from
// an Adreno VA, a physical allocation, or a gap in the firmware memory map.
#pragma once
#include "GaokunRotateProbe.h"
#include "../display/GaokunUbwc4Commands.h"
#if GK3_NM_KERNEL
#include "nm14/GaokunUbwc4IR3.inc"
#else
#include "GaokunUbwc4IR3.inc"
#endif

namespace gaokun::nm::tile {
using screen::page;
using screen::width;
using screen::height;
constexpr auto layout=ubwc4::kGaokunLandscapeLayout;
constexpr auto cfg=ubwc4::kSc8280xpUefiBootConfig;
constexpr unsigned pitch=width*8, flagWords=layout.flagPitch/4, activeWords=width/64;
static_assert(layout.valid && width==layout.width && height==layout.height &&
              layout.flagBytes==0x13000 && layout.totalBytes16K==1005*page &&
              cfg.highestBankBit==15 && flagWords==48 && activeWords==40);

struct Result {
    uint32_t pixels=0,bad=0,flags=0,guard=0,fence=0;
    void inspect(const uint32_t *rw) {
        fence=rw[0];
        for(unsigned i=1;i<page/4;i++) guard+=rw[i]!=screen::sentinel;
        const auto *bo=rw+page/4;
        for(unsigned i=0;i<layout.flagBytes/4;i++) {
            const bool active=i/flagWords<height/4 && i%flagWords<activeWords;
            if(active) flags+=bo[i]!=ubwc4::kUncompressedFlagU32;
            else guard+=bo[i]!=screen::sentinel;
        }
        for(unsigned i=layout.totalBytes4K/4;i<layout.totalBytes16K/4;i++)
            guard+=bo[i]!=screen::sentinel;
        for(unsigned y=0;y<height;y+=4) for(unsigned x=0;x<width;x+=16) {
            const auto off=ubwc4::pixelByteOffsetRgb32(x,y,layout,cfg);
            if(off>layout.pixelBytes-256 || off%256) { ++guard; continue; }
            const auto *block=bo+(layout.pixelOffset+off)/4;
            for(unsigned ly=0;ly<4;ly++) for(unsigned lx=0;lx<16;lx++) {
                const auto expect=ubwc4::bgraToUbwcAbgr(screen::color(x+lx,y+ly));
                bad+=block[ubwc4::pixelIndexInBlock16x4(lx,ly)]!=expect;
                ++pixels;
            }
        }
    }
    bool good() const {return fence==screen::marker && pixels==width*height && !bad && !flags && !guard;}
};

struct Frame {
    static constexpr uint32_t inputBytes=page+pitch*height, outputBytes=page+layout.totalBytes16K;
    ubwc4_pack::Commands commands{};
    Result result{};
    uint32_t prepare(uint32_t *ro,uint32_t *rw,uint64_t base,uint64_t target) {
        using C=ubwc4_pack::Commands;
        const ubwc4_pack::Job j{true,width,height,pitch,cfg.highestBankBit,base+page,
            target+page,base+offsetof(C,code),base+offsetof(C,table),target};
        const auto n=ubwc4_pack::encode(j,ubwc4HalfProgram,commands,screen::marker);
        if(!n)return 0;
        __builtin_memcpy(ro,&commands,sizeof(commands));
        auto *pixel=ro+page/4;
        for(unsigned y=0;y<height;y++) for(unsigned x=0;x<width;x++) {
            const auto c=screen::color(x,y);
            *pixel++=screen::halfBits((c>>16)&255) | (uint32_t(screen::halfBits((c>>8)&255))<<16);
            *pixel++=screen::halfBits(c&255) | 0x3c000000u;
        }
        // Start *every* output word poisoned, including active metadata.
        // Padding must stay untouched. This buffer can never be scanned out.
        __builtin_memset(rw,0x5a,outputBytes);
        rw[0]=0;
        return n;
    }
};
} // namespace gaokun::nm::tile
