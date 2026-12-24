// SPDX-License-Identifier: BSD-2-Clause-Patent
// NM12 — A690 minimal BGRA8Unorm linear SYSMEM single-triangle graphics canary.
// Host-offline, freestanding C++17, no KMD/HW submission and no pixel oracle.
//
// Provenance: both programs are exact cv->bin bytes from the pinned Mesa
// 85fda3b36405bcaea8bffc64aa4f2651dc90770d A690 gen-6 compiler for the NIR in
// tests/native_metal_a690_gfx_canary_mesa.cpp. The VS reads only gl_VertexID
// (SYSTEM_VALUE_VERTEX_ID, regid r0.x) and computes the standard three-vertex
// full-screen clip triangle (-1,-1),(3,-1),(-1,3), z=0,w=1. It has no VBO or
// vertex-attribute input. Pinned Turnip tu6_emit_vs wires that sysval through
// VFD_CNTL_1.REGID4VTX; NM12 carries that explicit, opt-in value in
// GraphicsSubmission.vsVertexIdWire and the independent raw verifier reports it.
// The FS writes constant (R,G,B,A)=(1.0,0.5,0,1). Under BGRA8Unorm the ideal
// byte oracle is [0x00,0x80,0xFF,0xFF]; under RGBA8 it would be FF,80,00,FF.
// Those are format-derived expectations only, NOT observed GPU pixels.
#ifndef GAOKUN_A690_GRAPHICS_CANARY_H
#define GAOKUN_A690_GRAPHICS_CANARY_H
#include "GaokunA690Admission.h"
#include "GaokunA690Arena.h"
namespace gaokun::a690::gfxcanary {
namespace admission=gaokun::a690::admission;
namespace arena=gaokun::a690::arena;
namespace batch=gaokun::a690::batch;
namespace graphics=gaokun::a690::metal;
namespace wire=gaokun::a690::wire;
using gaokun::a690::TargetError;

inline constexpr uint32_t kOsPageBytes=4096U;
// Nine-page caller-owned contiguous GPU-window CPU image (4 KiB aligned pages):
//   RO prefix (3 pages, 12,288 B):
//     page 0 @0      IB1 (single NM7/NM11-emitted batch; zero tail to page end)
//     page 1 @4096   VS gen-6 code (128 B + zero padding to page end)
//     page 2 @8192   FS gen-6 code (128 B + zero padding to page end)
//   RW suffix (6 pages, 24,576 B), all zero before the first submission:
//     pages 3..6 @12288 linear BGRA8Unorm RT 64x64, pitch 256, 16,384 B
//     page 7 @28672  Fence CACHE_FLUSH_TS target (8 meaningful bytes)
//     page 8 @32768  CCU scratch for event29 clean/invalidate (8 meaningful bytes)
// Future SMMU mapping may give exactly [base,base+roPrefixBytes) an ArmSmmu4KRead
// BO and [base+roPrefixBytes,base+windowBytes) an ArmSmmu4KRead|Write BO. This
// header only states the software contract; it maps no memory and submits no GPU.
inline constexpr uint32_t kIbRegionOffset=0U;
inline constexpr uint32_t kVsCodeRegionOffset=1U*kOsPageBytes;
inline constexpr uint32_t kFsCodeRegionOffset=2U*kOsPageBytes;
inline constexpr uint32_t kRenderTargetRegionOffset=3U*kOsPageBytes;
inline constexpr uint32_t kFenceRegionOffset=7U*kOsPageBytes;
inline constexpr uint32_t kCcuRegionOffset=8U*kOsPageBytes;
inline constexpr uint32_t kRoPrefixBytes=3U*kOsPageBytes;
inline constexpr uint32_t kRwSuffixBytes=6U*kOsPageBytes;
inline constexpr uint32_t kGraphicsCanaryGpuWindowBytes=kRoPrefixBytes+kRwSuffixBytes; // 36,864
inline constexpr uint32_t kGraphicsCanaryArenaImageOffset=kVsCodeRegionOffset; // IB is outside Arena
inline constexpr uint32_t kGraphicsCanaryArenaPackedBytes=8U*kOsPageBytes; // VS,FS,RT16K,Fence,CCU
// NM13 future two-BO contract: IB+VS+FS in RO, all six mutable pages in RW.
inline constexpr uint32_t kGraphicsCanaryRoArenaBytes=kRoPrefixBytes-kGraphicsCanaryArenaImageOffset; // 8192
inline constexpr uint32_t kGraphicsCanaryRwFenceOffset=kFenceRegionOffset-kRoPrefixBytes; // RW +0x4000
inline constexpr uint32_t kGraphicsCanaryIbDwords21=586U; // measured old graphics wrapper, see audit
enum class GraphicsCanaryRestoreMode:uint32_t { Union25=0U, Graphics21=1U };
inline const char *graphicsCanaryRestoreModeName(GraphicsCanaryRestoreMode m){return m==GraphicsCanaryRestoreMode::Union25?"Union25":m==GraphicsCanaryRestoreMode::Graphics21?"Graphics21":"UnknownRestoreMode";}
inline constexpr uint32_t kRenderTargetWidth=64U,kRenderTargetHeight=64U;
inline constexpr uint32_t kRenderTargetRowBytes=kRenderTargetWidth*4U; // 256
inline constexpr uint32_t kRenderTargetArrayPitchBytes=16384U; // 4 pages
inline constexpr uint32_t kRenderTargetBytes=kRenderTargetArrayPitchBytes;
inline constexpr uint32_t kFenceValue=0xA690F12DU;
inline constexpr uint32_t kPackageMagic=0x4E4D3132U; // little-endian "21MN" (NM12)
inline constexpr uint32_t kPackageVersion=1U;
inline constexpr uint32_t kRingDwords=4U;
inline constexpr uint32_t kIbPageDwords=kOsPageBytes/4U;
// Measured canonical NM7/NM11 one-solid-op BGRA8 + gl_VertexID IB1 length
// (590 dwords = 2,360 bytes; frozen in the generated golden with its digest).
inline constexpr uint32_t kGraphicsCanaryIbDwords=590U;
inline constexpr uint32_t kGraphicsCanaryMaxIbDwords=0x000fffffU;
inline constexpr uint32_t kIndirectOpcode=0x3fU;
inline constexpr uint32_t kRingHeader=gaokun::a690::pm4Type7Header(kIndirectOpcode,3U);
static_assert(kRingHeader==0x70bf8003U,"CP_INDIRECT_BUFFER Type7 odd-parity header changed");
static_assert(kGraphicsCanaryGpuWindowBytes==36864U,"NM12 fixed window must be nine pages");
static_assert(kRoPrefixBytes==12288U&&kRwSuffixBytes==24576U,"NM12 RO/RW contract changed");
static_assert(kGraphicsCanaryArenaImageOffset+kGraphicsCanaryArenaPackedBytes==kGraphicsCanaryGpuWindowBytes,"Arena packed image plus IB must tile the whole window");
static_assert(kGraphicsCanaryArenaImageOffset==kVsCodeRegionOffset,"Arena VS image follows IB page");
static_assert(kRenderTargetRegionOffset+kRenderTargetArrayPitchBytes==kFenceRegionOffset,"RT must occupy pages 3..6 exactly");
static_assert(kFenceRegionOffset+kOsPageBytes==kCcuRegionOffset&&kCcuRegionOffset+kOsPageBytes==kGraphicsCanaryGpuWindowBytes,"Fence and CCU must be the last two pages");

// Frozen real compiler assets. No machine word here is hand encoded.
inline constexpr uint32_t kInstrLen=1U,kVsConstLenVec4=8U,kFsConstLenVec4=0U;
inline constexpr uint32_t kCanaryType4Packets=243U,kCanaryType7Packets=17U;
inline constexpr int32_t kVsMaxReg=1,kFsMaxReg=0,kMaxHalfReg=-1;
inline constexpr uint32_t kBranchstackHw=0U,kNumSamp=0U,kNumUavs=0U;
inline constexpr uint32_t kVsOutputRegId=0x2U,kFsOutputRegId=0x0U; // r0.z and r0.x, real IR3/a3xx regid
inline constexpr uint32_t kVsValidSysvalRegs=1U,kFsValidSysvalRegs=0U;
inline constexpr uint32_t kVsVertexIdRegId=0x0U; // ir3_find_sysval_regid(vs,SYSTEM_VALUE_VERTEX_ID)
inline constexpr uint32_t kVsVertexIdWire=graphics::kVertexIdWireFlag|kVsVertexIdRegId;
inline constexpr uint32_t kVsDwords=32U,kFsDwords=32U,kCodeReservedBytes=128U;
inline constexpr uint64_t kVsFnv1a64=0xcb6f5e358dfeef6cULL,kFsFnv1a64=0xa09a651dda01c915ULL;
inline constexpr uint32_t kVsWords[kVsDwords]={
    0x20010000U, 0x43900001U, 0x20010000U, 0x46f00000U, 0x00000000U, 0x204cc004U, 0x3f800000U, 0x204cc005U,
    0x00000001U, 0x20144001U, 0x00000000U, 0x20144000U, 0x00000000U, 0x00000100U, 0x10041005U, 0x63808002U,
    0x10041005U, 0x63800003U, 0x00000000U, 0x03000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
};
inline constexpr uint32_t kFsWords[kFsDwords]={
    0x3f800000U, 0x204cc000U, 0x3f000000U, 0x204cc001U, 0x00000000U, 0x204cc002U, 0x3f800000U, 0x204cc003U,
    0x00000000U, 0x03000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
};
// Real compiler immediates: ir3 variant imm_state.values lives at c-bank vec4
// index const_state->allocs.max_const_offset_vec4 (=1 measured for this VS):
// c1 = (-1.0, 4.0, 0xd0d0d0d0, 0xd0d0d0d0). The other 28 dwords of the
// constlen=8-vec4 upload are zero. FS has constlen=0 and no upload.
inline constexpr uint32_t kVsConstantsDwords=kVsConstLenVec4*4U;
inline constexpr uint32_t kVsConstants[kVsConstantsDwords]={
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0xbf800000U, 0x40800000U, 0xd0d0d0d0U, 0xd0d0d0d0U,
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
};
static_assert(kVsDwords*4U==kCodeReservedBytes&&kFsDwords*4U==kCodeReservedBytes,"each frozen program fills its exact 128-byte code block");
static_assert(sizeof(kVsWords)==kVsDwords*4U&&sizeof(kFsWords)==kFsDwords*4U,"frozen code size mismatch");
static_assert(sizeof(kVsConstants)==kVsConstantsDwords*4U,"frozen VS constant upload size mismatch");
inline graphics::GraphicsShaderMeta canaryVsMeta(){
    graphics::GraphicsShaderMeta m{};
    m.stage=graphics::GraphicsStage::Vertex;m.instrLen=kInstrLen;m.constLenVec4=kVsConstLenVec4;
    m.maxReg=kVsMaxReg;m.maxHalfReg=kMaxHalfReg;m.branchstackHw=kBranchstackHw;m.numSamp=kNumSamp;m.numUavs=kNumUavs;
    m.doubleThreadsize=false;m.mergedRegs=true;m.earlyPreamble=false;m.totalIn=kVsValidSysvalRegs;
    m.pvtmemSizeBytes=0U;m.needFullQuad=false;m.needPixLod=false;m.outputsCount=1U;m.outputRegId=kVsOutputRegId;
    m.outputSlot=graphics::kVertexPositionSlot;m.outputHalf=false;m.outputAliasedComponents=0U;m.attrIn=0U;
    m.clipMask=0U;m.cullMask=0U;m.multiPosOutput=false;m.samplerPrefetch=0U;m.readsPrimid=false;m.sampleShading=false;
    m.fragFace=false;m.writesPosition=true;m.writesSampleMask=false;m.writesStencilRef=false;m.dualSrcBlend=false;
    m.fragCoordCompMask=0U;m.validSysvalRegs=kVsValidSysvalRegs;return m;
}
inline graphics::GraphicsShaderMeta canaryFsMeta(){
    graphics::GraphicsShaderMeta m{};
    m.stage=graphics::GraphicsStage::Fragment;m.instrLen=kInstrLen;m.constLenVec4=kFsConstLenVec4;
    m.maxReg=kFsMaxReg;m.maxHalfReg=kMaxHalfReg;m.branchstackHw=kBranchstackHw;m.numSamp=kNumSamp;m.numUavs=kNumUavs;
    m.doubleThreadsize=true;m.mergedRegs=true;m.earlyPreamble=false;m.totalIn=0U;m.pvtmemSizeBytes=0U;
    m.needFullQuad=false;m.needPixLod=false;m.outputsCount=1U;m.outputRegId=kFsOutputRegId;m.outputSlot=graphics::kFragmentData0Slot;
    m.outputHalf=false;m.outputAliasedComponents=0U;m.attrIn=0U;m.clipMask=0U;m.cullMask=0U;m.multiPosOutput=false;
    m.samplerPrefetch=0U;m.readsPrimid=false;m.sampleShading=false;m.fragFace=false;m.writesPosition=false;
    m.writesSampleMask=false;m.writesStencilRef=false;m.dualSrcBlend=false;m.fragCoordCompMask=0U;
    m.validSysvalRegs=kFsValidSysvalRegs;return m;
}
enum class A690GraphicsCanaryError:uint32_t {
    Ok=0, InvalidArgument, BadBaseIova, UnalignedWindow, WindowTooSmall, WindowTooLarge, WindowRangeOverflow,
    BackingTooSmall, BackingMisaligned, TargetRejected, ArenaRejected, InternalInvariant, InvalidPackage,
    WindowContractMismatch, RingSizeMismatch, RingStoredMismatch, RingBadType, RingReservedBits, RingBadOpcode,
    RingBadParity, RingBadCount, RingAddressMismatch, RingIbDwordsMismatch, IbDwordCountMismatch, IbHashMismatch,
    RoPrefixHashMismatch, ArenaRecordMismatch, WindowBounds, WindowPermission, ArenaFrameTagMismatch,
    VsImageMismatch, FsImageMismatch, RoPaddingNotZero, PlaceholderNotZero, RenderTargetFormatMismatch,
    GraphicsRejected, GraphicsMismatch, ConstantsImageMismatch,
    FenceMismatch, PixelMismatch, ChannelSwapDetected // NM13 post-submit readback
};
inline const char *graphicsCanaryErrorName(A690GraphicsCanaryError e){switch(e){
 case A690GraphicsCanaryError::Ok:return "Ok";case A690GraphicsCanaryError::InvalidArgument:return "InvalidArgument";
 case A690GraphicsCanaryError::BadBaseIova:return "BadBaseIova";case A690GraphicsCanaryError::UnalignedWindow:return "UnalignedWindow";
 case A690GraphicsCanaryError::WindowTooSmall:return "WindowTooSmall";case A690GraphicsCanaryError::WindowTooLarge:return "WindowTooLarge";
 case A690GraphicsCanaryError::WindowRangeOverflow:return "WindowRangeOverflow";case A690GraphicsCanaryError::BackingTooSmall:return "BackingTooSmall";
 case A690GraphicsCanaryError::BackingMisaligned:return "BackingMisaligned";case A690GraphicsCanaryError::TargetRejected:return "TargetRejected";
 case A690GraphicsCanaryError::ArenaRejected:return "ArenaRejected";case A690GraphicsCanaryError::InternalInvariant:return "InternalInvariant";
 case A690GraphicsCanaryError::InvalidPackage:return "InvalidPackage";case A690GraphicsCanaryError::WindowContractMismatch:return "WindowContractMismatch";
 case A690GraphicsCanaryError::RingSizeMismatch:return "RingSizeMismatch";case A690GraphicsCanaryError::RingStoredMismatch:return "RingStoredMismatch";
 case A690GraphicsCanaryError::RingBadType:return "RingBadType";case A690GraphicsCanaryError::RingReservedBits:return "RingReservedBits";
 case A690GraphicsCanaryError::RingBadOpcode:return "RingBadOpcode";case A690GraphicsCanaryError::RingBadParity:return "RingBadParity";
 case A690GraphicsCanaryError::RingBadCount:return "RingBadCount";case A690GraphicsCanaryError::RingAddressMismatch:return "RingAddressMismatch";
 case A690GraphicsCanaryError::RingIbDwordsMismatch:return "RingIbDwordsMismatch";case A690GraphicsCanaryError::IbDwordCountMismatch:return "IbDwordCountMismatch";
 case A690GraphicsCanaryError::IbHashMismatch:return "IbHashMismatch";case A690GraphicsCanaryError::RoPrefixHashMismatch:return "RoPrefixHashMismatch";
 case A690GraphicsCanaryError::ArenaRecordMismatch:return "ArenaRecordMismatch";case A690GraphicsCanaryError::WindowBounds:return "WindowBounds";
 case A690GraphicsCanaryError::WindowPermission:return "WindowPermission";case A690GraphicsCanaryError::ArenaFrameTagMismatch:return "ArenaFrameTagMismatch";
 case A690GraphicsCanaryError::VsImageMismatch:return "VsImageMismatch";case A690GraphicsCanaryError::FsImageMismatch:return "FsImageMismatch";
 case A690GraphicsCanaryError::RoPaddingNotZero:return "RoPaddingNotZero";case A690GraphicsCanaryError::PlaceholderNotZero:return "PlaceholderNotZero";
 case A690GraphicsCanaryError::RenderTargetFormatMismatch:return "RenderTargetFormatMismatch";case A690GraphicsCanaryError::GraphicsRejected:return "GraphicsRejected";
 case A690GraphicsCanaryError::GraphicsMismatch:return "GraphicsMismatch";case A690GraphicsCanaryError::ConstantsImageMismatch:return "ConstantsImageMismatch";
 case A690GraphicsCanaryError::FenceMismatch:return "FenceMismatch";case A690GraphicsCanaryError::PixelMismatch:return "PixelMismatch";case A690GraphicsCanaryError::ChannelSwapDetected:return "ChannelSwapDetected";
 }return "UnknownGraphicsCanaryError";}
// Caller-owned package embeds the NM9 layout (large; never a local). Backing is
// the CPU image of the one contiguous nine-page window that a future SMMU BO
// pair would map; build writes exactly kGraphicsCanaryGpuWindowBytes bytes.
struct A690GraphicsCanaryPackage {
    uint32_t magic=kPackageMagic,version=kPackageVersion;
    uint64_t baseIova=0ULL,windowBytes=0ULL;
    uint32_t roPrefixBytes=kRoPrefixBytes,rwSuffixBytes=kRwSuffixBytes;
    uint32_t ring[kRingDwords]={0U,0U,0U,0U}; // caller copies into the GPU ring
    uint32_t ringDwords=kRingDwords,ibDwords=0U;
    uint64_t ibFnv1a64=0ULL,roPrefixFnv1a64=0ULL;
    arena::A690ArenaLayout arena{};
};
struct A690GraphicsCanaryVerification {
    A690GraphicsCanaryError error=A690GraphicsCanaryError::Ok;
    arena::A690ArenaError arenaError=arena::A690ArenaError::Ok;
    TargetError graphicsError=TargetError::Ok;
    uint32_t ringDwords=0U,ibDwords=0U,roPrefixBytes=0U,rwSuffixBytes=0U;
    uint32_t arenaSegments=0U,materializedSegmentsChecked=0U,placeholderSegments=0U;
    uint32_t type4Packets=0U,type7Packets=0U,iovaReferences=0U,eventWrites=0U,descriptorChecks=0U;
    uint32_t drawPackets=0U,vsVertexIdWire=0U,rbMrtBufInfo=0U;
    uint64_t ringFnv1a64=0ULL,ibFnv1a64=0ULL,roPrefixFnv1a64=0ULL,arenaFrameTag=0ULL;
    // NM13 raw-detected restore mode and independently counted restore regs/packets.
    GraphicsCanaryRestoreMode restoreMode=GraphicsCanaryRestoreMode::Union25;
    uint32_t restoreRegisters=0U,restorePackets=0U;
};
inline A690GraphicsCanaryError graphicsCanaryBaseGeometry(uint64_t baseIova,uint64_t windowBytes){
    if(baseIova==0ULL||(baseIova&(uint64_t(kOsPageBytes)-1ULL))!=0ULL)return A690GraphicsCanaryError::BadBaseIova;
    if((windowBytes&(uint64_t(kOsPageBytes)-1ULL))!=0ULL)return A690GraphicsCanaryError::UnalignedWindow;
    if(windowBytes<uint64_t(kGraphicsCanaryGpuWindowBytes))return A690GraphicsCanaryError::WindowTooSmall;
    if(windowBytes>uint64_t(kGraphicsCanaryGpuWindowBytes))return A690GraphicsCanaryError::WindowTooLarge;
    if(windowBytes>uint64_t(batch::kBatchIovaLimit)||baseIova>uint64_t(batch::kBatchIovaLimit)-windowBytes)return A690GraphicsCanaryError::WindowRangeOverflow;
    return A690GraphicsCanaryError::Ok;
}
// The fixed window has no unclassified pages: the RO prefix and RW suffix
// must be exactly the exported constants and their sum must be windowBytes.
inline bool graphicsCanaryWindowContract(const A690GraphicsCanaryPackage&p){
    return p.windowBytes==uint64_t(kGraphicsCanaryGpuWindowBytes)&&p.roPrefixBytes==kRoPrefixBytes&&p.rwSuffixBytes==kRwSuffixBytes&&uint64_t(p.roPrefixBytes)+uint64_t(p.rwSuffixBytes)==p.windowBytes;
}

// ==== bounded-stack builder =================================================
// Builds plan only in caller scratch, validates NM7/NM11 with its external
// workspace, emits NM7/NM11 solid triangle directly into backing page 0, then
// NM9 materializes VS,FS,RT,Fence,CCU at backing+4096. The final nine pages are
// exactly the layout documented above. On a rejected plan package is zeroed
// and no PM4 is published; backing is only cleared after plan validation passed.
inline A690GraphicsCanaryError buildA690GraphicsCanaryPackage(uint64_t baseIova,uint64_t windowBytes,
        admission::A690AdmissionScratch*scratch,uint8_t*backing,size_t backingBytes,A690GraphicsCanaryPackage*out){
    if(out==nullptr)return A690GraphicsCanaryError::InvalidArgument;
    __builtin_memset(out,0,sizeof(*out));
    if(scratch==nullptr||backing==nullptr)return A690GraphicsCanaryError::InvalidArgument;
    A690GraphicsCanaryError ce=graphicsCanaryBaseGeometry(baseIova,windowBytes);
    if(ce!=A690GraphicsCanaryError::Ok)return ce;
    if(windowBytes>uint64_t(SIZE_MAX))return A690GraphicsCanaryError::WindowRangeOverflow;
    if(backingBytes<size_t(windowBytes))return A690GraphicsCanaryError::BackingTooSmall;
    if((reinterpret_cast<uintptr_t>(backing)&3U)!=0U)return A690GraphicsCanaryError::BackingMisaligned;
    const uint64_t vsIova=baseIova+kVsCodeRegionOffset,fsIova=baseIova+kFsCodeRegionOffset;
    const uint64_t rtIova=baseIova+kRenderTargetRegionOffset,fenceIova=baseIova+kFenceRegionOffset,ccuIova=baseIova+kCcuRegionOffset;
    auto &plan=scratch->plan;
    wire::wireResetPlan(plan);
    plan.view.chipId=kChipIdA690;plan.view.ccuScratchIova=ccuIova;plan.view.fenceIova=fenceIova;
    plan.view.fenceValue=kFenceValue;plan.view.fenceIrq=false;
    graphics::GraphicsSubmission &g=plan.solid[0];g=graphics::GraphicsSubmission{};
    g.vs=canaryVsMeta();g.fs=canaryFsMeta();
    g.vsCode=kVsWords;g.fsCode=kFsWords;g.vsDwords=kVsDwords;g.fsDwords=kFsDwords;g.vsIova=vsIova;g.fsIova=fsIova;
    g.vsConstants=kVsConstants;g.fsConstants=nullptr;
    g.width=kRenderTargetWidth;g.height=kRenderTargetHeight;g.rtIova=rtIova;g.rtArrayPitchBytes=kRenderTargetArrayPitchBytes;
    g.fenceIova=fenceIova;g.fenceValue=kFenceValue;g.ccuScratchIova=ccuIova;
    g.rtFormat=graphics::PixelFormat::Bgra8Unorm;g.vsVertexIdWire=kVsVertexIdWire;
    plan.ops[0]=batch::batchSolidOp(g);
    plan.opCount=1U;plan.computeCount=0U;plan.solidCount=1U;plan.quadCount=0U;plan.constantCount=0U;
    plan.view.opCount=1U;plan.view.ccuScratchIova=ccuIova;plan.view.fenceIova=fenceIova;plan.view.fenceValue=kFenceValue;plan.view.fenceIrq=false;
    if(plan.view.ops==nullptr)plan.view.ops=plan.ops;
    TargetError te=batch::validateA690BatchSubmissionInto(plan.submission(),plan.batchWorkspace.resources,batch::kBatchMaxResources);
    if(te!=TargetError::Ok){wire::wireResetPlan(plan);return A690GraphicsCanaryError::TargetRejected;}
    __builtin_memset(backing,0,size_t(kGraphicsCanaryGpuWindowBytes));
    size_t emitted=0U;uint64_t digest=0ULL;
    te=batch::emitA690BatchSubmissionInto(plan.submission(),reinterpret_cast<uint32_t*>(backing),kIbPageDwords,&emitted,&digest,plan.batchWorkspace);
    if(te!=TargetError::Ok||emitted!=size_t(kGraphicsCanaryIbDwords)||emitted>size_t(kIbPageDwords)||emitted>size_t(kGraphicsCanaryMaxIbDwords)){
        wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));__builtin_memset(backing,0,size_t(kGraphicsCanaryGpuWindowBytes));return A690GraphicsCanaryError::InternalInvariant;
    }
    // NM9 clears its eight compact pages at backing+4096, keeping IB1 intact.
    arena::A690ArenaError ae=arena::materializeA690Arena(plan,out->arena,backing+kGraphicsCanaryArenaImageOffset,size_t(windowBytes-kGraphicsCanaryArenaImageOffset));
    if(ae!=arena::A690ArenaError::Ok){wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));return ae==arena::A690ArenaError::BufferTooSmall?A690GraphicsCanaryError::BackingTooSmall:A690GraphicsCanaryError::ArenaRejected;}
    if(out->arena.segmentCount!=5U||out->arena.materializedCount!=2U||out->arena.packedBytes!=uint64_t(kGraphicsCanaryArenaPackedBytes)){
        wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));return A690GraphicsCanaryError::InternalInvariant;
    }
    out->magic=kPackageMagic;out->version=kPackageVersion;out->baseIova=baseIova;out->windowBytes=windowBytes;
    out->roPrefixBytes=kRoPrefixBytes;out->rwSuffixBytes=kRwSuffixBytes;
    out->ring[0]=kRingHeader;out->ring[1]=uint32_t(baseIova&0xffffffffULL);out->ring[2]=uint32_t(baseIova>>32U);out->ring[3]=uint32_t(emitted);
    out->ringDwords=kRingDwords;out->ibDwords=uint32_t(emitted);out->ibFnv1a64=digest;
    out->roPrefixFnv1a64=arena::arenaFnvStorage(backing,size_t(kRoPrefixBytes));
    return A690GraphicsCanaryError::Ok;
}

