// SPDX-License-Identifier: BSD-2-Clause-Patent
// NM10 — A690 first minimal Compute-only canary package + independently decoded
// IB1 wrapper. Host-offline, freestanding C++17, no KMD/HW submission.
//
// Provenance: the real A690 gen-6 CS below is the exact cv->bin produced by the
// pinned Mesa 85fda3b36405bcaea8bffc64aa4f2651dc90770d compiler for the NIR in
// tests/native_metal_a690_canary_mesa.cpp (four scalar SSBO stores at byte
// offsets 0,4,8,12; local size 1x1x1, one SSBO). No CS bytes are hand encoded.
// CP_INDIRECT_BUFFER calibration: pinned Mesa freedreno_pm4.h pm4_pkt7_hdr,
// adreno_pm4.xml CP_INDIRECT_BUFFER domain (IB_BASE reg64 at 0, IB_SIZE low
// 20 bits at word 2), and a6xx/fd6_emit.h fd6_emit_ib() which emits exactly
// count=3 Type7 words: [pm4_pkt7_hdr(opcode=0x3f,cnt=3), base_lo, base_hi,
// dwords_in_target]. dwords is a 32-bit word count (Mesa divides bytes by 4),
// must be >0 and fit low 20 bits. The local canary contract is stricter than
// Mesa's 64-byte ring suballocation: the target is a 4 KiB page boundary inside
// a caller-owned 4 KiB-aligned window. No hardware fetch behavior is assumed.
#ifndef GAOKUN_A690_CANARY_H
#define GAOKUN_A690_CANARY_H
#include "GaokunA690Admission.h"
#include "GaokunA690Arena.h"
namespace gaokun::a690::canary {
namespace admission = gaokun::a690::admission;
namespace arena = gaokun::a690::arena;
namespace batch = gaokun::a690::batch;
namespace compute = gaokun::a690::compute;
using gaokun::a690::TargetError;

inline constexpr uint32_t kOsPageBytes = 4096U;
// The caller's backing buffer is the CPU image of one contiguous GPU window.
// Its six deterministic 4 KiB reservations start with IB1; the next four
// (CS, descriptor table, SSBO, fence) coincide with NM9 Arena's compact
// materialized segment order. The final CCU page is reserved/zeroed outside
// Arena: a compute-only IB emits no CCU event, and NM9 rejects unreferenced
// segment metadata. This is a software layout contract, not a hardware VMA.
inline constexpr uint32_t kIbRegionOffset = 0U;
inline constexpr uint32_t kCodeRegionOffset = 1U * kOsPageBytes;
inline constexpr uint32_t kDescriptorRegionOffset = 2U * kOsPageBytes;
inline constexpr uint32_t kSsboRegionOffset = 3U * kOsPageBytes;
inline constexpr uint32_t kFenceRegionOffset = 4U * kOsPageBytes;
inline constexpr uint32_t kCcuRegionOffset = 5U * kOsPageBytes;
inline constexpr uint32_t kCanaryGpuWindowBytes = 6U * kOsPageBytes; // 24,576
// NM13 future two-BO contract: RO = IB,CS,descriptors; RW = SSBO,Fence,CCU.
inline constexpr uint32_t kCanaryRoPrefixBytes = 3U * kOsPageBytes; // 12,288
inline constexpr uint32_t kCanaryRwSuffixBytes = 3U * kOsPageBytes; // 12,288
inline constexpr uint32_t kCanaryReadbackFenceOffset = kFenceRegionOffset - kCanaryRoPrefixBytes; // RW +0x1000
static_assert(kCanaryRoPrefixBytes + kCanaryRwSuffixBytes == kCanaryGpuWindowBytes, "NM13 compute split bytes");
inline constexpr uint32_t kCanaryArenaImageOffset = kOsPageBytes;
inline constexpr uint32_t kCanaryArenaPackedBytes = 4U * kOsPageBytes; // 16,384 materialized/validated Arena bytes
inline constexpr uint32_t kCanaryCcuScratchBytes = kOsPageBytes; // reserved zeroed RW scratch, unreferenced by compute-only IB
inline constexpr uint32_t kCanarySsboBytes = kOsPageBytes;
inline constexpr uint32_t kCanaryFenceValue = 0xA690F00DU;
inline constexpr uint32_t kCanaryPackageMagic = 0x4E414339U; // little-endian "9CAN"
inline constexpr uint32_t kCanaryPackageVersion = 1U;
inline constexpr uint32_t kCanaryRingDwords = 4U;
inline constexpr uint32_t kCanaryIbPageDwords = kOsPageBytes / 4U;
inline constexpr uint32_t kCanaryMaxIbDwords = 0x000fffffU; // 20-bit IB_SIZE
inline constexpr uint32_t kCanaryIndirectOpcode = 0x3fU;
inline constexpr uint32_t kCanaryRingHeader = pm4Type7Header(kCanaryIndirectOpcode, 3U);
static_assert(kCanaryRingHeader == 0x70bf8003U, "A690 CP_INDIRECT_BUFFER Type7 odd-parity header changed");
static_assert(kCanaryGpuWindowBytes == kCanaryArenaImageOffset + kCanaryArenaPackedBytes + kCanaryCcuScratchBytes, "window/arena/ccu image mismatch");

// Frozen real compiler asset. Expected SSBO words are also the NIR inputs to
// the producer: the compiler emitted one cat6 stib with a four-dword write.
inline constexpr uint32_t kExpectedWords[4] = {0xA690C0DEU, 0x0F1E2D3CU, 0x5A5A5A5AU, 0xDEADBEEFU};
inline constexpr uint32_t kConstLenVec4 = 0U;
inline constexpr uint32_t kInstrLen = 1U;
inline constexpr int32_t kMaxReg = 1;
inline constexpr int32_t kMaxHalfReg = -1;
inline constexpr uint32_t kMergedRegs = 1U;
inline constexpr uint32_t kDoubleThreadsize = 0U;
inline constexpr uint32_t kEarlyPreamble = 0U;
inline constexpr uint32_t kBranchstackHw = 0U;
inline constexpr uint32_t kNumSamp = 0U;
inline constexpr uint32_t kNumUavs = 1U;
inline constexpr uint32_t kLocalIdRegId = 0xFCU;
inline constexpr uint32_t kWorkgroupIdRegId = 0xFCU;
inline constexpr uint32_t kCsDwords = 32U;
inline constexpr uint64_t kCsFnv1a64 = 0x423263ACB7657355ULL;
inline constexpr uint32_t kCsWords[kCsDwords] = {
    0x00000000U, 0x204CC000U, 0xA690C0DEU, 0x204CC001U, 0x0F1E2D3CU, 0x204CC002U, 0x5A5A5A5AU, 0x204CC003U,
    0xDEADBEEFU, 0x204CC004U, 0x00000000U, 0x00000500U, 0x00677000U, 0xC0260001U, 0x00000000U, 0x03000000U,
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
    0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U,
};
static_assert(kCsDwords * 4U == kInstrLen * 128U, "frozen CS fills one exact reserved code block");
static_assert(sizeof(kCsWords) == kCsDwords * 4U, "frozen CS size mismatch");

// Measured canonical NM7 batch size for this single-op compute canary. It is
// independent of baseIova: only IOVA payload words change. Ring IB_SIZE uses
// this exact dword count, not bytes and not a rounded page size.
inline constexpr uint32_t kCanaryIbDwords = 94U;

enum class A690CanaryError:uint32_t {
    Ok=0, InvalidArgument, BadBaseIova, UnalignedWindow, WindowTooSmall, WindowRangeOverflow,
    BackingTooSmall, BackingMisaligned, TargetRejected, ArenaRejected, InternalInvariant,
    InvalidPackage, RingSizeMismatch, RingStoredMismatch, RingBadType, RingReservedBits,
    RingBadOpcode, RingBadParity, RingBadCount, RingAddressMismatch, RingIbDwordsMismatch,
    IbDwordCountMismatch, IbHashMismatch, ArenaRecordMismatch, WindowBounds, WindowPermission,
    ArenaFrameTagMismatch, CsImageMismatch, DescriptorImageMismatch, PlaceholderNotZero,
    FenceMismatch, SsboMismatch, NonZeroTail // NM13 post-submit readback
};
inline const char *canaryErrorName(A690CanaryError e){switch(e){
 case A690CanaryError::Ok:return "Ok"; case A690CanaryError::InvalidArgument:return "InvalidArgument";
 case A690CanaryError::BadBaseIova:return "BadBaseIova"; case A690CanaryError::UnalignedWindow:return "UnalignedWindow";
 case A690CanaryError::WindowTooSmall:return "WindowTooSmall"; case A690CanaryError::WindowRangeOverflow:return "WindowRangeOverflow";
 case A690CanaryError::BackingTooSmall:return "BackingTooSmall"; case A690CanaryError::BackingMisaligned:return "BackingMisaligned";
 case A690CanaryError::TargetRejected:return "TargetRejected"; case A690CanaryError::ArenaRejected:return "ArenaRejected";
 case A690CanaryError::InternalInvariant:return "InternalInvariant"; case A690CanaryError::InvalidPackage:return "InvalidPackage";
 case A690CanaryError::RingSizeMismatch:return "RingSizeMismatch"; case A690CanaryError::RingStoredMismatch:return "RingStoredMismatch";
 case A690CanaryError::RingBadType:return "RingBadType"; case A690CanaryError::RingReservedBits:return "RingReservedBits";
 case A690CanaryError::RingBadOpcode:return "RingBadOpcode"; case A690CanaryError::RingBadParity:return "RingBadParity";
 case A690CanaryError::RingBadCount:return "RingBadCount"; case A690CanaryError::RingAddressMismatch:return "RingAddressMismatch";
 case A690CanaryError::RingIbDwordsMismatch:return "RingIbDwordsMismatch"; case A690CanaryError::IbDwordCountMismatch:return "IbDwordCountMismatch";
 case A690CanaryError::IbHashMismatch:return "IbHashMismatch"; case A690CanaryError::ArenaRecordMismatch:return "ArenaRecordMismatch";
 case A690CanaryError::WindowBounds:return "WindowBounds"; case A690CanaryError::WindowPermission:return "WindowPermission";
 case A690CanaryError::ArenaFrameTagMismatch:return "ArenaFrameTagMismatch"; case A690CanaryError::CsImageMismatch:return "CsImageMismatch";
 case A690CanaryError::DescriptorImageMismatch:return "DescriptorImageMismatch"; case A690CanaryError::PlaceholderNotZero:return "PlaceholderNotZero";
 case A690CanaryError::FenceMismatch:return "FenceMismatch"; case A690CanaryError::SsboMismatch:return "SsboMismatch"; case A690CanaryError::NonZeroTail:return "NonZeroTail";
 }return "UnknownCanaryError";}

// The package is caller-owned (about 17 KiB because it embeds the NM9 Arena
// layout). It is never a local. backing is the CPU image of the same window
// that will be GPU-mapped; build fills its first kCanaryGpuWindowBytes bytes.
struct A690CanaryPackage {
    uint32_t magic = kCanaryPackageMagic, version = kCanaryPackageVersion;
    uint64_t baseIova = 0ULL, windowBytes = 0ULL;
    uint32_t ring[kCanaryRingDwords] = {0U,0U,0U,0U}; // caller copies into ring
    uint32_t ringDwords = kCanaryRingDwords;
    uint32_t ibDwords = 0U;
    uint64_t ibFnv1a64 = 0ULL;
    arena::A690ArenaLayout arena{};
};
struct A690CanaryVerification {
    A690CanaryError error = A690CanaryError::Ok;
    arena::A690ArenaError arenaError = arena::A690ArenaError::Ok;
    uint32_t ringDwords = 0U, ibDwords = 0U;
    uint32_t arenaSegments = 0U, materializedSegmentsChecked = 0U, placeholderSegments = 0U;
    uint32_t type4Packets = 0U, type7Packets = 0U, iovaReferences = 0U, eventWrites = 0U, descriptorChecks = 0U;
    uint64_t ringFnv1a64 = 0ULL, ibFnv1a64 = 0ULL, arenaFrameTag = 0ULL;
};

inline A690CanaryError canaryBaseGeometry(uint64_t baseIova, uint64_t windowBytes) {
    if (baseIova == 0ULL || (baseIova & (uint64_t(kOsPageBytes)-1ULL)) != 0ULL) return A690CanaryError::BadBaseIova;
    if ((windowBytes & (uint64_t(kOsPageBytes)-1ULL)) != 0ULL) return A690CanaryError::UnalignedWindow;
    if (windowBytes < uint64_t(kCanaryGpuWindowBytes)) return A690CanaryError::WindowTooSmall;
    if (windowBytes > batch::kBatchIovaLimit || baseIova > batch::kBatchIovaLimit - windowBytes) return A690CanaryError::WindowRangeOverflow;
    return A690CanaryError::Ok;
}

// ==== bounded-stack builder =================================================
// Constructs plan in caller scratch, validates NM7 with external workspace,
// emits the single-op batch directly into backing[IB1 page], then materializes
// NM9 Arena at backing+4096. That image is exactly six pages:
//   IB1(0..4095), CS(4096..8191), desc(8192..12287), SSBO(12288..16383),
//   Fence(16384..20479), CCU(20480..24575).
// On validation/capacity failure package is zeroed and PM4 is not published.
inline A690CanaryError buildA690ComputeCanaryPackage(uint64_t baseIova,uint64_t windowBytes,
        admission::A690AdmissionScratch *scratch,uint8_t *backing,size_t backingBytes,
        A690CanaryPackage *out) {
    if (out == nullptr) return A690CanaryError::InvalidArgument;
    __builtin_memset(out,0,sizeof(*out));
    if (scratch == nullptr || backing == nullptr) return A690CanaryError::InvalidArgument;
    A690CanaryError ce = canaryBaseGeometry(baseIova,windowBytes);
    if (ce != A690CanaryError::Ok) return ce;
    if (windowBytes > uint64_t(SIZE_MAX)) return A690CanaryError::WindowRangeOverflow;
    if (backingBytes < size_t(windowBytes)) return A690CanaryError::BackingTooSmall;
    if ((reinterpret_cast<uintptr_t>(backing) & 3U) != 0U) return A690CanaryError::BackingMisaligned;

    const uint64_t codeIova = baseIova + kCodeRegionOffset;
    const uint64_t descIova = baseIova + kDescriptorRegionOffset;
    const uint64_t ssboIova = baseIova + kSsboRegionOffset;
    const uint64_t fenceIova = baseIova + kFenceRegionOffset;
    const uint64_t ccuIova = baseIova + kCcuRegionOffset;
    auto &plan = scratch->plan;
    wire::wireResetPlan(plan);
    plan.view.chipId = kChipIdA690;
    plan.view.ccuScratchIova = ccuIova;
    plan.view.fenceIova = fenceIova;
    plan.view.fenceValue = kCanaryFenceValue;
    plan.view.fenceIrq = false;
    compute::ComputeSubmission &cs = plan.compute[0];
    cs.shader.constLenVec4 = kConstLenVec4;
    cs.shader.instrLen = kInstrLen;
    cs.shader.maxReg = kMaxReg; cs.shader.maxHalfReg = kMaxHalfReg;
    cs.shader.mergedRegs = kMergedRegs != 0U; cs.shader.doubleThreadsize = false;
    cs.shader.earlyPreamble = kEarlyPreamble != 0U; cs.shader.branchstackHw = kBranchstackHw;
    cs.shader.numSamp = kNumSamp; cs.shader.numUavs = kNumUavs;
    cs.shader.localX = 1U; cs.shader.localY = 1U; cs.shader.localZ = 1U;
    cs.shader.localIdRegId = kLocalIdRegId; cs.shader.workgroupIdRegId = kWorkgroupIdRegId;
    cs.shader.sharedSizeBytes = 0U; cs.shader.pvtmemSizeBytes = 0U;
    cs.shaderCode = kCsWords; cs.shaderDwords = kCsDwords; cs.shaderIova = codeIova;
    cs.descriptorTableIova = descIova;
    plan.ssbos[0][0].iova = ssboIova; plan.ssbos[0][0].sizeBytes = kCanarySsboBytes;
    cs.ssbos = plan.ssbos[0]; cs.ssboCount = 1U;
    cs.constantDstVec4 = 0U; cs.constantDwords = nullptr; cs.constantCountDwords = 0U;
    cs.groupsX = 1U; cs.groupsY = 1U; cs.groupsZ = 1U; // one workgroup
    cs.fenceIova = fenceIova; cs.fenceValue = kCanaryFenceValue; cs.fenceIrq = false;
    plan.ops[0] = batch::batchComputeOp(cs);
    plan.opCount = 1U; plan.computeCount = 1U; plan.solidCount = 0U; plan.quadCount = 0U;
    plan.view.opCount = 1U;
    if (plan.view.ops == nullptr) plan.view.ops = plan.ops;

    // Whole plan validation and all capacity checks happen before publishing.
    TargetError te = batch::validateA690BatchSubmissionInto(plan.submission(),plan.batchWorkspace.resources,batch::kBatchMaxResources);
    if (te != TargetError::Ok) { wire::wireResetPlan(plan); return A690CanaryError::TargetRejected; }
    __builtin_memset(backing,0,size_t(kCanaryGpuWindowBytes));
    size_t emitted = 0U; uint64_t digest = 0ULL;
    te = batch::emitA690BatchSubmissionInto(plan.submission(),reinterpret_cast<uint32_t*>(backing),kCanaryIbPageDwords,&emitted,&digest,plan.batchWorkspace);
    if (te != TargetError::Ok || emitted != size_t(kCanaryIbDwords) || emitted > size_t(kCanaryMaxIbDwords)) {
        wire::wireResetPlan(plan); __builtin_memset(backing,0,size_t(kCanaryGpuWindowBytes)); return A690CanaryError::InternalInvariant;
    }
    // NM9 materializer zeroes its five compact pages, keeping IB1 page intact.
    arena::A690ArenaError ae = arena::materializeA690Arena(plan,out->arena,backing+kCanaryArenaImageOffset,size_t(windowBytes-kCanaryArenaImageOffset));
    if (ae != arena::A690ArenaError::Ok) { wire::wireResetPlan(plan); __builtin_memset(out,0,sizeof(*out)); __builtin_memset(backing,0,size_t(kCanaryGpuWindowBytes)); return ae==arena::A690ArenaError::BufferTooSmall?A690CanaryError::BackingTooSmall:A690CanaryError::ArenaRejected; }
    if (out->arena.segmentCount != 4U || out->arena.materializedCount != 2U || out->arena.packedBytes != kCanaryArenaPackedBytes) {
        wire::wireResetPlan(plan); __builtin_memset(out,0,sizeof(*out)); return A690CanaryError::InternalInvariant;
    }
    out->magic = kCanaryPackageMagic; out->version = kCanaryPackageVersion;
    out->baseIova = baseIova; out->windowBytes = windowBytes;
    out->ring[0] = kCanaryRingHeader;
    out->ring[1] = uint32_t(baseIova & 0xffffffffULL);
    out->ring[2] = uint32_t(baseIova >> 32U);
    out->ring[3] = uint32_t(emitted);
    out->ringDwords = kCanaryRingDwords; out->ibDwords = uint32_t(emitted);
    out->ibFnv1a64 = digest;
    return A690CanaryError::Ok;
}

// ==== independent top-level ring decoder + frozen canary verifier ===========
// Never calls the builder/NM7 emitter to decide correctness. It decodes the 4
// raw ring words itself, validates the frozen IB word count/hash, forwards the
// actual IB raw words + Arena layout/backing to NM9's independent verifier,
// then enforces the fixed six-page canary geometry, exact permissions, frozen
// real CS bytes, canonical R32_UINT descriptor, zero pre-launch placeholders
// and deterministic Arena metadata tag.
inline A690CanaryError verifyA690CanaryPackage(const uint32_t *ring,size_t ringDwords,
        const A690CanaryPackage &pkg,const uint8_t *backing,size_t backingBytes,
        A690CanaryVerification *out) {
    A690CanaryVerification local{}; A690CanaryVerification &rep=out?*out:local; rep=A690CanaryVerification{};
    auto fail=[&](A690CanaryError e)->A690CanaryError{rep.error=e;return e;};
    if (ring == nullptr || backing == nullptr) return fail(A690CanaryError::InvalidArgument);
    if (pkg.magic != kCanaryPackageMagic || pkg.version != kCanaryPackageVersion) return fail(A690CanaryError::InvalidPackage);
    A690CanaryError ce = canaryBaseGeometry(pkg.baseIova,pkg.windowBytes);
    if (ce != A690CanaryError::Ok) return fail(ce);
    if (pkg.windowBytes > uint64_t(SIZE_MAX) || backingBytes < size_t(pkg.windowBytes)) return fail(A690CanaryError::BackingTooSmall);
    if ((reinterpret_cast<uintptr_t>(backing) & 3U) != 0U) return fail(A690CanaryError::BackingMisaligned);
    if (ringDwords != size_t(kCanaryRingDwords) || pkg.ringDwords != kCanaryRingDwords) return fail(A690CanaryError::RingSizeMismatch);
    for (uint32_t i=0;i<kCanaryRingDwords;++i) if (ring[i] != pkg.ring[i]) return fail(A690CanaryError::RingStoredMismatch);
    if (pkg.ibDwords != kCanaryIbDwords) return fail(A690CanaryError::IbDwordCountMismatch);

    // Independent raw Type7 decode. Do not use emitter/summary bits here.
    const uint32_t h = ring[0];
    if ((h >> 28U) != 7U) return fail(A690CanaryError::RingBadType);
    if ((h & 0x0f000000U) != 0U) return fail(A690CanaryError::RingReservedBits);
    const uint32_t opcode = (h >> 16U) & 0x7fU;
    const uint32_t count = h & 0x3fffU;
    if (((h >> 15U) & 1U) != pm4OddParityBit(count) || ((h >> 23U) & 1U) != pm4OddParityBit(opcode)) return fail(A690CanaryError::RingBadParity);
    if (opcode != kCanaryIndirectOpcode) return fail(A690CanaryError::RingBadOpcode);
    if (count != 3U) return fail(A690CanaryError::RingBadCount);
    const uint64_t target = uint64_t(ring[1]) | (uint64_t(ring[2]) << 32U);
    if (target != pkg.baseIova || (target & (uint64_t(kOsPageBytes)-1ULL)) != 0ULL) return fail(A690CanaryError::RingAddressMismatch);
    if (ring[3] != kCanaryIbDwords) return fail(A690CanaryError::RingIbDwordsMismatch);

    const uint8_t *arenaImage = backing + kCanaryArenaImageOffset;
    if (pkg.arena.materialized != arenaImage) return fail(A690CanaryError::ArenaRecordMismatch);
    const uint64_t actualIbHash = arena::arenaFnvStorage(backing,size_t(kCanaryIbDwords)*4U);
    if (actualIbHash != pkg.ibFnv1a64) return fail(A690CanaryError::IbHashMismatch);
    rep.ringDwords = kCanaryRingDwords; rep.ibDwords = kCanaryIbDwords;
    rep.ringFnv1a64 = arena::arenaFnvStorage(ring,size_t(kCanaryRingDwords)*4U);
    rep.ibFnv1a64 = actualIbHash;

    const arena::A690ArenaLayout &l = pkg.arena;
    if (l.magic != arena::kA690ArenaMagic || l.version != arena::kA690ArenaVersion ||
        l.segmentCount != 4U || l.materializedCount != 2U || l.packedBytes != kCanaryArenaPackedBytes ||
        l.materializedBytes != size_t(kCanaryArenaPackedBytes) || l.materialized != arenaImage)
        return fail(A690CanaryError::ArenaRecordMismatch);
    const uint64_t base = pkg.baseIova, end = base + pkg.windowBytes;
    for (uint32_t i=0;i<l.segmentCount;++i) {
        const arena::A690ArenaSegment &s=l.segments[i];
        if (s.bytes == 0ULL || s.iova < base || s.iova >= end || s.iova > batch::kBatchIovaLimit || s.bytes > batch::kBatchIovaLimit || s.iova > batch::kBatchIovaLimit - s.bytes || s.iova + s.bytes > end)
            return fail(A690CanaryError::WindowBounds);
        if (s.iova < base + kOsPageBytes && s.iova + s.bytes > base) return fail(A690CanaryError::WindowBounds);
        if (s.bufferOffset >= uint64_t(kCanaryArenaPackedBytes) || (s.bufferOffset & (kOsPageBytes-1ULL)) != 0ULL) return fail(A690CanaryError::ArenaRecordMismatch);
    }
    struct Expected { arena::A690ArenaKind kind; uint64_t iova; uint64_t bytes; uint32_t uses; arena::A690ArenaAccess access; uint64_t bufferOffset; bool materialized; uint32_t instrUnits,codeDwords,descriptorCount; };
    const Expected e[4] = {
        {arena::A690ArenaKind::Code, base+kCodeRegionOffset, uint64_t(kInstrLen)*128ULL, arena::kArenaUseCsCode, arena::A690ArenaAccess::ReadOnly, 0ULL, true, kInstrLen, kCsDwords, 0U},
        {arena::A690ArenaKind::CsDescriptors, base+kDescriptorRegionOffset, 64ULL, arena::kArenaUseCsDescriptors, arena::A690ArenaAccess::ReadOnly, 4096ULL, true, 0U, 0U, 1U},
        {arena::A690ArenaKind::Ssbo, base+kSsboRegionOffset, uint64_t(kCanarySsboBytes), arena::kArenaUseCsSsbo, arena::A690ArenaAccess::ReadWrite, 8192ULL, false, 0U, 0U, 0U},
        {arena::A690ArenaKind::Fence, base+kFenceRegionOffset, 8ULL, arena::kArenaUseFence, arena::A690ArenaAccess::ReadWrite, 12288ULL, false, 0U, 0U, 0U},
    };
    for (uint32_t i=0;i<4U;++i) {
        const arena::A690ArenaSegment &s=l.segments[i]; const Expected &x=e[i];
        if (s.kind != x.kind || s.iova != x.iova || s.bytes != x.bytes || s.bufferOffset != x.bufferOffset ||
            s.materializedContent != x.materialized || s.instrUnits != x.instrUnits || s.codeDwords != x.codeDwords ||
            s.descriptorCount != x.descriptorCount || s.constLenVec4 != 0U)
            return fail(A690CanaryError::ArenaRecordMismatch);
        if (s.access != x.access || s.uses != x.uses) return fail(A690CanaryError::WindowPermission);
        if (x.kind == arena::A690ArenaKind::Fence) { if (s.fenceValue != kCanaryFenceValue) return fail(A690CanaryError::ArenaRecordMismatch); }
        else if (s.fenceValue != 0U) return fail(A690CanaryError::ArenaRecordMismatch);
        if (x.materialized) { if (s.contentFnv1a64 == 0ULL) return fail(A690CanaryError::ArenaRecordMismatch); }
        else if (s.contentFnv1a64 != 0ULL) return fail(A690CanaryError::ArenaRecordMismatch);
    }
    // Deterministic metadata-only FNV over exactly what materializer publishes.
    uint64_t ft = 14695981039346656037ULL;
    for (uint32_t i=0;i<l.segmentCount;++i) { const arena::A690ArenaSegment &s=l.segments[i];
        ft=arena::arenaFnvWord(ft,uint32_t(s.iova)); ft=arena::arenaFnvWord(ft,uint32_t(s.iova>>32U));
        ft=arena::arenaFnvWord(ft,uint32_t(s.bytes)); ft=arena::arenaFnvWord(ft,uint32_t(s.bytes>>32U));
        ft=arena::arenaFnvWord(ft,uint32_t(s.uses)); ft=arena::arenaFnvWord(ft,uint32_t(s.kind)); ft=arena::arenaFnvWord(ft,uint32_t(s.access));
    }
    if (ft != l.frameTag) return fail(A690CanaryError::ArenaFrameTagMismatch);
    // Frozen machine code: real Mesa cv->bin, not merely a matching hash.
    const uint8_t *codeImage = l.materialized + 0U; // Code segment bufferOffset==0
    for (uint32_t i=0;i<kCsDwords*4U;++i) { uint8_t byte=0U; __builtin_memcpy(&byte,codeImage+i,1U); if (byte != reinterpret_cast<const uint8_t*>(kCsWords)[i]) return fail(A690CanaryError::CsImageMismatch); }
    // Canonical single R32_UINT descriptor, dynamically relocated to SSBO IOVA.
    uint32_t wantDesc[16]; __builtin_memset(wantDesc,0,sizeof(wantDesc));
    wantDesc[0] = 0x12c0a880U; wantDesc[1] = kCanarySsboBytes / 4U; wantDesc[2] = 0x80000010U;
    const uint64_t ssboIova = base + kSsboRegionOffset;
    wantDesc[4] = uint32_t(ssboIova); wantDesc[5] = uint32_t(ssboIova >> 32U);
    const uint8_t *descImage = l.materialized + 4096U;
    for (uint32_t i=0;i<16U;++i) { uint32_t word=0U; __builtin_memcpy(&word,descImage+size_t(i)*4U,4U); if (word != wantDesc[i]) return fail(A690CanaryError::DescriptorImageMismatch); }
    // All writable/placeholder bytes must start zero for deterministic readback.
    for (uint32_t i=0;i<size_t(kCanaryArenaPackedBytes);++i) {
        uint8_t byte=0U; __builtin_memcpy(&byte,arenaImage+i,1U);
        bool known = i < kInstrLen*128U || (i >= 4096U && i < 4096U + 64U);
        if (!known && byte != 0U) return fail(A690CanaryError::PlaceholderNotZero);
    }
    // CCU scratch is reserved in the six-page window for the common KMD
    // template, but this compute-only IB emits no CCU event. It is therefore
    // intentionally outside Arena (which refuses unreferenced segments) and
    // independently required zero + inside window here.
    const uint64_t ccuIova = base + kCcuRegionOffset;
    if (ccuIova < base || ccuIova > end || uint64_t(kCanaryCcuScratchBytes) > end - ccuIova) return fail(A690CanaryError::WindowBounds);
    for (uint32_t i=0;i<kCanaryCcuScratchBytes;++i) { uint8_t byte=0U; __builtin_memcpy(&byte,backing+kCcuRegionOffset+i,1U); if (byte != 0U) return fail(A690CanaryError::PlaceholderNotZero); }

    arena::A690ArenaVerification av{};
    arena::A690ArenaError ae = arena::verifyA690Pm4AgainstArena(reinterpret_cast<const uint32_t*>(backing),size_t(kCanaryIbDwords),l,&av);
    rep.arenaError = ae;
    if (ae != arena::A690ArenaError::Ok) return fail(A690CanaryError::ArenaRejected);
    rep.arenaSegments = av.segments; rep.materializedSegmentsChecked = av.materializedSegmentsChecked; rep.placeholderSegments = av.placeholderSegments;
    rep.type4Packets = av.type4Packets; rep.type7Packets = av.type7Packets; rep.iovaReferences = av.iovaReferences;
    rep.eventWrites = av.eventWrites; rep.descriptorChecks = av.descriptorChecks; rep.arenaFrameTag = l.frameTag;
    return A690CanaryError::Ok;
}
inline A690CanaryError verifyA690CanaryPackage(const A690CanaryPackage &pkg,const uint8_t *backing,size_t backingBytes,A690CanaryVerification *out) {
    return verifyA690CanaryPackage(pkg.ring,size_t(kCanaryRingDwords),pkg,backing,backingBytes,out);
}
// ==== NM13 pure-memory post-submit readback (no hardware access) ============
// These checks inspect caller-supplied memory only. A successful result on real
// hardware would prove observed bytes; synthetic tests below prove only logic.
struct A690CanaryReadbackReport {
    A690CanaryError error=A690CanaryError::Ok;
    uint32_t fenceValue=0U,expectedFence=kCanaryFenceValue;
    uint32_t ssboWords[4]={0U,0U,0U,0U};
    uint32_t ssboMismatchedWords=0U,firstBadSsboWord=UINT32_MAX,firstBadSsboValue=0U;
    uint32_t firstNonZeroOffset=UINT32_MAX,firstNonZeroValue=0U;
};
inline A690CanaryError verifyA690ComputeCanaryReadback(const uint8_t *rwBacking,size_t rwBytes,A690CanaryReadbackReport *out){
    A690CanaryReadbackReport local{};A690CanaryReadbackReport &r=out?*out:local;r=A690CanaryReadbackReport{};
    if(rwBacking==nullptr||rwBytes<size_t(kCanaryRwSuffixBytes)){r.error=A690CanaryError::InvalidArgument;return r.error;}
    __builtin_memcpy(&r.fenceValue,rwBacking+kCanaryReadbackFenceOffset,4U);
    for(uint32_t i=0;i<4U;++i){__builtin_memcpy(&r.ssboWords[i],rwBacking+size_t(i)*4U,4U);
        if(r.ssboWords[i]!=kExpectedWords[i]){++r.ssboMismatchedWords;if(r.firstBadSsboWord==UINT32_MAX){r.firstBadSsboWord=i;r.firstBadSsboValue=r.ssboWords[i];}}}
    for(uint32_t i=16U;i<kCanaryRwSuffixBytes;++i){
        if(i>=kCanaryReadbackFenceOffset&&i<kCanaryReadbackFenceOffset+4U)continue;
        uint8_t b=0U;__builtin_memcpy(&b,rwBacking+i,1U);
        if(b!=0U&&r.firstNonZeroOffset==UINT32_MAX){r.firstNonZeroOffset=i;r.firstNonZeroValue=b;}
    }
    if(r.fenceValue!=kCanaryFenceValue)r.error=A690CanaryError::FenceMismatch;
    else if(r.ssboMismatchedWords!=0U)r.error=A690CanaryError::SsboMismatch;
    else if(r.firstNonZeroOffset!=UINT32_MAX)r.error=A690CanaryError::NonZeroTail;
    return r.error;
}
inline void canaryDiagText(char *dst,size_t cap,size_t &at,const char *s){while(*s!=0&&at+1U<cap)dst[at++]=*s++;if(cap!=0U)dst[at<cap?at:cap-1U]=0;}
inline void canaryDiagChar(char *dst,size_t cap,size_t &at,char c){if(at+1U<cap)dst[at++]=c;if(cap!=0U)dst[at<cap?at:cap-1U]=0;}
inline void canaryDiagHex(char *dst,size_t cap,size_t &at,uint32_t v){static const char d[]="0123456789ABCDEF";canaryDiagText(dst,cap,at,"0x");for(int s=28;s>=0;s-=4)canaryDiagChar(dst,cap,at,d[(v>>uint32_t(s))&15U]);}
inline size_t formatA690ComputeCanaryReadback(const A690CanaryReadbackReport &r,char *dst,size_t cap){
    if(dst==nullptr||cap==0U)return 0U;size_t at=0U;dst[0]=0;
    canaryDiagText(dst,cap,at,"NM13 compute readback rc=");canaryDiagText(dst,cap,at,canaryErrorName(r.error));
    canaryDiagText(dst,cap,at," fence=");canaryDiagHex(dst,cap,at,r.fenceValue);canaryDiagText(dst,cap,at," expectedFence=");canaryDiagHex(dst,cap,at,r.expectedFence);
    canaryDiagText(dst,cap,at," ssbo=");for(uint32_t i=0;i<4U;++i){if(i!=0U)canaryDiagText(dst,cap,at,",");canaryDiagHex(dst,cap,at,r.ssboWords[i]);}
    canaryDiagText(dst,cap,at," ssboMismatchedWords=");canaryDiagHex(dst,cap,at,r.ssboMismatchedWords);
    canaryDiagText(dst,cap,at," firstBadSsboWord=");canaryDiagHex(dst,cap,at,r.firstBadSsboWord);canaryDiagText(dst,cap,at," firstBadSsboValue=");canaryDiagHex(dst,cap,at,r.firstBadSsboValue);
    canaryDiagText(dst,cap,at," firstNonZeroOffset=");canaryDiagHex(dst,cap,at,r.firstNonZeroOffset);canaryDiagText(dst,cap,at," firstNonZeroValue=");canaryDiagHex(dst,cap,at,(uint32_t)r.firstNonZeroValue);
    return at;
}

// ==== NM13 zero-staging split BO builder and verifier ========================
inline A690CanaryError buildA690ComputeCanaryPackageSplit(uint64_t baseIova,
        admission::A690AdmissionScratch *scratch,uint8_t *roBacking,size_t roBytes,uint8_t *rwBacking,size_t rwBytes,
        A690CanaryPackage *out) {
    if (out == nullptr) return A690CanaryError::InvalidArgument;
    __builtin_memset(out,0,sizeof(*out));
    if (scratch == nullptr || roBacking == nullptr || rwBacking == nullptr) return A690CanaryError::InvalidArgument;
    if (arena::arenaByteRangesOverlap(roBacking,roBytes,rwBacking,rwBytes)) return A690CanaryError::InvalidArgument;
    const uint64_t windowBytes=uint64_t(kCanaryGpuWindowBytes);
    A690CanaryError ce = canaryBaseGeometry(baseIova,windowBytes);
    if (ce != A690CanaryError::Ok) return ce;
    if (roBytes < size_t(kCanaryRoPrefixBytes) || rwBytes < size_t(kCanaryRwSuffixBytes)) return A690CanaryError::BackingTooSmall;
    if ((reinterpret_cast<uintptr_t>(roBacking) & 3U) != 0U || (reinterpret_cast<uintptr_t>(rwBacking) & 3U) != 0U) return A690CanaryError::BackingMisaligned;

    const uint64_t codeIova = baseIova + kCodeRegionOffset;
    const uint64_t descIova = baseIova + kDescriptorRegionOffset;
    const uint64_t ssboIova = baseIova + kSsboRegionOffset;
    const uint64_t fenceIova = baseIova + kFenceRegionOffset;
    const uint64_t ccuIova = baseIova + kCcuRegionOffset;
    auto &plan = scratch->plan;
    wire::wireResetPlan(plan);
    plan.view.chipId = kChipIdA690;
    plan.view.ccuScratchIova = ccuIova;
    plan.view.fenceIova = fenceIova;
    plan.view.fenceValue = kCanaryFenceValue;
    plan.view.fenceIrq = false;
    compute::ComputeSubmission &cs = plan.compute[0];
    cs.shader.constLenVec4 = kConstLenVec4;
    cs.shader.instrLen = kInstrLen;
    cs.shader.maxReg = kMaxReg; cs.shader.maxHalfReg = kMaxHalfReg;
    cs.shader.mergedRegs = kMergedRegs != 0U; cs.shader.doubleThreadsize = false;
    cs.shader.earlyPreamble = kEarlyPreamble != 0U; cs.shader.branchstackHw = kBranchstackHw;
    cs.shader.numSamp = kNumSamp; cs.shader.numUavs = kNumUavs;
    cs.shader.localX = 1U; cs.shader.localY = 1U; cs.shader.localZ = 1U;
    cs.shader.localIdRegId = kLocalIdRegId; cs.shader.workgroupIdRegId = kWorkgroupIdRegId;
    cs.shader.sharedSizeBytes = 0U; cs.shader.pvtmemSizeBytes = 0U;
    cs.shaderCode = kCsWords; cs.shaderDwords = kCsDwords; cs.shaderIova = codeIova;
    cs.descriptorTableIova = descIova;
    plan.ssbos[0][0].iova = ssboIova; plan.ssbos[0][0].sizeBytes = kCanarySsboBytes;
    cs.ssbos = plan.ssbos[0]; cs.ssboCount = 1U;
    cs.constantDstVec4 = 0U; cs.constantDwords = nullptr; cs.constantCountDwords = 0U;
    cs.groupsX = 1U; cs.groupsY = 1U; cs.groupsZ = 1U; // one workgroup
    cs.fenceIova = fenceIova; cs.fenceValue = kCanaryFenceValue; cs.fenceIrq = false;
    plan.ops[0] = batch::batchComputeOp(cs);
    plan.opCount = 1U; plan.computeCount = 1U; plan.solidCount = 0U; plan.quadCount = 0U;
    plan.view.opCount = 1U;
    if (plan.view.ops == nullptr) plan.view.ops = plan.ops;

    // Whole plan validation and all capacity checks happen before publishing.
    TargetError te = batch::validateA690BatchSubmissionInto(plan.submission(),plan.batchWorkspace.resources,batch::kBatchMaxResources);
    if (te != TargetError::Ok) { wire::wireResetPlan(plan); return A690CanaryError::TargetRejected; }
    __builtin_memset(roBacking,0,size_t(kCanaryRoPrefixBytes));
    __builtin_memset(rwBacking,0,size_t(kCanaryRwSuffixBytes));
    size_t emitted = 0U; uint64_t digest = 0ULL;
    te = batch::emitA690BatchSubmissionInto(plan.submission(),reinterpret_cast<uint32_t*>(roBacking),kCanaryIbPageDwords,&emitted,&digest,plan.batchWorkspace);
    if (te != TargetError::Ok || emitted != size_t(kCanaryIbDwords) || emitted > size_t(kCanaryMaxIbDwords)) {
        wire::wireResetPlan(plan); __builtin_memset(out,0,sizeof(*out)); __builtin_memset(roBacking,0,size_t(kCanaryRoPrefixBytes)); __builtin_memset(rwBacking,0,size_t(kCanaryRwSuffixBytes)); return A690CanaryError::InternalInvariant;
    }
    // NM9 materializer zeroes its five compact pages, keeping IB1 page intact.
    arena::A690ArenaError ae = arena::materializeA690ArenaSplit(plan,out->arena,roBacking+kCanaryArenaImageOffset,size_t(kCanaryRoPrefixBytes-kCanaryArenaImageOffset),rwBacking,rwBytes);
    if (ae != arena::A690ArenaError::Ok) { wire::wireResetPlan(plan); __builtin_memset(out,0,sizeof(*out)); __builtin_memset(roBacking,0,size_t(kCanaryRoPrefixBytes)); __builtin_memset(rwBacking,0,size_t(kCanaryRwSuffixBytes)); return ae==arena::A690ArenaError::BufferTooSmall?A690CanaryError::BackingTooSmall:A690CanaryError::ArenaRejected; }
    if (out->arena.segmentCount != 4U || out->arena.materializedCount != 2U || out->arena.packedBytes != kCanaryArenaPackedBytes) {
        wire::wireResetPlan(plan); __builtin_memset(out,0,sizeof(*out)); __builtin_memset(roBacking,0,size_t(kCanaryRoPrefixBytes)); __builtin_memset(rwBacking,0,size_t(kCanaryRwSuffixBytes)); return A690CanaryError::InternalInvariant;
    }
    out->magic = kCanaryPackageMagic; out->version = kCanaryPackageVersion;
    out->baseIova = baseIova; out->windowBytes = windowBytes;
    out->ring[0] = kCanaryRingHeader;
    out->ring[1] = uint32_t(baseIova & 0xffffffffULL);
    out->ring[2] = uint32_t(baseIova >> 32U);
    out->ring[3] = uint32_t(emitted);
    out->ringDwords = kCanaryRingDwords; out->ibDwords = uint32_t(emitted);
    out->ibFnv1a64 = digest;
    return A690CanaryError::Ok;
}


inline A690CanaryError verifyA690CanaryPackageSplit(const uint32_t *ring,size_t ringDwords,
        const A690CanaryPackage &pkg,const uint8_t *roBacking,size_t roBytes,const uint8_t *rwBacking,size_t rwBytes,
        A690CanaryVerification *out) {
    A690CanaryVerification local{}; A690CanaryVerification &rep=out?*out:local; rep=A690CanaryVerification{};
    auto fail=[&](A690CanaryError e)->A690CanaryError{rep.error=e;return e;};
    if (ring == nullptr || roBacking == nullptr || rwBacking == nullptr) return fail(A690CanaryError::InvalidArgument);
    if (arena::arenaByteRangesOverlap(roBacking,roBytes,rwBacking,rwBytes)) return fail(A690CanaryError::InvalidArgument);
    if (pkg.magic != kCanaryPackageMagic || pkg.version != kCanaryPackageVersion) return fail(A690CanaryError::InvalidPackage);
    A690CanaryError ce = canaryBaseGeometry(pkg.baseIova,pkg.windowBytes);
    if (ce != A690CanaryError::Ok) return fail(ce);
    if (pkg.windowBytes > uint64_t(SIZE_MAX) || roBytes < size_t(kCanaryRoPrefixBytes) || rwBytes < size_t(kCanaryRwSuffixBytes)) return fail(A690CanaryError::BackingTooSmall);
    if ((reinterpret_cast<uintptr_t>(roBacking) & 3U) != 0U || (reinterpret_cast<uintptr_t>(rwBacking) & 3U) != 0U) return fail(A690CanaryError::BackingMisaligned);
    if (ringDwords != size_t(kCanaryRingDwords) || pkg.ringDwords != kCanaryRingDwords) return fail(A690CanaryError::RingSizeMismatch);
    for (uint32_t i=0;i<kCanaryRingDwords;++i) if (ring[i] != pkg.ring[i]) return fail(A690CanaryError::RingStoredMismatch);
    if (pkg.ibDwords != kCanaryIbDwords) return fail(A690CanaryError::IbDwordCountMismatch);

    // Independent raw Type7 decode. Do not use emitter/summary bits here.
    const uint32_t h = ring[0];
    if ((h >> 28U) != 7U) return fail(A690CanaryError::RingBadType);
    if ((h & 0x0f000000U) != 0U) return fail(A690CanaryError::RingReservedBits);
    const uint32_t opcode = (h >> 16U) & 0x7fU;
    const uint32_t count = h & 0x3fffU;
    if (((h >> 15U) & 1U) != pm4OddParityBit(count) || ((h >> 23U) & 1U) != pm4OddParityBit(opcode)) return fail(A690CanaryError::RingBadParity);
    if (opcode != kCanaryIndirectOpcode) return fail(A690CanaryError::RingBadOpcode);
    if (count != 3U) return fail(A690CanaryError::RingBadCount);
    const uint64_t target = uint64_t(ring[1]) | (uint64_t(ring[2]) << 32U);
    if (target != pkg.baseIova || (target & (uint64_t(kOsPageBytes)-1ULL)) != 0ULL) return fail(A690CanaryError::RingAddressMismatch);
    if (ring[3] != kCanaryIbDwords) return fail(A690CanaryError::RingIbDwordsMismatch);

    const uint8_t *arenaImage = roBacking + kCanaryArenaImageOffset;
    if (pkg.arena.materialized != arenaImage || pkg.arena.materializedBytes != size_t(kCanaryRoPrefixBytes-kCanaryArenaImageOffset)) return fail(A690CanaryError::ArenaRecordMismatch);
    const uint64_t actualIbHash = arena::arenaFnvStorage(roBacking,size_t(kCanaryIbDwords)*4U);
    if (actualIbHash != pkg.ibFnv1a64) return fail(A690CanaryError::IbHashMismatch);
    rep.ringDwords = kCanaryRingDwords; rep.ibDwords = kCanaryIbDwords;
    rep.ringFnv1a64 = arena::arenaFnvStorage(ring,size_t(kCanaryRingDwords)*4U);
    rep.ibFnv1a64 = actualIbHash;

    const arena::A690ArenaLayout &l = pkg.arena;
    if (l.magic != arena::kA690ArenaMagic || l.version != arena::kA690ArenaVersion ||
        l.segmentCount != 4U || l.materializedCount != 2U || l.packedBytes != kCanaryArenaPackedBytes ||
        l.materializedBytes != size_t(kCanaryRoPrefixBytes-kCanaryArenaImageOffset) || l.materialized != arenaImage)
        return fail(A690CanaryError::ArenaRecordMismatch);
    const uint64_t base = pkg.baseIova, end = base + pkg.windowBytes;
    for (uint32_t i=0;i<l.segmentCount;++i) {
        const arena::A690ArenaSegment &s=l.segments[i];
        if (s.bytes == 0ULL || s.iova < base || s.iova >= end || s.iova > batch::kBatchIovaLimit || s.bytes > batch::kBatchIovaLimit || s.iova > batch::kBatchIovaLimit - s.bytes || s.iova + s.bytes > end)
            return fail(A690CanaryError::WindowBounds);
        if (s.iova < base + kOsPageBytes && s.iova + s.bytes > base) return fail(A690CanaryError::WindowBounds);
        if (s.bufferOffset >= uint64_t(kCanaryArenaPackedBytes) || (s.bufferOffset & (kOsPageBytes-1ULL)) != 0ULL) return fail(A690CanaryError::ArenaRecordMismatch);
    }
    struct Expected { arena::A690ArenaKind kind; uint64_t iova; uint64_t bytes; uint32_t uses; arena::A690ArenaAccess access; uint64_t bufferOffset; bool materialized; uint32_t instrUnits,codeDwords,descriptorCount; };
    const Expected e[4] = {
        {arena::A690ArenaKind::Code, base+kCodeRegionOffset, uint64_t(kInstrLen)*128ULL, arena::kArenaUseCsCode, arena::A690ArenaAccess::ReadOnly, 0ULL, true, kInstrLen, kCsDwords, 0U},
        {arena::A690ArenaKind::CsDescriptors, base+kDescriptorRegionOffset, 64ULL, arena::kArenaUseCsDescriptors, arena::A690ArenaAccess::ReadOnly, 4096ULL, true, 0U, 0U, 1U},
        {arena::A690ArenaKind::Ssbo, base+kSsboRegionOffset, uint64_t(kCanarySsboBytes), arena::kArenaUseCsSsbo, arena::A690ArenaAccess::ReadWrite, 8192ULL, false, 0U, 0U, 0U},
        {arena::A690ArenaKind::Fence, base+kFenceRegionOffset, 8ULL, arena::kArenaUseFence, arena::A690ArenaAccess::ReadWrite, 12288ULL, false, 0U, 0U, 0U},
    };
    for (uint32_t i=0;i<4U;++i) {
        const arena::A690ArenaSegment &s=l.segments[i]; const Expected &x=e[i];
        if (s.kind != x.kind || s.iova != x.iova || s.bytes != x.bytes || s.bufferOffset != x.bufferOffset ||
            s.materializedContent != x.materialized || s.instrUnits != x.instrUnits || s.codeDwords != x.codeDwords ||
            s.descriptorCount != x.descriptorCount || s.constLenVec4 != 0U)
            return fail(A690CanaryError::ArenaRecordMismatch);
        if (s.access != x.access || s.uses != x.uses) return fail(A690CanaryError::WindowPermission);
        if (x.kind == arena::A690ArenaKind::Fence) { if (s.fenceValue != kCanaryFenceValue) return fail(A690CanaryError::ArenaRecordMismatch); }
        else if (s.fenceValue != 0U) return fail(A690CanaryError::ArenaRecordMismatch);
        if (x.materialized) { if (s.contentFnv1a64 == 0ULL) return fail(A690CanaryError::ArenaRecordMismatch); }
        else if (s.contentFnv1a64 != 0ULL) return fail(A690CanaryError::ArenaRecordMismatch);
    }
    // Deterministic metadata-only FNV over exactly what materializer publishes.
    uint64_t ft = 14695981039346656037ULL;
    for (uint32_t i=0;i<l.segmentCount;++i) { const arena::A690ArenaSegment &s=l.segments[i];
        ft=arena::arenaFnvWord(ft,uint32_t(s.iova)); ft=arena::arenaFnvWord(ft,uint32_t(s.iova>>32U));
        ft=arena::arenaFnvWord(ft,uint32_t(s.bytes)); ft=arena::arenaFnvWord(ft,uint32_t(s.bytes>>32U));
        ft=arena::arenaFnvWord(ft,uint32_t(s.uses)); ft=arena::arenaFnvWord(ft,uint32_t(s.kind)); ft=arena::arenaFnvWord(ft,uint32_t(s.access));
    }
    if (ft != l.frameTag) return fail(A690CanaryError::ArenaFrameTagMismatch);
    // Frozen machine code: real Mesa cv->bin, not merely a matching hash.
    const uint8_t *codeImage = l.materialized + 0U; // Code segment bufferOffset==0
    for (uint32_t i=0;i<kCsDwords*4U;++i) { uint8_t byte=0U; __builtin_memcpy(&byte,codeImage+i,1U); if (byte != reinterpret_cast<const uint8_t*>(kCsWords)[i]) return fail(A690CanaryError::CsImageMismatch); }
    // Canonical single R32_UINT descriptor, dynamically relocated to SSBO IOVA.
    uint32_t wantDesc[16]; __builtin_memset(wantDesc,0,sizeof(wantDesc));
    wantDesc[0] = 0x12c0a880U; wantDesc[1] = kCanarySsboBytes / 4U; wantDesc[2] = 0x80000010U;
    const uint64_t ssboIova = base + kSsboRegionOffset;
    wantDesc[4] = uint32_t(ssboIova); wantDesc[5] = uint32_t(ssboIova >> 32U);
    const uint8_t *descImage = l.materialized + 4096U;
    for (uint32_t i=0;i<16U;++i) { uint32_t word=0U; __builtin_memcpy(&word,descImage+size_t(i)*4U,4U); if (word != wantDesc[i]) return fail(A690CanaryError::DescriptorImageMismatch); }
    // All writable/placeholder bytes must start zero for deterministic readback.
    for (uint32_t i=0;i<size_t(kCanaryArenaPackedBytes);++i) {
        const uint8_t *vp=i < size_t(kCanaryRoPrefixBytes-kCanaryArenaImageOffset) ? arenaImage+i : rwBacking+(i-size_t(kCanaryRoPrefixBytes-kCanaryArenaImageOffset)); uint8_t byte=0U; __builtin_memcpy(&byte,vp,1U);
        bool known = i < kInstrLen*128U || (i >= 4096U && i < 4096U + 64U);
        if (!known && byte != 0U) return fail(A690CanaryError::PlaceholderNotZero);
    }
    // CCU scratch is reserved in the six-page window for the common KMD
    // template, but this compute-only IB emits no CCU event. It is therefore
    // intentionally outside Arena (which refuses unreferenced segments) and
    // independently required zero + inside window here.
    const uint64_t ccuIova = base + kCcuRegionOffset;
    if (ccuIova < base || ccuIova > end || uint64_t(kCanaryCcuScratchBytes) > end - ccuIova) return fail(A690CanaryError::WindowBounds);
    for (uint32_t i=0;i<kCanaryCcuScratchBytes;++i) { uint8_t byte=0U; __builtin_memcpy(&byte,rwBacking+(kCcuRegionOffset-kCanaryRoPrefixBytes)+i,1U); if (byte != 0U) return fail(A690CanaryError::PlaceholderNotZero); }

    arena::A690ArenaVerification av{};
    arena::A690ArenaError ae = arena::verifyA690Pm4AgainstArenaSplit(reinterpret_cast<const uint32_t*>(roBacking),size_t(kCanaryIbDwords),l,arenaImage,size_t(kCanaryRoPrefixBytes-kCanaryArenaImageOffset),rwBacking,rwBytes,&av);
    rep.arenaError = ae;
    if (ae != arena::A690ArenaError::Ok) return fail(A690CanaryError::ArenaRejected);
    rep.arenaSegments = av.segments; rep.materializedSegmentsChecked = av.materializedSegmentsChecked; rep.placeholderSegments = av.placeholderSegments;
    rep.type4Packets = av.type4Packets; rep.type7Packets = av.type7Packets; rep.iovaReferences = av.iovaReferences;
    rep.eventWrites = av.eventWrites; rep.descriptorChecks = av.descriptorChecks; rep.arenaFrameTag = l.frameTag;
    return A690CanaryError::Ok;
}

inline A690CanaryError verifyA690CanaryPackageSplit(const A690CanaryPackage &pkg,const uint8_t *roBacking,size_t roBytes,const uint8_t *rwBacking,size_t rwBytes,A690CanaryVerification *out) {
    return verifyA690CanaryPackageSplit(pkg.ring,size_t(pkg.ringDwords),pkg,roBacking,roBytes,rwBacking,rwBytes,out);
}
} // namespace gaokun::a690::canary
#endif // GAOKUN_A690_CANARY_H
