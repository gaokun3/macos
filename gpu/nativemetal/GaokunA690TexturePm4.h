// SPDX-License-Identifier: BSD-2-Clause-Patent
// NM5a: host-only A690/A6xx descriptor encoders, calibrated against pinned Mesa
// fdl6_view_init<A6XX> and the A6xx Tu sampler field emission. No OS/libc++ dependency.
#ifndef GAOKUN_A690_TEXTURE_PM4_H
#define GAOKUN_A690_TEXTURE_PM4_H
#include <stdint.h>
#include <stddef.h>
#include "../native/GaokunA690Pm4.h"
namespace gaokun::a690::metal {
using gaokun::a690::TargetError;
inline constexpr uint32_t kTextureDescriptorDwords=16U,kSamplerDescriptorDwords=4U;
// Explicit NM5 sampler policy, calibrated to pinned Tu TEX_SAMP field emission:
// transparent-black border enum 0 (Anv default, not universal VkSampler default),
// CLAMP_TO_EDGE for U/V/W, no mip selection/aniso/LOD bias/compare, minLod=0
// and maxLod=4095/256. Filter controls both magnification and minification.
enum class GraphicsTexFilter:uint32_t{Nearest=0U,Linear=1U};
// NM11 explicit pixel format. Numeric values are the native Metal format tags
// carried by the upstream NMCB wire; the legacy Rgba8Unorm value is the default
// for every pre-NM11 descriptor so existing RGBA8 encodings stay bit-identical.
enum class PixelFormat:uint16_t{Rgba8Unorm=70U,Bgra8Unorm=80U};
inline bool isSupportedPixelFormat(PixelFormat f){return f==PixelFormat::Rgba8Unorm||f==PixelFormat::Bgra8Unorm;}
inline const char *pixelFormatName(PixelFormat f){return f==PixelFormat::Rgba8Unorm?"Rgba8Unorm":(f==PixelFormat::Bgra8Unorm?"Bgra8Unorm":"UnsupportedPixelFormat");}
// TEX_CONST_0: FMT6_8_8_8_8_UNORM(0x30)<<22, TILE6_LINEAR, XYZW swizzle
// 0x6880; RGBA8 has WXYZ swap=0 and WXYZ=(0x0c006880). BGRA8 has Mesa
// fd6_texture_swap=WXYZ(enum 1) in bits31:30 and the same XYZW reg swizzle
// (0x4c006880). See NM11 pinned fdl6_view_init differential.
inline constexpr uint32_t kTextureConst0Rgba8=0x0c006880U,kTextureConst0Bgra8=0x4c006880U;
inline uint32_t texture2DLinearConst0Word(PixelFormat f){return f==PixelFormat::Bgra8Unorm?kTextureConst0Bgra8:kTextureConst0Rgba8;}
struct Texture2DLinearRgba8Descriptor{
 uint64_t iova=0ULL; uint32_t width=0U,height=0U,pitchBytes=0U; PixelFormat format=PixelFormat::Rgba8Unorm;
};
inline TargetError validateTexture2DLinearRgba8(const Texture2DLinearRgba8Descriptor&t){
 if(!isSupportedPixelFormat(t.format))return TargetError::InvalidArgument;
 if(t.iova==0ULL||t.width==0U||t.height==0U||t.pitchBytes==0U)return TargetError::InvalidArgument;
 if((t.iova&63ULL)!=0ULL)return TargetError::BadAlignment;
 if(t.iova>0x1ffffffffffc0ULL)return TargetError::RangeOverflow;
 if((t.pitchBytes&255U)!=0U)return TargetError::BadAlignment;
 if(t.width>32767U||t.height>16383U||t.pitchBytes>0x3fff00U)return TargetError::RangeOverflow;
 if(t.pitchBytes<t.width*4U)return TargetError::InvalidArgument;
 const uint64_t rows=(static_cast<uint64_t>(t.height)+3ULL)&~3ULL;
 if(((static_cast<uint64_t>(t.pitchBytes)*rows+4095ULL)>>12U)>0x7fffffULL)return TargetError::RangeOverflow;
 return TargetError::Ok;
}
inline void encodeValidatedTexture2DLinearRgba8(uint32_t out[16],const Texture2DLinearRgba8Descriptor&t){
 for(uint32_t i=0;i<16U;i++)out[i]=0U;
 // FDL6 RGBA8/BGRA8 UNORM: TILE6_LINEAR=0, FMT6_8_8_8_8_UNORM=48,
 // XYZW reg swizzle; Rgba8 swap=0, Bgra8 swap=WXYZ(1), no MSAA/UBWC,
 // one mip; base is already 64B aligned. Only word0 changes by format.
 out[0]=texture2DLinearConst0Word(t.format);
 out[1]=t.width|(t.height<<15);
 // FDL explicit linear layout normalizes pitchalign to 6 => field 0;
 // pitch bytes directly in bits[28:7]; type 2D=1 at bits[31:29].
 out[2]=0x20000000U|(t.pitchBytes<<7);
 // Linear single-layer FDL default height4 pad then align(layer,4096),
 // encoded as ARRAY_PITCH in 4 KiB units; depth=1 in word5 bits[30:17].
 const uint64_t rows=(static_cast<uint64_t>(t.height)+3ULL)&~3ULL;
 const uint64_t raw=static_cast<uint64_t>(t.pitchBytes)*rows;
 out[3]=static_cast<uint32_t>((raw+4095ULL)>>12U);
 out[4]=static_cast<uint32_t>(t.iova);
 out[5]=static_cast<uint32_t>(t.iova>>32U)|0x00020000U;
 // words6..15: min_lod_clamp=0, no UBWC flag/base/pitch, no filter.
}
inline TargetError encodeA690Texture2DLinearRgba8(uint32_t out[16],const Texture2DLinearRgba8Descriptor&t){
 if(out==nullptr)return TargetError::InvalidArgument; const TargetError e=validateTexture2DLinearRgba8(t); if(e!=TargetError::Ok)return e;
 uint32_t tmp[16]; encodeValidatedTexture2DLinearRgba8(tmp,t); for(uint32_t i=0;i<16U;i++)out[i]=tmp[i]; return TargetError::Ok;
}
inline TargetError verifyA690Texture2DLinearRgba8Descriptor(const uint32_t desc[16],size_t dwords,const Texture2DLinearRgba8Descriptor&t){
 if(desc==nullptr||dwords!=16U)return TargetError::InvalidPayload; const TargetError e=validateTexture2DLinearRgba8(t); if(e!=TargetError::Ok)return e;
 uint32_t exp[16]; encodeValidatedTexture2DLinearRgba8(exp,t); for(uint32_t i=0;i<16U;i++)if(desc[i]!=exp[i])return TargetError::InvalidPayload; return TargetError::Ok;
}
struct Sampler2DDescriptor{GraphicsTexFilter filter=GraphicsTexFilter::Nearest;};
inline TargetError encodeA690Sampler2D(uint32_t out[4],const Sampler2DDescriptor&s){
 if(out==nullptr)return TargetError::InvalidArgument; if(s.filter!=GraphicsTexFilter::Nearest&&s.filter!=GraphicsTexFilter::Linear)return TargetError::InvalidArgument;
 const uint32_t f=static_cast<uint32_t>(s.filter);
 // TEX_SAMP_0: miplinear=0, TMAG=TMIN=f, wrap S/T/R=CLAMP_TO_EDGE(1),
 // aniso=0, signed LOD bias=0. TEX_SAMP_1: minLod=0, maxLod=4095/256.
 out[0]=0x920U|(f<<1)|(f<<3); out[1]=0x000fff00U; out[2]=0U; out[3]=0U; return TargetError::Ok;
}
inline TargetError verifyA690Sampler2DDescriptor(const uint32_t desc[4],size_t dwords,const Sampler2DDescriptor&s){
 if(desc==nullptr||dwords!=4U)return TargetError::InvalidPayload; uint32_t exp[4]; const TargetError e=encodeA690Sampler2D(exp,s); if(e!=TargetError::Ok)return e; for(uint32_t i=0;i<4U;i++)if(desc[i]!=exp[i])return TargetError::InvalidPayload; return TargetError::Ok;
}
} // namespace gaokun::a690::metal
#endif