// ==== NM13 explicit restore mode builder (legacy builder above unchanged) ====
inline A690GraphicsCanaryError buildA690GraphicsCanaryPackageWithRestore(uint64_t baseIova,uint64_t windowBytes,
        admission::A690AdmissionScratch*scratch,uint8_t*backing,size_t backingBytes,GraphicsCanaryRestoreMode restoreMode,A690GraphicsCanaryPackage*out){
    if(out==nullptr)return A690GraphicsCanaryError::InvalidArgument;
    __builtin_memset(out,0,sizeof(*out));
    if(restoreMode!=GraphicsCanaryRestoreMode::Union25&&restoreMode!=GraphicsCanaryRestoreMode::Graphics21)return A690GraphicsCanaryError::InvalidArgument;
    if(scratch==nullptr||backing==nullptr)return A690GraphicsCanaryError::InvalidArgument;
    A690GraphicsCanaryError ce=graphicsCanaryBaseGeometry(baseIova,windowBytes);
    if(ce!=A690GraphicsCanaryError::Ok)return ce;
    if(windowBytes>uint64_t(SIZE_MAX))return A690GraphicsCanaryError::WindowRangeOverflow;
    if(backingBytes<size_t(windowBytes))return A690GraphicsCanaryError::BackingTooSmall;
    if((reinterpret_cast<uintptr_t>(backing)&3U)!=0U)return A690GraphicsCanaryError::BackingMisaligned;
    const uint64_t vsIova=baseIova+kVsCodeRegionOffset,fsIova=baseIova+kFsCodeRegionOffset;
    const uint64_t rtIova=baseIova+kRenderTargetRegionOffset,fenceIova=baseIova+kFenceRegionOffset,ccuIova=baseIova+kCcuRegionOffset;
    auto &plan=scratch->plan;
    wire::wireResetPlan(plan);
    plan.view.chipId=kChipIdA690;plan.view.ccuScratchIova=ccuIova;plan.view.fenceIova=fenceIova;
    plan.view.fenceValue=kFenceValue;plan.view.fenceIrq=false;
    graphics::GraphicsSubmission &g=plan.solid[0];g=graphics::GraphicsSubmission{};
    g.vs=canaryVsMeta();g.fs=canaryFsMeta();
    g.vsCode=kVsWords;g.fsCode=kFsWords;g.vsDwords=kVsDwords;g.fsDwords=kFsDwords;g.vsIova=vsIova;g.fsIova=fsIova;
    g.vsConstants=kVsConstants;g.fsConstants=nullptr;
    g.width=kRenderTargetWidth;g.height=kRenderTargetHeight;g.rtIova=rtIova;g.rtArrayPitchBytes=kRenderTargetArrayPitchBytes;
    g.fenceIova=fenceIova;g.fenceValue=kFenceValue;g.ccuScratchIova=ccuIova;
    g.rtFormat=graphics::PixelFormat::Bgra8Unorm;g.vsVertexIdWire=kVsVertexIdWire;
    plan.ops[0]=batch::batchSolidOp(g);
    plan.opCount=1U;plan.computeCount=0U;plan.solidCount=1U;plan.quadCount=0U;plan.constantCount=0U;
    plan.view.opCount=1U;plan.view.ccuScratchIova=ccuIova;plan.view.fenceIova=fenceIova;plan.view.fenceValue=kFenceValue;plan.view.fenceIrq=false;
    if(plan.view.ops==nullptr)plan.view.ops=plan.ops;
    TargetError te=batch::validateA690BatchSubmissionInto(plan.submission(),plan.batchWorkspace.resources,batch::kBatchMaxResources);
    if(te!=TargetError::Ok){wire::wireResetPlan(plan);return A690GraphicsCanaryError::TargetRejected;}
    __builtin_memset(backing,0,size_t(kGraphicsCanaryGpuWindowBytes));
    size_t emitted=0U;uint64_t digest=0ULL;
    if(restoreMode==GraphicsCanaryRestoreMode::Union25){
        te=batch::emitA690BatchSubmissionInto(plan.submission(),reinterpret_cast<uint32_t*>(backing),kIbPageDwords,&emitted,&digest,plan.batchWorkspace);
    }else{
        emitted=0U;
        te=graphics::emitA690GraphicsSubmission(plan.solid[0],reinterpret_cast<uint32_t*>(backing),kIbPageDwords,&emitted,nullptr,nullptr);
        if(te==TargetError::Ok)digest=arena::arenaFnvStorage(backing,emitted*4U);
    }
    if(te!=TargetError::Ok||emitted!=size_t(restoreMode==GraphicsCanaryRestoreMode::Graphics21?kGraphicsCanaryIbDwords21:kGraphicsCanaryIbDwords)||emitted>size_t(kIbPageDwords)||emitted>size_t(kGraphicsCanaryMaxIbDwords)){
        wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));__builtin_memset(backing,0,size_t(kGraphicsCanaryGpuWindowBytes));return A690GraphicsCanaryError::InternalInvariant;
    }
    // NM9 clears its eight compact pages at backing+4096, keeping IB1 intact.
    arena::A690ArenaError ae=arena::materializeA690Arena(plan,out->arena,backing+kGraphicsCanaryArenaImageOffset,size_t(windowBytes-kGraphicsCanaryArenaImageOffset));
    if(ae!=arena::A690ArenaError::Ok){wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));return ae==arena::A690ArenaError::BufferTooSmall?A690GraphicsCanaryError::BackingTooSmall:A690GraphicsCanaryError::ArenaRejected;}
    if(out->arena.segmentCount!=5U||out->arena.materializedCount!=2U||out->arena.packedBytes!=uint64_t(kGraphicsCanaryArenaPackedBytes)){
        wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));return A690GraphicsCanaryError::InternalInvariant;
    }
    out->magic=kPackageMagic;out->version=kPackageVersion;out->baseIova=baseIova;out->windowBytes=windowBytes;
    out->roPrefixBytes=kRoPrefixBytes;out->rwSuffixBytes=kRwSuffixBytes;
    out->ring[0]=kRingHeader;out->ring[1]=uint32_t(baseIova&0xffffffffULL);out->ring[2]=uint32_t(baseIova>>32U);out->ring[3]=uint32_t(emitted);
    out->ringDwords=kRingDwords;out->ibDwords=uint32_t(emitted);out->ibFnv1a64=digest;
    out->roPrefixFnv1a64=arena::arenaFnvStorage(backing,size_t(kRoPrefixBytes));
    return A690GraphicsCanaryError::Ok;
}


