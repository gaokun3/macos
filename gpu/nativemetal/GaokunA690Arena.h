// Gaokun A690 NM9 — offline Arena layout, deterministic materialization and
// independent raw-PM4 cross-check.  Host-offline only; no GPU submission.
#ifndef GAOKUN_A690_ARENA_H
#define GAOKUN_A690_ARENA_H
#include "GaokunA690WireBridge.h"
namespace gaokun::a690::arena {
using gaokun::a690::TargetError;
using namespace gaokun::a690::wire;
using gaokun::a690::metal::PixelFormat;
using gaokun::a690::metal::isSupportedPixelFormat;
inline constexpr uint32_t kA690ArenaMaxSegments=192U;
inline constexpr uint64_t kA690ArenaPageBytes=4096ULL;
inline constexpr uint32_t kA690ArenaMagic=0x4e4d3941U; // "A9MN" little-endian marker
inline constexpr uint32_t kA690ArenaVersion=1U;

enum class A690ArenaError:uint32_t { Ok=0,InvalidArgument,InvalidPlan,TooManySegments,RangeOverflow,BadAlignment,Overlap,Conflict,BufferTooSmall,MaterializationMismatch,MaterializationMissing,TruncatedPacket,BadParity,UnsupportedPacket,InvalidBinding,StrideMismatch,LengthMismatch,UnknownIova,NotSegmentStart,PermissionDenied,KindMismatch,InvalidLayout,LayoutOverlap,ContentHashMismatch,DescriptorMismatch,UnsupportedEvent,MissingFence,UnreferencedSegment };
inline const char *arenaErrorName(A690ArenaError e){switch(e){
 case A690ArenaError::Ok:return "Ok";
 case A690ArenaError::InvalidArgument:return "InvalidArgument";
 case A690ArenaError::InvalidPlan:return "InvalidPlan";
 case A690ArenaError::TooManySegments:return "TooManySegments";
 case A690ArenaError::RangeOverflow:return "RangeOverflow";
 case A690ArenaError::BadAlignment:return "BadAlignment";
 case A690ArenaError::Overlap:return "Overlap";
 case A690ArenaError::Conflict:return "Conflict";
 case A690ArenaError::BufferTooSmall:return "BufferTooSmall";
 case A690ArenaError::MaterializationMismatch:return "MaterializationMismatch";
 case A690ArenaError::MaterializationMissing:return "MaterializationMissing";
 case A690ArenaError::TruncatedPacket:return "TruncatedPacket";
 case A690ArenaError::BadParity:return "BadParity";
 case A690ArenaError::UnsupportedPacket:return "UnsupportedPacket";
 case A690ArenaError::InvalidBinding:return "InvalidBinding";
 case A690ArenaError::StrideMismatch:return "StrideMismatch";
 case A690ArenaError::LengthMismatch:return "LengthMismatch";
 case A690ArenaError::UnknownIova:return "UnknownIova";
 case A690ArenaError::NotSegmentStart:return "NotSegmentStart";
 case A690ArenaError::PermissionDenied:return "PermissionDenied";
 case A690ArenaError::KindMismatch:return "KindMismatch";
 case A690ArenaError::InvalidLayout:return "InvalidLayout";
 case A690ArenaError::LayoutOverlap:return "LayoutOverlap";
 case A690ArenaError::ContentHashMismatch:return "ContentHashMismatch";
 case A690ArenaError::DescriptorMismatch:return "DescriptorMismatch";
 case A690ArenaError::UnsupportedEvent:return "UnsupportedEvent";
 case A690ArenaError::MissingFence:return "MissingFence";
 case A690ArenaError::UnreferencedSegment:return "UnreferencedSegment";
 } return "UnknownArenaError";
}

enum class A690ArenaKind:uint8_t { Code=0U,CsDescriptors=1U,TexState=2U,Vbo=3U,TextureData=4U,RenderTarget=5U,Ssbo=6U,CcuScratch=7U,Fence=8U };
enum class A690ArenaAccess:uint8_t { ReadOnly=0U,ReadWrite=1U,RenderWrite=2U };
inline constexpr uint32_t kArenaUseCsCode=1U<<0,kArenaUseCsDescriptors=1U<<1,kArenaUseCsSsbo=1U<<2,kArenaUseVsCode=1U<<3,kArenaUseFsCode=1U<<4,kArenaUseRenderTarget=1U<<5,kArenaUseTexState=1U<<6,kArenaUseTextureData=1U<<7,kArenaUseVbo=1U<<8,kArenaUseFence=1U<<9,kArenaUseCcuScratch=1U<<10;

// bytes are the exact hardware-reserved span.  bufferOffset is 4 KiB aligned
// in the caller's packed CPU backing buffer.  Only Code, CsDescriptors and
// TexState have known read-only payloads and a materialized content digest.
// VBO/texture bytes belong to the caller, and RT/SSBO/CCU/fence are mutable:
// those spans are reserved placeholders and never claimed as content-attested.
struct A690ArenaSegment {
    uint64_t iova=0ULL,bytes=0ULL,contentFnv1a64=0ULL,bufferOffset=0ULL;
    uint32_t uses=0U;
    uint32_t instrUnits=0U,codeDwords=0U,constLenVec4=0U,descriptorCount=0U;
    uint32_t width=0U,height=0U,rowPitch=0U,arrayPitch=0U;
    uint32_t vertexCount=0U,vertexStride=0U;
    uint32_t fenceValue=0U;
    bool materializedContent=false;
    // NM11 declared format for RenderTarget/TexState/TextureData; default RGBA8.
    // Fits prior padding (sizeof segment stays 88); not included in frameTag so
    // legacy RGBA8 materialization hashes/layouts stay identical.
    PixelFormat pixelFormat=PixelFormat::Rgba8Unorm;
    A690ArenaKind kind=A690ArenaKind::Code;
    A690ArenaAccess access=A690ArenaAccess::ReadOnly;
};
struct A690ArenaLayout {
    uint32_t magic=0U,version=0U;
    uint32_t segmentCount=0U,materializedCount=0U;
    uint64_t packedBytes=0ULL;
    uint64_t frameTag=0ULL; // deterministic digest of the packed layout, not a MAC
    const uint8_t *materialized=nullptr;
    size_t materializedBytes=0U;
    A690ArenaSegment segments[kA690ArenaMaxSegments]{};
};
struct A690ArenaVerification {
    A690ArenaError error=A690ArenaError::Ok;
    uint32_t packets=0U,type4Packets=0U,type7Packets=0U;
    uint32_t iovaReferences=0U,eventWrites=0U,descriptorChecks=0U;
    uint32_t materializedSegmentsChecked=0U,placeholderSegments=0U;
    uint32_t segments=0U;
};

inline void arenaClearLayout(A690ArenaLayout &l){__builtin_memset(&l,0,sizeof(l));}
inline uint64_t arenaFnvBytes(uint64_t h,const void *p,size_t n){const uint8_t *b=static_cast<const uint8_t*>(p);for(size_t i=0;i<n;++i){h^=b[i];h*=1099511628211ULL;}return h;}
inline uint64_t arenaFnvWord(uint64_t h,uint32_t w){uint8_t b[4]={uint8_t(w),uint8_t(w>>8U),uint8_t(w>>16U),uint8_t(w>>24U)};return arenaFnvBytes(h,b,4U);}
inline uint64_t arenaFnvStorage(const void *p,size_t n){return arenaFnvBytes(14695981039346656037ULL,p,n);}
inline uint32_t arenaMinAlignment(A690ArenaKind k){switch(k){case A690ArenaKind::Code:return 128U;case A690ArenaKind::CsDescriptors:return 64U;case A690ArenaKind::TexState:return 64U;case A690ArenaKind::Vbo:return 64U;case A690ArenaKind::TextureData:return 64U;case A690ArenaKind::RenderTarget:return 64U;case A690ArenaKind::Ssbo:return 4U;case A690ArenaKind::CcuScratch:return 8U;case A690ArenaKind::Fence:return 8U;}return 0U;}
inline A690ArenaAccess arenaKindAccess(A690ArenaKind k){switch(k){case A690ArenaKind::Ssbo:case A690ArenaKind::CcuScratch:case A690ArenaKind::Fence:return A690ArenaAccess::ReadWrite;case A690ArenaKind::RenderTarget:return A690ArenaAccess::RenderWrite;default:return A690ArenaAccess::ReadOnly;}}
inline bool arenaValidKind(A690ArenaKind k){return static_cast<uint32_t>(k)<=static_cast<uint32_t>(A690ArenaKind::Fence);}
inline bool arenaSameMetadata(const A690ArenaSegment&a,const A690ArenaSegment&b){
    return a.bytes==b.bytes&&a.kind==b.kind&&a.access==b.access&&a.materializedContent==b.materializedContent&&
        a.contentFnv1a64==b.contentFnv1a64&&a.instrUnits==b.instrUnits&&a.codeDwords==b.codeDwords&&a.constLenVec4==b.constLenVec4&&
        a.descriptorCount==b.descriptorCount&&a.width==b.width&&a.height==b.height&&a.rowPitch==b.rowPitch&&a.arrayPitch==b.arrayPitch&&
        a.vertexCount==b.vertexCount&&a.vertexStride==b.vertexStride&&a.fenceValue==b.fenceValue&&a.pixelFormat==b.pixelFormat;
}
inline A690ArenaError arenaAddSegment(A690ArenaLayout &l,A690ArenaSegment s){
    if(!arenaValidKind(s.kind)||s.uses==0U||s.iova==0ULL||s.bytes==0ULL)return A690ArenaError::InvalidArgument;
    if(!isSupportedPixelFormat(s.pixelFormat))return A690ArenaError::InvalidArgument;
    if(s.kind!=A690ArenaKind::RenderTarget&&s.kind!=A690ArenaKind::TexState&&s.kind!=A690ArenaKind::TextureData&&s.pixelFormat!=PixelFormat::Rgba8Unorm)return A690ArenaError::InvalidArgument;
    if(s.access!=arenaKindAccess(s.kind))return A690ArenaError::PermissionDenied;
    if(s.iova>kBatchIovaLimit||s.bytes>kBatchIovaLimit||s.iova>kBatchIovaLimit-s.bytes)return A690ArenaError::RangeOverflow;
    const uint32_t a=arenaMinAlignment(s.kind);if(a==0U||(s.iova&(uint64_t(a)-1ULL))!=0ULL)return A690ArenaError::BadAlignment;
    const bool known=s.kind==A690ArenaKind::Code||s.kind==A690ArenaKind::CsDescriptors||s.kind==A690ArenaKind::TexState;
    if(s.materializedContent!=known)return A690ArenaError::MaterializationMismatch;
    if(!known&&s.contentFnv1a64!=0ULL)return A690ArenaError::MaterializationMismatch;
    const uint64_t end=s.iova+s.bytes;
    for(uint32_t i=0;i<l.segmentCount;++i){
        const A690ArenaSegment&q=l.segments[i];
        if(q.iova==s.iova){if(!arenaSameMetadata(q,s))return A690ArenaError::Conflict;l.segments[i].uses|=s.uses;return A690ArenaError::Ok;}
        const uint64_t qend=q.iova+q.bytes;
        if(s.iova<qend&&q.iova<end)return A690ArenaError::Overlap;
    }
    if(l.segmentCount>=kA690ArenaMaxSegments)return A690ArenaError::TooManySegments;
    if((s.bytes&(kA690ArenaPageBytes-1ULL))!=0ULL&&s.bytes>UINT64_MAX-(kA690ArenaPageBytes-1ULL))return A690ArenaError::RangeOverflow;
    const uint64_t rounded=(s.bytes+kA690ArenaPageBytes-1ULL)&~(kA690ArenaPageBytes-1ULL);
    const uint64_t off=(l.packedBytes+kA690ArenaPageBytes-1ULL)&~(kA690ArenaPageBytes-1ULL);
    if(rounded>UINT64_MAX-off)return A690ArenaError::RangeOverflow;
    s.bufferOffset=off;l.segments[l.segmentCount++]=s;l.packedBytes=off+rounded;return A690ArenaError::Ok;
}
inline A690ArenaError arenaEnsure(A690ArenaError e){return e;}
inline uint64_t arenaPaddedCodeFnv(const uint32_t *words,uint32_t dwords,uint64_t reservedBytes){
    uint64_t h=14695981039346656037ULL;h=arenaFnvBytes(h,words,size_t(dwords)*4U);
    for(uint64_t i=uint64_t(dwords)*4ULL;i<reservedBytes;i+=4U){h=arenaFnvWord(h,0U);}return h;
}
inline uint64_t arenaSsboTableFnv(const SsboBuffer *ssbos,uint32_t count){
    uint64_t h=14695981039346656037ULL;
    for(uint32_t i=0;i<count;++i){uint32_t d[16];gaokun::a690::compute::encodeValidatedR32UintSsboDescriptor(d,ssbos[i]);h=arenaFnvBytes(h,d,sizeof(d));}
    return h;
}

// Build a deterministic Arena layout and materialize read-only known payloads.
// IOVAs come from the already validated NM8 plan (no silent relocation).  CPU
// backing is compact and 4 KiB aligned per segment.  On any error layout is
// cleared and the caller's memory buffer is not touched.
inline A690ArenaError materializeA690ArenaImpl(const A690WirePlan &plan,A690ArenaLayout &layout,uint8_t *memory,size_t memoryBytes){
    arenaClearLayout(layout);
    if(memory==nullptr)return A690ArenaError::InvalidArgument;
    const A690BatchSubmission view=plan.submission();
    if(plan.opCount==0U||plan.opCount>kMaxBatchOps||plan.view.opCount!=plan.opCount||view.chipId!=kChipIdA690)return A690ArenaError::InvalidPlan;
    if(view.ccuScratchIova==0ULL||view.fenceIova==0ULL||(view.ccuScratchIova&7ULL)!=0ULL||(view.fenceIova&7ULL)!=0ULL||view.ccuScratchIova==view.fenceIova)return A690ArenaError::InvalidPlan;
    for(uint32_t i=0;i<plan.opCount;++i){
        const BatchOp&o=plan.ops[i];A690ArenaError ae=A690ArenaError::Ok;
        if(o.kind==BatchOpKind::Compute){
            if(o.compute==nullptr)return A690ArenaError::InvalidPlan;
            ComputeSubmission c=*o.compute;c.fenceIova=view.fenceIova;c.fenceValue=view.fenceValue;c.fenceIrq=view.fenceIrq;
            size_t required=0U;if(gaokun::a690::compute::validateComputeSubmission(c,required)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
            A690ArenaSegment s{};s.iova=c.shaderIova;s.bytes=uint64_t(c.shader.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseCsCode;s.materializedContent=true;
            s.instrUnits=c.shader.instrLen;s.codeDwords=c.shaderDwords;s.constLenVec4=c.shader.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(c.shaderCode,c.shaderDwords,s.bytes);
            if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
            s=A690ArenaSegment{};s.iova=c.descriptorTableIova;s.bytes=uint64_t(c.ssboCount)*64ULL;s.kind=A690ArenaKind::CsDescriptors;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseCsDescriptors;s.materializedContent=true;s.descriptorCount=c.ssboCount;s.contentFnv1a64=arenaSsboTableFnv(c.ssbos,c.ssboCount);
            if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
            for(uint32_t k=0;k<c.ssboCount;++k){s=A690ArenaSegment{};s.iova=c.ssbos[k].iova;s.bytes=c.ssbos[k].sizeBytes;s.kind=A690ArenaKind::Ssbo;s.access=A690ArenaAccess::ReadWrite;s.uses=kArenaUseCsSsbo;if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;}
        } else if(o.kind==BatchOpKind::SolidTriangle||o.kind==BatchOpKind::TexturedQuad){
            uint64_t vsIova=0ULL,fsIova=0ULL,rtIova=0ULL;uint32_t vsDwords=0U,fsDwords=0U,rtBytes=0U,width=0U,height=0U;const uint32_t *vsCode=nullptr,*fsCode=nullptr;
            if(o.kind==BatchOpKind::SolidTriangle){
                if(o.solid==nullptr)return A690ArenaError::InvalidPlan;
                GraphicsSubmission g=*o.solid;g.fenceIova=view.fenceIova;g.fenceValue=view.fenceValue;g.ccuScratchIova=view.ccuScratchIova;
                if(gaokun::a690::metal::validateGraphicsSubmission(g)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
                vsIova=g.vsIova;fsIova=g.fsIova;rtIova=g.rtIova;vsDwords=uint32_t(g.vsDwords);fsDwords=uint32_t(g.fsDwords);rtBytes=g.rtArrayPitchBytes;width=g.width;height=g.height;vsCode=g.vsCode;fsCode=g.fsCode;
                A690ArenaSegment s{};s.iova=vsIova;s.bytes=uint64_t(g.vs.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseVsCode;s.materializedContent=true;s.instrUnits=g.vs.instrLen;s.codeDwords=vsDwords;s.constLenVec4=g.vs.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(vsCode,vsDwords,s.bytes);
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=fsIova;s.bytes=uint64_t(g.fs.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseFsCode;s.materializedContent=true;s.instrUnits=g.fs.instrLen;s.codeDwords=fsDwords;s.constLenVec4=g.fs.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(fsCode,fsDwords,s.bytes);
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
            } else {
                if(o.quad==nullptr)return A690ArenaError::InvalidPlan;
                TexturedQuadSubmission q=*o.quad;q.fenceIova=view.fenceIova;q.fenceValue=view.fenceValue;q.ccuScratchIova=view.ccuScratchIova;
                if(gaokun::a690::metal::validateTexturedQuadSubmission(q)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
                if(gaokun::a690::metal::verifyA690Texture2DLinearRgba8Descriptor(q.texState,kTextureDescriptorDwords,q.texture)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
                if(gaokun::a690::metal::verifyA690Sampler2DDescriptor(q.texState+kTextureDescriptorDwords,kSamplerDescriptorDwords,q.sampler)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
                vsIova=q.vsIova;fsIova=q.fsIova;rtIova=q.rtIova;vsDwords=uint32_t(q.vsDwords);fsDwords=uint32_t(q.fsDwords);rtBytes=q.rtArrayPitchBytes;width=q.width;height=q.height;vsCode=q.vsCode;fsCode=q.fsCode;
                A690ArenaSegment s{};s.iova=vsIova;s.bytes=uint64_t(q.vs.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseVsCode;s.materializedContent=true;s.instrUnits=q.vs.instrLen;s.codeDwords=vsDwords;s.constLenVec4=q.vs.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(vsCode,vsDwords,s.bytes);
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=fsIova;s.bytes=uint64_t(q.fs.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseFsCode;s.materializedContent=true;s.instrUnits=q.fs.instrLen;s.codeDwords=fsDwords;s.constLenVec4=q.fs.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(fsCode,fsDwords,s.bytes);
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=q.texStateIova;s.bytes=uint64_t(kVaryingTextureStateDwords)*4ULL;s.kind=A690ArenaKind::TexState;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseTexState;s.materializedContent=true;s.instrUnits=kVaryingTextureStateDwords;s.contentFnv1a64=arenaFnvStorage(q.texState,size_t(kVaryingTextureStateDwords)*4U);s.pixelFormat=q.texture.format;
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=q.texture.iova;s.bytes=gaokun::a690::metal::texturedTextureRegionBytes(q.texture);s.kind=A690ArenaKind::TextureData;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseTextureData;s.width=q.texture.width;s.height=q.texture.height;s.rowPitch=q.texture.pitchBytes;s.arrayPitch=s.bytes;s.pixelFormat=q.texture.format;
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=q.vboIova;s.bytes=q.vboSize;s.kind=A690ArenaKind::Vbo;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseVbo;s.vertexCount=q.vertexCount;s.vertexStride=q.vertexStride;
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
            }
            A690ArenaSegment rt{};rt.pixelFormat=o.kind==BatchOpKind::SolidTriangle?o.solid->rtFormat:o.quad->rtFormat;rt.kind=A690ArenaKind::RenderTarget;rt.access=A690ArenaAccess::RenderWrite;rt.uses=kArenaUseRenderTarget;rt.iova=rtIova;rt.bytes=rtBytes;rt.width=width;rt.height=height;rt.rowPitch=width*4U;rt.arrayPitch=rtBytes;
            if((ae=arenaAddSegment(layout,rt))!=A690ArenaError::Ok)return ae;
        } else return A690ArenaError::InvalidPlan;
    }
    A690ArenaSegment s{};s.kind=A690ArenaKind::Fence;s.access=A690ArenaAccess::ReadWrite;s.uses=kArenaUseFence;s.iova=view.fenceIova;s.bytes=8ULL;s.fenceValue=view.fenceValue;A690ArenaError ae=arenaAddSegment(layout,s);if(ae!=A690ArenaError::Ok)return ae;
    // A pure-compute batch emits no CCU clean/invalidate events, so its only writable shared region is the final fence. Materialize the CCU scratch segment only when a graphics op actually emits CCU event references; otherwise it would be an unreferenced Arena segment and NM9 verification must reject it. Graphics-bearing batches retain the exact previous layout/frameTag.
    bool usesCcu=false;for(uint32_t i=0;i<plan.opCount;++i)if(plan.ops[i].kind!=BatchOpKind::Compute){usesCcu=true;break;}
    if(usesCcu){s=A690ArenaSegment{};s.kind=A690ArenaKind::CcuScratch;s.access=A690ArenaAccess::ReadWrite;s.uses=kArenaUseCcuScratch;s.iova=view.ccuScratchIova;s.bytes=8ULL;ae=arenaAddSegment(layout,s);if(ae!=A690ArenaError::Ok)return ae;}
    if(layout.packedBytes>size_t(memoryBytes)){arenaClearLayout(layout);return A690ArenaError::BufferTooSmall;}
    __builtin_memset(memory,0,size_t(layout.packedBytes));
    for(uint32_t i=0;i<plan.opCount;++i){
        const BatchOp&o=plan.ops[i];
        if(o.kind==BatchOpKind::Compute){const ComputeSubmission&c=*o.compute;for(uint32_t k=0;k<layout.segmentCount;++k){A690ArenaSegment&g=layout.segments[k];if(g.kind==A690ArenaKind::Code&&g.iova==c.shaderIova){__builtin_memcpy(memory+g.bufferOffset,c.shaderCode,size_t(c.shaderDwords)*4U);}else if(g.kind==A690ArenaKind::CsDescriptors&&g.iova==c.descriptorTableIova){for(uint32_t j=0;j<c.ssboCount;++j){uint32_t d[16];gaokun::a690::compute::encodeValidatedR32UintSsboDescriptor(d,c.ssbos[j]);__builtin_memcpy(memory+g.bufferOffset+size_t(j)*64U,d,64U);}}}}
        else if(o.kind==BatchOpKind::SolidTriangle){const GraphicsSubmission&g=*o.solid;for(uint32_t k=0;k<layout.segmentCount;++k){A690ArenaSegment&s=layout.segments[k];if(s.kind==A690ArenaKind::Code&&s.iova==g.vsIova)__builtin_memcpy(memory+s.bufferOffset,g.vsCode,size_t(g.vsDwords)*4U);else if(s.kind==A690ArenaKind::Code&&s.iova==g.fsIova)__builtin_memcpy(memory+s.bufferOffset,g.fsCode,size_t(g.fsDwords)*4U);}}
        else if(o.kind==BatchOpKind::TexturedQuad){const TexturedQuadSubmission&q=*o.quad;for(uint32_t k=0;k<layout.segmentCount;++k){A690ArenaSegment&g=layout.segments[k];if(g.kind==A690ArenaKind::Code&&g.iova==q.vsIova)__builtin_memcpy(memory+g.bufferOffset,q.vsCode,size_t(q.vsDwords)*4U);else if(g.kind==A690ArenaKind::Code&&g.iova==q.fsIova)__builtin_memcpy(memory+g.bufferOffset,q.fsCode,size_t(q.fsDwords)*4U);else if(g.kind==A690ArenaKind::TexState&&g.iova==q.texStateIova)__builtin_memcpy(memory+g.bufferOffset,q.texState,size_t(kVaryingTextureStateDwords)*4U);}}
    }
    uint64_t frame=14695981039346656037ULL;uint32_t mc=0U;
    for(uint32_t i=0;i<layout.segmentCount;++i){A690ArenaSegment&g=layout.segments[i];
        if(g.materializedContent){const uint64_t actual=arenaFnvStorage(memory+g.bufferOffset,size_t(g.bytes));if(actual!=g.contentFnv1a64){arenaClearLayout(layout);return A690ArenaError::MaterializationMismatch;}++mc;}
        frame=arenaFnvWord(frame,uint32_t(g.iova));frame=arenaFnvWord(frame,uint32_t(g.iova>>32U));frame=arenaFnvWord(frame,uint32_t(g.bytes));frame=arenaFnvWord(frame,uint32_t(g.bytes>>32U));frame=arenaFnvWord(frame,uint32_t(g.uses));frame=arenaFnvWord(frame,uint32_t(g.kind));frame=arenaFnvWord(frame,uint32_t(g.access));
    }
    layout.magic=kA690ArenaMagic;layout.version=kA690ArenaVersion;layout.materializedCount=mc;layout.materialized=memory;layout.materializedBytes=size_t(layout.packedBytes);layout.frameTag=frame;return A690ArenaError::Ok;
}

// Public fail-closed wrapper: even a late capacity/conflict/alignment error
// clears the layout, leaving only the caller's backing bytes as they were.
inline A690ArenaError materializeA690Arena(const A690WirePlan &plan,A690ArenaLayout &layout,uint8_t *memory,size_t memoryBytes){
    const A690ArenaError e=materializeA690ArenaImpl(plan,layout,memory,memoryBytes);
    if(e!=A690ArenaError::Ok)arenaClearLayout(layout);
    return e;
}

inline bool arenaByteRangesOverlap(const void *a,size_t an,const void *b,size_t bn){
    if(a==nullptr||b==nullptr||an==0U||bn==0U)return false;
    const uintptr_t ap=reinterpret_cast<uintptr_t>(a),bp=reinterpret_cast<uintptr_t>(b);
    return ap<=bp?bp-ap<an:ap-bp<bn;
}
// Additive NM13 zero-staging split materializer. Legacy materializeA690Arena
// and all old metadata/Arena behavior are unchanged.
inline A690ArenaError materializeA690ArenaSplitImpl(const A690WirePlan &plan,A690ArenaLayout &layout,uint8_t *roMemory,size_t roMemoryBytes,uint8_t *rwMemory,size_t rwMemoryBytes){
    arenaClearLayout(layout);
    if(roMemory==nullptr||rwMemory==nullptr||arenaByteRangesOverlap(roMemory,roMemoryBytes,rwMemory,rwMemoryBytes))return A690ArenaError::InvalidArgument;
    if((reinterpret_cast<uintptr_t>(roMemory)&3U)!=0U||(reinterpret_cast<uintptr_t>(rwMemory)&3U)!=0U)return A690ArenaError::InvalidArgument;
    const A690BatchSubmission view=plan.submission();
    if(plan.opCount==0U||plan.opCount>kMaxBatchOps||plan.view.opCount!=plan.opCount||view.chipId!=kChipIdA690)return A690ArenaError::InvalidPlan;
    if(view.ccuScratchIova==0ULL||view.fenceIova==0ULL||(view.ccuScratchIova&7ULL)!=0ULL||(view.fenceIova&7ULL)!=0ULL||view.ccuScratchIova==view.fenceIova)return A690ArenaError::InvalidPlan;
    for(uint32_t i=0;i<plan.opCount;++i){
        const BatchOp&o=plan.ops[i];A690ArenaError ae=A690ArenaError::Ok;
        if(o.kind==BatchOpKind::Compute){
            if(o.compute==nullptr)return A690ArenaError::InvalidPlan;
            ComputeSubmission c=*o.compute;c.fenceIova=view.fenceIova;c.fenceValue=view.fenceValue;c.fenceIrq=view.fenceIrq;
            size_t required=0U;if(gaokun::a690::compute::validateComputeSubmission(c,required)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
            A690ArenaSegment s{};s.iova=c.shaderIova;s.bytes=uint64_t(c.shader.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseCsCode;s.materializedContent=true;
            s.instrUnits=c.shader.instrLen;s.codeDwords=c.shaderDwords;s.constLenVec4=c.shader.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(c.shaderCode,c.shaderDwords,s.bytes);
            if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
            s=A690ArenaSegment{};s.iova=c.descriptorTableIova;s.bytes=uint64_t(c.ssboCount)*64ULL;s.kind=A690ArenaKind::CsDescriptors;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseCsDescriptors;s.materializedContent=true;s.descriptorCount=c.ssboCount;s.contentFnv1a64=arenaSsboTableFnv(c.ssbos,c.ssboCount);
            if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
            for(uint32_t k=0;k<c.ssboCount;++k){s=A690ArenaSegment{};s.iova=c.ssbos[k].iova;s.bytes=c.ssbos[k].sizeBytes;s.kind=A690ArenaKind::Ssbo;s.access=A690ArenaAccess::ReadWrite;s.uses=kArenaUseCsSsbo;if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;}
        } else if(o.kind==BatchOpKind::SolidTriangle||o.kind==BatchOpKind::TexturedQuad){
            uint64_t vsIova=0ULL,fsIova=0ULL,rtIova=0ULL;uint32_t vsDwords=0U,fsDwords=0U,rtBytes=0U,width=0U,height=0U;const uint32_t *vsCode=nullptr,*fsCode=nullptr;
            if(o.kind==BatchOpKind::SolidTriangle){
                if(o.solid==nullptr)return A690ArenaError::InvalidPlan;
                GraphicsSubmission g=*o.solid;g.fenceIova=view.fenceIova;g.fenceValue=view.fenceValue;g.ccuScratchIova=view.ccuScratchIova;
                if(gaokun::a690::metal::validateGraphicsSubmission(g)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
                vsIova=g.vsIova;fsIova=g.fsIova;rtIova=g.rtIova;vsDwords=uint32_t(g.vsDwords);fsDwords=uint32_t(g.fsDwords);rtBytes=g.rtArrayPitchBytes;width=g.width;height=g.height;vsCode=g.vsCode;fsCode=g.fsCode;
                A690ArenaSegment s{};s.iova=vsIova;s.bytes=uint64_t(g.vs.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseVsCode;s.materializedContent=true;s.instrUnits=g.vs.instrLen;s.codeDwords=vsDwords;s.constLenVec4=g.vs.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(vsCode,vsDwords,s.bytes);
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=fsIova;s.bytes=uint64_t(g.fs.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseFsCode;s.materializedContent=true;s.instrUnits=g.fs.instrLen;s.codeDwords=fsDwords;s.constLenVec4=g.fs.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(fsCode,fsDwords,s.bytes);
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
            } else {
                if(o.quad==nullptr)return A690ArenaError::InvalidPlan;
                TexturedQuadSubmission q=*o.quad;q.fenceIova=view.fenceIova;q.fenceValue=view.fenceValue;q.ccuScratchIova=view.ccuScratchIova;
                if(gaokun::a690::metal::validateTexturedQuadSubmission(q)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
                if(gaokun::a690::metal::verifyA690Texture2DLinearRgba8Descriptor(q.texState,kTextureDescriptorDwords,q.texture)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
                if(gaokun::a690::metal::verifyA690Sampler2DDescriptor(q.texState+kTextureDescriptorDwords,kSamplerDescriptorDwords,q.sampler)!=TargetError::Ok)return A690ArenaError::InvalidPlan;
                vsIova=q.vsIova;fsIova=q.fsIova;rtIova=q.rtIova;vsDwords=uint32_t(q.vsDwords);fsDwords=uint32_t(q.fsDwords);rtBytes=q.rtArrayPitchBytes;width=q.width;height=q.height;vsCode=q.vsCode;fsCode=q.fsCode;
                A690ArenaSegment s{};s.iova=vsIova;s.bytes=uint64_t(q.vs.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseVsCode;s.materializedContent=true;s.instrUnits=q.vs.instrLen;s.codeDwords=vsDwords;s.constLenVec4=q.vs.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(vsCode,vsDwords,s.bytes);
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=fsIova;s.bytes=uint64_t(q.fs.instrLen)*128ULL;s.kind=A690ArenaKind::Code;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseFsCode;s.materializedContent=true;s.instrUnits=q.fs.instrLen;s.codeDwords=fsDwords;s.constLenVec4=q.fs.constLenVec4;s.contentFnv1a64=arenaPaddedCodeFnv(fsCode,fsDwords,s.bytes);
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=q.texStateIova;s.bytes=uint64_t(kVaryingTextureStateDwords)*4ULL;s.kind=A690ArenaKind::TexState;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseTexState;s.materializedContent=true;s.instrUnits=kVaryingTextureStateDwords;s.contentFnv1a64=arenaFnvStorage(q.texState,size_t(kVaryingTextureStateDwords)*4U);s.pixelFormat=q.texture.format;
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=q.texture.iova;s.bytes=gaokun::a690::metal::texturedTextureRegionBytes(q.texture);s.kind=A690ArenaKind::TextureData;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseTextureData;s.width=q.texture.width;s.height=q.texture.height;s.rowPitch=q.texture.pitchBytes;s.arrayPitch=s.bytes;s.pixelFormat=q.texture.format;
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
                s=A690ArenaSegment{};s.iova=q.vboIova;s.bytes=q.vboSize;s.kind=A690ArenaKind::Vbo;s.access=A690ArenaAccess::ReadOnly;s.uses=kArenaUseVbo;s.vertexCount=q.vertexCount;s.vertexStride=q.vertexStride;
                if((ae=arenaAddSegment(layout,s))!=A690ArenaError::Ok)return ae;
            }
            A690ArenaSegment rt{};rt.pixelFormat=o.kind==BatchOpKind::SolidTriangle?o.solid->rtFormat:o.quad->rtFormat;rt.kind=A690ArenaKind::RenderTarget;rt.access=A690ArenaAccess::RenderWrite;rt.uses=kArenaUseRenderTarget;rt.iova=rtIova;rt.bytes=rtBytes;rt.width=width;rt.height=height;rt.rowPitch=width*4U;rt.arrayPitch=rtBytes;
            if((ae=arenaAddSegment(layout,rt))!=A690ArenaError::Ok)return ae;
        } else return A690ArenaError::InvalidPlan;
    }
    A690ArenaSegment s{};s.kind=A690ArenaKind::Fence;s.access=A690ArenaAccess::ReadWrite;s.uses=kArenaUseFence;s.iova=view.fenceIova;s.bytes=8ULL;s.fenceValue=view.fenceValue;A690ArenaError ae=arenaAddSegment(layout,s);if(ae!=A690ArenaError::Ok)return ae;
    // A pure-compute batch emits no CCU clean/invalidate events, so its only writable shared region is the final fence. Materialize the CCU scratch segment only when a graphics op actually emits CCU event references; otherwise it would be an unreferenced Arena segment and NM9 verification must reject it. Graphics-bearing batches retain the exact previous layout/frameTag.
    bool usesCcu=false;for(uint32_t i=0;i<plan.opCount;++i)if(plan.ops[i].kind!=BatchOpKind::Compute){usesCcu=true;break;}
    if(usesCcu){s=A690ArenaSegment{};s.kind=A690ArenaKind::CcuScratch;s.access=A690ArenaAccess::ReadWrite;s.uses=kArenaUseCcuScratch;s.iova=view.ccuScratchIova;s.bytes=8ULL;ae=arenaAddSegment(layout,s);if(ae!=A690ArenaError::Ok)return ae;}
    if(roMemoryBytes==0U||rwMemoryBytes==0U||(roMemoryBytes&(kA690ArenaPageBytes-1ULL))!=0U||(rwMemoryBytes&(kA690ArenaPageBytes-1ULL))!=0U){arenaClearLayout(layout);return A690ArenaError::InvalidArgument;}
    if(layout.packedBytes>uint64_t(roMemoryBytes)+uint64_t(rwMemoryBytes)||layout.packedBytes<uint64_t(roMemoryBytes)){arenaClearLayout(layout);return A690ArenaError::BufferTooSmall;}
    // NM13 split contract: the complete logical packed image is RO[0..roMemoryBytes)
    // followed by RW[0..packedBytes-roMemoryBytes). Known RO payloads must fit
    // the RO BO; mutable placeholders never receive staging copies here.
    for(uint32_t i=0;i<layout.segmentCount;++i){const A690ArenaSegment&g=layout.segments[i];if(g.materializedContent&&(g.bufferOffset>uint64_t(roMemoryBytes)||g.bytes>uint64_t(roMemoryBytes)-g.bufferOffset)){arenaClearLayout(layout);return A690ArenaError::PermissionDenied;}}
    __builtin_memset(roMemory,0,roMemoryBytes);
    __builtin_memset(rwMemory,0,size_t(layout.packedBytes-uint64_t(roMemoryBytes)));
    auto memoryAt=[&](uint64_t offset)->uint8_t*{return offset<uint64_t(roMemoryBytes)?roMemory+offset:rwMemory+(offset-uint64_t(roMemoryBytes));};
    for(uint32_t i=0;i<plan.opCount;++i){
        const BatchOp&o=plan.ops[i];
        if(o.kind==BatchOpKind::Compute){const ComputeSubmission&c=*o.compute;for(uint32_t k=0;k<layout.segmentCount;++k){A690ArenaSegment&g=layout.segments[k];if(g.kind==A690ArenaKind::Code&&g.iova==c.shaderIova){__builtin_memcpy(memoryAt(g.bufferOffset),c.shaderCode,size_t(c.shaderDwords)*4U);}else if(g.kind==A690ArenaKind::CsDescriptors&&g.iova==c.descriptorTableIova){for(uint32_t j=0;j<c.ssboCount;++j){uint32_t d[16];gaokun::a690::compute::encodeValidatedR32UintSsboDescriptor(d,c.ssbos[j]);__builtin_memcpy(memoryAt(g.bufferOffset)+size_t(j)*64U,d,64U);}}}}
        else if(o.kind==BatchOpKind::SolidTriangle){const GraphicsSubmission&g=*o.solid;for(uint32_t k=0;k<layout.segmentCount;++k){A690ArenaSegment&s=layout.segments[k];if(s.kind==A690ArenaKind::Code&&s.iova==g.vsIova)__builtin_memcpy(memoryAt(s.bufferOffset),g.vsCode,size_t(g.vsDwords)*4U);else if(s.kind==A690ArenaKind::Code&&s.iova==g.fsIova)__builtin_memcpy(memoryAt(s.bufferOffset),g.fsCode,size_t(g.fsDwords)*4U);}}
        else if(o.kind==BatchOpKind::TexturedQuad){const TexturedQuadSubmission&q=*o.quad;for(uint32_t k=0;k<layout.segmentCount;++k){A690ArenaSegment&g=layout.segments[k];if(g.kind==A690ArenaKind::Code&&g.iova==q.vsIova)__builtin_memcpy(memoryAt(g.bufferOffset),q.vsCode,size_t(q.vsDwords)*4U);else if(g.kind==A690ArenaKind::Code&&g.iova==q.fsIova)__builtin_memcpy(memoryAt(g.bufferOffset),q.fsCode,size_t(q.fsDwords)*4U);else if(g.kind==A690ArenaKind::TexState&&g.iova==q.texStateIova)__builtin_memcpy(memoryAt(g.bufferOffset),q.texState,size_t(kVaryingTextureStateDwords)*4U);}}
    }
    uint64_t frame=14695981039346656037ULL;uint32_t mc=0U;
    for(uint32_t i=0;i<layout.segmentCount;++i){A690ArenaSegment&g=layout.segments[i];
        if(g.materializedContent){const uint64_t actual=arenaFnvStorage(memoryAt(g.bufferOffset),size_t(g.bytes));if(actual!=g.contentFnv1a64){arenaClearLayout(layout);return A690ArenaError::MaterializationMismatch;}++mc;}
        frame=arenaFnvWord(frame,uint32_t(g.iova));frame=arenaFnvWord(frame,uint32_t(g.iova>>32U));frame=arenaFnvWord(frame,uint32_t(g.bytes));frame=arenaFnvWord(frame,uint32_t(g.bytes>>32U));frame=arenaFnvWord(frame,uint32_t(g.uses));frame=arenaFnvWord(frame,uint32_t(g.kind));frame=arenaFnvWord(frame,uint32_t(g.access));
    }
    layout.magic=kA690ArenaMagic;layout.version=kA690ArenaVersion;layout.materializedCount=mc;layout.materialized=roMemory;layout.materializedBytes=roMemoryBytes;layout.frameTag=frame;return A690ArenaError::Ok;
}

inline A690ArenaError materializeA690ArenaSplit(const A690WirePlan &plan,A690ArenaLayout &layout,uint8_t *roMemory,size_t roMemoryBytes,uint8_t *rwMemory,size_t rwMemoryBytes){
    const A690ArenaError e=materializeA690ArenaSplitImpl(plan,layout,roMemory,roMemoryBytes,rwMemory,rwMemoryBytes);
    if(e!=A690ArenaError::Ok)arenaClearLayout(layout);
    return e;
}

struct A690ArenaScan {
    const A690ArenaLayout *layout=nullptr;
    uint8_t *seen=nullptr;
    uint32_t boundVs=UINT32_MAX,boundFs=UINT32_MAX,boundCs=UINT32_MAX,boundDesc=UINT32_MAX,boundVbo=UINT32_MAX,boundRt=UINT32_MAX;
    uint32_t rawVsInstr=0U,rawFsInstr=0U,rawCsInstr=0U,rawDescCount=0U;
    // Per-operation MRT format state. Each graphics op begins with the
    // common 0xaaf2 restore and emits its own 0x8822 packet. Binding records
    // that this op was checked, so a following compute op cannot inherit it.
    uint32_t rawRbMrtBufInfo=0U;bool rawRbMrtSeen=false,rbMrtOpValidated=false,anyRbMrtBinding=false;
    uint64_t rawRowPitch=0ULL,rawArrayPitch=0ULL;
    uint32_t iovaReferences=0U,eventWrites=0U,fenceWrites=0U,descriptorChecks=0U;
    // NM13 additive split-view fields; zero for every legacy verifier scan.
    bool splitMemory=false; size_t splitFirstBytes=0U,splitSecondBytes=0U; const uint8_t *splitSecond=nullptr;
};
inline uint32_t arenaLookupExact(const A690ArenaLayout &l,uint64_t iova){for(uint32_t i=0;i<l.segmentCount;++i)if(l.segments[i].iova==iova)return i;return UINT32_MAX;}
inline bool arenaContainsInterior(const A690ArenaLayout &l,uint64_t iova){for(uint32_t i=0;i<l.segmentCount;++i){const A690ArenaSegment&s=l.segments[i];if(iova>s.iova&&iova<s.iova+s.bytes)return true;}return false;}
inline A690ArenaError arenaUseExact(A690ArenaScan &sc,uint64_t iova,A690ArenaKind kind,uint32_t use,A690ArenaAccess access,uint32_t *indexOut=nullptr){
    const A690ArenaLayout&l=*sc.layout;uint32_t ix=arenaLookupExact(l,iova);
    if(ix==UINT32_MAX){if(arenaContainsInterior(l,iova))return A690ArenaError::NotSegmentStart;return A690ArenaError::UnknownIova;}
    const A690ArenaSegment&s=l.segments[ix];if(s.kind!=kind)return A690ArenaError::KindMismatch;
    if((s.uses&use)==0U||s.access!=access)return A690ArenaError::PermissionDenied;
    sc.seen[ix]=1U;++sc.iovaReferences;if(indexOut!=nullptr)*indexOut=ix;return A690ArenaError::Ok;
}

inline A690ArenaError arenaCheckLayout(const A690ArenaLayout &l,uint32_t &known,uint32_t &placeholder){
    known=0U;placeholder=0U;
    if(l.magic!=kA690ArenaMagic||l.version!=kA690ArenaVersion)return A690ArenaError::InvalidLayout;
    if(l.segmentCount==0U||l.segmentCount>kA690ArenaMaxSegments)return A690ArenaError::InvalidLayout;
    if(l.materialized==nullptr||l.materializedBytes!=size_t(l.packedBytes)||l.packedBytes==0ULL||(l.packedBytes&(kA690ArenaPageBytes-1ULL))!=0ULL)return A690ArenaError::InvalidLayout;
    for(uint32_t i=0;i<l.segmentCount;++i){
        const A690ArenaSegment&s=l.segments[i];
        if(!arenaValidKind(s.kind)||s.uses==0U||(s.uses&~uint32_t(0x7ffU))!=0U)return A690ArenaError::InvalidLayout;
        if(!isSupportedPixelFormat(s.pixelFormat))return A690ArenaError::InvalidLayout;
        if(s.kind!=A690ArenaKind::RenderTarget&&s.kind!=A690ArenaKind::TexState&&s.kind!=A690ArenaKind::TextureData&&s.pixelFormat!=PixelFormat::Rgba8Unorm)return A690ArenaError::InvalidLayout;
        if(s.access!=arenaKindAccess(s.kind))return A690ArenaError::PermissionDenied;
        if(s.iova==0ULL||s.bytes==0ULL||s.iova>kBatchIovaLimit||s.bytes>kBatchIovaLimit||s.iova>kBatchIovaLimit-s.bytes)return A690ArenaError::RangeOverflow;
        const uint32_t a=arenaMinAlignment(s.kind);if((s.iova&(uint64_t(a)-1ULL))!=0ULL)return A690ArenaError::BadAlignment;
        const bool isKnown=s.kind==A690ArenaKind::Code||s.kind==A690ArenaKind::CsDescriptors||s.kind==A690ArenaKind::TexState;
        if(s.materializedContent!=isKnown)return A690ArenaError::InvalidLayout;
        if((s.bufferOffset&(kA690ArenaPageBytes-1ULL))!=0ULL)return A690ArenaError::BadAlignment;
        if((s.bytes+kA690ArenaPageBytes-1ULL)&~(kA690ArenaPageBytes-1ULL)){const uint64_t rounded=(s.bytes+kA690ArenaPageBytes-1ULL)&~(kA690ArenaPageBytes-1ULL);if(rounded>l.packedBytes||s.bufferOffset>l.packedBytes-rounded)return A690ArenaError::RangeOverflow;}
        for(uint32_t j=0;j<i;++j){const A690ArenaSegment&q=l.segments[j];
            if(s.iova==q.iova)return A690ArenaError::LayoutOverlap;
            if(s.iova<q.iova+q.bytes&&q.iova<s.iova+s.bytes)return A690ArenaError::LayoutOverlap;
            if(s.bufferOffset==q.bufferOffset)return A690ArenaError::LayoutOverlap;
        }
        if(isKnown){const uint64_t actual=arenaFnvStorage(l.materialized+s.bufferOffset,size_t(s.bytes));if(actual!=s.contentFnv1a64)return A690ArenaError::ContentHashMismatch;++known;}
        else {if(s.contentFnv1a64!=0ULL)return A690ArenaError::MaterializationMismatch;++placeholder;}
    }
    if(l.materializedCount!=known)return A690ArenaError::InvalidLayout;
    return A690ArenaError::Ok;
}

// Parse the materialized 16-dword R32_UINT BUFFER descriptors and tie each
// embedded base/residual/element-count to one Arena SSBO segment.
inline A690ArenaError arenaCheckSsboTable(A690ArenaScan &sc,uint32_t tableIndex){
    const A690ArenaSegment&t=sc.layout->segments[tableIndex];
    if(t.kind!=A690ArenaKind::CsDescriptors||t.bytes!=uint64_t(t.descriptorCount)*64ULL||t.descriptorCount==0U)return A690ArenaError::DescriptorMismatch;
    if((t.uses&kArenaUseCsDescriptors)==0U)return A690ArenaError::PermissionDenied;
    for(uint32_t j=0;j<t.descriptorCount;++j){uint32_t d[16];__builtin_memcpy(d,sc.layout->materialized+t.bufferOffset+size_t(j)*64U,64U);
        if(d[0]!=0x12c0a880U||d[3]!=0U||(d[2]&0x7ff0ffffU)!=0x10U)return A690ArenaError::DescriptorMismatch;
        for(uint32_t k=6;k<16;++k)if(d[k]!=0U)return A690ArenaError::DescriptorMismatch;
        const uint32_t texel=(d[2]>>16U)&0xfU;if((d[2]&0x000f0000U)!=(texel<<16U))return A690ArenaError::DescriptorMismatch;
        const uint64_t base=uint64_t(d[4])|(uint64_t(d[5])<<32U);if(base==0ULL||(base&63ULL)!=0ULL||base>=kBatchIovaLimit)return A690ArenaError::DescriptorMismatch;
        const uint64_t iova=base+uint64_t(texel)*4ULL;const uint32_t ix=arenaLookupExact(*sc.layout,iova);
        if(ix==UINT32_MAX){if(arenaContainsInterior(*sc.layout,iova))return A690ArenaError::NotSegmentStart;return A690ArenaError::UnknownIova;}
        uint32_t bound=UINT32_MAX;A690ArenaError e=arenaUseExact(sc,iova,A690ArenaKind::Ssbo,kArenaUseCsSsbo,A690ArenaAccess::ReadWrite,&bound);if(e!=A690ArenaError::Ok)return e;
        const A690ArenaSegment&b=sc.layout->segments[bound];
        if(b.iova!=iova||base!=(iova&~63ULL)||texel!=uint32_t((iova&63ULL)/4ULL))return A690ArenaError::DescriptorMismatch;
        if(b.bytes%4ULL!=0ULL||d[1]==0U||uint64_t(d[1])!=b.bytes/4ULL)return A690ArenaError::LengthMismatch;
        ++sc.descriptorChecks;
    }
    return A690ArenaError::Ok;
}

// Validate the actual materialized texState (16-word texture + 4-word sampler).
inline A690ArenaError arenaCheckTexState(A690ArenaScan &sc,uint32_t texIndex){
    const A690ArenaSegment&ts=sc.layout->segments[texIndex];
    if(ts.kind!=A690ArenaKind::TexState||ts.bytes!=uint64_t(kVaryingTextureStateDwords)*4ULL)return A690ArenaError::DescriptorMismatch;
    if((ts.uses&kArenaUseTexState)==0U)return A690ArenaError::PermissionDenied;
    uint32_t w[kVaryingTextureStateDwords];__builtin_memcpy(w,sc.layout->materialized+ts.bufferOffset,sizeof(w));
    const uint64_t txIova=uint64_t(w[4])|(uint64_t(w[5]&0x1ffffU)<<32U);
    uint32_t txIndex=UINT32_MAX;A690ArenaError e=arenaUseExact(sc,txIova,A690ArenaKind::TextureData,kArenaUseTextureData,A690ArenaAccess::ReadOnly,&txIndex);if(e!=A690ArenaError::Ok)return e;
    const A690ArenaSegment&tx=sc.layout->segments[txIndex];
    // NM11: actual texState bytes must describe the declared format on both
    // the texture payload and state segment; expected format never derives
    // from the bytes being verified.
    if(ts.pixelFormat!=tx.pixelFormat||!isSupportedPixelFormat(ts.pixelFormat))return A690ArenaError::DescriptorMismatch;
    gaokun::a690::metal::Texture2DLinearRgba8Descriptor t{};t.iova=txIova;t.width=w[1]&0x7fffU;t.height=(w[1]>>15U)&0x3fffU;t.pitchBytes=tx.rowPitch;t.format=ts.pixelFormat;
    if((w[1]>>29U)!=0U||t.width==0U||t.height==0U||t.pitchBytes==0U||t.width!=tx.width||t.height!=tx.height||(t.pitchBytes&255U)!=0U)return A690ArenaError::DescriptorMismatch;
    if(gaokun::a690::metal::texturedTextureRegionBytes(t)!=tx.bytes||tx.bytes!=tx.arrayPitch)return A690ArenaError::LengthMismatch;
    uint32_t exp[16];gaokun::a690::metal::encodeValidatedTexture2DLinearRgba8(exp,t);for(uint32_t k=0;k<16U;++k)if(w[k]!=exp[k])return A690ArenaError::DescriptorMismatch;
    const uint32_t s0=w[16];if(!((s0==0x920U||s0==0x92aU)&&w[17]==0x000fff00U&&w[18]==0U&&w[19]==0U))return A690ArenaError::DescriptorMismatch;
    return A690ArenaError::Ok;
}

inline A690ArenaError verifyA690Pm4AgainstArena(const uint32_t *pm4,size_t dwords,const A690ArenaLayout &layout,A690ArenaVerification *out){
    A690ArenaVerification local{};A690ArenaVerification &rep=out?*out:local;rep=A690ArenaVerification{};
    if(pm4==nullptr||dwords==0U){rep.error=A690ArenaError::InvalidArgument;return rep.error;}
    uint32_t known=0U,placeholder=0U;A690ArenaError e=arenaCheckLayout(layout,known,placeholder);if(e!=A690ArenaError::Ok){rep.error=e;return e;}
    rep.segments=layout.segmentCount;rep.materializedSegmentsChecked=known;rep.placeholderSegments=placeholder;
    uint8_t seen[kA690ArenaMaxSegments]{};
    A690ArenaScan sc{};sc.layout=&layout;sc.seen=seen;
    auto fail=[&](A690ArenaError err)->A690ArenaError{rep.error=err;return err;};
    size_t i=0U;
    while(i<dwords){
        const uint32_t h=pm4[i];const uint32_t nib=h>>28U;
        if(nib==4U){
            const uint32_t reg=(h>>8U)&0x3ffffU,count=h&0x7fU;
            if(pm4Type4Header(reg,count)!=h)return fail(A690ArenaError::BadParity);
            if(i+1U+count>dwords)return fail(A690ArenaError::TruncatedPacket);
            const uint32_t *p=pm4+i+1U;++rep.packets;++rep.type4Packets;
            const uint64_t pair=uint64_t(p[0])|(uint64_t(p[1])<<32U);uint32_t ix=UINT32_MAX;
            if(reg==0xaaf2U){
                if(sc.rawRbMrtSeen&&!sc.rbMrtOpValidated)return fail(A690ArenaError::DescriptorMismatch);
                sc.rawRbMrtSeen=false;sc.rawRbMrtBufInfo=0U;sc.rbMrtOpValidated=false;
            }
            const bool isMrt=reg>=0x8825U&&reg<=0x885dU&&((reg-0x8825U)%8U)==0U;
            const bool isExtPair=reg>=0x8903U&&reg<=0x8918U&&((reg-0x8903U)%3U)==0U;
            if(reg==0xa9b4U||reg==0xa81cU||reg==0xa983U){
                if(count!=2U)return fail(A690ArenaError::InvalidBinding);
                const uint32_t use=reg==0xa9b4U?kArenaUseCsCode:(reg==0xa81cU?kArenaUseVsCode:kArenaUseFsCode);
                e=arenaUseExact(sc,pair,A690ArenaKind::Code,use,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);
                const A690ArenaSegment&s=layout.segments[ix];
                if(reg==0xa9b4U){if(sc.rawCsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundCs=ix;}
                else if(reg==0xa81cU){if(sc.rawVsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundVs=ix;}
                else {if(sc.rawFsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundFs=ix;}
            } else if(reg==0xa9f2U||reg==0xa9e0U||reg==0xa9e4U||reg==0xa010U) {
                if(count!=2U)return fail(A690ArenaError::InvalidBinding);
                if(reg==0xa9f2U){e=arenaUseExact(sc,pair,A690ArenaKind::CsDescriptors,kArenaUseCsDescriptors,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);sc.boundDesc=ix;}
                else if(reg==0xa010U){e=arenaUseExact(sc,pair,A690ArenaKind::Vbo,kArenaUseVbo,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);sc.boundVbo=ix;}
                else {uint32_t found=UINT32_MAX;for(uint32_t k=0;k<layout.segmentCount;++k){const A690ArenaSegment&s=layout.segments[k];if(s.kind==A690ArenaKind::TexState&&s.iova+(reg==0xa9e0U?64ULL:0ULL)==pair){found=k;break;}}
                    if(found==UINT32_MAX)return fail(arenaContainsInterior(layout,pair)?A690ArenaError::NotSegmentStart:A690ArenaError::UnknownIova);
                    const A690ArenaSegment&s=layout.segments[found];if(s.kind!=A690ArenaKind::TexState)return fail(A690ArenaError::KindMismatch);if((s.uses&kArenaUseTexState)==0U||s.access!=A690ArenaAccess::ReadOnly)return fail(A690ArenaError::PermissionDenied);seen[found]=1U;++sc.iovaReferences;sc.boundDesc=sc.boundDesc;
                }
            } else if(reg==0x8825U){
                if(count!=2U)return fail(A690ArenaError::InvalidBinding);
                e=arenaUseExact(sc,pair,A690ArenaKind::RenderTarget,kArenaUseRenderTarget,A690ArenaAccess::RenderWrite,&ix);if(e!=A690ArenaError::Ok)return fail(e);
                const A690ArenaSegment&s=layout.segments[ix];if(sc.rawRowPitch!=uint64_t(s.rowPitch)||sc.rawArrayPitch!=uint64_t(s.arrayPitch))return fail(A690ArenaError::StrideMismatch);
                if(!isSupportedPixelFormat(s.pixelFormat))return fail(A690ArenaError::DescriptorMismatch);
                // BGRA8 requires actual calibrated RB_MRT_BUF_INFO. RGBA8 keeps
                // legacy streams without it; if present it must describe RGBA8.
                if(s.pixelFormat==PixelFormat::Bgra8Unorm&&(!sc.rawRbMrtSeen||sc.rawRbMrtBufInfo!=kRbMrtBufInfoBgra8))return fail(A690ArenaError::DescriptorMismatch);
                if(s.pixelFormat==PixelFormat::Rgba8Unorm&&sc.rawRbMrtSeen)return fail(A690ArenaError::DescriptorMismatch);
                sc.boundRt=ix;sc.rbMrtOpValidated=true;sc.anyRbMrtBinding=true;
            } else if(reg==kRbMrtBufInfoReg){
                if(count!=1U)return fail(A690ArenaError::InvalidBinding);
                if(sc.rawRbMrtSeen)return fail(A690ArenaError::DescriptorMismatch);
                const uint32_t v=p[0];
                // Only explicit BGRA8 has a packet; RGBA8 uses the legacy absent form.
                if(v!=kRbMrtBufInfoBgra8)return fail(A690ArenaError::DescriptorMismatch);
                sc.rawRbMrtSeen=true;sc.rawRbMrtBufInfo=v;
            } else if(isMrt||isExtPair){
                if(count!=2U)return fail(A690ArenaError::InvalidBinding);if(pair!=0ULL)return fail(A690ArenaError::UnsupportedPacket);
            } else if(reg==0xa9bcU||reg==0xaa00U||reg==0xa824U||reg==0xab05U||reg==0xa012U||reg==0xa013U||reg==0xa090U||reg==0xa092U||reg==0xa091U||reg==0xa093U||reg==0x8823U||reg==0x8824U){
                if(count!=1U)return fail(A690ArenaError::InvalidBinding);const uint32_t val=p[0];
                if(reg==0xa9bcU){if(sc.boundCs!=UINT32_MAX&&val!=layout.segments[sc.boundCs].instrUnits)return fail(A690ArenaError::LengthMismatch);sc.rawCsInstr=val;}
                else if(reg==0xa824U){sc.rawVsInstr=val;}
                else if(reg==0xab05U){sc.rawFsInstr=val;}
                else if(reg==0xaa00U){sc.rawDescCount=val;if(sc.boundDesc!=UINT32_MAX&&val!=layout.segments[sc.boundDesc].descriptorCount)return fail(A690ArenaError::LengthMismatch);}
                else if(reg==0xa012U){if(sc.boundVbo==UINT32_MAX||val==0U||uint64_t(val)!=layout.segments[sc.boundVbo].bytes)return fail(A690ArenaError::LengthMismatch);}
                else if(reg==0xa013U){if(sc.boundVbo==UINT32_MAX||val==0U||val!=layout.segments[sc.boundVbo].vertexStride)return fail(A690ArenaError::StrideMismatch);}
                else if(reg==0xa090U||reg==0xa092U){
                    if(sc.boundVbo==UINT32_MAX)return fail(A690ArenaError::InvalidBinding);const A690ArenaSegment&v=layout.segments[sc.boundVbo];
                    if((val&~0xc7f1ffe0U)!=0U||((val>>20U)&0x7fU)!=0x67U)return fail(A690ArenaError::StrideMismatch);
                    const uint32_t off=(val>>5U)&0xfffU;if(off+8U>v.vertexStride)return fail(A690ArenaError::StrideMismatch);
                } else if(reg==0xa091U||reg==0xa093U){if(val!=1U)return fail(A690ArenaError::StrideMismatch);}
                else if(reg==0x8823U){if(val==0U)return fail(A690ArenaError::StrideMismatch);sc.rawRowPitch=uint64_t(val)<<6U;}
                else if(reg==0x8824U){if(val==0U)return fail(A690ArenaError::StrideMismatch);sc.rawArrayPitch=uint64_t(val)<<6U;}
            }
            i+=1U+count;continue;
        }
        if(nib==7U){
            const uint32_t opcode=(h>>16U)&0x7fU,count=h&0x3fffU;
            if(pm4Type7Header(opcode,count)!=h)return fail(A690ArenaError::BadParity);
            if(i+1U+count>dwords)return fail(A690ArenaError::TruncatedPacket);
            const uint32_t *p=pm4+i+1U;++rep.packets;++rep.type7Packets;
            if(opcode==0x46U){
                if(count==4U){
                    const uint32_t ev=p[0]&0xffU;const uint64_t addr=uint64_t(p[1])|(uint64_t(p[2])<<32U);uint32_t ix=UINT32_MAX;
                    if((p[0]&~0x800000ffU)!=0U)return fail(A690ArenaError::UnsupportedEvent);
                    // Batch normalization emits one barrier (event29 first) before
                    // each graphics op and removes per-op restores. This is the
                    // per-op format-state boundary in a batch stream.
                    if(ev==29U){
                        if(sc.rawRbMrtSeen&&!sc.rbMrtOpValidated)return fail(A690ArenaError::DescriptorMismatch);
                        sc.rawRbMrtSeen=false;sc.rawRbMrtBufInfo=0U;sc.rbMrtOpValidated=false;
                    }
                    if(ev==4U){e=arenaUseExact(sc,addr,A690ArenaKind::Fence,kArenaUseFence,A690ArenaAccess::ReadWrite,&ix);if(e!=A690ArenaError::Ok)return fail(e);if(p[3]!=layout.segments[ix].fenceValue)return fail(A690ArenaError::DescriptorMismatch);++sc.fenceWrites;++sc.eventWrites;}
                    else if(ev==29U||ev==28U){e=arenaUseExact(sc,addr,A690ArenaKind::CcuScratch,kArenaUseCcuScratch,A690ArenaAccess::ReadWrite,&ix);if(e!=A690ArenaError::Ok)return fail(e);if(p[3]!=0U)return fail(A690ArenaError::DescriptorMismatch);++sc.eventWrites;}
                    else return fail(A690ArenaError::UnsupportedEvent);
                } else if(count!=1U)return fail(A690ArenaError::UnsupportedPacket);
            } else if(opcode==0x32U||opcode==0x34U){
                if(count<3U)return fail(A690ArenaError::TruncatedPacket);const uint32_t w0=p[0];const uint32_t src=(w0>>16U)&3U;
                if(src==2U){
                    if(count!=3U)return fail(A690ArenaError::UnsupportedPacket);
                    const uint64_t addr=uint64_t(p[1])|(uint64_t(p[2])<<32U);uint32_t ix=UINT32_MAX;
                    if(opcode==0x32U){
                        if((w0&0x003fffffU)!=((2U<<16U)|(8U<<18U)))return fail(A690ArenaError::UnsupportedPacket);
                        e=arenaUseExact(sc,addr,A690ArenaKind::Code,kArenaUseVsCode,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);
                        const A690ArenaSegment&s=layout.segments[ix];const uint32_t units=(w0>>22U)&0x3ffU;uint32_t expect=s.instrUnits<127U?s.instrUnits:127U;if(units!=expect||sc.rawVsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundVs=ix;
                    } else if(((w0>>18U)&0xfU)==0x0dU){
                        const uint32_t type=(w0>>14U)&3U;const uint32_t units=(w0>>22U)&0x3ffU;
                        if(type==3U){e=arenaUseExact(sc,addr,A690ArenaKind::CsDescriptors,kArenaUseCsDescriptors,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);const A690ArenaSegment&s=layout.segments[ix];if(units!=s.descriptorCount)return fail(A690ArenaError::LengthMismatch);sc.boundDesc=ix;e=arenaCheckSsboTable(sc,ix);if(e!=A690ArenaError::Ok)return fail(e);}
                        else if(type==0U){e=arenaUseExact(sc,addr,A690ArenaKind::Code,kArenaUseCsCode,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);const A690ArenaSegment&s=layout.segments[ix];uint32_t expect=s.instrUnits<127U?s.instrUnits:127U;if(units!=expect||sc.rawCsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundCs=ix;}
                        else return fail(A690ArenaError::UnsupportedPacket);
                    } else if(((w0>>18U)&0xfU)==12U){
                        if((w0&0x003fffffU)!=((2U<<16U)|(12U<<18U)))return fail(A690ArenaError::UnsupportedPacket);
                        e=arenaUseExact(sc,addr,A690ArenaKind::Code,kArenaUseFsCode,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);const A690ArenaSegment&s=layout.segments[ix];uint32_t units=(w0>>22U)&0x3ffU;uint32_t expect=s.instrUnits<127U?s.instrUnits:127U;if(units!=expect||sc.rawFsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundFs=ix;
                    } else if(((w0>>18U)&0xfU)==4U){
                        if(w0==((1U<<22U)|(2U<<16U)|(4U<<18U))){uint32_t found=UINT32_MAX;for(uint32_t k=0;k<layout.segmentCount;++k){const A690ArenaSegment&s=layout.segments[k];if(s.kind==A690ArenaKind::TexState&&s.iova+64ULL==addr){found=k;break;}}if(found==UINT32_MAX)return fail(A690ArenaError::NotSegmentStart);seen[found]=1U;++sc.iovaReferences;uint32_t ti=found;e=arenaCheckTexState(sc,ti);if(e!=A690ArenaError::Ok)return fail(e);}
                        else if(w0==((1U<<22U)|(1U<<14U)|(2U<<16U)|(4U<<18U))){e=arenaUseExact(sc,addr,A690ArenaKind::TexState,kArenaUseTexState,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);e=arenaCheckTexState(sc,ix);if(e!=A690ArenaError::Ok)return fail(e);}
                        else return fail(A690ArenaError::UnsupportedPacket);
                    } else return fail(A690ArenaError::UnsupportedPacket);
                } else if(src==0U){
                    const uint32_t type=(w0>>14U)&3U;const uint32_t block=(w0>>18U)&0xfU;const uint32_t units=(w0>>22U)&0x3ffU;
                    if(type!=1U||(block!=0x0dU&&block!=8U&&block!=12U))return fail(A690ArenaError::UnsupportedPacket);
                    if(p[1]!=0U||p[2]!=0U)return fail(A690ArenaError::InvalidBinding);
                    uint32_t bound=block==0x0dU?sc.boundCs:(block==8U?sc.boundVs:sc.boundFs);if(bound==UINT32_MAX)return fail(A690ArenaError::InvalidBinding);
                    const A690ArenaSegment&s=layout.segments[bound];if(s.kind!=A690ArenaKind::Code)return fail(A690ArenaError::KindMismatch);
                    if(block==0x0dU&&opcode!=0x34U)return fail(A690ArenaError::UnsupportedPacket);if(block==8U&&opcode!=0x32U)return fail(A690ArenaError::UnsupportedPacket);
                    if(units!=s.constLenVec4)return fail(A690ArenaError::LengthMismatch);if(uint64_t(count-3U)!=uint64_t(units)*4ULL)return fail(A690ArenaError::LengthMismatch);
                } else return fail(A690ArenaError::UnsupportedPacket);
            } else if(opcode==0x38U){
                if(count!=3U)return fail(A690ArenaError::UnsupportedPacket);
                if(sc.boundRt==UINT32_MAX)return fail(A690ArenaError::InvalidBinding);
                if(p[0]!=0x84U&&p[0]!=0x86U)return fail(A690ArenaError::UnsupportedPacket);if(p[1]!=1U)return fail(A690ArenaError::InvalidBinding);
                if(p[2]==0U)return fail(A690ArenaError::LengthMismatch);
                if(sc.boundVbo!=UINT32_MAX){const A690ArenaSegment&v=layout.segments[sc.boundVbo];if(p[2]!=v.vertexCount)return fail(A690ArenaError::LengthMismatch);if(uint64_t(p[2])*uint64_t(v.vertexStride)>v.bytes)return fail(A690ArenaError::RangeOverflow);}
            }
            i+=1U+count;continue;
        }
        return fail(A690ArenaError::UnsupportedPacket);
    }
    if(sc.fenceWrites!=1U)return fail(A690ArenaError::MissingFence);
    // A graphics stream must bind and validate its render target. A compute-only
    // stream (NM10 canary or a Compute-only batch op) has no RT binding at all;
    // it must not acquire graphic bindings or stray MRT packet state.
    if(sc.boundRt!=UINT32_MAX){ if(!sc.anyRbMrtBinding)return fail(A690ArenaError::InvalidBinding); }
    else if(sc.boundVs!=UINT32_MAX||sc.boundFs!=UINT32_MAX||sc.anyRbMrtBinding)return fail(A690ArenaError::InvalidBinding);
    // A packet in the final op must have reached its MRT binding. Earlier
    // graphics ops were already cross-checked at their bindings before the
    // next restore reset the per-operation format state.
    if(sc.rawRbMrtSeen&&!sc.rbMrtOpValidated)return fail(A690ArenaError::DescriptorMismatch);
    for(uint32_t k=0;k<layout.segmentCount;++k)if(seen[k]==0U)return fail(A690ArenaError::UnreferencedSegment);
    rep.error=A690ArenaError::Ok;rep.iovaReferences=sc.iovaReferences;rep.eventWrites=sc.eventWrites;rep.descriptorChecks=sc.descriptorChecks;return A690ArenaError::Ok;
}
// NM13 split-view reads: logical packed offsets below firstBytes are in the
// RO BO image; remaining offsets are in the RW BO image. No contiguous copy.
struct A690ArenaSplitView {const uint8_t *ro=nullptr;size_t roBytes=0U;const uint8_t *rw=nullptr;size_t rwBytes=0U;};
inline bool arenaSplitRead(const A690ArenaSplitView &v,uint64_t off,uint64_t n,const uint8_t *&p){
    if(v.ro==nullptr||v.rw==nullptr)return false;
    if(off<=uint64_t(v.roBytes)&&n<=uint64_t(v.roBytes)-off){p=v.ro+off;return true;}
    if(off>=uint64_t(v.roBytes)){const uint64_t rel=off-uint64_t(v.roBytes);if(rel<=uint64_t(v.rwBytes)&&n<=uint64_t(v.rwBytes)-rel){p=v.rw+rel;return true;}}
    return false;
}
inline bool arenaScanRead(const A690ArenaScan &sc,uint64_t off,uint64_t n,const uint8_t *&p){
    if(!sc.splitMemory)return false;
    const A690ArenaSplitView v{sc.layout->materialized,sc.splitFirstBytes,sc.splitSecond,sc.splitSecondBytes};
    return arenaSplitRead(v,off,n,p);
}
inline A690ArenaError arenaCheckLayoutSplit(const A690ArenaLayout &l,const uint8_t *roMemory,size_t roMemoryBytes,const uint8_t *rwMemory,size_t rwMemoryBytes,uint32_t &known,uint32_t &placeholder){
    known=0U;placeholder=0U;
    if(l.magic!=kA690ArenaMagic||l.version!=kA690ArenaVersion)return A690ArenaError::InvalidLayout;
    if(l.segmentCount==0U||l.segmentCount>kA690ArenaMaxSegments)return A690ArenaError::InvalidLayout;
    if(roMemory==nullptr||rwMemory==nullptr||roMemoryBytes==0U||roMemoryBytes>l.packedBytes||(roMemoryBytes&(kA690ArenaPageBytes-1ULL))!=0U||(l.packedBytes-uint64_t(roMemoryBytes))>uint64_t(rwMemoryBytes)||l.materialized!=roMemory||l.materializedBytes!=roMemoryBytes||l.packedBytes==0ULL||(l.packedBytes&(kA690ArenaPageBytes-1ULL))!=0ULL)return A690ArenaError::InvalidLayout;
    for(uint32_t i=0;i<l.segmentCount;++i){
        const A690ArenaSegment&s=l.segments[i];
        if(!arenaValidKind(s.kind)||s.uses==0U||(s.uses&~uint32_t(0x7ffU))!=0U)return A690ArenaError::InvalidLayout;
        if(!isSupportedPixelFormat(s.pixelFormat))return A690ArenaError::InvalidLayout;
        if(s.kind!=A690ArenaKind::RenderTarget&&s.kind!=A690ArenaKind::TexState&&s.kind!=A690ArenaKind::TextureData&&s.pixelFormat!=PixelFormat::Rgba8Unorm)return A690ArenaError::InvalidLayout;
        if(s.access!=arenaKindAccess(s.kind))return A690ArenaError::PermissionDenied;
        if(s.iova==0ULL||s.bytes==0ULL||s.iova>kBatchIovaLimit||s.bytes>kBatchIovaLimit||s.iova>kBatchIovaLimit-s.bytes)return A690ArenaError::RangeOverflow;
        const uint32_t a=arenaMinAlignment(s.kind);if((s.iova&(uint64_t(a)-1ULL))!=0ULL)return A690ArenaError::BadAlignment;
        const bool isKnown=s.kind==A690ArenaKind::Code||s.kind==A690ArenaKind::CsDescriptors||s.kind==A690ArenaKind::TexState;
        if(s.materializedContent!=isKnown)return A690ArenaError::InvalidLayout;
        if((s.bufferOffset&(kA690ArenaPageBytes-1ULL))!=0ULL)return A690ArenaError::BadAlignment;
        if((s.bytes+kA690ArenaPageBytes-1ULL)&~(kA690ArenaPageBytes-1ULL)){const uint64_t rounded=(s.bytes+kA690ArenaPageBytes-1ULL)&~(kA690ArenaPageBytes-1ULL);if(rounded>l.packedBytes||s.bufferOffset>l.packedBytes-rounded)return A690ArenaError::RangeOverflow;}
        for(uint32_t j=0;j<i;++j){const A690ArenaSegment&q=l.segments[j];
            if(s.iova==q.iova)return A690ArenaError::LayoutOverlap;
            if(s.iova<q.iova+q.bytes&&q.iova<s.iova+s.bytes)return A690ArenaError::LayoutOverlap;
            if(s.bufferOffset==q.bufferOffset)return A690ArenaError::LayoutOverlap;
        }
        if(isKnown){const uint8_t *vp=nullptr;const A690ArenaSplitView view{roMemory,roMemoryBytes,rwMemory,rwMemoryBytes};if(!arenaSplitRead(view,s.bufferOffset,s.bytes,vp))return A690ArenaError::RangeOverflow;const uint64_t actual=arenaFnvStorage(vp,size_t(s.bytes));if(actual!=s.contentFnv1a64)return A690ArenaError::ContentHashMismatch;++known;}
        else {if(s.contentFnv1a64!=0ULL)return A690ArenaError::MaterializationMismatch;++placeholder;}
    }
    if(l.materializedCount!=known)return A690ArenaError::InvalidLayout;
    return A690ArenaError::Ok;
}


inline A690ArenaError arenaCheckSsboTableSplit(A690ArenaScan &sc,uint32_t tableIndex){
    const A690ArenaSegment&t=sc.layout->segments[tableIndex];
    if(t.kind!=A690ArenaKind::CsDescriptors||t.bytes!=uint64_t(t.descriptorCount)*64ULL||t.descriptorCount==0U)return A690ArenaError::DescriptorMismatch;
    if((t.uses&kArenaUseCsDescriptors)==0U)return A690ArenaError::PermissionDenied;
    for(uint32_t j=0;j<t.descriptorCount;++j){uint32_t d[16];const uint8_t *vp=nullptr;if(!arenaScanRead(sc,t.bufferOffset+size_t(j)*64U,64U,vp))return A690ArenaError::RangeOverflow;__builtin_memcpy(d,vp,64U);
        if(d[0]!=0x12c0a880U||d[3]!=0U||(d[2]&0x7ff0ffffU)!=0x10U)return A690ArenaError::DescriptorMismatch;
        for(uint32_t k=6;k<16;++k)if(d[k]!=0U)return A690ArenaError::DescriptorMismatch;
        const uint32_t texel=(d[2]>>16U)&0xfU;if((d[2]&0x000f0000U)!=(texel<<16U))return A690ArenaError::DescriptorMismatch;
        const uint64_t base=uint64_t(d[4])|(uint64_t(d[5])<<32U);if(base==0ULL||(base&63ULL)!=0ULL||base>=kBatchIovaLimit)return A690ArenaError::DescriptorMismatch;
        const uint64_t iova=base+uint64_t(texel)*4ULL;const uint32_t ix=arenaLookupExact(*sc.layout,iova);
        if(ix==UINT32_MAX){if(arenaContainsInterior(*sc.layout,iova))return A690ArenaError::NotSegmentStart;return A690ArenaError::UnknownIova;}
        uint32_t bound=UINT32_MAX;A690ArenaError e=arenaUseExact(sc,iova,A690ArenaKind::Ssbo,kArenaUseCsSsbo,A690ArenaAccess::ReadWrite,&bound);if(e!=A690ArenaError::Ok)return e;
        const A690ArenaSegment&b=sc.layout->segments[bound];
        if(b.iova!=iova||base!=(iova&~63ULL)||texel!=uint32_t((iova&63ULL)/4ULL))return A690ArenaError::DescriptorMismatch;
        if(b.bytes%4ULL!=0ULL||d[1]==0U||uint64_t(d[1])!=b.bytes/4ULL)return A690ArenaError::LengthMismatch;
        ++sc.descriptorChecks;
    }
    return A690ArenaError::Ok;
}


inline A690ArenaError arenaCheckTexStateSplit(A690ArenaScan &sc,uint32_t texIndex){
    const A690ArenaSegment&ts=sc.layout->segments[texIndex];
    if(ts.kind!=A690ArenaKind::TexState||ts.bytes!=uint64_t(kVaryingTextureStateDwords)*4ULL)return A690ArenaError::DescriptorMismatch;
    if((ts.uses&kArenaUseTexState)==0U)return A690ArenaError::PermissionDenied;
    uint32_t w[kVaryingTextureStateDwords];const uint8_t *vp=nullptr;if(!arenaScanRead(sc,ts.bufferOffset,sizeof(w),vp))return A690ArenaError::RangeOverflow;__builtin_memcpy(w,vp,sizeof(w));
    const uint64_t txIova=uint64_t(w[4])|(uint64_t(w[5]&0x1ffffU)<<32U);
    uint32_t txIndex=UINT32_MAX;A690ArenaError e=arenaUseExact(sc,txIova,A690ArenaKind::TextureData,kArenaUseTextureData,A690ArenaAccess::ReadOnly,&txIndex);if(e!=A690ArenaError::Ok)return e;
    const A690ArenaSegment&tx=sc.layout->segments[txIndex];
    // NM11: actual texState bytes must describe the declared format on both
    // the texture payload and state segment; expected format never derives
    // from the bytes being verified.
    if(ts.pixelFormat!=tx.pixelFormat||!isSupportedPixelFormat(ts.pixelFormat))return A690ArenaError::DescriptorMismatch;
    gaokun::a690::metal::Texture2DLinearRgba8Descriptor t{};t.iova=txIova;t.width=w[1]&0x7fffU;t.height=(w[1]>>15U)&0x3fffU;t.pitchBytes=tx.rowPitch;t.format=ts.pixelFormat;
    if((w[1]>>29U)!=0U||t.width==0U||t.height==0U||t.pitchBytes==0U||t.width!=tx.width||t.height!=tx.height||(t.pitchBytes&255U)!=0U)return A690ArenaError::DescriptorMismatch;
    if(gaokun::a690::metal::texturedTextureRegionBytes(t)!=tx.bytes||tx.bytes!=tx.arrayPitch)return A690ArenaError::LengthMismatch;
    uint32_t exp[16];gaokun::a690::metal::encodeValidatedTexture2DLinearRgba8(exp,t);for(uint32_t k=0;k<16U;++k)if(w[k]!=exp[k])return A690ArenaError::DescriptorMismatch;
    const uint32_t s0=w[16];if(!((s0==0x920U||s0==0x92aU)&&w[17]==0x000fff00U&&w[18]==0U&&w[19]==0U))return A690ArenaError::DescriptorMismatch;
    return A690ArenaError::Ok;
}


inline A690ArenaError verifyA690Pm4AgainstArenaSplit(const uint32_t *pm4,size_t dwords,const A690ArenaLayout &layout,const uint8_t *roMemory,size_t roMemoryBytes,const uint8_t *rwMemory,size_t rwMemoryBytes,A690ArenaVerification *out){
    A690ArenaVerification local{};A690ArenaVerification &rep=out?*out:local;rep=A690ArenaVerification{};
    if(pm4==nullptr||dwords==0U){rep.error=A690ArenaError::InvalidArgument;return rep.error;}
    if(roMemory==nullptr||rwMemory==nullptr||roMemoryBytes==0U||rwMemoryBytes==0U||arenaByteRangesOverlap(roMemory,roMemoryBytes,rwMemory,rwMemoryBytes)){rep.error=A690ArenaError::InvalidArgument;return rep.error;}
    uint32_t known=0U,placeholder=0U;A690ArenaError e=arenaCheckLayoutSplit(layout,roMemory,roMemoryBytes,rwMemory,rwMemoryBytes,known,placeholder);if(e!=A690ArenaError::Ok){rep.error=e;return e;}
    rep.segments=layout.segmentCount;rep.materializedSegmentsChecked=known;rep.placeholderSegments=placeholder;
    uint8_t seen[kA690ArenaMaxSegments]{};
    A690ArenaScan sc{};sc.layout=&layout;sc.seen=seen;sc.splitMemory=true;sc.splitFirstBytes=roMemoryBytes;sc.splitSecond=rwMemory;sc.splitSecondBytes=rwMemoryBytes;
    auto fail=[&](A690ArenaError err)->A690ArenaError{rep.error=err;return err;};
    size_t i=0U;
    while(i<dwords){
        const uint32_t h=pm4[i];const uint32_t nib=h>>28U;
        if(nib==4U){
            const uint32_t reg=(h>>8U)&0x3ffffU,count=h&0x7fU;
            if(pm4Type4Header(reg,count)!=h)return fail(A690ArenaError::BadParity);
            if(i+1U+count>dwords)return fail(A690ArenaError::TruncatedPacket);
            const uint32_t *p=pm4+i+1U;++rep.packets;++rep.type4Packets;
            const uint64_t pair=uint64_t(p[0])|(uint64_t(p[1])<<32U);uint32_t ix=UINT32_MAX;
            if(reg==0xaaf2U){
                if(sc.rawRbMrtSeen&&!sc.rbMrtOpValidated)return fail(A690ArenaError::DescriptorMismatch);
                sc.rawRbMrtSeen=false;sc.rawRbMrtBufInfo=0U;sc.rbMrtOpValidated=false;
            }
            const bool isMrt=reg>=0x8825U&&reg<=0x885dU&&((reg-0x8825U)%8U)==0U;
            const bool isExtPair=reg>=0x8903U&&reg<=0x8918U&&((reg-0x8903U)%3U)==0U;
            if(reg==0xa9b4U||reg==0xa81cU||reg==0xa983U){
                if(count!=2U)return fail(A690ArenaError::InvalidBinding);
                const uint32_t use=reg==0xa9b4U?kArenaUseCsCode:(reg==0xa81cU?kArenaUseVsCode:kArenaUseFsCode);
                e=arenaUseExact(sc,pair,A690ArenaKind::Code,use,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);
                const A690ArenaSegment&s=layout.segments[ix];
                if(reg==0xa9b4U){if(sc.rawCsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundCs=ix;}
                else if(reg==0xa81cU){if(sc.rawVsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundVs=ix;}
                else {if(sc.rawFsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundFs=ix;}
            } else if(reg==0xa9f2U||reg==0xa9e0U||reg==0xa9e4U||reg==0xa010U) {
                if(count!=2U)return fail(A690ArenaError::InvalidBinding);
                if(reg==0xa9f2U){e=arenaUseExact(sc,pair,A690ArenaKind::CsDescriptors,kArenaUseCsDescriptors,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);sc.boundDesc=ix;}
                else if(reg==0xa010U){e=arenaUseExact(sc,pair,A690ArenaKind::Vbo,kArenaUseVbo,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);sc.boundVbo=ix;}
                else {uint32_t found=UINT32_MAX;for(uint32_t k=0;k<layout.segmentCount;++k){const A690ArenaSegment&s=layout.segments[k];if(s.kind==A690ArenaKind::TexState&&s.iova+(reg==0xa9e0U?64ULL:0ULL)==pair){found=k;break;}}
                    if(found==UINT32_MAX)return fail(arenaContainsInterior(layout,pair)?A690ArenaError::NotSegmentStart:A690ArenaError::UnknownIova);
                    const A690ArenaSegment&s=layout.segments[found];if(s.kind!=A690ArenaKind::TexState)return fail(A690ArenaError::KindMismatch);if((s.uses&kArenaUseTexState)==0U||s.access!=A690ArenaAccess::ReadOnly)return fail(A690ArenaError::PermissionDenied);seen[found]=1U;++sc.iovaReferences;sc.boundDesc=sc.boundDesc;
                }
            } else if(reg==0x8825U){
                if(count!=2U)return fail(A690ArenaError::InvalidBinding);
                e=arenaUseExact(sc,pair,A690ArenaKind::RenderTarget,kArenaUseRenderTarget,A690ArenaAccess::RenderWrite,&ix);if(e!=A690ArenaError::Ok)return fail(e);
                const A690ArenaSegment&s=layout.segments[ix];if(sc.rawRowPitch!=uint64_t(s.rowPitch)||sc.rawArrayPitch!=uint64_t(s.arrayPitch))return fail(A690ArenaError::StrideMismatch);
                if(!isSupportedPixelFormat(s.pixelFormat))return fail(A690ArenaError::DescriptorMismatch);
                // BGRA8 requires actual calibrated RB_MRT_BUF_INFO. RGBA8 keeps
                // legacy streams without it; if present it must describe RGBA8.
                if(s.pixelFormat==PixelFormat::Bgra8Unorm&&(!sc.rawRbMrtSeen||sc.rawRbMrtBufInfo!=kRbMrtBufInfoBgra8))return fail(A690ArenaError::DescriptorMismatch);
                if(s.pixelFormat==PixelFormat::Rgba8Unorm&&sc.rawRbMrtSeen)return fail(A690ArenaError::DescriptorMismatch);
                sc.boundRt=ix;sc.rbMrtOpValidated=true;sc.anyRbMrtBinding=true;
            } else if(reg==kRbMrtBufInfoReg){
                if(count!=1U)return fail(A690ArenaError::InvalidBinding);
                if(sc.rawRbMrtSeen)return fail(A690ArenaError::DescriptorMismatch);
                const uint32_t v=p[0];
                // Only explicit BGRA8 has a packet; RGBA8 uses the legacy absent form.
                if(v!=kRbMrtBufInfoBgra8)return fail(A690ArenaError::DescriptorMismatch);
                sc.rawRbMrtSeen=true;sc.rawRbMrtBufInfo=v;
            } else if(isMrt||isExtPair){
                if(count!=2U)return fail(A690ArenaError::InvalidBinding);if(pair!=0ULL)return fail(A690ArenaError::UnsupportedPacket);
            } else if(reg==0xa9bcU||reg==0xaa00U||reg==0xa824U||reg==0xab05U||reg==0xa012U||reg==0xa013U||reg==0xa090U||reg==0xa092U||reg==0xa091U||reg==0xa093U||reg==0x8823U||reg==0x8824U){
                if(count!=1U)return fail(A690ArenaError::InvalidBinding);const uint32_t val=p[0];
                if(reg==0xa9bcU){if(sc.boundCs!=UINT32_MAX&&val!=layout.segments[sc.boundCs].instrUnits)return fail(A690ArenaError::LengthMismatch);sc.rawCsInstr=val;}
                else if(reg==0xa824U){sc.rawVsInstr=val;}
                else if(reg==0xab05U){sc.rawFsInstr=val;}
                else if(reg==0xaa00U){sc.rawDescCount=val;if(sc.boundDesc!=UINT32_MAX&&val!=layout.segments[sc.boundDesc].descriptorCount)return fail(A690ArenaError::LengthMismatch);}
                else if(reg==0xa012U){if(sc.boundVbo==UINT32_MAX||val==0U||uint64_t(val)!=layout.segments[sc.boundVbo].bytes)return fail(A690ArenaError::LengthMismatch);}
                else if(reg==0xa013U){if(sc.boundVbo==UINT32_MAX||val==0U||val!=layout.segments[sc.boundVbo].vertexStride)return fail(A690ArenaError::StrideMismatch);}
                else if(reg==0xa090U||reg==0xa092U){
                    if(sc.boundVbo==UINT32_MAX)return fail(A690ArenaError::InvalidBinding);const A690ArenaSegment&v=layout.segments[sc.boundVbo];
                    if((val&~0xc7f1ffe0U)!=0U||((val>>20U)&0x7fU)!=0x67U)return fail(A690ArenaError::StrideMismatch);
                    const uint32_t off=(val>>5U)&0xfffU;if(off+8U>v.vertexStride)return fail(A690ArenaError::StrideMismatch);
                } else if(reg==0xa091U||reg==0xa093U){if(val!=1U)return fail(A690ArenaError::StrideMismatch);}
                else if(reg==0x8823U){if(val==0U)return fail(A690ArenaError::StrideMismatch);sc.rawRowPitch=uint64_t(val)<<6U;}
                else if(reg==0x8824U){if(val==0U)return fail(A690ArenaError::StrideMismatch);sc.rawArrayPitch=uint64_t(val)<<6U;}
            }
            i+=1U+count;continue;
        }
        if(nib==7U){
            const uint32_t opcode=(h>>16U)&0x7fU,count=h&0x3fffU;
            if(pm4Type7Header(opcode,count)!=h)return fail(A690ArenaError::BadParity);
            if(i+1U+count>dwords)return fail(A690ArenaError::TruncatedPacket);
            const uint32_t *p=pm4+i+1U;++rep.packets;++rep.type7Packets;
            if(opcode==0x46U){
                if(count==4U){
                    const uint32_t ev=p[0]&0xffU;const uint64_t addr=uint64_t(p[1])|(uint64_t(p[2])<<32U);uint32_t ix=UINT32_MAX;
                    if((p[0]&~0x800000ffU)!=0U)return fail(A690ArenaError::UnsupportedEvent);
                    // Batch normalization emits one barrier (event29 first) before
                    // each graphics op and removes per-op restores. This is the
                    // per-op format-state boundary in a batch stream.
                    if(ev==29U){
                        if(sc.rawRbMrtSeen&&!sc.rbMrtOpValidated)return fail(A690ArenaError::DescriptorMismatch);
                        sc.rawRbMrtSeen=false;sc.rawRbMrtBufInfo=0U;sc.rbMrtOpValidated=false;
                    }
                    if(ev==4U){e=arenaUseExact(sc,addr,A690ArenaKind::Fence,kArenaUseFence,A690ArenaAccess::ReadWrite,&ix);if(e!=A690ArenaError::Ok)return fail(e);if(p[3]!=layout.segments[ix].fenceValue)return fail(A690ArenaError::DescriptorMismatch);++sc.fenceWrites;++sc.eventWrites;}
                    else if(ev==29U||ev==28U){e=arenaUseExact(sc,addr,A690ArenaKind::CcuScratch,kArenaUseCcuScratch,A690ArenaAccess::ReadWrite,&ix);if(e!=A690ArenaError::Ok)return fail(e);if(p[3]!=0U)return fail(A690ArenaError::DescriptorMismatch);++sc.eventWrites;}
                    else return fail(A690ArenaError::UnsupportedEvent);
                } else if(count!=1U)return fail(A690ArenaError::UnsupportedPacket);
            } else if(opcode==0x32U||opcode==0x34U){
                if(count<3U)return fail(A690ArenaError::TruncatedPacket);const uint32_t w0=p[0];const uint32_t src=(w0>>16U)&3U;
                if(src==2U){
                    if(count!=3U)return fail(A690ArenaError::UnsupportedPacket);
                    const uint64_t addr=uint64_t(p[1])|(uint64_t(p[2])<<32U);uint32_t ix=UINT32_MAX;
                    if(opcode==0x32U){
                        if((w0&0x003fffffU)!=((2U<<16U)|(8U<<18U)))return fail(A690ArenaError::UnsupportedPacket);
                        e=arenaUseExact(sc,addr,A690ArenaKind::Code,kArenaUseVsCode,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);
                        const A690ArenaSegment&s=layout.segments[ix];const uint32_t units=(w0>>22U)&0x3ffU;uint32_t expect=s.instrUnits<127U?s.instrUnits:127U;if(units!=expect||sc.rawVsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundVs=ix;
                    } else if(((w0>>18U)&0xfU)==0x0dU){
                        const uint32_t type=(w0>>14U)&3U;const uint32_t units=(w0>>22U)&0x3ffU;
                        if(type==3U){e=arenaUseExact(sc,addr,A690ArenaKind::CsDescriptors,kArenaUseCsDescriptors,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);const A690ArenaSegment&s=layout.segments[ix];if(units!=s.descriptorCount)return fail(A690ArenaError::LengthMismatch);sc.boundDesc=ix;e=arenaCheckSsboTableSplit(sc,ix);if(e!=A690ArenaError::Ok)return fail(e);}
                        else if(type==0U){e=arenaUseExact(sc,addr,A690ArenaKind::Code,kArenaUseCsCode,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);const A690ArenaSegment&s=layout.segments[ix];uint32_t expect=s.instrUnits<127U?s.instrUnits:127U;if(units!=expect||sc.rawCsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundCs=ix;}
                        else return fail(A690ArenaError::UnsupportedPacket);
                    } else if(((w0>>18U)&0xfU)==12U){
                        if((w0&0x003fffffU)!=((2U<<16U)|(12U<<18U)))return fail(A690ArenaError::UnsupportedPacket);
                        e=arenaUseExact(sc,addr,A690ArenaKind::Code,kArenaUseFsCode,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);const A690ArenaSegment&s=layout.segments[ix];uint32_t units=(w0>>22U)&0x3ffU;uint32_t expect=s.instrUnits<127U?s.instrUnits:127U;if(units!=expect||sc.rawFsInstr!=s.instrUnits)return fail(A690ArenaError::LengthMismatch);sc.boundFs=ix;
                    } else if(((w0>>18U)&0xfU)==4U){
                        if(w0==((1U<<22U)|(2U<<16U)|(4U<<18U))){uint32_t found=UINT32_MAX;for(uint32_t k=0;k<layout.segmentCount;++k){const A690ArenaSegment&s=layout.segments[k];if(s.kind==A690ArenaKind::TexState&&s.iova+64ULL==addr){found=k;break;}}if(found==UINT32_MAX)return fail(A690ArenaError::NotSegmentStart);seen[found]=1U;++sc.iovaReferences;uint32_t ti=found;e=arenaCheckTexStateSplit(sc,ti);if(e!=A690ArenaError::Ok)return fail(e);}
                        else if(w0==((1U<<22U)|(1U<<14U)|(2U<<16U)|(4U<<18U))){e=arenaUseExact(sc,addr,A690ArenaKind::TexState,kArenaUseTexState,A690ArenaAccess::ReadOnly,&ix);if(e!=A690ArenaError::Ok)return fail(e);e=arenaCheckTexStateSplit(sc,ix);if(e!=A690ArenaError::Ok)return fail(e);}
                        else return fail(A690ArenaError::UnsupportedPacket);
                    } else return fail(A690ArenaError::UnsupportedPacket);
                } else if(src==0U){
                    const uint32_t type=(w0>>14U)&3U;const uint32_t block=(w0>>18U)&0xfU;const uint32_t units=(w0>>22U)&0x3ffU;
                    if(type!=1U||(block!=0x0dU&&block!=8U&&block!=12U))return fail(A690ArenaError::UnsupportedPacket);
                    if(p[1]!=0U||p[2]!=0U)return fail(A690ArenaError::InvalidBinding);
                    uint32_t bound=block==0x0dU?sc.boundCs:(block==8U?sc.boundVs:sc.boundFs);if(bound==UINT32_MAX)return fail(A690ArenaError::InvalidBinding);
                    const A690ArenaSegment&s=layout.segments[bound];if(s.kind!=A690ArenaKind::Code)return fail(A690ArenaError::KindMismatch);
                    if(block==0x0dU&&opcode!=0x34U)return fail(A690ArenaError::UnsupportedPacket);if(block==8U&&opcode!=0x32U)return fail(A690ArenaError::UnsupportedPacket);
                    if(units!=s.constLenVec4)return fail(A690ArenaError::LengthMismatch);if(uint64_t(count-3U)!=uint64_t(units)*4ULL)return fail(A690ArenaError::LengthMismatch);
                } else return fail(A690ArenaError::UnsupportedPacket);
            } else if(opcode==0x38U){
                if(count!=3U)return fail(A690ArenaError::UnsupportedPacket);
                if(sc.boundRt==UINT32_MAX)return fail(A690ArenaError::InvalidBinding);
                if(p[0]!=0x84U&&p[0]!=0x86U)return fail(A690ArenaError::UnsupportedPacket);if(p[1]!=1U)return fail(A690ArenaError::InvalidBinding);
                if(p[2]==0U)return fail(A690ArenaError::LengthMismatch);
                if(sc.boundVbo!=UINT32_MAX){const A690ArenaSegment&v=layout.segments[sc.boundVbo];if(p[2]!=v.vertexCount)return fail(A690ArenaError::LengthMismatch);if(uint64_t(p[2])*uint64_t(v.vertexStride)>v.bytes)return fail(A690ArenaError::RangeOverflow);}
            }
            i+=1U+count;continue;
        }
        return fail(A690ArenaError::UnsupportedPacket);
    }
    if(sc.fenceWrites!=1U)return fail(A690ArenaError::MissingFence);
    // A graphics stream must bind and validate its render target. A compute-only
    // stream (NM10 canary or a Compute-only batch op) has no RT binding at all;
    // it must not acquire graphic bindings or stray MRT packet state.
    if(sc.boundRt!=UINT32_MAX){ if(!sc.anyRbMrtBinding)return fail(A690ArenaError::InvalidBinding); }
    else if(sc.boundVs!=UINT32_MAX||sc.boundFs!=UINT32_MAX||sc.anyRbMrtBinding)return fail(A690ArenaError::InvalidBinding);
    // A packet in the final op must have reached its MRT binding. Earlier
    // graphics ops were already cross-checked at their bindings before the
    // next restore reset the per-operation format state.
    if(sc.rawRbMrtSeen&&!sc.rbMrtOpValidated)return fail(A690ArenaError::DescriptorMismatch);
    for(uint32_t k=0;k<layout.segmentCount;++k)if(seen[k]==0U)return fail(A690ArenaError::UnreferencedSegment);
    rep.error=A690ArenaError::Ok;rep.iovaReferences=sc.iovaReferences;rep.eventWrites=sc.eventWrites;rep.descriptorChecks=sc.descriptorChecks;return A690ArenaError::Ok;
}

} // namespace gaokun::a690::arena
#endif
