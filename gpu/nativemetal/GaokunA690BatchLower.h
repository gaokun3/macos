// SPDX-License-Identifier: BSD-2-Clause-Patent
// NM7: host-only, freestanding A690 mixed compute/graphics batch lowerer.
// It composes the reviewed NM3 compute, NM4b solid triangle and NM6 textured
// quad packets into ONE bounded stream: one common A690 restore, batch-owned
// synchronization, one terminal cache-flush fence. NOT a KMD, GPU runner,
// memory allocator or hardware-verified synchronization/pixel claim.
#ifndef GAOKUN_A690_BATCH_LOWER_H
#define GAOKUN_A690_BATCH_LOWER_H
#include "GaokunA690ComputePm4.h"
#include "GaokunA690TexturedQuadPm4.h"
namespace gaokun::a690::batch {
using gaokun::a690::TargetError;
using gaokun::a690::kChipIdA690;
using gaokun::a690::pm4Type4Header;
using gaokun::a690::pm4Type7Header;
using gaokun::a690::pm4OddParityBit;
using gaokun::a690::compute::ComputeSubmission;
using gaokun::a690::compute::SsboBuffer;
using gaokun::a690::compute::kRestoreRegsA690;
using gaokun::a690::compute::encodeValidatedR32UintSsboDescriptor;
using gaokun::a690::compute::computeCodeFnv1a64;
using gaokun::a690::metal::GraphicsSubmission;
using gaokun::a690::metal::TexturedQuadSubmission;
using gaokun::a690::metal::QuadPrimitive;
using gaokun::a690::metal::QuadBlendMode;
using gaokun::a690::metal::kVaryingTextureStateDwords;
using gaokun::a690::metal::texturedTextureRegionBytes;
using gaokun::a690::metal::PixelFormat;
using gaokun::a690::metal::isSupportedPixelFormat;

inline constexpr uint32_t kMaxBatchOps = 8U;
inline constexpr size_t kBatchRestoreDwords = 25U;   // shared NM3 union restore: 13 regs, 12 packets
inline constexpr size_t kBatchBarrierDwords = 15U;   // color/depth clean, invalidate, WAIT_FOR_IDLE
inline constexpr size_t kBatchFenceDwords = 5U;
inline constexpr size_t kBatchOpScratchDwords = 4096U; // every accepted single op fits (max bounded below)
inline constexpr uint64_t kBatchIovaLimit = 1ULL << 49;
static_assert(kBatchRestoreDwords + kBatchBarrierDwords + kBatchFenceDwords <= kBatchOpScratchDwords,
              "batch scratch must cover fixed packets");

enum class BatchOpKind : uint32_t { Compute = 0U, SolidTriangle = 1U, TexturedQuad = 2U };

// Exactly one pointer is selected by kind. The referenced submission stays
// owned by the caller for the duration of validate/emit/verify. Fence/CCU
// fields inside the referenced submission are deliberately batch-managed:
// the lowerer copies it, overwrites fenceIova/fenceValue/fenceIrq and (for
// graphics) ccuScratchIova with the shared A690BatchSubmission fields.
struct BatchOp {
    BatchOpKind kind = BatchOpKind::Compute;
    const ComputeSubmission *compute = nullptr;
    const GraphicsSubmission *solid = nullptr;
    const TexturedQuadSubmission *quad = nullptr;
};
inline BatchOp batchComputeOp(const ComputeSubmission&s){return BatchOp{BatchOpKind::Compute,&s,nullptr,nullptr};}
inline BatchOp batchSolidOp(const GraphicsSubmission&s){return BatchOp{BatchOpKind::SolidTriangle,nullptr,&s,nullptr};}
inline BatchOp batchQuadOp(const TexturedQuadSubmission&s){return BatchOp{BatchOpKind::TexturedQuad,nullptr,nullptr,&s};}

struct A690BatchSubmission {
    uint32_t chipId = kChipIdA690;
    const BatchOp *ops = nullptr;
    uint32_t opCount = 0U;
    uint64_t ccuScratchIova = 0ULL; // one writable 8-byte TS scratch shared by all CCU clean events
    uint64_t fenceIova = 0ULL;      // one shared completion location, 8-byte aligned
    uint32_t fenceValue = 0U;
    bool fenceIrq = false;          // controls only the final CACHE_FLUSH_TS IRQ bit
};
// Public plan spelling: a validated description consumed by validate/emit/verify.
using A690BatchPlan = A690BatchSubmission;

// Resource policy (all byte intervals, half-open [iova,iova+bytes)):
//  * All code spans reserve instrLen*128 bytes (the fetched instruction block),
//    not merely the populated dwords. Descriptor tables reserve count*64;
//    a render target reserves the full rtArrayPitchBytes slice.
//  * All spans must be nonzero and within the 49-bit IOVA window.
//  * Render targets are write-only to this model. Two RTs may alias only when
//    role, iova, reserved bytes, width, height and pitch all match exactly.
//  * SSBOs are read/write; two SSBOs may alias only at the same iova and size.
//  * Code/descriptor/texState may alias only the same role at the exact same
//    span and with identical host-known content/dword count. VBO and texture
//    payloads (contents not supplied to this layer) may alias only same role,
//    exact same span. Any read-only<->write overlap or partial overlap fails.
//  * Fence and CCU scratch are two shared writable spans; neither may overlap
//    any op resource or each other. No claim is made about GPU cache coherence:
//    the explicit cleaned/invalidated CCU state is only stream ordering.
using BatchAccess = uint8_t;
inline constexpr BatchAccess kBatchReadOnly=0U,kBatchReadWrite=1U,kBatchRenderWrite=2U;
enum class BatchResourceRole:uint8_t { CsCode=0U,CsDescriptors=1U,CsSsbo=2U,VsCode=3U,FsCode=4U,RenderTarget=5U,TexState=6U,TextureData=7U,Vbo=8U,Fence=9U,CcuScratch=10U };
inline constexpr uint32_t kBatchMaxResources = kMaxBatchOps * (127U + 3U) + 2U;
struct BatchResource {
    uint64_t iova=0ULL,bytes=0ULL,hash=0ULL;
    uint32_t a0=0U,a1=0U,a2=0U;
    BatchResourceRole role=BatchResourceRole::CsCode;
    BatchAccess access=kBatchReadOnly;
    bool hashed=false;
    // NM11 explicit declared pixel format for RenderTarget/TexState/TextureData.
    // Other roles must retain the RGBA8 default (their format is not applicable).
    PixelFormat pixelFormat=PixelFormat::Rgba8Unorm;
};

inline uint64_t batchHashVboLike(const SsboBuffer *ssbos,uint32_t count) {
    uint64_t h=0xcbf29ce484222325ULL;
    for(uint32_t i=0;i<count;++i){
        uint32_t d[16]; encodeValidatedR32UintSsboDescriptor(d,ssbos[i]);
        for(uint32_t j=0;j<16U;++j) for(uint32_t b=0;b<4U;++b){h^=(d[j]>>(8U*b))&0xffU;h*=0x100000001b3ULL;}
    }
    return h;
}
inline bool batchHashRole(BatchResourceRole r){return r==BatchResourceRole::CsCode||r==BatchResourceRole::CsDescriptors||r==BatchResourceRole::VsCode||r==BatchResourceRole::FsCode||r==BatchResourceRole::TexState;}

inline TargetError validateBatchResource(const BatchResource&r){
    if(r.iova==0ULL||r.bytes==0ULL)return TargetError::InvalidArgument;
    if(r.iova>kBatchIovaLimit||r.bytes>kBatchIovaLimit||r.iova>kBatchIovaLimit-r.bytes)return TargetError::RangeOverflow;
    if(!isSupportedPixelFormat(r.pixelFormat))return TargetError::InvalidArgument;
    const bool fmtRole=r.role==BatchResourceRole::RenderTarget||r.role==BatchResourceRole::TexState||r.role==BatchResourceRole::TextureData;
    if(!fmtRole&&r.pixelFormat!=PixelFormat::Rgba8Unorm)return TargetError::InvalidArgument;
    return TargetError::Ok;
}

// Caller-owned scratch for the bounded NM7 emission path.  The legacy value
// wrappers keep their original signatures and put this object on their own
// host stack; NM9 admission never calls those wrappers.
struct A690BatchWorkspace {
    uint32_t scratch[kBatchOpScratchDwords]{};
    BatchResource resources[kBatchMaxResources]{};
    size_t lens[kMaxBatchOps]{};
    bool bars[kMaxBatchOps]{};
};

inline TargetError validateA690BatchSubmissionInto(const A690BatchSubmission&p,BatchResource*rs,uint32_t resourceCapacity){
    if(rs==nullptr||resourceCapacity<kBatchMaxResources)return TargetError::InvalidArgument;
    if(p.chipId!=kChipIdA690)return TargetError::UnsupportedChip;
    if(p.ops==nullptr||p.opCount==0U)return TargetError::InvalidArgument;
    if(p.opCount>kMaxBatchOps)return TargetError::RangeOverflow;
    if(p.ccuScratchIova==0ULL||p.fenceIova==0ULL)return TargetError::InvalidArgument;
    if((p.ccuScratchIova&7ULL)!=0ULL||(p.fenceIova&7ULL)!=0ULL)return TargetError::BadAlignment;
    if(p.ccuScratchIova>kBatchIovaLimit-8ULL||p.fenceIova>kBatchIovaLimit-8ULL)return TargetError::RangeOverflow;
    if(p.ccuScratchIova==p.fenceIova)return TargetError::InvalidArgument;
    uint32_t rn=0U;
    auto add=[&](BatchResourceRole role,BatchAccess access,uint64_t iova,uint64_t bytes,uint64_t hash,bool hashed,uint32_t a0,uint32_t a1,uint32_t a2,PixelFormat pixelFormat)->TargetError{
        if(rn>=kBatchMaxResources)return TargetError::BufferOverflow;
        BatchResource&r=rs[rn++]; r.iova=iova;r.bytes=bytes;r.hash=hash;r.a0=a0;r.a1=a1;r.a2=a2;r.role=role;r.access=access;r.hashed=hashed;r.pixelFormat=pixelFormat;
        return validateBatchResource(r);
    };
    for(uint32_t i=0;i<p.opCount;++i){
        const BatchOp&o=p.ops[i]; TargetError e=TargetError::Ok;
        if(o.kind==BatchOpKind::Compute){
            if(o.compute==nullptr)return TargetError::InvalidArgument;
            ComputeSubmission c=*o.compute; c.fenceIova=p.fenceIova;c.fenceValue=p.fenceValue;c.fenceIrq=p.fenceIrq;
            size_t required=0U; e=gaokun::a690::compute::validateComputeSubmission(c,required); if(e!=TargetError::Ok)return e;
            e=add(BatchResourceRole::CsCode,kBatchReadOnly,c.shaderIova,uint64_t(c.shader.instrLen)*128ULL,computeCodeFnv1a64(c.shaderCode,c.shaderDwords),true,static_cast<uint32_t>(c.shaderDwords),0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
            e=add(BatchResourceRole::CsDescriptors,kBatchReadOnly,c.descriptorTableIova,uint64_t(c.ssboCount)*64ULL,batchHashVboLike(c.ssbos,c.ssboCount),true,c.ssboCount,0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
            for(uint32_t k=0;k<c.ssboCount;++k){e=add(BatchResourceRole::CsSsbo,kBatchReadWrite,c.ssbos[k].iova,c.ssbos[k].sizeBytes,0ULL,false,c.ssbos[k].sizeBytes,0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;}
        } else if(o.kind==BatchOpKind::SolidTriangle||o.kind==BatchOpKind::TexturedQuad){
            if(o.kind==BatchOpKind::SolidTriangle){
                if(o.solid==nullptr)return TargetError::InvalidArgument;
                GraphicsSubmission g=*o.solid;g.fenceIova=p.fenceIova;g.fenceValue=p.fenceValue;g.ccuScratchIova=p.ccuScratchIova;
                e=gaokun::a690::metal::validateGraphicsSubmission(g);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::VsCode,kBatchReadOnly,g.vsIova,uint64_t(g.vs.instrLen)*128ULL,computeCodeFnv1a64(g.vsCode,g.vsDwords),true,static_cast<uint32_t>(g.vsDwords),0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::FsCode,kBatchReadOnly,g.fsIova,uint64_t(g.fs.instrLen)*128ULL,computeCodeFnv1a64(g.fsCode,g.fsDwords),true,static_cast<uint32_t>(g.fsDwords),0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::RenderTarget,kBatchRenderWrite,g.rtIova,g.rtArrayPitchBytes,0ULL,false,g.width,g.height,g.rtArrayPitchBytes,g.rtFormat);if(e!=TargetError::Ok)return e;
            } else {
                if(o.quad==nullptr)return TargetError::InvalidArgument;
                TexturedQuadSubmission q=*o.quad;q.fenceIova=p.fenceIova;q.fenceValue=p.fenceValue;q.ccuScratchIova=p.ccuScratchIova;
                e=gaokun::a690::metal::validateTexturedQuadSubmission(q);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::VsCode,kBatchReadOnly,q.vsIova,uint64_t(q.vs.instrLen)*128ULL,computeCodeFnv1a64(q.vsCode,q.vsDwords),true,static_cast<uint32_t>(q.vsDwords),0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::FsCode,kBatchReadOnly,q.fsIova,uint64_t(q.fs.instrLen)*128ULL,computeCodeFnv1a64(q.fsCode,q.fsDwords),true,static_cast<uint32_t>(q.fsDwords),0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::RenderTarget,kBatchRenderWrite,q.rtIova,q.rtArrayPitchBytes,0ULL,false,q.width,q.height,q.rtArrayPitchBytes,q.rtFormat);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::TexState,kBatchReadOnly,q.texStateIova,uint64_t(kVaryingTextureStateDwords)*4ULL,computeCodeFnv1a64(q.texState,kVaryingTextureStateDwords),true,kVaryingTextureStateDwords,0U,0U,q.texture.format);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::TextureData,kBatchReadOnly,q.texture.iova,texturedTextureRegionBytes(q.texture),0ULL,false,0U,0U,0U,q.texture.format);if(e!=TargetError::Ok)return e;
                e=add(BatchResourceRole::Vbo,kBatchReadOnly,q.vboIova,q.vboSize,0ULL,false,q.vboSize,0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
            }
        } else return TargetError::InvalidArgument;
    }
    TargetError e=add(BatchResourceRole::Fence,kBatchReadWrite,p.fenceIova,8ULL,0ULL,false,0U,0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
    e=add(BatchResourceRole::CcuScratch,kBatchReadWrite,p.ccuScratchIova,8ULL,0ULL,false,0U,0U,0U,PixelFormat::Rgba8Unorm);if(e!=TargetError::Ok)return e;
    for(uint32_t i=0;i<rn;++i)for(uint32_t j=0;j<i;++j){
        const BatchResource&a=rs[i];const BatchResource&b=rs[j];
        const bool overlap=a.iova<b.iova+b.bytes&&b.iova<a.iova+a.bytes;
        if(!overlap)continue;
        if(a.role!=b.role||a.iova!=b.iova||a.bytes!=b.bytes)return TargetError::InvalidArgument;
        if(a.pixelFormat!=b.pixelFormat)return TargetError::InvalidArgument;
        if(a.role==BatchResourceRole::RenderTarget){if(a.a0!=b.a0||a.a1!=b.a1||a.a2!=b.a2)return TargetError::InvalidArgument;}
        else if(a.role==BatchResourceRole::CsSsbo||a.role==BatchResourceRole::Vbo||a.role==BatchResourceRole::TextureData){/* same read/write class and exact span */}
        else if(batchHashRole(a.role)){if(!a.hashed||!b.hashed||a.hash!=b.hash||a.a0!=b.a0)return TargetError::InvalidArgument;}
        else return TargetError::InvalidArgument;
    }
    return TargetError::Ok;
}

inline TargetError validateA690BatchSubmission(const A690BatchSubmission&p){
    BatchResource rs[kBatchMaxResources];
    return validateA690BatchSubmissionInto(p,rs,kBatchMaxResources);
}
inline void batchWriteUnifiedRestore(uint32_t*out,size_t&at){
    for(uint32_t r=0;r<13U;++r){
        if(r==3U){out[at++]=pm4Type4Header(kRestoreRegsA690[r][0],2U);out[at++]=kRestoreRegsA690[r][1];out[at++]=kRestoreRegsA690[++r][1];}
        else{out[at++]=pm4Type4Header(kRestoreRegsA690[r][0],1U);out[at++]=kRestoreRegsA690[r][1];}
    }
}
// Pinned Mesa Tu ordering (tu_cmd_buffer.cc tu6_emit_flushes): clean color,
// clean depth, invalidate color, invalidate depth, then WAIT_FOR_IDLE. Each
// clean uses the shared 8-byte TS scratch; events are ordered raw CP events,
// not host waits and not by themselves proof of hardware completion.
inline void batchWriteBarrier(uint32_t*out,size_t&at,uint64_t ccu){
    const uint32_t lo=static_cast<uint32_t>(ccu),hi=static_cast<uint32_t>(ccu>>32);
    out[at++]=pm4Type7Header(0x46U,4U);out[at++]=29U;out[at++]=lo;out[at++]=hi;out[at++]=0U;
    out[at++]=pm4Type7Header(0x46U,4U);out[at++]=28U;out[at++]=lo;out[at++]=hi;out[at++]=0U;
    out[at++]=pm4Type7Header(0x46U,1U);out[at++]=25U;
    out[at++]=pm4Type7Header(0x46U,1U);out[at++]=24U;
    out[at++]=pm4Type7Header(0x26U,0U);
}
inline void batchWriteFence(uint32_t*out,size_t&at,uint64_t iova,uint32_t value,bool irq){
    out[at++]=pm4Type7Header(0x46U,4U);out[at++]=(irq?0x80000000U:0U)|4U;out[at++]=static_cast<uint32_t>(iova);out[at++]=static_cast<uint32_t>(iova>>32);out[at++]=value;
}

// Locate and remove the per-graphics-op copy of the begin sync (15 words)
// from a raw NM4b/NM6 submission; the batch emits this block itself. The
// trailing LRZ event38 + CCU color clean stay with each graphics body so a
// final graphics op still cleans CCU before the batch's single completion TS.
inline TargetError batchNormalizeGraphics(uint32_t*scratch,size_t raw,uint64_t ccu,const uint32_t*&section,size_t&len){
    if(raw<21U+15U+5U)return TargetError::InvalidPayload;
    const size_t bodyStart=21U,bodyLen=raw-21U-5U;uint32_t*b=scratch+bodyStart;
    size_t i=0U,found=static_cast<size_t>(-1);
    while(i<bodyLen){
        const uint32_t h=b[i];const uint32_t nib=h>>28U;
        if(nib==4U){const size_t cnt=h&0x7fU;if(cnt==0U||1U+cnt>bodyLen-i)return TargetError::InvalidPayload;i+=1U+cnt;}
        else if(nib==7U){const size_t cnt=h&0x3fffU;if(cnt>bodyLen-i-1U)return TargetError::InvalidPayload;
            if(((h>>16U)&0x7fU)==0x46U&&cnt==4U&&(b[i+1]&0xffU)==29U&&b[i+4]==0U&&
               (uint64_t(b[i+2])|(uint64_t(b[i+3])<<32))==ccu){found=i;break;}
            i+=1U+cnt;
        } else return TargetError::InvalidPayload;
    }
    if(found==static_cast<size_t>(-1)||found+15U>bodyLen)return TargetError::InvalidPayload;
    const uint32_t*e=b+found;
    auto hdrEq=[&](size_t off,uint32_t opcode,uint32_t cnt){return e[off]==pm4Type7Header(opcode,cnt);};
    auto addeq=[&](size_t off){return e[off+2]==static_cast<uint32_t>(ccu)&&e[off+3]==static_cast<uint32_t>(ccu>>32)&&e[off+4]==0U&&e[off]==pm4Type7Header(0x46U,4U);};
    if(!(e[0]==pm4Type7Header(0x46U,4U)&&e[1]==29U&&addeq(0)))return TargetError::InvalidPayload;
    if(!(e[5]==pm4Type7Header(0x46U,4U)&&e[6]==28U&&addeq(5)))return TargetError::InvalidPayload;
    if(!(hdrEq(10U,0x46U,1U)&&e[11]==25U))return TargetError::InvalidPayload;
    if(!(hdrEq(12U,0x46U,1U)&&e[13]==24U))return TargetError::InvalidPayload;
    if(!hdrEq(14U,0x26U,0U))return TargetError::InvalidPayload;
    for(size_t k=found;k+15U<bodyLen;++k)b[k]=b[k+15U];
    section=b;len=bodyLen-15U;return TargetError::Ok;
}

inline TargetError batchEmitCore(const A690BatchSubmission&p,const BatchOp&o,uint32_t*scratch,size_t cap,const uint32_t*&section,size_t&len){
    section=nullptr;len=0U;
    if(o.kind==BatchOpKind::Compute){
        if(o.compute==nullptr)return TargetError::InvalidArgument;
        ComputeSubmission c=*o.compute;c.fenceIova=p.fenceIova;c.fenceValue=p.fenceValue;c.fenceIrq=p.fenceIrq;
        size_t raw=0U;TargetError e=gaokun::a690::compute::emitA690ComputeSubmission(c,scratch,cap,&raw);if(e!=TargetError::Ok)return e;
        if(raw<kBatchRestoreDwords+kBatchFenceDwords)return TargetError::InvalidPayload;
        section=scratch+kBatchRestoreDwords;len=raw-kBatchRestoreDwords-kBatchFenceDwords;return TargetError::Ok;
    }
    if(o.kind==BatchOpKind::SolidTriangle){
        if(o.solid==nullptr)return TargetError::InvalidArgument;
        GraphicsSubmission g=*o.solid;g.fenceIova=p.fenceIova;g.fenceValue=p.fenceValue;g.ccuScratchIova=p.ccuScratchIova;
        size_t raw=0U;TargetError e=gaokun::a690::metal::emitA690GraphicsSubmission(g,scratch,cap,&raw);if(e!=TargetError::Ok)return e;
        return batchNormalizeGraphics(scratch,raw,p.ccuScratchIova,section,len);
    }
    if(o.kind==BatchOpKind::TexturedQuad){
        if(o.quad==nullptr)return TargetError::InvalidArgument;
        TexturedQuadSubmission q=*o.quad;q.fenceIova=p.fenceIova;q.fenceValue=p.fenceValue;q.ccuScratchIova=p.ccuScratchIova;
        size_t raw=0U;TargetError e=gaokun::a690::metal::emitA690TexturedQuadSubmission(q,scratch,cap,&raw);if(e!=TargetError::Ok)return e;
        return batchNormalizeGraphics(scratch,raw,p.ccuScratchIova,section,len);
    }
    return TargetError::InvalidArgument;
}

// Atomic for all validation/capacity failures: out, outDwords and digest are
// untouched unless the complete stream was written. Geometry: shared restore;
// then for each op a barrier (always before Graphics; before Compute only when
// the previous op was Graphics), the normalized op body; finally one TS fence.
inline TargetError emitA690BatchSubmissionInto(const A690BatchSubmission&p,uint32_t*out,size_t capacity,size_t*outDwords,uint64_t*outStreamDigest,A690BatchWorkspace&ws){
    if(outDwords==nullptr)return TargetError::InvalidArgument;
    TargetError e=validateA690BatchSubmissionInto(p,ws.resources,kBatchMaxResources);if(e!=TargetError::Ok)return e;
    uint32_t*scratch=ws.scratch;size_t*lens=ws.lens;bool*bars=ws.bars;
    size_t total=kBatchRestoreDwords+kBatchFenceDwords;bool prevGraphics=false;
    for(uint32_t i=0;i<p.opCount;++i){
        const BatchOp&o=p.ops[i];if(o.kind!=BatchOpKind::Compute&&o.kind!=BatchOpKind::SolidTriangle&&o.kind!=BatchOpKind::TexturedQuad)return TargetError::InvalidArgument;
        const uint32_t*s=nullptr;size_t len=0U;e=batchEmitCore(p,o,scratch,kBatchOpScratchDwords,s,len);if(e!=TargetError::Ok)return e;
        const bool graphics=o.kind!=BatchOpKind::Compute;bars[i]=graphics||(prevGraphics&&o.kind==BatchOpKind::Compute);
        lens[i]=len;total+=len+(bars[i]?kBatchBarrierDwords:0U);prevGraphics=graphics;
    }
    if(out==nullptr)return TargetError::InvalidArgument;
    if(total>capacity)return TargetError::BufferOverflow;
    size_t at=0U;batchWriteUnifiedRestore(out,at);prevGraphics=false;
    for(uint32_t i=0;i<p.opCount;++i){
        const BatchOp&o=p.ops[i];const bool graphics=o.kind!=BatchOpKind::Compute;
        if(bars[i])batchWriteBarrier(out,at,p.ccuScratchIova);
        const uint32_t*s=nullptr;size_t len=0U;e=batchEmitCore(p,o,scratch,kBatchOpScratchDwords,s,len);if(e!=TargetError::Ok)return e;
        if(len!=lens[i])return TargetError::InvalidPayload;
        for(size_t k=0;k<len;++k)out[at++]=s[k];prevGraphics=graphics;
    }
    batchWriteFence(out,at,p.fenceIova,p.fenceValue,p.fenceIrq);
    if(at!=total)return TargetError::InvalidPayload;
    *outDwords=at;if(outStreamDigest!=nullptr)*outStreamDigest=computeCodeFnv1a64(out,at);
    return TargetError::Ok;
}

inline TargetError emitA690BatchSubmission(const A690BatchSubmission&p,uint32_t*out,size_t capacity,size_t*outDwords,uint64_t*outStreamDigest=nullptr){
    A690BatchWorkspace ws{};
    return emitA690BatchSubmissionInto(p,out,capacity,outDwords,outStreamDigest,ws);
}

struct A690BatchVerification {
    TargetError error=TargetError::Ok;
    size_t dwords=0U;uint64_t streamFnv1a64=0ULL;
    uint32_t opCount=0U,type4Packets=0U,type7Packets=0U;
    uint32_t restoreRegisters=0U,restorePackets=0U;
    uint32_t computeOps=0U,solidOps=0U,quadOps=0U,computeDispatches=0U,draws=0U;
    uint32_t barriers=0U,waitForIdle=0U;
    uint32_t ccuFlushColorTS=0U,ccuFlushDepthTS=0U,ccuInvalidateColor=0U,ccuInvalidateDepth=0U,lrzFlushInvalidate=0U;
    uint32_t fences=0U;uint64_t fenceIova=0ULL;uint32_t fenceValue=0U;bool fenceIrq=false;
    size_t opDwords[kMaxBatchOps]={0U,0U,0U,0U,0U,0U,0U,0U};
    BatchOpKind opKinds[kMaxBatchOps]={BatchOpKind::Compute,BatchOpKind::Compute,BatchOpKind::Compute,BatchOpKind::Compute,BatchOpKind::Compute,BatchOpKind::Compute,BatchOpKind::Compute,BatchOpKind::Compute};
};

inline TargetError batchCheckHeader(const uint32_t*h,size_t remain,uint32_t&cnt,uint32_t&nib){
    nib=h[0]>>28U;
    if(nib==4U){cnt=h[0]&0x7fU;const uint32_t reg=(h[0]>>8U)&0x3ffffU;
        if(((h[0]>>7U)&1U)!=pm4OddParityBit(cnt)||((h[0]>>27U)&1U)!=pm4OddParityBit(reg))return TargetError::ParityMismatch;
        if((h[0]&(1U<<26U))!=0U||cnt==0U||reg==0U)return TargetError::InvalidPayload;
    } else if(nib==7U){cnt=h[0]&0x3fffU;const uint32_t op=(h[0]>>16U)&0x7fU;
        if(((h[0]>>15U)&1U)!=pm4OddParityBit(cnt)||((h[0]>>23U)&1U)!=pm4OddParityBit(op))return TargetError::ParityMismatch;
        if((h[0]&0x00004000U)!=0U||(h[0]&0x0f000000U)!=0U)return TargetError::InvalidPayload;
    } else return TargetError::InvalidOpcode;
    if(size_t(cnt)+1U>remain)return TargetError::Truncated;
    return TargetError::Ok;
}
inline TargetError batchScanRaw(const uint32_t*s,size_t n,A690BatchVerification&r){
    size_t i=0U;
    while(i<n){
        uint32_t cnt=0U,nib=0U;TargetError e=batchCheckHeader(s+i,n-i,cnt,nib);if(e!=TargetError::Ok)return e;
        if(nib==4U)++r.type4Packets;else{
            ++r.type7Packets;const uint32_t op=(s[i]>>16U)&0x7fU;
            if(op==0x26U){if(cnt!=0U)return TargetError::InvalidPayload;++r.waitForIdle;}
            else if(op==0x46U){if(cnt==0U)return TargetError::InvalidPayload;const uint32_t ev=s[i+1]&0xffU;
                if(cnt==4U&&ev==29U)++r.ccuFlushColorTS;else if(cnt==4U&&ev==28U)++r.ccuFlushDepthTS;
                else if(cnt==1U&&ev==25U)++r.ccuInvalidateColor;else if(cnt==1U&&ev==24U)++r.ccuInvalidateDepth;
                else if(cnt==1U&&ev==38U)++r.lrzFlushInvalidate;else if(cnt==4U&&ev==4U)++r.fences;
            }
        }
        i+=size_t(cnt)+1U;
    }
    return TargetError::Ok;
}
inline TargetError batchVerifyRestore(const uint32_t*s,A690BatchVerification&r){
    size_t i=0U;uint32_t packets=0U,regs=0U;
    for(uint32_t k=0;k<13U;++k){
        if(i>=kBatchRestoreDwords)return TargetError::Truncated;
        const uint32_t h=s[i];const uint32_t cnt=h&0x7fU;const uint32_t reg=(h>>8U)&0x3ffffU;
        if((h>>28U)!=4U)return TargetError::InvalidOpcode;
        if(((h>>7U)&1U)!=pm4OddParityBit(cnt)||((h>>27U)&1U)!=pm4OddParityBit(reg))return TargetError::ParityMismatch;
        if((h&(1U<<26U))!=0U||reg!=kRestoreRegsA690[k][0])return TargetError::InvalidPayload;
        if(k==3U){if(cnt!=2U||i+3U>kBatchRestoreDwords)return TargetError::InvalidPayload;
            if(s[i+1]!=kRestoreRegsA690[3][1]||s[i+2]!=kRestoreRegsA690[4][1])return TargetError::InvalidPayload;regs+=2U;++k;i+=3U;++packets;
        }else{if(cnt!=1U||i+2U>kBatchRestoreDwords||s[i+1]!=kRestoreRegsA690[k][1])return TargetError::InvalidPayload;++regs;i+=2U;++packets;}
    }
    if(i!=kBatchRestoreDwords)return TargetError::InvalidPayload;r.restoreRegisters=regs;r.restorePackets=packets;return TargetError::Ok;
}
inline bool batchIsBarrier(const uint32_t*s,size_t remain,uint64_t ccu){
    if(remain<kBatchBarrierDwords)return false;
    const uint32_t lo=static_cast<uint32_t>(ccu),hi=static_cast<uint32_t>(ccu>>32);
    const uint32_t want[kBatchBarrierDwords]={pm4Type7Header(0x46U,4U),29U,lo,hi,0U,pm4Type7Header(0x46U,4U),28U,lo,hi,0U,pm4Type7Header(0x46U,1U),25U,pm4Type7Header(0x46U,1U),24U,pm4Type7Header(0x26U,0U)};
    for(size_t i=0;i<kBatchBarrierDwords;++i)if(s[i]!=want[i])return false;return true;
}
inline bool batchIsFinalFence(const uint32_t*s,size_t remain,const A690BatchSubmission&p){
    if(remain!=kBatchFenceDwords)return false;
    const uint32_t want[kBatchFenceDwords]={pm4Type7Header(0x46U,4U),(p.fenceIrq?0x80000000U:0U)|4U,static_cast<uint32_t>(p.fenceIova),static_cast<uint32_t>(p.fenceIova>>32),p.fenceValue};
    for(size_t i=0;i<kBatchFenceDwords;++i)if(s[i]!=want[i])return false;return true;
}
inline TargetError batchFindOpEnd(BatchOpKind kind,const uint32_t*s,size_t n,size_t start,uint64_t ccu,size_t&end){
    size_t i=start;
    while(i<n){
        uint32_t cnt=0U,nib=0U;const uint32_t op=(s[i]>>16U)&0x7fU;TargetError e=batchCheckHeader(s+i,n-i,cnt,nib);if(e!=TargetError::Ok)return e;
        if(nib==7U&&op==0x33U){
            if(kind!=BatchOpKind::Compute||cnt!=4U)return TargetError::InvalidPayload;end=i+5U;return TargetError::Ok;
        }
        if(nib==7U&&op==0x38U){
            if(kind==BatchOpKind::Compute||cnt!=3U)return TargetError::InvalidPayload;
            const size_t tail=i+4U;if(tail+11U>n)return TargetError::Truncated;
            // Fixed reviewed tail after draw: op1d0, reg8100=0, event38(c1), event29(c4).
            const uint32_t want[11]={pm4Type7Header(0x1dU,1U),0U,pm4Type4Header(0x8100U,1U),0U,pm4Type7Header(0x46U,1U),38U,pm4Type7Header(0x46U,4U),29U,static_cast<uint32_t>(ccu),static_cast<uint32_t>(ccu>>32),0U};
            // The per-graphics tail must clean the exact shared scratch with a zero timestamp.
            for(size_t k=0;k<11U;++k)if(s[tail+k]!=want[k])return TargetError::InvalidPayload;
            end=tail+11U;return TargetError::Ok;
        }
        i+=size_t(cnt)+1U;
    }
    return TargetError::Truncated;
}
inline bool batchFindGraphicsInsertion(const uint32_t*s,size_t n,size_t&off){
    size_t i=0U;
    while(i<n){uint32_t cnt=0U,nib=0U;if(batchCheckHeader(s+i,n-i,cnt,nib)!=TargetError::Ok)return false;
        if(nib==7U&&((s[i]>>16U)&0x7fU)==0x65U){const size_t j=i+1U+cnt;if(cnt!=1U||s[i+1]!=1U||j>=n)return false;
            uint32_t c2=0U,n2=0U;if(batchCheckHeader(s+j,n-j,c2,n2)!=TargetError::Ok||n2!=7U||((s[j]>>16U)&0x7fU)!=0x1dU||c2!=1U||s[j+1]!=0U)return false;off=j+2U;return true;}
        i+=size_t(cnt)+1U;
    }return false;
}

// Independent raw-section verification. It rebuilds only the OLD per-pass
// wrapper (static calibrated restore tables / WFI/CCU begin block / TS fence)
// and asks the already reviewed, emitter-independent NM3/NM4b/NM6 raw parsers
// to verify the exact canonical body. No NM3/NM4b/NM6/NM7 emit function is
// called here. The wrapper is never returned; binding fields are then compared
// with the plan and the actual batch counters come from the raw batch scan.
inline TargetError batchVerifySection(const A690BatchSubmission&p,uint32_t idx,const uint32_t*section,size_t len){
    const BatchOp&o=p.ops[idx];uint32_t w[kBatchOpScratchDwords];size_t at=0U;
    if(o.kind==BatchOpKind::Compute){
        if(o.compute==nullptr)return TargetError::InvalidArgument;ComputeSubmission c=*o.compute;c.fenceIova=p.fenceIova;c.fenceValue=p.fenceValue;c.fenceIrq=p.fenceIrq;
        if(len+30U>kBatchOpScratchDwords)return TargetError::RangeOverflow;
        batchWriteUnifiedRestore(w,at);for(size_t k=0;k<len;++k)w[at++]=section[k];
        batchWriteFence(w,at,p.fenceIova,p.fenceValue,p.fenceIrq);
        gaokun::a690::compute::ComputeVerifyReport v=gaokun::a690::compute::verifyA690ComputeStream(w,at);
        if(v.error!=TargetError::Ok)return v.error;
        if(v.restoreRegisters!=13U||v.fences!=1U||v.computeDispatches!=1U||v.shaderIova!=c.shaderIova||v.descriptorTableIova!=c.descriptorTableIova||v.fenceIova!=p.fenceIova||v.fenceValue!=p.fenceValue||v.fenceIrq!=p.fenceIrq||v.numUavs!=c.ssboCount||v.localX!=c.shader.localX||v.localY!=c.shader.localY||v.localZ!=c.shader.localZ||v.groupsX!=c.groupsX||v.groupsY!=c.groupsY||v.groupsZ!=c.groupsZ)return TargetError::InvalidPayload;
        return TargetError::Ok;
    }
    const TexturedQuadSubmission*qc=nullptr;GraphicsSubmission g{};TexturedQuadSubmission q{};
    if(o.kind==BatchOpKind::SolidTriangle){if(o.solid==nullptr)return TargetError::InvalidArgument;g=*o.solid;g.fenceIova=p.fenceIova;g.fenceValue=p.fenceValue;g.ccuScratchIova=p.ccuScratchIova;}
    else if(o.kind==BatchOpKind::TexturedQuad){if(o.quad==nullptr)return TargetError::InvalidArgument;q=*o.quad;q.fenceIova=p.fenceIova;q.fenceValue=p.fenceValue;q.ccuScratchIova=p.ccuScratchIova;qc=&q;}
    else return TargetError::InvalidArgument;
    if(len+41U>kBatchOpScratchDwords)return TargetError::RangeOverflow;
    // Old graphics restore (11 magic registers, 10 packets, 21 words).
    for(uint32_t r=0;r<11U;++r){const uint32_t*v=gaokun::a690::metal::kRestoreRegs[r];if(r==1U){w[at++]=pm4Type4Header(v[0],2U);w[at++]=v[1];w[at++]=gaokun::a690::metal::kRestoreRegs[++r][1];}else{w[at++]=pm4Type4Header(v[0],1U);w[at++]=v[1];}}
    size_t ins=0U;if(!batchFindGraphicsInsertion(section,len,ins))return TargetError::InvalidPayload;
    for(size_t k=0;k<ins;++k)w[at++]=section[k];
    batchWriteBarrier(w,at,p.ccuScratchIova);
    for(size_t k=ins;k<len;++k)w[at++]=section[k];
    batchWriteFence(w,at,p.fenceIova,p.fenceValue,false);
    if(o.kind==BatchOpKind::SolidTriangle){
        gaokun::a690::metal::GraphicsVerification v{};
        const TargetError e=gaokun::a690::metal::verifyA690GraphicsStream(w,at,&v);if(e!=TargetError::Ok)return e;
        if(v.drawPackets!=1U||v.width!=g.width||v.height!=g.height||v.rtIova!=g.rtIova||v.rtRowPitchWords!=g.width/16U||v.rtArrayPitchWords!=g.rtArrayPitchBytes/64U||v.vsIova!=g.vsIova||v.fsIova!=g.fsIova||v.fenceIova!=p.fenceIova||v.fenceValue!=p.fenceValue||v.ccuScratchIova!=p.ccuScratchIova||v.vsInstrLen!=g.vs.instrLen||v.fsInstrLen!=g.fs.instrLen||v.vsOutputRegId!=g.vs.outputRegId||v.fsOutputRegId!=g.fs.outputRegId)return TargetError::InvalidPayload;
        return TargetError::Ok;
    }
    if(qc==nullptr||q.texState==nullptr)return TargetError::InvalidArgument;
    gaokun::a690::metal::TexturedQuadVerification v{};
    const TargetError e=gaokun::a690::metal::verifyA690TexturedQuadStream(w,at,q.texState,static_cast<size_t>(kVaryingTextureStateDwords),&v);if(e!=TargetError::Ok)return e;
    if(v.drawPackets!=1U||v.width!=q.width||v.height!=q.height||v.rtIova!=q.rtIova||v.rtArrayPitchWords!=q.rtArrayPitchBytes/64U||v.vsIova!=q.vsIova||v.fsIova!=q.fsIova||v.fenceIova!=p.fenceIova||v.fenceValue!=p.fenceValue||v.ccuScratchIova!=p.ccuScratchIova||v.texStateIova!=q.texStateIova||v.samplerStateIova!=q.texStateIova+64ULL||v.textureIova!=q.texture.iova||v.vboIova!=q.vboIova||v.vboSize!=q.vboSize||v.vertexCount!=q.vertexCount||v.vsInstrLen!=q.vs.instrLen||v.fsInstrLen!=q.fs.instrLen||v.primitive!=q.primitive||v.blend!=q.blend)return TargetError::InvalidPayload;
    return TargetError::Ok;
}

// Raw batch verifier: one shared restore, exact expected barrier positions
// (always before Graphics; at Graphics->Compute), each op body via the three
// reviewed raw pass verifiers, and exactly one terminal CACHE_FLUSH_TS fence.
inline TargetError verifyA690BatchStream(const uint32_t*stream,size_t dwords,const A690BatchSubmission&p,A690BatchVerification*out=nullptr){
    A690BatchVerification r{};r.dwords=dwords;
    auto finish=[&](TargetError e)->TargetError{r.error=e;if(out!=nullptr)*out=r;return e;};
    TargetError e=validateA690BatchSubmission(p);if(e!=TargetError::Ok)return finish(e);
    if(stream==nullptr||dwords==0U)return finish(TargetError::InvalidArgument);
    r.streamFnv1a64=computeCodeFnv1a64(stream,dwords);
    e=batchScanRaw(stream,dwords,r);if(e!=TargetError::Ok)return finish(e);
    if(dwords<kBatchRestoreDwords+kBatchFenceDwords)return finish(TargetError::Truncated);
    e=batchVerifyRestore(stream,r);if(e!=TargetError::Ok)return finish(e);
    size_t at=kBatchRestoreDwords;bool prevGraphics=false;
    for(uint32_t i=0;i<p.opCount;++i){
        const BatchOpKind kind=p.ops[i].kind;const bool graphics=kind!=BatchOpKind::Compute;
        if(kind!=BatchOpKind::Compute&&kind!=BatchOpKind::SolidTriangle&&kind!=BatchOpKind::TexturedQuad)return finish(TargetError::InvalidArgument);
        if(at>=dwords)return finish(TargetError::Truncated);
        const bool sawBarrier=batchIsBarrier(stream+at,dwords-at,p.ccuScratchIova);
        if(sawBarrier){at+=kBatchBarrierDwords;++r.barriers;}
        const bool wantBarrier=graphics||(prevGraphics&&kind==BatchOpKind::Compute);
        if(sawBarrier!=wantBarrier)return finish(TargetError::InvalidPayload);
        if(at>=dwords)return finish(TargetError::Truncated);
        size_t end=0U;e=batchFindOpEnd(kind,stream,dwords,at,p.ccuScratchIova,end);if(e!=TargetError::Ok)return finish(e);
        const size_t len=end-at;
        e=batchVerifySection(p,i,stream+at,len);if(e!=TargetError::Ok)return finish(e);
        r.opDwords[i]=len;r.opKinds[i]=kind;++r.opCount;
        if(kind==BatchOpKind::Compute){++r.computeOps;++r.computeDispatches;}else if(kind==BatchOpKind::SolidTriangle){++r.solidOps;++r.draws;}else{++r.quadOps;++r.draws;}
        at=end;prevGraphics=graphics;
    }
    if(dwords-at<kBatchFenceDwords)return finish(TargetError::Truncated);
    if(dwords-at!=kBatchFenceDwords)return finish(TargetError::InvalidPayload);
    if(!batchIsFinalFence(stream+at,dwords-at,p))return finish(TargetError::InvalidPayload);
    at+=kBatchFenceDwords;
    if(at!=dwords)return finish(TargetError::InvalidPayload);
    if(r.fences!=1U||r.barriers!=r.waitForIdle||r.ccuFlushDepthTS!=r.barriers||r.ccuInvalidateColor!=r.barriers||r.ccuInvalidateDepth!=r.barriers||r.ccuFlushColorTS!=r.barriers+r.solidOps+r.quadOps||r.lrzFlushInvalidate!=r.solidOps+r.quadOps||r.computeOps!=r.computeDispatches||r.draws!=r.solidOps+r.quadOps)return finish(TargetError::InvalidPayload);
    r.fenceIova=p.fenceIova;r.fenceValue=p.fenceValue;r.fenceIrq=p.fenceIrq;
    return finish(TargetError::Ok);
}

} // namespace gaokun::a690::batch
#endif // GAOKUN_A690_BATCH_LOWER_H