// Low-stack bridge to the reviewed NM4b raw verifier. NM7 batch wrapping is
// decoded here (restore/barrier/body boundaries/final fence) and the old
// per-pass wrapper is assembled in CALLER-OWNED scratch, not on the stack.
// This avoids instantiating NM7 verifyA690BatchStream/batchVerifySection, whose
// 16 KiB local scratch arrays are unsuitable for the bounded verifier stack.
__attribute__((noinline)) inline TargetError graphicsCanaryVerifyGraphics(const uint32_t *ib,size_t ibDwords,uint64_t base,uint32_t *work,size_t workDwords,bool *bindingMismatch=nullptr,GraphicsCanaryRestoreMode *modeOut=nullptr){
    if(bindingMismatch!=nullptr)*bindingMismatch=false;
    if(modeOut!=nullptr)*modeOut=GraphicsCanaryRestoreMode::Union25;
    if(ib==nullptr||work==nullptr||ibDwords==0U)return TargetError::InvalidArgument;
    batch::A690BatchVerification bv{};
    TargetError e=batch::batchScanRaw(ib,ibDwords,bv);if(e!=TargetError::Ok)return e;
    if((ib[0]>>28U)!=4U)return TargetError::InvalidPayload;
    const uint32_t firstReg=(ib[0]>>8U)&0x3ffffU;
    const bool graphics21=firstReg==0xaaf2U;
    if(!graphics21&&firstReg!=0xae0fU)return TargetError::InvalidPayload;
    if(modeOut!=nullptr)*modeOut=graphics21?GraphicsCanaryRestoreMode::Graphics21:GraphicsCanaryRestoreMode::Union25;
    if(bv.type7Packets!=kCanaryType7Packets||bv.waitForIdle!=1U||
        bv.ccuFlushColorTS!=2U||bv.ccuFlushDepthTS!=1U||bv.ccuInvalidateColor!=1U||bv.ccuInvalidateDepth!=1U||
        bv.lrzFlushInvalidate!=1U||bv.fences!=1U)return TargetError::InvalidPayload;
    const uint64_t fenceIova=base+kFenceRegionOffset,ccu=base+kCcuRegionOffset;
    metal::GraphicsVerification gv{};
    if(graphics21){
        if(ibDwords!=size_t(kGraphicsCanaryIbDwords21)||bv.type4Packets!=kCanaryType4Packets-2U)return TargetError::InvalidPayload;
        // Exact old NM4b wrapper: 21-word restore + normalized body with an
        // embedded reviewed barrier + final 5-word TS fence. Raw verifier
        // owns its restore table and WFI/CCU order; no emitter runs here.
        e=metal::verifyA690GraphicsStream(ib,ibDwords,&gv);if(e!=TargetError::Ok)return e;
    }else{
        if(ibDwords!=size_t(kGraphicsCanaryIbDwords)||bv.type4Packets!=kCanaryType4Packets)return TargetError::InvalidPayload;
        e=batch::batchVerifyRestore(ib,bv);if(e!=TargetError::Ok)return e;
        if(bv.restoreRegisters!=13U||bv.restorePackets!=12U)return TargetError::InvalidPayload;
        size_t at=batch::kBatchRestoreDwords;
        if(at>=ibDwords||!batch::batchIsBarrier(ib+at,ibDwords-at,ccu))return TargetError::InvalidPayload;
        at+=batch::kBatchBarrierDwords;
        size_t end=0U;
        e=batch::batchFindOpEnd(batch::BatchOpKind::SolidTriangle,ib,ibDwords,at,ccu,end);if(e!=TargetError::Ok)return e;
        if(end>ibDwords||ibDwords-end!=batch::kBatchFenceDwords)return TargetError::InvalidPayload;
        const uint32_t ft[5]={pm4Type7Header(0x46U,4U),4U,uint32_t(fenceIova),uint32_t(fenceIova>>32U),kFenceValue};
        for(size_t k=0;k<5U;++k)if(ib[end+k]!=ft[k])return TargetError::InvalidPayload;
        const size_t len=end-at;if(len+41U>workDwords)return TargetError::RangeOverflow;
        size_t wi=0U;
        for(uint32_t r=0;r<11U;++r){const uint32_t*v=metal::kRestoreRegs[r];if(r==1U){work[wi++]=pm4Type4Header(v[0],2U);work[wi++]=v[1];work[wi++]=metal::kRestoreRegs[++r][1];}else{work[wi++]=pm4Type4Header(v[0],1U);work[wi++]=v[1];}}
        size_t ins=0U;if(!batch::batchFindGraphicsInsertion(ib+at,len,ins))return TargetError::InvalidPayload;
        for(size_t k=0;k<ins;++k)work[wi++]=ib[at+k];
        batch::batchWriteBarrier(work,wi,ccu);
        for(size_t k=ins;k<len;++k)work[wi++]=ib[at+k];
        batch::batchWriteFence(work,wi,fenceIova,kFenceValue,false);
        e=metal::verifyA690GraphicsStream(work,wi,&gv);if(e!=TargetError::Ok)return e;
    }
    if(gv.dwords!=size_t(kGraphicsCanaryIbDwords21)||gv.drawPackets!=1U||gv.width!=kRenderTargetWidth||gv.height!=kRenderTargetHeight||
        gv.rtIova!=base+kRenderTargetRegionOffset||gv.rtRowPitchWords!=kRenderTargetRowBytes/64U||gv.rtArrayPitchWords!=kRenderTargetArrayPitchBytes/64U||
        gv.vsIova!=base+kVsCodeRegionOffset||gv.fsIova!=base+kFsCodeRegionOffset||gv.fenceIova!=fenceIova||gv.fenceValue!=kFenceValue||gv.ccuScratchIova!=ccu||
        gv.vsInstrLen!=kInstrLen||gv.fsInstrLen!=kInstrLen||gv.vsOutputRegId!=kVsOutputRegId||gv.fsOutputRegId!=kFsOutputRegId){if(bindingMismatch!=nullptr)*bindingMismatch=true;return TargetError::InvalidPayload;}
    if(gv.rbMrtBufInfo!=metal::kRbMrtBufInfoBgra8||gv.rtFormat!=metal::PixelFormat::Bgra8Unorm||!gv.rbMrtExplicit||gv.vsVertexIdWire!=(metal::kVertexIdWireFlag|kVsVertexIdRegId)){if(bindingMismatch!=nullptr)*bindingMismatch=true;return TargetError::InvalidPayload;}
    if(gv.vsConstSlots!=(metal::graphicsConstConfigWord(canaryVsMeta())&0x7fU)||gv.fsConstSlots!=0U||
        gv.vsCntl0!=metal::graphicsCntl0Word(canaryVsMeta())||gv.fsCntl0!=metal::graphicsCntl0Word(canaryFsMeta())){if(bindingMismatch!=nullptr)*bindingMismatch=true;return TargetError::InvalidPayload;}
    return TargetError::Ok;
}
// ==== independent raw ring + graphics + Arena verifier ======================
// Never calls builder/NM7 emitter to decide correctness. Decodes the four raw
// ring words, checks frozen IB1 byte/hash and RO/RW page partitions, checks
// real frozen VS/FS bytes and compiler constants, forwards the raw IB1 words
// and Arena layout to NM9, then additionally checks graphics raw semantics
// (BGRA RB_MRT_BUF_INFO, vertex-ID VFD_CNTL_1 wiring, registers, fence, all
// nine window pages, and every dword of the compiler constant upload).
inline A690GraphicsCanaryError verifyA690GraphicsCanaryPackage(const uint32_t *ring,size_t ringDwords,
        const A690GraphicsCanaryPackage &pkg,const uint8_t *backing,size_t backingBytes,uint32_t *verifyScratch,size_t verifyScratchDwords,A690GraphicsCanaryVerification *out){
    A690GraphicsCanaryVerification local{};A690GraphicsCanaryVerification &rep=out?*out:local;rep=A690GraphicsCanaryVerification{};
    auto fail=[&](A690GraphicsCanaryError e)->A690GraphicsCanaryError{rep.error=e;return e;};
    if(ring==nullptr||backing==nullptr)return fail(A690GraphicsCanaryError::InvalidArgument);
    if(verifyScratch==nullptr||verifyScratchDwords<batch::kBatchOpScratchDwords)return fail(A690GraphicsCanaryError::InvalidArgument);
    if(pkg.magic!=kPackageMagic||pkg.version!=kPackageVersion)return fail(A690GraphicsCanaryError::InvalidPackage);
    A690GraphicsCanaryError ce=graphicsCanaryBaseGeometry(pkg.baseIova,pkg.windowBytes);
    if(ce!=A690GraphicsCanaryError::Ok)return fail(ce);
    if(!graphicsCanaryWindowContract(pkg))return fail(A690GraphicsCanaryError::WindowContractMismatch);
    if(pkg.windowBytes>uint64_t(SIZE_MAX)||backingBytes<size_t(pkg.windowBytes))return fail(A690GraphicsCanaryError::BackingTooSmall);
    if((reinterpret_cast<uintptr_t>(backing)&3U)!=0U)return fail(A690GraphicsCanaryError::BackingMisaligned);
    uint32_t firstWord=0U;__builtin_memcpy(&firstWord,backing,4U);
    const bool graphics21=(firstWord>>28U)==4U&&((firstWord>>8U)&0x3ffffU)==0xaaf2U;
    const size_t ibDwords=graphics21?size_t(kGraphicsCanaryIbDwords21):size_t(kGraphicsCanaryIbDwords);
    if(ringDwords!=size_t(kRingDwords)||pkg.ringDwords!=kRingDwords)return fail(A690GraphicsCanaryError::RingSizeMismatch);
    for(uint32_t i=0;i<kRingDwords;++i)if(ring[i]!=pkg.ring[i])return fail(A690GraphicsCanaryError::RingStoredMismatch);
    if(pkg.ibDwords!=uint32_t(ibDwords))return fail(A690GraphicsCanaryError::IbDwordCountMismatch);
    const uint32_t h=ring[0];
    if((h>>28U)!=7U)return fail(A690GraphicsCanaryError::RingBadType);
    if((h&0x0f000000U)!=0U)return fail(A690GraphicsCanaryError::RingReservedBits);
    const uint32_t opcode=(h>>16U)&0x7fU,count=h&0x3fffU;
    if(((h>>15U)&1U)!=gaokun::a690::pm4OddParityBit(count)||((h>>23U)&1U)!=gaokun::a690::pm4OddParityBit(opcode))return fail(A690GraphicsCanaryError::RingBadParity);
    if(opcode!=kIndirectOpcode)return fail(A690GraphicsCanaryError::RingBadOpcode);
    if(count!=3U)return fail(A690GraphicsCanaryError::RingBadCount);
    const uint64_t target=uint64_t(ring[1])|(uint64_t(ring[2])<<32U);
    if(target!=pkg.baseIova||(target&(uint64_t(kOsPageBytes)-1ULL))!=0ULL)return fail(A690GraphicsCanaryError::RingAddressMismatch);
    if(ring[3]!=uint32_t(ibDwords))return fail(A690GraphicsCanaryError::RingIbDwordsMismatch);

    const uint8_t *arenaImage=backing+kGraphicsCanaryArenaImageOffset;
    if(pkg.arena.materialized!=arenaImage)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
    const uint64_t actualIbHash=arena::arenaFnvStorage(backing,ibDwords*4U);
    if(actualIbHash!=pkg.ibFnv1a64)return fail(A690GraphicsCanaryError::IbHashMismatch);
    const uint64_t actualRoHash=arena::arenaFnvStorage(backing,size_t(kRoPrefixBytes));
    if(actualRoHash!=pkg.roPrefixFnv1a64)return fail(A690GraphicsCanaryError::RoPrefixHashMismatch);
    rep.ringDwords=kRingDwords;rep.ibDwords=uint32_t(ibDwords);rep.roPrefixBytes=kRoPrefixBytes;rep.rwSuffixBytes=kRwSuffixBytes;
    rep.ringFnv1a64=arena::arenaFnvStorage(ring,size_t(kRingDwords)*4U);rep.ibFnv1a64=actualIbHash;rep.roPrefixFnv1a64=actualRoHash;

    const arena::A690ArenaLayout &l=pkg.arena;
    if(l.magic!=arena::kA690ArenaMagic||l.version!=arena::kA690ArenaVersion||l.segmentCount!=5U||l.materializedCount!=2U||
        l.packedBytes!=uint64_t(kGraphicsCanaryArenaPackedBytes)||l.materializedBytes!=size_t(kGraphicsCanaryArenaPackedBytes)||l.materialized!=arenaImage)
        return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
    const uint64_t base=pkg.baseIova,end=base+pkg.windowBytes,roEnd=base+uint64_t(kRoPrefixBytes);
    if(roEnd>end)return fail(A690GraphicsCanaryError::WindowBounds);
    for(uint32_t i=0;i<l.segmentCount;++i){
        const arena::A690ArenaSegment &s=l.segments[i];
        if(s.bytes==0ULL||s.iova<base||s.iova>=end||s.iova>batch::kBatchIovaLimit||s.bytes>batch::kBatchIovaLimit||s.iova>batch::kBatchIovaLimit-s.bytes||s.bytes>end-s.iova)return fail(A690GraphicsCanaryError::WindowBounds);
        if(s.bufferOffset>=uint64_t(kGraphicsCanaryArenaPackedBytes)||(s.bufferOffset&(kOsPageBytes-1ULL))!=0ULL)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
        if(s.bufferOffset>uint64_t(kGraphicsCanaryArenaPackedBytes)-s.bytes)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
        const bool readOnly=s.access==arena::A690ArenaAccess::ReadOnly;
        const bool roSpan=s.iova>=base&&s.bytes<=roEnd-s.iova;
        const bool rwSpan=s.iova>=roEnd&&s.bytes<=end-s.iova;
        if((readOnly&&!roSpan)||(!readOnly&&!rwSpan))return fail(A690GraphicsCanaryError::WindowPermission);
    }
    struct Expected {arena::A690ArenaKind kind;uint64_t iova,bytes,bufferOffset,contentHash;arena::A690ArenaAccess access;uint32_t uses,instrUnits,codeDwords,constLen,dim0,dim1,rowPitch,arrayPitch,fenceValue;bool materialized;graphics::PixelFormat format;};
    const Expected e[5]={
        {arena::A690ArenaKind::Code,base+kVsCodeRegionOffset,kCodeReservedBytes,0ULL,kVsFnv1a64,arena::A690ArenaAccess::ReadOnly,arena::kArenaUseVsCode,kInstrLen,kVsDwords,kVsConstLenVec4,0U,0U,0U,0U,0U,true,graphics::PixelFormat::Rgba8Unorm},
        {arena::A690ArenaKind::Code,base+kFsCodeRegionOffset,kCodeReservedBytes,4096ULL,kFsFnv1a64,arena::A690ArenaAccess::ReadOnly,arena::kArenaUseFsCode,kInstrLen,kFsDwords,kFsConstLenVec4,0U,0U,0U,0U,0U,true,graphics::PixelFormat::Rgba8Unorm},
        {arena::A690ArenaKind::RenderTarget,base+kRenderTargetRegionOffset,uint64_t(kRenderTargetArrayPitchBytes),8192ULL,0ULL,arena::A690ArenaAccess::RenderWrite,arena::kArenaUseRenderTarget,0U,0U,0U,kRenderTargetWidth,kRenderTargetHeight,kRenderTargetRowBytes,kRenderTargetArrayPitchBytes,0U,false,graphics::PixelFormat::Bgra8Unorm},
        {arena::A690ArenaKind::Fence,base+kFenceRegionOffset,8ULL,24576ULL,0ULL,arena::A690ArenaAccess::ReadWrite,arena::kArenaUseFence,0U,0U,0U,0U,0U,0U,0U,kFenceValue,false,graphics::PixelFormat::Rgba8Unorm},
        {arena::A690ArenaKind::CcuScratch,base+kCcuRegionOffset,8ULL,28672ULL,0ULL,arena::A690ArenaAccess::ReadWrite,arena::kArenaUseCcuScratch,0U,0U,0U,0U,0U,0U,0U,0U,false,graphics::PixelFormat::Rgba8Unorm},
    };
    for(uint32_t i=0;i<5U;++i){
        const arena::A690ArenaSegment &s=l.segments[i];const Expected &x=e[i];
        if(s.kind!=x.kind||s.iova!=x.iova||s.bytes!=x.bytes||s.bufferOffset!=x.bufferOffset||s.materializedContent!=x.materialized||
            s.instrUnits!=x.instrUnits||s.codeDwords!=x.codeDwords||s.constLenVec4!=x.constLen||s.descriptorCount!=0U||
            s.width!=x.dim0||s.height!=x.dim1||s.rowPitch!=x.rowPitch||s.arrayPitch!=x.arrayPitch||s.fenceValue!=x.fenceValue)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
        if(s.pixelFormat!=x.format)return fail(x.kind==arena::A690ArenaKind::RenderTarget?A690GraphicsCanaryError::RenderTargetFormatMismatch:A690GraphicsCanaryError::ArenaRecordMismatch);
        if(s.access!=x.access||s.uses!=x.uses)return fail(A690GraphicsCanaryError::WindowPermission);
        if(x.materialized){if(s.contentFnv1a64!=x.contentHash)return fail(i==0U?A690GraphicsCanaryError::VsImageMismatch:A690GraphicsCanaryError::FsImageMismatch);}
        else if(s.contentFnv1a64!=0ULL)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
    }
    uint64_t ft=14695981039346656037ULL;
    for(uint32_t i=0;i<l.segmentCount;++i){const arena::A690ArenaSegment &s=l.segments[i];
        ft=arena::arenaFnvWord(ft,uint32_t(s.iova));ft=arena::arenaFnvWord(ft,uint32_t(s.iova>>32U));
        ft=arena::arenaFnvWord(ft,uint32_t(s.bytes));ft=arena::arenaFnvWord(ft,uint32_t(s.bytes>>32U));
        ft=arena::arenaFnvWord(ft,uint32_t(s.uses));ft=arena::arenaFnvWord(ft,uint32_t(s.kind));ft=arena::arenaFnvWord(ft,uint32_t(s.access));
    }
    if(ft!=l.frameTag)return fail(A690GraphicsCanaryError::ArenaFrameTagMismatch);

    // Frozen machine code byte-for-byte: real pinned Mesa produced assets.
    const uint8_t *vsImage=backing+kVsCodeRegionOffset,*fsImage=backing+kFsCodeRegionOffset;
    for(uint32_t i=0;i<kCodeReservedBytes;++i){uint8_t b=0U;__builtin_memcpy(&b,vsImage+i,1U);if(b!=reinterpret_cast<const uint8_t*>(kVsWords)[i])return fail(A690GraphicsCanaryError::VsImageMismatch);}
    for(uint32_t i=0;i<kCodeReservedBytes;++i){uint8_t b=0U;__builtin_memcpy(&b,fsImage+i,1U);if(b!=reinterpret_cast<const uint8_t*>(kFsWords)[i])return fail(A690GraphicsCanaryError::FsImageMismatch);}
    // RO page tails are deterministic zero; only documented live bytes exist.
    for(uint32_t off=uint32_t(ibDwords)*4U;off<kVsCodeRegionOffset;++off){uint8_t b=0U;__builtin_memcpy(&b,backing+off,1U);if(b!=0U)return fail(A690GraphicsCanaryError::RoPaddingNotZero);}
    for(uint32_t off=kVsCodeRegionOffset+kCodeReservedBytes;off<kFsCodeRegionOffset;++off){uint8_t b=0U;__builtin_memcpy(&b,backing+off,1U);if(b!=0U)return fail(A690GraphicsCanaryError::RoPaddingNotZero);}
    for(uint32_t off=kFsCodeRegionOffset+kCodeReservedBytes;off<kRoPrefixBytes;++off){uint8_t b=0U;__builtin_memcpy(&b,backing+off,1U);if(b!=0U)return fail(A690GraphicsCanaryError::RoPaddingNotZero);}
    // Entire RW suffix must be zero before the first hardware submission.
    for(uint32_t off=kRoPrefixBytes;off<kGraphicsCanaryGpuWindowBytes;++off){uint8_t b=0U;__builtin_memcpy(&b,backing+off,1U);if(b!=0U)return fail(A690GraphicsCanaryError::PlaceholderNotZero);}

    // NM9 is the first semantic gate after the raw hashes: a BGRA RB_MRT_BUF_INFO
    // tamper with recomputed hashes fails here through Arena raw verification.
    arena::A690ArenaVerification av{};
    arena::A690ArenaError ae=arena::verifyA690Pm4AgainstArena(reinterpret_cast<const uint32_t*>(backing),ibDwords,l,&av);
    rep.arenaError=ae;
    if(ae!=arena::A690ArenaError::Ok)return fail(A690GraphicsCanaryError::ArenaRejected);
    rep.arenaSegments=av.segments;rep.materializedSegmentsChecked=av.materializedSegmentsChecked;rep.placeholderSegments=av.placeholderSegments;
    rep.type4Packets=av.type4Packets;rep.type7Packets=av.type7Packets;rep.iovaReferences=av.iovaReferences;
    rep.eventWrites=av.eventWrites;rep.descriptorChecks=av.descriptorChecks;rep.arenaFrameTag=l.frameTag;

    // Independent raw batch-section verification: NM7 rebuilds only the OLD
    // Verify the batch wrapper independently and send the reconstructed graphics
    // body to NM4b raw verifier via caller-owned bounded scratch. Frozen
    // compiler metadata/constants are expected values; no emitter runs here.
    const uint32_t *ib=reinterpret_cast<const uint32_t*>(backing);
    bool bindingMismatch=false;
    GraphicsCanaryRestoreMode restoreMode=GraphicsCanaryRestoreMode::Union25;
    const TargetError ge=graphicsCanaryVerifyGraphics(ib,ibDwords,base,verifyScratch,verifyScratchDwords,&bindingMismatch,&restoreMode);
    rep.graphicsError=ge;rep.restoreMode=restoreMode;rep.restoreRegisters=restoreMode==GraphicsCanaryRestoreMode::Graphics21?11U:13U;rep.restorePackets=restoreMode==GraphicsCanaryRestoreMode::Graphics21?10U:12U;
    if(ge!=TargetError::Ok)return fail(bindingMismatch?A690GraphicsCanaryError::GraphicsMismatch:A690GraphicsCanaryError::GraphicsRejected);
    // Walk the already independently validated raw IB1: verify exact BGRA
    // RB_MRT_BUF_INFO, VS vertex-ID VFD_CNTL_1 wiring, stage const slots, draw
    // count, then every payload word of the compiler immediate upload.
    size_t wi=0U;uint32_t vsUploads=0U,fsUploads=0U,a001Count=0U,a001Value=0U,rbCount=0U,rbValue=0U,drawCount=0U,
        vsConfigCount=0U,fsConfigCount=0U,vsCntl0Count=0U,fsCntl0Count=0U,vsConfigSlots=0U,fsConfigSlots=0U,vsConfigWord=0U,fsConfigWord=0U;
    while(wi<ibDwords){
        const uint32_t head=ib[wi];const uint32_t nib=head>>28U;
        if(nib==4U){const uint32_t reg=(head>>8U)&0x3ffffU,cnt=head&0x7fU;
            if(wi+1U+size_t(cnt)>ibDwords||cnt==0U)return fail(A690GraphicsCanaryError::GraphicsMismatch);
            const uint32_t *pay=ib+wi+1U;
            if(reg==0xa001U){++a001Count;if(cnt!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);a001Value=pay[0];}
            else if(reg==graphics::kRbMrtBufInfoReg){++rbCount;if(cnt!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);rbValue=pay[0];}
            else if(reg==0xb800U){if(cnt!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);++vsConfigCount;vsConfigWord=pay[0];vsConfigSlots=pay[0]&0x7fU;}
            else if(reg==0xbb10U){if(cnt!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);++fsConfigCount;fsConfigWord=pay[0];fsConfigSlots=pay[0]&0x7fU;}
            else if(reg==0xa800U){if(cnt!=1U||pay[0]!=graphics::graphicsCntl0Word(canaryVsMeta()))return fail(A690GraphicsCanaryError::GraphicsMismatch);++vsCntl0Count;}
            else if(reg==0xa980U){if(cnt!=1U||pay[0]!=graphics::graphicsCntl0Word(canaryFsMeta()))return fail(A690GraphicsCanaryError::GraphicsMismatch);++fsCntl0Count;}
            wi+=1U+size_t(cnt);continue;}
        if(nib!=7U)return fail(A690GraphicsCanaryError::GraphicsMismatch);
        const uint32_t op=(head>>16U)&0x7fU,cnt=head&0x3fffU;const uint32_t *pay=ib+wi+1U;
        if(wi+1U+size_t(cnt)>ibDwords)return fail(A690GraphicsCanaryError::GraphicsMismatch);
        if(op==0x38U)++drawCount;
        if((op==0x32U||op==0x34U)&&cnt>=3U){
            const uint32_t w0=pay[0];const uint32_t src=(w0>>16U)&3U,type=(w0>>14U)&3U,block=(w0>>18U)&0xfU,units=(w0>>22U)&0x3ffU;
            if(src==0U&&type==1U&&(block==8U||block==12U)){
                const uint32_t n=cnt-3U;
                if(block==8U){if(op!=0x32U||units!=kVsConstLenVec4||n!=kVsConstantsDwords||vsUploads!=0U)return fail(A690GraphicsCanaryError::ConstantsImageMismatch);
                    for(uint32_t k=0;k<kVsConstantsDwords;++k)if(pay[3U+k]!=kVsConstants[k])return fail(A690GraphicsCanaryError::ConstantsImageMismatch);
                    ++vsUploads;
                } else {if(op!=0x34U||fsUploads!=0U||kFsConstLenVec4!=0U)return fail(A690GraphicsCanaryError::ConstantsImageMismatch);++fsUploads;}
            }
        }
        wi+=1U+size_t(cnt);
    }
    if(wi!=ibDwords||vsUploads!=1U||fsUploads!=0U)return fail(A690GraphicsCanaryError::ConstantsImageMismatch);
    if(drawCount!=1U||a001Count!=1U||rbCount!=1U||vsConfigCount!=1U||fsConfigCount!=1U||vsCntl0Count!=1U||fsCntl0Count!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);
    if(a001Value!=(0xfcfcfc00U|kVsVertexIdRegId))return fail(A690GraphicsCanaryError::GraphicsMismatch);
    if(rbValue!=graphics::kRbMrtBufInfoBgra8)return fail(A690GraphicsCanaryError::RenderTargetFormatMismatch);
    if(vsConfigSlots!=(graphics::graphicsConstConfigWord(canaryVsMeta())&0x7fU)||fsConfigSlots!=0U||vsConfigWord!=graphics::graphicsConstConfigWord(canaryVsMeta())||fsConfigWord!=graphics::graphicsConstConfigWord(canaryFsMeta()))return fail(A690GraphicsCanaryError::GraphicsMismatch);
    rep.drawPackets=drawCount;rep.vsVertexIdWire=graphics::kVertexIdWireFlag|kVsVertexIdRegId;rep.rbMrtBufInfo=rbValue;
    return A690GraphicsCanaryError::Ok;
}
inline A690GraphicsCanaryError verifyA690GraphicsCanaryPackage(const A690GraphicsCanaryPackage &pkg,const uint8_t *backing,size_t backingBytes,uint32_t *verifyScratch,size_t verifyScratchDwords,A690GraphicsCanaryVerification *out){
    return verifyA690GraphicsCanaryPackage(pkg.ring,size_t(pkg.ringDwords),pkg,backing,backingBytes,verifyScratch,verifyScratchDwords,out);
}
// ==== NM13 pure-memory post-submit graphics readback (no hardware access) =====
// The expected/swap words are little-endian BGRA8 byte tuples [00,80,FF,FF] and
// [FF,80,00,FF]. They describe the format contract; synthetic tests are not
// evidence that real GPU pixels equal either pattern.
inline constexpr uint32_t kExpectedBgraPixelWord=0xFFFF8000U;
inline constexpr uint32_t kChannelSwappedBgraPixelWord=0xFF0080FFU;
struct A690GraphicsCanaryReadbackReport {
    A690GraphicsCanaryError error=A690GraphicsCanaryError::Ok;
    uint32_t fenceValue=0U,expectedFence=kFenceValue;
    uint32_t expectedPixelValue=kExpectedBgraPixelWord,channelSwappedPixelValue=kChannelSwappedBgraPixelWord;
    uint32_t matchedPixels=0U,mismatchedPixels=0U,channelSwappedPixels=0U;
    uint32_t firstMismatchX=0U,firstMismatchY=0U,firstMismatchValue=0U;
};
inline A690GraphicsCanaryError verifyA690GraphicsCanaryReadback(const uint8_t *rwBacking,size_t rwBytes,A690GraphicsCanaryReadbackReport *out){
    A690GraphicsCanaryReadbackReport local{};A690GraphicsCanaryReadbackReport &r=out?*out:local;r=A690GraphicsCanaryReadbackReport{};
    if(rwBacking==nullptr||rwBytes<size_t(kRwSuffixBytes)){r.error=A690GraphicsCanaryError::InvalidArgument;return r.error;}
    __builtin_memcpy(&r.fenceValue,rwBacking+kGraphicsCanaryRwFenceOffset,4U);
    bool first=true;
    for(uint32_t y=0;y<kRenderTargetHeight;++y){
        for(uint32_t x=0;x<kRenderTargetWidth;++x){
            const uint8_t *p=rwBacking+size_t(y)*size_t(kRenderTargetRowBytes)+size_t(x)*4U;
            const uint32_t v=uint32_t(p[0])|(uint32_t(p[1])<<8U)|(uint32_t(p[2])<<16U)|(uint32_t(p[3])<<24U);
            if(v==kExpectedBgraPixelWord){++r.matchedPixels;}
            else {++r.mismatchedPixels;if(first){first=false;r.firstMismatchX=x;r.firstMismatchY=y;r.firstMismatchValue=v;}}
            if(v==kChannelSwappedBgraPixelWord)++r.channelSwappedPixels;
        }
    }
    if(r.fenceValue!=kFenceValue)r.error=A690GraphicsCanaryError::FenceMismatch;
    else if(r.channelSwappedPixels==kRenderTargetWidth*kRenderTargetHeight)r.error=A690GraphicsCanaryError::ChannelSwapDetected;
    else if(r.mismatchedPixels!=0U)r.error=A690GraphicsCanaryError::PixelMismatch;
    return r.error;
}
inline void graphicsReadbackDiagText(char *dst,size_t cap,size_t &at,const char *s){while(*s!=0&&at+1U<cap)dst[at++]=*s++;if(cap!=0U)dst[at<cap?at:cap-1U]=0;}
inline void graphicsReadbackDiagHex(char *dst,size_t cap,size_t &at,uint32_t v){static const char d[]="0123456789ABCDEF";graphicsReadbackDiagText(dst,cap,at,"0x");for(int s=28;s>=0;s-=4){if(at+1U<cap)dst[at++]=d[(v>>uint32_t(s))&15U];if(cap!=0U)dst[at<cap?at:cap-1U]=0;}}
inline size_t formatA690GraphicsCanaryReadback(const A690GraphicsCanaryReadbackReport &r,char *dst,size_t cap){
    if(dst==nullptr||cap==0U)return 0U;size_t at=0U;dst[0]=0;
    graphicsReadbackDiagText(dst,cap,at,"NM13 graphics readback rc=");graphicsReadbackDiagText(dst,cap,at,graphicsCanaryErrorName(r.error));
    graphicsReadbackDiagText(dst,cap,at," fence=");graphicsReadbackDiagHex(dst,cap,at,r.fenceValue);graphicsReadbackDiagText(dst,cap,at," expectedFence=");graphicsReadbackDiagHex(dst,cap,at,r.expectedFence);
    graphicsReadbackDiagText(dst,cap,at," expectedPixel=");graphicsReadbackDiagHex(dst,cap,at,r.expectedPixelValue);graphicsReadbackDiagText(dst,cap,at," channelSwappedPixel=");graphicsReadbackDiagHex(dst,cap,at,r.channelSwappedPixelValue);
    graphicsReadbackDiagText(dst,cap,at," matchedPixels=");graphicsReadbackDiagHex(dst,cap,at,r.matchedPixels);graphicsReadbackDiagText(dst,cap,at," mismatchedPixels=");graphicsReadbackDiagHex(dst,cap,at,r.mismatchedPixels);graphicsReadbackDiagText(dst,cap,at," channelSwappedPixels=");graphicsReadbackDiagHex(dst,cap,at,r.channelSwappedPixels);
    graphicsReadbackDiagText(dst,cap,at," firstMismatchX=");graphicsReadbackDiagHex(dst,cap,at,r.firstMismatchX);graphicsReadbackDiagText(dst,cap,at," firstMismatchY=");graphicsReadbackDiagHex(dst,cap,at,r.firstMismatchY);graphicsReadbackDiagText(dst,cap,at," firstMismatchValue=");graphicsReadbackDiagHex(dst,cap,at,r.firstMismatchValue);
    return at;
}
inline A690GraphicsCanaryError buildA690GraphicsCanaryPackageSplitWithRestore(uint64_t baseIova,
        admission::A690AdmissionScratch*scratch,uint8_t*roBacking,size_t roBytes,uint8_t*rwBacking,size_t rwBytes,GraphicsCanaryRestoreMode restoreMode,A690GraphicsCanaryPackage*out){
    if(out==nullptr)return A690GraphicsCanaryError::InvalidArgument;
    __builtin_memset(out,0,sizeof(*out));
    if(restoreMode!=GraphicsCanaryRestoreMode::Union25&&restoreMode!=GraphicsCanaryRestoreMode::Graphics21)return A690GraphicsCanaryError::InvalidArgument;
    if(scratch==nullptr||roBacking==nullptr||rwBacking==nullptr)return A690GraphicsCanaryError::InvalidArgument;
    if(arena::arenaByteRangesOverlap(roBacking,roBytes,rwBacking,rwBytes))return A690GraphicsCanaryError::InvalidArgument;
    const uint64_t windowBytes=uint64_t(kGraphicsCanaryGpuWindowBytes);
    A690GraphicsCanaryError ce=graphicsCanaryBaseGeometry(baseIova,windowBytes);
    if(ce!=A690GraphicsCanaryError::Ok)return ce;
    if(roBytes<size_t(kRoPrefixBytes)||rwBytes<size_t(kRwSuffixBytes))return A690GraphicsCanaryError::BackingTooSmall;
    if((reinterpret_cast<uintptr_t>(roBacking)&3U)!=0U||(reinterpret_cast<uintptr_t>(rwBacking)&3U)!=0U)return A690GraphicsCanaryError::BackingMisaligned;
    const uint64_t vsIova=baseIova+kVsCodeRegionOffset,fsIova=baseIova+kFsCodeRegionOffset;
    const uint64_t rtIova=baseIova+kRenderTargetRegionOffset,fenceIova=baseIova+kFenceRegionOffset,ccuIova=baseIova+kCcuRegionOffset;
    auto &plan=scratch->plan;
    wire::wireResetPlan(plan);
    plan.view.chipId=kChipIdA690;plan.view.ccuScratchIova=ccuIova;plan.view.fenceIova=fenceIova;
    plan.view.fenceValue=kFenceValue;plan.view.fenceIrq=false;
    graphics::GraphicsSubmission &g=plan.solid[0];g=graphics::GraphicsSubmission{};
    g.vs=canaryVsMeta();g.fs=canaryFsMeta();
    g.vsCode=kVsWords;g.fsCode=kFsWords;g.vsDwords=kVsDwords;g.fsDwords=kFsDwords;g.vsIova=vsIova;g.fsIova=fsIova;
    g.vsConstants=kVsConstants;g.fsConstants=nullptr;
    g.width=kRenderTargetWidth;g.height=kRenderTargetHeight;g.rtIova=rtIova;g.rtArrayPitchBytes=kRenderTargetArrayPitchBytes;
    g.fenceIova=fenceIova;g.fenceValue=kFenceValue;g.ccuScratchIova=ccuIova;
    g.rtFormat=graphics::PixelFormat::Bgra8Unorm;g.vsVertexIdWire=kVsVertexIdWire;
    plan.ops[0]=batch::batchSolidOp(g);
    plan.opCount=1U;plan.computeCount=0U;plan.solidCount=1U;plan.quadCount=0U;plan.constantCount=0U;
    plan.view.opCount=1U;plan.view.ccuScratchIova=ccuIova;plan.view.fenceIova=fenceIova;plan.view.fenceValue=kFenceValue;plan.view.fenceIrq=false;
    if(plan.view.ops==nullptr)plan.view.ops=plan.ops;
    TargetError te=batch::validateA690BatchSubmissionInto(plan.submission(),plan.batchWorkspace.resources,batch::kBatchMaxResources);
    if(te!=TargetError::Ok){wire::wireResetPlan(plan);return A690GraphicsCanaryError::TargetRejected;}
    __builtin_memset(roBacking,0,size_t(kRoPrefixBytes));
    __builtin_memset(rwBacking,0,size_t(kRwSuffixBytes));
    size_t emitted=0U;uint64_t digest=0ULL;
    if(restoreMode==GraphicsCanaryRestoreMode::Union25){
        te=batch::emitA690BatchSubmissionInto(plan.submission(),reinterpret_cast<uint32_t*>(roBacking),kIbPageDwords,&emitted,&digest,plan.batchWorkspace);
    }else{
        emitted=0U;
        te=graphics::emitA690GraphicsSubmission(plan.solid[0],reinterpret_cast<uint32_t*>(roBacking),kIbPageDwords,&emitted,nullptr,nullptr);
        if(te==TargetError::Ok)digest=arena::arenaFnvStorage(roBacking,emitted*4U);
    }
    if(te!=TargetError::Ok||emitted!=size_t(restoreMode==GraphicsCanaryRestoreMode::Graphics21?kGraphicsCanaryIbDwords21:kGraphicsCanaryIbDwords)||emitted>size_t(kIbPageDwords)||emitted>size_t(kGraphicsCanaryMaxIbDwords)){
        wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));__builtin_memset(roBacking,0,size_t(kRoPrefixBytes));__builtin_memset(rwBacking,0,size_t(kRwSuffixBytes));return A690GraphicsCanaryError::InternalInvariant;
    }
    // NM9 split materialization keeps IB1 in the RO BO and scatters known payloads into RO/RW.
    arena::A690ArenaError ae=arena::materializeA690ArenaSplit(plan,out->arena,roBacking+kGraphicsCanaryArenaImageOffset,size_t(kGraphicsCanaryRoArenaBytes),rwBacking,rwBytes);
    if(ae!=arena::A690ArenaError::Ok){wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));__builtin_memset(roBacking,0,size_t(kRoPrefixBytes));__builtin_memset(rwBacking,0,size_t(kRwSuffixBytes));return ae==arena::A690ArenaError::BufferTooSmall?A690GraphicsCanaryError::BackingTooSmall:A690GraphicsCanaryError::ArenaRejected;}
    if(out->arena.segmentCount!=5U||out->arena.materializedCount!=2U||out->arena.packedBytes!=uint64_t(kGraphicsCanaryArenaPackedBytes)){
        wire::wireResetPlan(plan);__builtin_memset(out,0,sizeof(*out));__builtin_memset(roBacking,0,size_t(kRoPrefixBytes));__builtin_memset(rwBacking,0,size_t(kRwSuffixBytes));return A690GraphicsCanaryError::InternalInvariant;
    }
    out->magic=kPackageMagic;out->version=kPackageVersion;out->baseIova=baseIova;out->windowBytes=windowBytes;
    out->roPrefixBytes=kRoPrefixBytes;out->rwSuffixBytes=kRwSuffixBytes;
    out->ring[0]=kRingHeader;out->ring[1]=uint32_t(baseIova&0xffffffffULL);out->ring[2]=uint32_t(baseIova>>32U);out->ring[3]=uint32_t(emitted);
    out->ringDwords=kRingDwords;out->ibDwords=uint32_t(emitted);out->ibFnv1a64=digest;
    out->roPrefixFnv1a64=arena::arenaFnvStorage(roBacking,size_t(kRoPrefixBytes));
    return A690GraphicsCanaryError::Ok;
}



