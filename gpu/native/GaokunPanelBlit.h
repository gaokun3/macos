// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board-owned A690 A2D stream only. Mesa 85fda3b tu_clear_blit.cc
// r2d_{setup_common,src_buffer,dst_buffer,run}, NativeMetal f99ddcd
// swapped destination rectangle. All words checked against A6XX packers.
#pragma once
namespace gaokun::nm::blit {
using namespace gaokun::a690;
constexpr uint64_t page=16384,sourceBytes=2560*1600*8;
constexpr uint64_t ib=0x80000000ULL+page;
constexpr uint64_t first=ib+18*page;
constexpr uint64_t plane=1600*2560*2;
constexpr uint64_t marker(unsigned slot){return first+slot*(2*plane+2*page);}
constexpr uint64_t scan(unsigned slot){return 0x90000000ULL+slot*(plane+page);}

inline unsigned encode(uint32_t *out,unsigned cap,uint64_t src,uint64_t dst,
                       uint64_t stamp,uint32_t seq,unsigned slot,unsigned rot,bool live) {
    if(!out || cap<67 || slot>1 || (rot!=1 && rot!=3) || stamp!=marker(slot) || !seq ||
       dst!=(live?scan(slot):stamp+page) || src<0x20000000 ||
       src>0x60000000-sourceBytes || (src&4095))return 0;
    Pm4Builder b(kChipIdA690,out,cap);
    DrawStateGroup off{};
    off.disableAllGroups=true;
    // Producer fence already observed. No GMEM, UBWC, scratch relocations,
    // non-context clock/config writes or A7xx-only TPL1_A2D_BLT_CNTL.
    b.waitForIdle();
    b.setDrawStateGroup(off);
    b.cacheInvalidate();
    b.waitForIdle();
    b.setMarker(12);
    b.writeReg(0x8c01,0);
    b.writeReg(0x8c00,0x00f00e00|rot);
    b.writeReg(0x8400,0x00f00e00|rot);
    b.writeReg(0xacc0,0xf071);
    b.writeReg(0xb4c0,0x500062);
    b.writeReg(0xb4c1,0x03200a00);
    b.writeReg64(0xb4c2,src);
    b.writeReg(0xb4c4,0x28000);
    b.writeReg(0x8c17,0x40e);
    b.writeReg64(0x8c18,dst);
    b.writeReg(0x8c1a,0x32);
    b.writeReg(0x8405,0);
    b.writeReg(0x8406,0x09ff063f);
    b.writeReg(0x8401,0);
    b.writeReg(0x8402,0x9ff00);
    b.writeReg(0x8403,0);
    b.writeReg(0x8404,0x63f00);
    b.writeReg(0x840a,0);
    b.writeReg(0x840b,0x09ff063f);
    b.waitForIdle();
    b.emitRaw(pm4Type7Header(0x2c,1));
    b.emitRaw(3);
    b.eventWriteWithValue(kEventPcCcuFlushColorTs,stamp,0u);
    b.waitForIdle();
    b.eventWrite(kEventPcCcuInvalidateColor);
    b.waitForIdle();
    b.emitCacheFlushFence(stamp,seq);
    return b.error()==TargetError::Ok?unsigned(b.dwords()):0;
}

// Hardware A2D FP16 (RGhA) -> portrait 1600x2560 32-bit XBGR8888 UBWC 4.0 compressed (A2D rotates 90 deg; DPU scans 1:1 with zero rotation/QSEED4).
inline unsigned encodeUbwc4(uint32_t *out,unsigned cap,uint64_t src,uint64_t flagVa,
                            uint64_t stamp,uint32_t seq,unsigned slot) {
    if(!out || cap<74 || slot>1 || stamp!=marker(slot) || !seq ||
       (flagVa!=0x90000000ULL && flagVa!=0x91000000ULL) ||
       src<0x20000000 || src>0x60000000-sourceBytes || (src&4095))return 0;
    const uint64_t pixelVa = flagVa + 0x14000ULL;
    Pm4Builder b(kChipIdA690,out,cap);
    DrawStateGroup off{};
    off.disableAllGroups=true;
    b.waitForIdle();
    b.setDrawStateGroup(off);
    b.cacheInvalidate();
    b.waitForIdle();
    b.setMarker(12);
    b.writeReg(0x8c01,0);
    b.writeReg(0x8c00,0x00f03001); // RB_2D_BLIT_CNTL: mask=0xf, FMT6_8_8_8_8_UNORM (0x30), rot=1 (90 deg CW)
    b.writeReg(0x8400,0x00f03001); // GRAS_2D_BLIT_CNTL
    b.writeReg(0xacc0,0xf181);     // SP_A2D_OUTPUT_INFO: MASK=0xf | FMT6_8_8_8_8_UNORM(0x30<<3) | HALF_PRECISION
    b.writeReg(0xb4c0,0x500062);   // TPL1_A2D_SRC_TEXTURE_INFO: RGhA FP16 linear
    b.writeReg(0xb4c1,0x03200a00); // 2560x1600
    b.writeReg64(0xb4c2,src);
    b.writeReg(0xb4c4,0x28000);    // src pitch = 20480
    b.writeReg(0x8c17,0x1330);     // RB_A2D_DEST_BUFFER_INFO: FMT6_8_8_8_8_UNORM(0x30) | TILE6_3(0x300) | WZYX(0) | FLAGS(0x1000)
    b.writeReg64(0x8c18,pixelVa);  // pixel base (+0x14000)
    b.writeReg(0x8c1a,0x64);       // pixel pitch = 6400 >> 6 = 0x64
    b.writeReg64(0x8c20,flagVa);   // RB_A2D_DEST_FLAG_BUFFER_BASE
    b.writeReg(0x8c22,0x2);        // RB_A2D_DEST_FLAG_BUFFER_PITCH = 128 >> 6 = 2
    b.writeReg(0x8405,0);
    b.writeReg(0x8406,0x09ff063f); // portrait BR (1599, 2559)
    b.writeReg(0x8401,0);
    b.writeReg(0x8402,0x9ff00);
    b.writeReg(0x8403,0);
    b.writeReg(0x8404,0x63f00);
    b.writeReg(0x840a,0);
    b.writeReg(0x840b,0x09ff063f);
    b.waitForIdle();
    b.emitRaw(pm4Type7Header(0x2c,1));
    b.emitRaw(3);
    b.eventWriteWithValue(kEventPcCcuFlushColorTs,stamp,0u);
    b.waitForIdle();
    b.eventWrite(kEventPcCcuInvalidateColor);
    b.waitForIdle();
    b.emitCacheFlushFence(stamp,seq);
    return b.error()==TargetError::Ok?unsigned(b.dwords()):0;
}

// An exact conversion (no component tolerances) must explain the entire
// private image and every later grid. The blitter may quantize from FP16
// directly, or use its UNORM8 intermediate. No FP/SIMD in the kernel.
constexpr unsigned component(uint16_t value,unsigned max) {
    if((value&0x8000u) || value>0x7c00u)return 0;
    if(value>=0x3c00u)return max;
    const unsigned shift=25-(value>>10);
    return ((1024+(value&1023))*max+(1u<<(shift-1)))>>shift;
}
constexpr uint16_t direct(uint64_t v) {
    return uint16_t((component(uint16_t(v),31)<<11) |
        (component(uint16_t(v>>16),63)<<5) | component(uint16_t(v>>32),31));
}
constexpr uint16_t nearest(uint32_t rgb) {
    return uint16_t(((((rgb>>16)&255)*31+127)/255<<11) |
                    ((((rgb>>8)&255)*63+127)/255<<5) | ((rgb&255)*31+127)/255);
}
constexpr unsigned match(uint16_t actual,uint16_t truncated,uint16_t rounded,uint16_t half) {
    return (actual==truncated?1u:0u) | (actual==rounded?2u:0u) | (actual==half?4u:0u);
}
struct Proof {
    unsigned forward=7,reverse=7,wrong=0,backWrong=0,swapped=0;
    void add(uint16_t front,uint16_t back,uint16_t trunc,uint16_t rounded,uint16_t half) {
        const auto a=match(front,trunc,rounded,half);
        const auto b=match(back,trunc,rounded,half);
        forward&=a;
        reverse&=b;
        wrong+=!a;
        backWrong+=!b;
        const auto v=uint16_t((front>>11)|(front&0x7e0)|(front<<11));
        swapped+=!match(v,trunc,rounded,half);
    }
};
} // namespace gaokun::nm::blit