// ==== NM13 graphics zero-staging split BO builder and verifier ================
// Caller supplies separately mapped BO images. No temporary contiguous copy is
// made: IB/VS/FS are written to RO, mutable placeholder pages to RW. Legacy
// contiguous APIs above remain byte-for-byte compatible.
inline A690GraphicsCanaryError buildA690GraphicsCanaryPackageSplit(uint64_t baseIova,admission::A690AdmissionScratch*scratch,uint8_t*roBacking,size_t roBytes,uint8_t*rwBacking,size_t rwBytes,A690GraphicsCanaryPackage*out){
    return buildA690GraphicsCanaryPackageSplitWithRestore(baseIova,scratch,roBacking,roBytes,rwBacking,rwBytes,GraphicsCanaryRestoreMode::Union25,out);
}
inline A690GraphicsCanaryError buildA690GraphicsCanaryPackageSplit(uint64_t baseIova,admission::A690AdmissionScratch*scratch,uint8_t*roBacking,size_t roBytes,uint8_t*rwBacking,size_t rwBytes,GraphicsCanaryRestoreMode restoreMode,A690GraphicsCanaryPackage*out){
    return buildA690GraphicsCanaryPackageSplitWithRestore(baseIova,scratch,roBacking,roBytes,rwBacking,rwBytes,restoreMode,out);
}
inline A690GraphicsCanaryError buildA690GraphicsCanaryPackage(uint64_t baseIova,uint64_t windowBytes,admission::A690AdmissionScratch*scratch,uint8_t*backing,size_t backingBytes,GraphicsCanaryRestoreMode restoreMode,A690GraphicsCanaryPackage*out){
    return buildA690GraphicsCanaryPackageWithRestore(baseIova,windowBytes,scratch,backing,backingBytes,restoreMode,out);
}

inline A690GraphicsCanaryError verifyA690GraphicsCanaryPackageSplit(const uint32_t *ring,size_t ringDwords,
        const A690GraphicsCanaryPackage &pkg,const uint8_t *roBacking,size_t roBytes,const uint8_t *rwBacking,size_t rwBytes,uint32_t *verifyScratch,size_t verifyScratchDwords,A690GraphicsCanaryVerification *out){
    A690GraphicsCanaryVerification local{};A690GraphicsCanaryVerification &rep=out?*out:local;rep=A690GraphicsCanaryVerification{};
    auto fail=[&](A690GraphicsCanaryError e)->A690GraphicsCanaryError{rep.error=e;return e;};
    if(ring==nullptr||roBacking==nullptr||rwBacking==nullptr)return fail(A690GraphicsCanaryError::InvalidArgument);
    if(arena::arenaByteRangesOverlap(roBacking,roBytes,rwBacking,rwBytes))return fail(A690GraphicsCanaryError::InvalidArgument);
    if(verifyScratch==nullptr||verifyScratchDwords<batch::kBatchOpScratchDwords)return fail(A690GraphicsCanaryError::InvalidArgument);
    if(pkg.magic!=kPackageMagic||pkg.version!=kPackageVersion)return fail(A690GraphicsCanaryError::InvalidPackage);
    A690GraphicsCanaryError ce=graphicsCanaryBaseGeometry(pkg.baseIova,pkg.windowBytes);
    if(ce!=A690GraphicsCanaryError::Ok)return fail(ce);
    if(!graphicsCanaryWindowContract(pkg))return fail(A690GraphicsCanaryError::WindowContractMismatch);
    if(pkg.windowBytes>uint64_t(SIZE_MAX)||roBytes<size_t(kRoPrefixBytes)||rwBytes<size_t(kRwSuffixBytes))return fail(A690GraphicsCanaryError::BackingTooSmall);
    if((reinterpret_cast<uintptr_t>(roBacking)&3U)!=0U||(reinterpret_cast<uintptr_t>(rwBacking)&3U)!=0U)return fail(A690GraphicsCanaryError::BackingMisaligned);
    uint32_t firstWord=0U;__builtin_memcpy(&firstWord,roBacking,4U);
    const bool graphics21=(firstWord>>28U)==4U&&((firstWord>>8U)&0x3ffffU)==0xaaf2U;
    const size_t ibDwords=graphics21?size_t(kGraphicsCanaryIbDwords21):size_t(kGraphicsCanaryIbDwords);
    if(ringDwords!=size_t(kRingDwords)||pkg.ringDwords!=kRingDwords)return fail(A690GraphicsCanaryError::RingSizeMismatch);
    for(uint32_t i=0;i<kRingDwords;++i)if(ring[i]!=pkg.ring[i])return fail(A690GraphicsCanaryError::RingStoredMismatch);
    if(pkg.ibDwords!=uint32_t(ibDwords))return fail(A690GraphicsCanaryError::IbDwordCountMismatch);
    const uint32_t h=ring[0];
    if((h>>28U)!=7U)return fail(A690GraphicsCanaryError::RingBadType);
    if((h&0x0f000000U)!=0U)return fail(A690GraphicsCanaryError::RingReservedBits);
    const uint32_t opcode=(h>>16U)&0x7fU,count=h&0x3fffU;
    if(((h>>15U)&1U)!=gaokun::a690::pm4OddParityBit(count)||((h>>23U)&1U)!=gaokun::a690::pm4OddParityBit(opcode))return fail(A690GraphicsCanaryError::RingBadParity);
    if(opcode!=kIndirectOpcode)return fail(A690GraphicsCanaryError::RingBadOpcode);
    if(count!=3U)return fail(A690GraphicsCanaryError::RingBadCount);
    const uint64_t target=uint64_t(ring[1])|(uint64_t(ring[2])<<32U);
    if(target!=pkg.baseIova||(target&(uint64_t(kOsPageBytes)-1ULL))!=0ULL)return fail(A690GraphicsCanaryError::RingAddressMismatch);
    if(ring[3]!=uint32_t(ibDwords))return fail(A690GraphicsCanaryError::RingIbDwordsMismatch);

    const uint8_t *arenaImage=roBacking+kGraphicsCanaryArenaImageOffset;
    if(pkg.arena.materialized!=arenaImage||pkg.arena.materializedBytes!=size_t(kGraphicsCanaryRoArenaBytes))return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
    const uint64_t actualIbHash=arena::arenaFnvStorage(roBacking,ibDwords*4U);
    if(actualIbHash!=pkg.ibFnv1a64)return fail(A690GraphicsCanaryError::IbHashMismatch);
    const uint64_t actualRoHash=arena::arenaFnvStorage(roBacking,size_t(kRoPrefixBytes));
    if(actualRoHash!=pkg.roPrefixFnv1a64)return fail(A690GraphicsCanaryError::RoPrefixHashMismatch);
    rep.ringDwords=kRingDwords;rep.ibDwords=uint32_t(ibDwords);rep.roPrefixBytes=kRoPrefixBytes;rep.rwSuffixBytes=kRwSuffixBytes;
    rep.ringFnv1a64=arena::arenaFnvStorage(ring,size_t(kRingDwords)*4U);rep.ibFnv1a64=actualIbHash;rep.roPrefixFnv1a64=actualRoHash;

    const arena::A690ArenaLayout &l=pkg.arena;
    if(l.magic!=arena::kA690ArenaMagic||l.version!=arena::kA690ArenaVersion||l.segmentCount!=5U||l.materializedCount!=2U||
        l.packedBytes!=uint64_t(kGraphicsCanaryArenaPackedBytes)||l.materializedBytes!=size_t(kGraphicsCanaryRoArenaBytes)||l.materialized!=arenaImage)
        return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
    const uint64_t base=pkg.baseIova,end=base+pkg.windowBytes,roEnd=base+uint64_t(kRoPrefixBytes);
    if(roEnd>end)return fail(A690GraphicsCanaryError::WindowBounds);
    for(uint32_t i=0;i<l.segmentCount;++i){
        const arena::A690ArenaSegment &s=l.segments[i];
        if(s.bytes==0ULL||s.iova<base||s.iova>=end||s.iova>batch::kBatchIovaLimit||s.bytes>batch::kBatchIovaLimit||s.iova>batch::kBatchIovaLimit-s.bytes||s.bytes>end-s.iova)return fail(A690GraphicsCanaryError::WindowBounds);
        if(s.bufferOffset>=uint64_t(kGraphicsCanaryArenaPackedBytes)||(s.bufferOffset&(kOsPageBytes-1ULL))!=0ULL)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
        if(s.bufferOffset>uint64_t(kGraphicsCanaryArenaPackedBytes)-s.bytes)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
        const bool readOnly=s.access==arena::A690ArenaAccess::ReadOnly;
        const bool roSpan=s.iova>=base&&s.bytes<=roEnd-s.iova;
        const bool rwSpan=s.iova>=roEnd&&s.bytes<=end-s.iova;
        if((readOnly&&!roSpan)||(!readOnly&&!rwSpan))return fail(A690GraphicsCanaryError::WindowPermission);
    }
    struct Expected {arena::A690ArenaKind kind;uint64_t iova,bytes,bufferOffset,contentHash;arena::A690ArenaAccess access;uint32_t uses,instrUnits,codeDwords,constLen,dim0,dim1,rowPitch,arrayPitch,fenceValue;bool materialized;graphics::PixelFormat format;};
    const Expected e[5]={
        {arena::A690ArenaKind::Code,base+kVsCodeRegionOffset,kCodeReservedBytes,0ULL,kVsFnv1a64,arena::A690ArenaAccess::ReadOnly,arena::kArenaUseVsCode,kInstrLen,kVsDwords,kVsConstLenVec4,0U,0U,0U,0U,0U,true,graphics::PixelFormat::Rgba8Unorm},
        {arena::A690ArenaKind::Code,base+kFsCodeRegionOffset,kCodeReservedBytes,4096ULL,kFsFnv1a64,arena::A690ArenaAccess::ReadOnly,arena::kArenaUseFsCode,kInstrLen,kFsDwords,kFsConstLenVec4,0U,0U,0U,0U,0U,true,graphics::PixelFormat::Rgba8Unorm},
        {arena::A690ArenaKind::RenderTarget,base+kRenderTargetRegionOffset,uint64_t(kRenderTargetArrayPitchBytes),8192ULL,0ULL,arena::A690ArenaAccess::RenderWrite,arena::kArenaUseRenderTarget,0U,0U,0U,kRenderTargetWidth,kRenderTargetHeight,kRenderTargetRowBytes,kRenderTargetArrayPitchBytes,0U,false,graphics::PixelFormat::Bgra8Unorm},
        {arena::A690ArenaKind::Fence,base+kFenceRegionOffset,8ULL,24576ULL,0ULL,arena::A690ArenaAccess::ReadWrite,arena::kArenaUseFence,0U,0U,0U,0U,0U,0U,0U,kFenceValue,false,graphics::PixelFormat::Rgba8Unorm},
        {arena::A690ArenaKind::CcuScratch,base+kCcuRegionOffset,8ULL,28672ULL,0ULL,arena::A690ArenaAccess::ReadWrite,arena::kArenaUseCcuScratch,0U,0U,0U,0U,0U,0U,0U,0U,false,graphics::PixelFormat::Rgba8Unorm},
    };
    for(uint32_t i=0;i<5U;++i){
        const arena::A690ArenaSegment &s=l.segments[i];const Expected &x=e[i];
        if(s.kind!=x.kind||s.iova!=x.iova||s.bytes!=x.bytes||s.bufferOffset!=x.bufferOffset||s.materializedContent!=x.materialized||
            s.instrUnits!=x.instrUnits||s.codeDwords!=x.codeDwords||s.constLenVec4!=x.constLen||s.descriptorCount!=0U||
            s.width!=x.dim0||s.height!=x.dim1||s.rowPitch!=x.rowPitch||s.arrayPitch!=x.arrayPitch||s.fenceValue!=x.fenceValue)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
        if(s.pixelFormat!=x.format)return fail(x.kind==arena::A690ArenaKind::RenderTarget?A690GraphicsCanaryError::RenderTargetFormatMismatch:A690GraphicsCanaryError::ArenaRecordMismatch);
        if(s.access!=x.access||s.uses!=x.uses)return fail(A690GraphicsCanaryError::WindowPermission);
        if(x.materialized){if(s.contentFnv1a64!=x.contentHash)return fail(i==0U?A690GraphicsCanaryError::VsImageMismatch:A690GraphicsCanaryError::FsImageMismatch);}
        else if(s.contentFnv1a64!=0ULL)return fail(A690GraphicsCanaryError::ArenaRecordMismatch);
    }
    uint64_t ft=14695981039346656037ULL;
    for(uint32_t i=0;i<l.segmentCount;++i){const arena::A690ArenaSegment &s=l.segments[i];
        ft=arena::arenaFnvWord(ft,uint32_t(s.iova));ft=arena::arenaFnvWord(ft,uint32_t(s.iova>>32U));
        ft=arena::arenaFnvWord(ft,uint32_t(s.bytes));ft=arena::arenaFnvWord(ft,uint32_t(s.bytes>>32U));
        ft=arena::arenaFnvWord(ft,uint32_t(s.uses));ft=arena::arenaFnvWord(ft,uint32_t(s.kind));ft=arena::arenaFnvWord(ft,uint32_t(s.access));
    }
    if(ft!=l.frameTag)return fail(A690GraphicsCanaryError::ArenaFrameTagMismatch);

    // Frozen machine code byte-for-byte: real pinned Mesa produced assets.
    const uint8_t *vsImage=roBacking+kVsCodeRegionOffset,*fsImage=roBacking+kFsCodeRegionOffset;
    for(uint32_t i=0;i<kCodeReservedBytes;++i){uint8_t b=0U;__builtin_memcpy(&b,vsImage+i,1U);if(b!=reinterpret_cast<const uint8_t*>(kVsWords)[i])return fail(A690GraphicsCanaryError::VsImageMismatch);}
    for(uint32_t i=0;i<kCodeReservedBytes;++i){uint8_t b=0U;__builtin_memcpy(&b,fsImage+i,1U);if(b!=reinterpret_cast<const uint8_t*>(kFsWords)[i])return fail(A690GraphicsCanaryError::FsImageMismatch);}
    // RO page tails are deterministic zero; only documented live bytes exist.
    for(uint32_t off=uint32_t(ibDwords)*4U;off<kVsCodeRegionOffset;++off){uint8_t b=0U;__builtin_memcpy(&b,roBacking+off,1U);if(b!=0U)return fail(A690GraphicsCanaryError::RoPaddingNotZero);}
    for(uint32_t off=kVsCodeRegionOffset+kCodeReservedBytes;off<kFsCodeRegionOffset;++off){uint8_t b=0U;__builtin_memcpy(&b,roBacking+off,1U);if(b!=0U)return fail(A690GraphicsCanaryError::RoPaddingNotZero);}
    for(uint32_t off=kFsCodeRegionOffset+kCodeReservedBytes;off<kRoPrefixBytes;++off){uint8_t b=0U;__builtin_memcpy(&b,roBacking+off,1U);if(b!=0U)return fail(A690GraphicsCanaryError::RoPaddingNotZero);}
    // Entire RW suffix must be zero before the first hardware submission.
    for(uint32_t off=0U;off<kRwSuffixBytes;++off){uint8_t b=0U;__builtin_memcpy(&b,rwBacking+off,1U);if(b!=0U)return fail(A690GraphicsCanaryError::PlaceholderNotZero);}

    // NM9 is the first semantic gate after the raw hashes: a BGRA RB_MRT_BUF_INFO
    // tamper with recomputed hashes fails here through Arena raw verification.
    arena::A690ArenaVerification av{};
    arena::A690ArenaError ae=arena::verifyA690Pm4AgainstArenaSplit(reinterpret_cast<const uint32_t*>(roBacking),ibDwords,l,arenaImage,size_t(kGraphicsCanaryRoArenaBytes),rwBacking,rwBytes,&av);
    rep.arenaError=ae;
    if(ae!=arena::A690ArenaError::Ok)return fail(A690GraphicsCanaryError::ArenaRejected);
    rep.arenaSegments=av.segments;rep.materializedSegmentsChecked=av.materializedSegmentsChecked;rep.placeholderSegments=av.placeholderSegments;
    rep.type4Packets=av.type4Packets;rep.type7Packets=av.type7Packets;rep.iovaReferences=av.iovaReferences;
    rep.eventWrites=av.eventWrites;rep.descriptorChecks=av.descriptorChecks;rep.arenaFrameTag=l.frameTag;

    // Independent raw batch-section verification: NM7 rebuilds only the OLD
    // Verify the batch wrapper independently and send the reconstructed graphics
    // body to NM4b raw verifier via caller-owned bounded scratch. Frozen
    // compiler metadata/constants are expected values; no emitter runs here.
    const uint32_t *ib=reinterpret_cast<const uint32_t*>(roBacking);
    bool bindingMismatch=false;
    GraphicsCanaryRestoreMode restoreMode=GraphicsCanaryRestoreMode::Union25;
    const TargetError ge=graphicsCanaryVerifyGraphics(ib,ibDwords,base,verifyScratch,verifyScratchDwords,&bindingMismatch,&restoreMode);
    rep.graphicsError=ge;rep.restoreMode=restoreMode;rep.restoreRegisters=restoreMode==GraphicsCanaryRestoreMode::Graphics21?11U:13U;rep.restorePackets=restoreMode==GraphicsCanaryRestoreMode::Graphics21?10U:12U;
    if(ge!=TargetError::Ok)return fail(bindingMismatch?A690GraphicsCanaryError::GraphicsMismatch:A690GraphicsCanaryError::GraphicsRejected);
    // Walk the already independently validated raw IB1: verify exact BGRA
    // RB_MRT_BUF_INFO, VS vertex-ID VFD_CNTL_1 wiring, stage const slots, draw
    // count, then every payload word of the compiler immediate upload.
    size_t wi=0U;uint32_t vsUploads=0U,fsUploads=0U,a001Count=0U,a001Value=0U,rbCount=0U,rbValue=0U,drawCount=0U,
        vsConfigCount=0U,fsConfigCount=0U,vsCntl0Count=0U,fsCntl0Count=0U,vsConfigSlots=0U,fsConfigSlots=0U,vsConfigWord=0U,fsConfigWord=0U;
    while(wi<ibDwords){
        const uint32_t head=ib[wi];const uint32_t nib=head>>28U;
        if(nib==4U){const uint32_t reg=(head>>8U)&0x3ffffU,cnt=head&0x7fU;
            if(wi+1U+size_t(cnt)>ibDwords||cnt==0U)return fail(A690GraphicsCanaryError::GraphicsMismatch);
            const uint32_t *pay=ib+wi+1U;
            if(reg==0xa001U){++a001Count;if(cnt!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);a001Value=pay[0];}
            else if(reg==graphics::kRbMrtBufInfoReg){++rbCount;if(cnt!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);rbValue=pay[0];}
            else if(reg==0xb800U){if(cnt!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);++vsConfigCount;vsConfigWord=pay[0];vsConfigSlots=pay[0]&0x7fU;}
            else if(reg==0xbb10U){if(cnt!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);++fsConfigCount;fsConfigWord=pay[0];fsConfigSlots=pay[0]&0x7fU;}
            else if(reg==0xa800U){if(cnt!=1U||pay[0]!=graphics::graphicsCntl0Word(canaryVsMeta()))return fail(A690GraphicsCanaryError::GraphicsMismatch);++vsCntl0Count;}
            else if(reg==0xa980U){if(cnt!=1U||pay[0]!=graphics::graphicsCntl0Word(canaryFsMeta()))return fail(A690GraphicsCanaryError::GraphicsMismatch);++fsCntl0Count;}
            wi+=1U+size_t(cnt);continue;}
        if(nib!=7U)return fail(A690GraphicsCanaryError::GraphicsMismatch);
        const uint32_t op=(head>>16U)&0x7fU,cnt=head&0x3fffU;const uint32_t *pay=ib+wi+1U;
        if(wi+1U+size_t(cnt)>ibDwords)return fail(A690GraphicsCanaryError::GraphicsMismatch);
        if(op==0x38U)++drawCount;
        if((op==0x32U||op==0x34U)&&cnt>=3U){
            const uint32_t w0=pay[0];const uint32_t src=(w0>>16U)&3U,type=(w0>>14U)&3U,block=(w0>>18U)&0xfU,units=(w0>>22U)&0x3ffU;
            if(src==0U&&type==1U&&(block==8U||block==12U)){
                const uint32_t n=cnt-3U;
                if(block==8U){if(op!=0x32U||units!=kVsConstLenVec4||n!=kVsConstantsDwords||vsUploads!=0U)return fail(A690GraphicsCanaryError::ConstantsImageMismatch);
                    for(uint32_t k=0;k<kVsConstantsDwords;++k)if(pay[3U+k]!=kVsConstants[k])return fail(A690GraphicsCanaryError::ConstantsImageMismatch);
                    ++vsUploads;
                } else {if(op!=0x34U||fsUploads!=0U||kFsConstLenVec4!=0U)return fail(A690GraphicsCanaryError::ConstantsImageMismatch);++fsUploads;}
            }
        }
        wi+=1U+size_t(cnt);
    }
    if(wi!=ibDwords||vsUploads!=1U||fsUploads!=0U)return fail(A690GraphicsCanaryError::ConstantsImageMismatch);
    if(drawCount!=1U||a001Count!=1U||rbCount!=1U||vsConfigCount!=1U||fsConfigCount!=1U||vsCntl0Count!=1U||fsCntl0Count!=1U)return fail(A690GraphicsCanaryError::GraphicsMismatch);
    if(a001Value!=(0xfcfcfc00U|kVsVertexIdRegId))return fail(A690GraphicsCanaryError::GraphicsMismatch);
    if(rbValue!=graphics::kRbMrtBufInfoBgra8)return fail(A690GraphicsCanaryError::RenderTargetFormatMismatch);
    if(vsConfigSlots!=(graphics::graphicsConstConfigWord(canaryVsMeta())&0x7fU)||fsConfigSlots!=0U||vsConfigWord!=graphics::graphicsConstConfigWord(canaryVsMeta())||fsConfigWord!=graphics::graphicsConstConfigWord(canaryFsMeta()))return fail(A690GraphicsCanaryError::GraphicsMismatch);
    rep.drawPackets=drawCount;rep.vsVertexIdWire=graphics::kVertexIdWireFlag|kVsVertexIdRegId;rep.rbMrtBufInfo=rbValue;
    return A690GraphicsCanaryError::Ok;
}

inline A690GraphicsCanaryError verifyA690GraphicsCanaryPackageSplit(const A690GraphicsCanaryPackage &pkg,const uint8_t *roBacking,size_t roBytes,const uint8_t *rwBacking,size_t rwBytes,uint32_t *verifyScratch,size_t verifyScratchDwords,A690GraphicsCanaryVerification *out){
    return verifyA690GraphicsCanaryPackageSplit(pkg.ring,size_t(pkg.ringDwords),pkg,roBacking,roBytes,rwBacking,rwBytes,verifyScratch,verifyScratchDwords,out);
}

} // namespace gaokun::a690::gfxcanary
#endif
