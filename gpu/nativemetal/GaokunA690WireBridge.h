// SPDX-License-Identifier: BSD-2-Clause-Patent
// NM8 host-only, header-only, freestanding C++17 bridge:
// authentic NativeMetal v2 NMCB wire + explicit read-only BO table
//   -> explicit precompiled A690 shader/descriptor registry
//   -> NM7 A690BatchSubmission -> existing emitA690BatchSubmission / verifyA690BatchStream.
// No GPU execution, no memory dereference at wire IOVAs, no driver/OS dependency.
#ifndef GAOKUN_A690_WIRE_BRIDGE_H
#define GAOKUN_A690_WIRE_BRIDGE_H

#include <stddef.h>
#include <stdint.h>
#include "GaokunA690BatchLower.h"

namespace gaokun::a690::wire {
using namespace gaokun::a690;
using namespace gaokun::a690::metal;
using namespace gaokun::a690::batch;
using compute::ComputeShaderMeta;
using compute::kA690MaxSsboBytes;
using compute::computeFullRegFootprint;
using compute::computeHalfRegFootprint;

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__)
static_assert(__BYTE_ORDER__ != __ORDER_BIG_ENDIAN__, "NM8 wire decoder assumes little-endian");
#endif

inline constexpr uint32_t kNmcbMagic = 0x4e4d4342U; // numeric u32; little-endian wire bytes are 42 43 4d 4e
inline constexpr uint16_t kNmcbAbiMajor = 1U;
inline constexpr uint16_t kNmcbAbiMinor = 2U;
inline constexpr uint32_t kNmcbBackendXnuAdreno = 2U;
inline constexpr uint32_t kNmcbMaxBytes = 256U * 1024U * 1024U;
inline constexpr uint32_t kNmcbHeaderBytes = 112U;
inline constexpr uint32_t kNmcbCommandBytes = 64U;
inline constexpr uint32_t kNmcbResourceBytes = 80U;
inline constexpr uint32_t kNmcbRelocBytes = 32U;
inline constexpr uint32_t kNmcbFenceBytes = 32U;
inline constexpr uint32_t kNmcbBeginPassBytes = 608U;
inline constexpr uint32_t kNmcbRenderPipelineBytes = 192U;
inline constexpr uint32_t kNmcbViewportBytes = 64U;
inline constexpr uint32_t kNmcbVertexInputBytes = 656U;
// A deliberately bounded admission subset. Exceeding any bound is an error,
// never truncation, a loop through all 256 MiB of attacker input, or allocation.
inline constexpr uint32_t kMaxWireCommands = 64U;
inline constexpr uint32_t kMaxWireResources = 256U;
inline constexpr uint32_t kMaxWireRelocs = 256U;
inline constexpr uint32_t kMaxWirePayloadBytes = 16384U;
inline constexpr uint32_t kMaxWireComputeSsbo = 16U;
inline constexpr uint32_t kMaxWireConstVec4 = 32U; // 128 dwords per stage
inline constexpr uint32_t kMaxWireRegistryEntries = 64U;

enum class WireError : uint32_t {
    Ok = 0,
    InvalidArgument,
    UnsupportedChip,
    InvalidRegistry,
    Truncated,
    TrailingBytes,
    InvalidMagic,
    UnsupportedVersion,
    UnsupportedBackend,
    UnsupportedFeatureBits,
    UnsupportedFlags,
    BoundsOverflow,
    NonCanonicalLayout,
    ChecksumMismatch,
    GenerationMismatch,
    InvalidReservedPadding,
    InvalidResource,
    BadResource,
    DuplicateResourceToken,
    ResourceConflict,
    MissingResource,
    UnusedResource,
    AccessDenied,
    BadRelocation,
    UnsupportedOpcode,
    UnsupportedPayload,
    UnsupportedGraphicsOrder,
    UnsupportedPipeline,
    UnsupportedShaderMeta,
    UnsupportedFormat,
    UnsupportedBlend,
    UnsupportedTopology,
    UnsupportedDimensions,
    InvalidViewport,
    InvalidFence,
    InvalidConstantUpload,
    TooManyOps,
    TooManyCommands,
    TooManyResources,
    TooManyRelocations,
    TargetRejected,
};

struct NmcbResourceToken { uint64_t id; uint32_t generation; uint16_t kind; uint16_t flags; };
struct NmcbGpuAddress { uint64_t va, addressSpaceGeneration, sizeBytes; uint32_t alignBytes, flags; };
struct NmcbVisibility { uint32_t coherencyMode, cpuAccessMask, gpuAccessMask, capabilityFlags; };
struct NmcbHeader {
    uint32_t magic; uint16_t abiMajor, abiMinor; uint32_t totalBytes, headerBytes;
    uint64_t featureBits; uint32_t backendKind, flags; uint64_t addressSpaceGeneration, batchId;
    uint32_t commandCount, resourceCount, relocCount, fenceCount;
    uint32_t commandsOffset, commandsBytes, resourcesOffset, resourcesBytes;
    uint32_t relocsOffset, relocsBytes, fencesOffset, fencesBytes;
    uint32_t payloadOffset, payloadBytes, checksum, reserved;
};
struct NmcbCommand {
    uint16_t opcode, flags; uint32_t passId, resourceStart, resourceCount, payloadOffset, payloadBytes;
    uint64_t inlineArgs[5];
};
struct NmcbResourceDescriptor {
    NmcbResourceToken token; NmcbGpuAddress gpuAddr; NmcbVisibility visibility;
    uint16_t layout, pixelFormat; uint32_t width, height, strideBytes;
};
struct NmcbReloc {
    uint32_t commandIndex, resourceIndex; uint64_t offsetInResource, expectedVa;
    uint32_t accessFlags, reserved;
};
struct NmcbFence { uint32_t backendKind, ctxId; uint64_t generation, value; uint32_t opKind, stageMask; };
struct NmcbAttachment {
    uint64_t va, sizeBytes; uint32_t width, height, strideBytes, arrayPitchBytes;
    uint16_t pixelFormat, layout, loadAction, storeAction; uint32_t clearValue[4];
    uint32_t sampleCount, flags;
};
struct NmcbBeginPassPayload {
    uint32_t colorCount, hasDepthStencil, renderWidth, renderHeight, sampleCount, renderMode;
    uint32_t stencilClearValue, reserved; NmcbAttachment colors[8], depthStencil;
};
struct NmcbRenderPipelinePayload {
    uint64_t vsVa; uint32_t vsConstlenVec4s, vsInstrlen, vsFullRegs, vsHalfRegs, vsBranchstack, vsFlags;
    uint64_t fsVa; uint32_t fsConstlenVec4s, fsInstrlen, fsFullRegs, fsHalfRegs, fsBranchstack, fsFlags;
    uint32_t vpcStride, posLoc, psizeLoc, numNonposVar, vsOutCount, vfdVertexRegid, vfdInstanceRegid;
    uint32_t psIjPerspPixelRegid; uint32_t vsOutReg[4], vsVpcDst[4];
    uint32_t cullMode, frontFacingCw, fillMode, sampleCount, colorWriteMask, blendEnable;
    uint32_t srcRgbFactor, dstRgbFactor, rgbBlendOp, srcAlphaFactor, dstAlphaFactor, alphaBlendOp;
    uint32_t mrt0Format, psOutputRegid, psSysvalRegs, reserved;
};
struct NmcbViewportScissorPayload {
    float originX, originY, width, height, znear, zfar;
    uint32_t scissorX, scissorY, scissorW, scissorH, viewportIndex, viewportCount;
    uint32_t guardbandHorz, guardbandVert, flags, reserved;
};
struct NmcbVertexBinding { uint64_t va, sizeBytes; uint32_t stride, stepFunction; };
struct NmcbVertexAttr { uint32_t bufferIndex, offset, vertexFormat, dstRegid; };
struct NmcbVertexInputPayload {
    uint32_t bindingCount, attrCount, reserved0, reserved1;
    NmcbVertexBinding bindings[16]; NmcbVertexAttr attrs[16];
};
static_assert(sizeof(NmcbResourceToken) == 16U, "NMCB token layout");
static_assert(sizeof(NmcbGpuAddress) == 32U && sizeof(NmcbVisibility) == 16U, "NMCB address layout");
static_assert(sizeof(NmcbHeader) == kNmcbHeaderBytes, "NMCB header layout");
static_assert(sizeof(NmcbCommand) == kNmcbCommandBytes, "NMCB command layout");
static_assert(sizeof(NmcbResourceDescriptor) == kNmcbResourceBytes, "NMCB BO layout");
static_assert(sizeof(NmcbReloc) == kNmcbRelocBytes && sizeof(NmcbFence) == kNmcbFenceBytes, "NMCB reloc/fence layout");
static_assert(sizeof(NmcbAttachment) == 64U && sizeof(NmcbBeginPassPayload) == kNmcbBeginPassBytes, "NMCB pass payload layout");
static_assert(sizeof(NmcbRenderPipelinePayload) == kNmcbRenderPipelineBytes, "NMCB pipeline payload layout");
static_assert(sizeof(NmcbViewportScissorPayload) == kNmcbViewportBytes, "NMCB viewport layout");
static_assert(sizeof(NmcbVertexInputPayload) == kNmcbVertexInputBytes, "NMCB vertex input layout");

template <typename T> inline void wireLoad(T &out, const uint8_t *p) { __builtin_memcpy(&out, p, sizeof(T)); }
template <typename T> inline void wireStore(T &out, const void *p) { __builtin_memcpy(&out, p, sizeof(T)); }

// IEEE 802.3 CRC32, bit-reflected polynomial 0xEDB88320, checksum field treated as zero.
inline uint32_t wireNmcbCrc32(const uint8_t *p, size_t n) {
    uint32_t c = 0xffffffffU;
    for (size_t i = 0U; i < n; ++i) {
        uint8_t b = (i >= 104U && i < 108U) ? 0U : p[i];
        c ^= static_cast<uint32_t>(b);
        for (unsigned k = 0U; k < 8U; ++k) c = (c >> 1U) ^ ((c & 1U) ? 0xedb88320U : 0U);
    }
    return ~c;
}

// Explicit runtime side of the A690 contract. NMCB has no chip-id field and its
// fence dependency identifies a token, not an A690 address; these are therefore
// supplied by the host-side A690 endpoint/admission policy, never guessed.
struct A690WireBridgeContext {
    uint32_t chipId = kChipIdA690;
    uint64_t addressSpaceGeneration = 0ULL;
    // NMCB fence.token is a (backend, ctx, generation, value) domain tuple.
    // ctxId/generation are matched explicitly here; value is mapped below.
    uint32_t fenceCtxId = 0U;
    uint64_t fenceGeneration = 0ULL;
    uint64_t ccuScratchIova = 0ULL;
    uint64_t fenceIova = 0ULL;
    bool fenceIrq = false;
};

// Registry entries are immutable, precompiled A690 artifacts. They, not the
// wire, own code/metadata/texState and the A690 descriptor-table allocation.
struct A690WireComputeEntry {
    uint64_t shaderIova = 0ULL;
    const uint32_t *code = nullptr; uint32_t dwords = 0U; uint64_t codeFnv1a64 = 0ULL;
    ComputeShaderMeta meta{};
    uint64_t descriptorTableIova = 0ULL;
};
struct A690WireSolidPipeline {
    uint64_t vsIova = 0ULL, fsIova = 0ULL;
    const uint32_t *vsCode = nullptr, *fsCode = nullptr; uint32_t vsDwords = 0U, fsDwords = 0U;
    uint64_t vsFnv1a64 = 0ULL, fsFnv1a64 = 0ULL;
    GraphicsShaderMeta vs{}, fs{};
    // NM11 explicit precompiled target format; old zero/default entries are RGBA8.
    PixelFormat rtFormat=PixelFormat::Rgba8Unorm;
};
enum class WireBlend : uint8_t { Opaque = 0U, SrcOver = 1U };
struct A690WireTexturedPipeline {
    uint64_t vsIova = 0ULL, fsIova = 0ULL;
    const uint32_t *vsCode = nullptr, *fsCode = nullptr; uint32_t vsDwords = 0U, fsDwords = 0U;
    uint64_t vsFnv1a64 = 0ULL, fsFnv1a64 = 0ULL;
    TexturedShaderMeta vs{}, fs{}; TexturedShaderInput vertexInputs[2]{};
    uint64_t texStateIova = 0ULL; const uint32_t *texState = nullptr;
    Texture2DLinearRgba8Descriptor texture{};
    Sampler2DDescriptor sampler{};
    WireBlend blend = WireBlend::SrcOver;
    // NM11 explicit precompiled render-target format; texture.format is the
    // separate sampled-payload declaration verified against wire BO/texState.
    PixelFormat rtFormat=PixelFormat::Rgba8Unorm;
};
struct A690WireRegistry {
    const A690WireComputeEntry *compute = nullptr; uint32_t computeCount = 0U;
    const A690WireSolidPipeline *solid = nullptr; uint32_t solidCount = 0U;
    const A690WireTexturedPipeline *textured = nullptr; uint32_t texturedCount = 0U;
};

// Decoder temporaries live in the caller's plan rather than in the ~2.7 KiB
// stack frame of lowerA690WireBatchInto.  None of these fields is a result.
struct A690WireDecodeScratch {
    NmcbBeginPassPayload begin{};
    NmcbRenderPipelinePayload pipeline{};
    NmcbVertexInputPayload vertexInput{};
    NmcbViewportScissorPayload viewport{};
    NmcbCommand beginCommand{}, bindCommand{}, viewportCommand{}, drawCommand{};
    NmcbCommand scanCommand{}, parityCommand{}, previousCommand{}, payloadCommand{}, firstCommand{};
    NmcbCommand computeBindCommand{}, computeDispatchCommand{};
    NmcbCommand vertexBindingCommand{}, constantsCommand{}, endCommand{};
    NmcbResourceDescriptor computeRes{}, ssboRes{}, renderTargetRes{}, vsRes{}, fsRes{}, vboRes{}, textureRes{};
    uint32_t texStateExpected[kVaryingTextureStateDwords]{};
    uint32_t seenPassIds[kMaxBatchOps]{};
    uint8_t roles[kMaxWireResources]{};
};

// Caller-owned result storage. Its pointers refer to its own arrays, so do not
// copy/move it while using batch(); call submission() to obtain NM7's view.
struct A690WirePlan {
    A690BatchSubmission view{};
    BatchOp ops[kMaxBatchOps]{};
    ComputeSubmission compute[kMaxBatchOps]{};
    GraphicsSubmission solid[kMaxBatchOps]{};
    TexturedQuadSubmission quad[kMaxBatchOps]{};
    SsboBuffer ssbos[kMaxBatchOps][kMaxWireComputeSsbo]{};
    uint32_t constants[kMaxBatchOps * 2U][kMaxWireConstVec4 * 4U]{};
    A690BatchWorkspace batchWorkspace{}; // owned scratch for bounded NM7 emitters
    A690WireDecodeScratch decode{};
    uint32_t opCount = 0U, computeCount = 0U, solidCount = 0U, quadCount = 0U, constantCount = 0U;
    A690BatchSubmission submission() const {
        A690BatchSubmission b = view; b.ops = ops; b.opCount = opCount; return b;
    }
};

inline bool wireFinite(float f) { uint32_t u; __builtin_memcpy(&u, &f, 4U); return ((u >> 23U) & 0xffU) != 0xffU; }
inline uint32_t wireFloatBits(float f) { uint32_t u; __builtin_memcpy(&u, &f, 4U); return u; }
inline float wireBitsFloat(uint32_t u) { float f; __builtin_memcpy(&f, &u, 4U); return f; }
// Exact upstream metal-plan/src/render_pass.rs calc_guardband_a740 for full target.
inline uint32_t wireCalcGuardband(float offset, float scale) {
    const uint32_t maxGb = 0x1ffU;
    if (!wireFinite(offset) || !wireFinite(scale)) return maxGb;
    const float absScale = scale < 0.0f ? -scale : scale;
    if (!(absScale > 0.0f)) return maxGb;
    const float gbMinNdc = (-32768.0f - offset) / absScale;
    const float gbMaxNdc = (32767.0f - offset) / absScale;
    const float gbAdj = (-gbMinNdc) < gbMaxNdc ? -gbMinNdc : gbMaxNdc;
    if (!(gbAdj >= 1.0f) || !wireFinite(gbAdj)) return maxGb;
    const uint32_t bits = wireFloatBits(gbAdj);
    const int32_t biasedExp = static_cast<int32_t>((bits >> 23U) & 0xffU);
    const int32_t exp = biasedExp - 126;
    if (exp <= 0 || exp > 8) return maxGb;
    const float mant = wireBitsFloat((bits & 0x007fffffU) | 0x3f000000U);
    const uint32_t expBits = static_cast<uint32_t>(exp - 1);
    const uint32_t mantPart = static_cast<uint32_t>(mant * 128.0f) - 64U;
    return (expBits << 6U) | mantPart;
}
inline bool wireRangeFits(uint64_t a, uint64_t bytes, uint64_t limit) { return a <= limit && bytes <= limit - a; }
inline bool wireOverlaps(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) { return an != 0ULL && bn != 0ULL && a < b + bn && b < a + an; }

inline WireError wireReadBank(const uint8_t *bytes, size_t bytesSize, const NmcbHeader &h, uint32_t offset,
                              uint32_t bytesNeeded, const uint8_t *&out) {
    (void)h;
    if (bytes == nullptr || offset > bytesSize || bytesNeeded > bytesSize - static_cast<size_t>(offset))
        return WireError::BoundsOverflow;
    out = bytes + offset; return WireError::Ok;
}
inline WireError wireReadResource(const uint8_t *bytes, size_t bytesSize, const NmcbHeader &h, uint32_t i,
                                  NmcbResourceDescriptor &r) {
    if (i >= h.resourceCount) return WireError::MissingResource;
    const uint8_t *p = nullptr; WireError e = wireReadBank(bytes, bytesSize, h,
        h.resourcesOffset + i * kNmcbResourceBytes, kNmcbResourceBytes, p);
    if (e != WireError::Ok) return e; wireLoad(r, p); return WireError::Ok;
}
inline WireError wireReadReloc(const uint8_t *bytes, size_t bytesSize, const NmcbHeader &h, uint32_t i, NmcbReloc &r) {
    if (i >= h.relocCount) return WireError::BadRelocation;
    const uint8_t *p = nullptr; WireError e = wireReadBank(bytes, bytesSize, h,
        h.relocsOffset + i * kNmcbRelocBytes, kNmcbRelocBytes, p);
    if (e != WireError::Ok) return e; wireLoad(r, p); return WireError::Ok;
}
inline WireError wireReadCommand(const uint8_t *bytes, size_t bytesSize, const NmcbHeader &h, uint32_t i, NmcbCommand &c) {
    if (i >= h.commandCount) return WireError::BoundsOverflow;
    const uint8_t *p = nullptr; WireError e = wireReadBank(bytes, bytesSize, h,
        h.commandsOffset + i * kNmcbCommandBytes, kNmcbCommandBytes, p);
    if (e != WireError::Ok) return e; wireLoad(c, p); return WireError::Ok;
}
inline WireError wireCommandPayload(const uint8_t *bytes, size_t bytesSize, const NmcbHeader &h, const NmcbCommand &c,
                                    uint32_t wantedBytes, const uint8_t *&out) {
    if (c.payloadBytes != wantedBytes) return WireError::UnsupportedPayload;
    if (wantedBytes == 0U) { out = nullptr; return c.payloadOffset == 0U ? WireError::Ok : WireError::InvalidReservedPadding; }
    if (c.payloadOffset > h.payloadBytes || wantedBytes > h.payloadBytes - c.payloadOffset) return WireError::BoundsOverflow;
    const uint64_t off = static_cast<uint64_t>(h.payloadOffset) + c.payloadOffset;
    if (off > bytesSize || wantedBytes > bytesSize - static_cast<size_t>(off)) return WireError::BoundsOverflow;
    out = bytes + off; return WireError::Ok;
}

inline WireError wireCheckCode(const uint32_t *code, uint32_t dwords, uint32_t instrLen, uint64_t expectedFnv) {
    if (code == nullptr || dwords == 0U || instrLen == 0U || dwords > instrLen * 32U) return WireError::InvalidRegistry;
    if (graphicsFnv1a64(code, dwords) != expectedFnv) return WireError::InvalidRegistry;
    return WireError::Ok;
}

inline bool wireRoleAllowed(uint8_t used, uint8_t role) { return used == 0U || used == role; }
// NM11 supported wire pixel tags are the explicit Metal numeric enum.
inline bool wirePixelFormatFromTag(uint16_t tag, PixelFormat &f) {
    if (tag == static_cast<uint16_t>(PixelFormat::Rgba8Unorm)) { f = PixelFormat::Rgba8Unorm; return true; }
    if (tag == static_cast<uint16_t>(PixelFormat::Bgra8Unorm)) { f = PixelFormat::Bgra8Unorm; return true; }
    return false;
}
enum WireRole : uint8_t { kRoleExec = 1U, kRoleSsbo = 2U, kRoleRt = 4U, kRoleVbo = 8U, kRoleSample = 16U };

// Validate the immutable BO table once: unique live tokens, no overflow, only
// supported A690 resource kinds/formats, and disjoint 49-bit ranges. These are
// per-index descriptors, not a dereference of caller-provided GPU memory.
inline WireError wireValidateResources(const uint8_t *bytes, size_t bytesSize, const NmcbHeader &h) {
    if (h.resourceCount == 0U) return WireError::MissingResource;
    for (uint32_t i = 0U; i < h.resourceCount; ++i) {
        NmcbResourceDescriptor a{};
        WireError e = wireReadResource(bytes, bytesSize, h, i, a); if (e != WireError::Ok) return e;
        if (a.token.id == 0ULL || a.token.flags != 0U || a.token.generation == 0U) return WireError::InvalidResource;
        if (a.token.kind != 1U && a.token.kind != 2U && a.token.kind != 9U) return WireError::InvalidResource;
        if (a.gpuAddr.va == 0ULL || a.gpuAddr.sizeBytes == 0ULL || a.gpuAddr.flags != 0U) return WireError::InvalidResource;
        if (!wireRangeFits(a.gpuAddr.va, a.gpuAddr.sizeBytes, kBatchIovaLimit)) return WireError::BoundsOverflow;
        if (a.gpuAddr.alignBytes == 0U || (a.gpuAddr.alignBytes & (a.gpuAddr.alignBytes - 1U)) != 0U ||
            (a.gpuAddr.va & static_cast<uint64_t>(a.gpuAddr.alignBytes - 1U)) != 0ULL) return WireError::InvalidResource;
        if (a.gpuAddr.addressSpaceGeneration != h.addressSpaceGeneration) return WireError::GenerationMismatch;
        if (a.visibility.coherencyMode != 2U || a.visibility.capabilityFlags != 0U) return WireError::InvalidResource;
        if ((a.visibility.gpuAccessMask & ~7U) != 0U || a.visibility.gpuAccessMask == 0U ||
            (a.visibility.cpuAccessMask & ~7U) != 0U) return WireError::AccessDenied;
        if (a.layout != 0U) return WireError::UnsupportedFormat;
        if (a.token.kind == 2U) {
            PixelFormat bf = PixelFormat::Rgba8Unorm;
            if (!wirePixelFormatFromTag(a.pixelFormat, bf) || a.width == 0U || a.height == 0U || a.width > 1024U || a.height > 1024U ||
                a.strideBytes != a.width * 4U) return WireError::UnsupportedFormat;
        } else {
            if (a.pixelFormat != 0U) return WireError::UnsupportedFormat;
        }
        for (uint32_t j = 0U; j < i; ++j) {
            NmcbResourceDescriptor b{};
            e = wireReadResource(bytes, bytesSize, h, j, b); if (e != WireError::Ok) return e;
            if (a.token.id == b.token.id) return WireError::DuplicateResourceToken;
            if (wireOverlaps(a.gpuAddr.va, a.gpuAddr.sizeBytes, b.gpuAddr.va, b.gpuAddr.sizeBytes))
                return WireError::ResourceConflict;
        }
    }
    return WireError::Ok;
}

// Validate global reloc table against the upstream structural contract, add
// strict nonzero access flags and canonical per-command payload metadata.
inline WireError wireValidateRelocs(const uint8_t *bytes, size_t bytesSize, const NmcbHeader &h) {
    for (uint32_t i = 0U; i < h.relocCount; ++i) {
        NmcbReloc r{}; WireError e = wireReadReloc(bytes, bytesSize, h, i, r); if (e != WireError::Ok) return e;
        if (r.commandIndex >= h.commandCount || r.resourceIndex >= h.resourceCount || r.reserved != 0U ||
            r.accessFlags == 0U || (r.accessFlags & ~7U) != 0U) return WireError::BadRelocation;
        NmcbResourceDescriptor d{}; e = wireReadResource(bytes, bytesSize, h, r.resourceIndex, d);
        if (e != WireError::Ok) return e;
        if ((r.accessFlags & d.visibility.gpuAccessMask) != r.accessFlags) return WireError::AccessDenied;
        if (r.offsetInResource > d.gpuAddr.sizeBytes) return WireError::BoundsOverflow;
        if (!wireRangeFits(d.gpuAddr.va, r.offsetInResource, kBatchIovaLimit) ||
            d.gpuAddr.va + r.offsetInResource != r.expectedVa) return WireError::BadRelocation;
        for (uint32_t j = 0U; j < i; ++j) {
            NmcbReloc q{}; e = wireReadReloc(bytes, bytesSize, h, j, q); if (e != WireError::Ok) return e;
            if (q.commandIndex == r.commandIndex && q.resourceIndex == r.resourceIndex &&
                q.offsetInResource == r.offsetInResource) return WireError::BadRelocation;
        }
    }
    return WireError::Ok;
}

inline WireError wireMarkRole(uint8_t *roles, uint32_t resourceIndex, uint8_t role) {
    if (resourceIndex >= kMaxWireResources) return WireError::TooManyResources;
    if (!wireRoleAllowed(roles[resourceIndex], role)) return WireError::ResourceConflict;
    roles[resourceIndex] = role; return WireError::Ok;
}
inline WireError wireTakeReloc(const uint8_t *bytes, size_t bytesSize, const NmcbHeader &h, uint32_t cmdIndex,
                               uint32_t &cursor, uint8_t requiredFlags, NmcbResourceDescriptor &descOut,
                               uint32_t &ridxOut, uint64_t &offOut, uint64_t &expectedVaOut) {
    NmcbReloc r{};
    if (cursor >= h.relocCount) return WireError::BadRelocation;
    WireError e = wireReadReloc(bytes, bytesSize, h, cursor, r); if (e != WireError::Ok) return e;
    // NativeMetal emits relocations for each command contiguously and in command order.
    if (r.commandIndex != cmdIndex || r.accessFlags != requiredFlags) return WireError::BadRelocation;
    e = wireReadResource(bytes, bytesSize, h, r.resourceIndex, descOut); if (e != WireError::Ok) return e;
    ridxOut = r.resourceIndex; offOut = r.offsetInResource; expectedVaOut = r.expectedVa; ++cursor; return WireError::Ok;
}

// Alignment and role-profile validation for upstream NmRenderPipelinePayload.
inline WireError wireCheckPipelineCore(const NmcbRenderPipelinePayload &p, bool solid, const A690WireSolidPipeline *se,
                                       const A690WireTexturedPipeline *te, bool &srcOverOut) {
    const uint64_t vsVa = solid ? se->vsIova : te->vsIova;
    const uint64_t fsVa = solid ? se->fsIova : te->fsIova;
    const uint32_t vsInstr = solid ? se->vs.instrLen : te->vs.instrLen;
    const uint32_t vsConst = solid ? se->vs.constLenVec4 : te->vs.constLenVec4;
    const int32_t vsMax = solid ? se->vs.maxReg : te->vs.maxReg;
    const int32_t vsHalf = solid ? se->vs.maxHalfReg : te->vs.maxHalfReg;
    const uint32_t vsBranch = solid ? se->vs.branchstackHw : te->vs.branchstackHw;
    const uint32_t fsInstr = solid ? se->fs.instrLen : te->fs.instrLen;
    const uint32_t fsConst = solid ? se->fs.constLenVec4 : te->fs.constLenVec4;
    const int32_t fsMax = solid ? se->fs.maxReg : te->fs.maxReg;
    const int32_t fsHalf = solid ? se->fs.maxHalfReg : te->fs.maxHalfReg;
    const uint32_t fsBranch = solid ? se->fs.branchstackHw : te->fs.branchstackHw;
    const uint32_t outputReg = solid ? se->fs.outputRegId : te->fs.outputs[0].regid;
    if (p.vsVa != vsVa || p.fsVa != fsVa) return WireError::UnsupportedPipeline;
    const PixelFormat declaredRt = solid ? se->rtFormat : te->rtFormat;
    // Preserve NM8's exact legacy error for its out-of-profile mrt0Format=1
    // sentinel; every other tag outside the explicit NM11 set is a format error.
    if (p.mrt0Format != static_cast<uint16_t>(PixelFormat::Rgba8Unorm) &&
        p.mrt0Format != static_cast<uint16_t>(PixelFormat::Bgra8Unorm)) {
        return p.mrt0Format == 1U ? WireError::UnsupportedPipeline : WireError::UnsupportedFormat;
    }
    if (p.vsConstlenVec4s != vsConst || p.vsInstrlen != vsInstr || p.vsBranchstack != vsBranch ||
        p.vsFullRegs != static_cast<uint32_t>(vsMax + 1) || p.vsHalfRegs != static_cast<uint32_t>(vsHalf + 1) ||
        p.fsConstlenVec4s != fsConst || p.fsInstrlen != fsInstr || p.fsBranchstack != fsBranch ||
        p.fsFullRegs != static_cast<uint32_t>(fsMax + 1) || p.fsHalfRegs != static_cast<uint32_t>(fsHalf + 1) ||
        p.vsFlags != 0U || p.fsFlags != 0U) return WireError::UnsupportedShaderMeta;
    // Canonical A690 graph used by NM7: one solid fill, no culling, no depth,
    // no MSAA, RGBA8 MRT0, fixed linkage slots and no sysval linkage metadata.
    if (p.cullMode != 0U || p.frontFacingCw != 0U || p.fillMode != 0U || p.sampleCount != 1U ||
        p.colorWriteMask != 0xfU || p.psOutputRegid != outputReg ||
        p.psSysvalRegs != 0U || p.reserved != 0U || p.posLoc != 0U || p.psizeLoc != 0U ||
        p.vfdVertexRegid != 0U || p.vfdInstanceRegid != 0U || p.psIjPerspPixelRegid != 0U ||
        p.vpcStride != (solid ? 4U : 6U) || p.numNonposVar != (solid ? 0U : 1U) || p.vsOutCount != (solid ? 1U : 2U))
        return WireError::UnsupportedPipeline;
    // NM11: the selected precompiled pipeline declares its target format;
    // wire mrt0 must equal both that declaration and the attachment/BO.
    // Check after the legacy canonical-shape check so an out-of-profile mrt0
    // (e.g. 1) keeps the existing NM8 UnsupportedPipeline error precedence.
    if (!isSupportedPixelFormat(declaredRt) || p.mrt0Format != static_cast<uint16_t>(declaredRt)) return WireError::UnsupportedFormat;
    for (uint32_t i = 0U; i < 4U; ++i) if (p.vsOutReg[i] != 0U || p.vsVpcDst[i] != 0U) return WireError::UnsupportedPipeline;
    if (p.rgbBlendOp != 0U || p.alphaBlendOp != 0U) return WireError::UnsupportedBlend;
    const bool opaque = p.blendEnable == 0U && p.srcRgbFactor == 1U && p.dstRgbFactor == 0U &&
                        p.srcAlphaFactor == 1U && p.dstAlphaFactor == 0U;
    const bool srcOver = p.blendEnable == 1U && p.srcRgbFactor == 1U && p.dstRgbFactor == 5U &&
                         p.srcAlphaFactor == 1U && p.dstAlphaFactor == 5U;
    if (solid) { if (!opaque) return WireError::UnsupportedBlend; srcOverOut = false; }
    else {
        // A precompiled descriptor profile fixes which blend state it can lower.
        // Opaque and SrcOver wire encodings are both understood; a cross-profile
        // request is rejected rather than silently replacing its sampler/state.
        if (te->blend == WireBlend::Opaque) { if (!opaque) return WireError::UnsupportedBlend; srcOverOut = false; }
        else { if (!srcOver) return WireError::UnsupportedBlend; srcOverOut = true; }
    }
    return WireError::Ok;
}

inline WireError wireValidateBegin(const NmcbBeginPassPayload &p, uint32_t &width, uint32_t &height, uint32_t &pitch, PixelFormat *formatOut = nullptr) {
    if (p.colorCount != 1U || p.hasDepthStencil != 0U || p.sampleCount != 1U || p.renderMode != 0U ||
        p.stencilClearValue != 0U || p.reserved != 0U) return WireError::UnsupportedFormat;
    width = p.renderWidth; height = p.renderHeight;
    if (width == 0U || height == 0U || width > 1024U || height > 1024U) return WireError::UnsupportedDimensions;
    const uint64_t row = static_cast<uint64_t>(width) * 4ULL;
    if ((row & 63ULL) != 0ULL) return WireError::UnsupportedDimensions;
    const NmcbAttachment &a = p.colors[0];
    PixelFormat af = PixelFormat::Rgba8Unorm;
    if (!wirePixelFormatFromTag(a.pixelFormat, af) || a.layout != 0U || a.loadAction != 0U || a.storeAction != 0U ||
        a.sampleCount != 1U || a.flags != 0U) return WireError::UnsupportedFormat;
    if (formatOut != nullptr) *formatOut = af;
    for (uint32_t i = 0U; i < 4U; ++i) if (a.clearValue[i] != 0U) return WireError::UnsupportedFormat;
    if (a.width != width || a.height != height || a.strideBytes != static_cast<uint32_t>(row))
        return WireError::UnsupportedDimensions;
    pitch = a.arrayPitchBytes;
    if ((pitch & 63U) != 0U || static_cast<uint64_t>(pitch) < row * height) return WireError::UnsupportedDimensions;
    if (a.va == 0ULL || (a.va & 63ULL) != 0ULL || a.sizeBytes == 0ULL || a.sizeBytes > kBatchIovaLimit) return WireError::InvalidResource;
    if (!wireRangeFits(a.va, a.sizeBytes, kBatchIovaLimit) || a.sizeBytes < row * height) return WireError::BoundsOverflow;
    for (uint32_t i = 1U; i < 8U; ++i) {
        const uint8_t *q = reinterpret_cast<const uint8_t *>(&p.colors[i]);
        for (uint32_t k = 0U; k < sizeof(NmcbAttachment); ++k) if (q[k] != 0U) return WireError::UnsupportedFormat;
    }
    const uint8_t *q = reinterpret_cast<const uint8_t *>(&p.depthStencil);
    for (uint32_t k = 0U; k < sizeof(NmcbAttachment); ++k) if (q[k] != 0U) return WireError::UnsupportedFormat;
    return WireError::Ok;
}

inline WireError wireValidateViewport(const NmcbViewportScissorPayload &v, uint32_t width, uint32_t height) {
    if (v.flags != 0U || v.reserved != 0U || v.viewportIndex != 0U || v.viewportCount != 1U) return WireError::InvalidViewport;
    // NM7's single canonical target is a full-target, top-left origin, [0,1]
    // depth viewport and matching scissor. A sub-rectangle cannot be lowered.
    if (wireFloatBits(v.originX) != 0U || wireFloatBits(v.originY) != 0U ||
        v.width != static_cast<float>(width) || v.height != static_cast<float>(height) ||
        wireFloatBits(v.znear) != 0U || wireFloatBits(v.zfar) != 0x3f800000U ||
        v.scissorX != 0U || v.scissorY != 0U || v.scissorW != width || v.scissorH != height)
        return WireError::InvalidViewport;
    const float xscale = v.width * 0.5f, xoffset = v.originX + xscale;
    const float yscale = -v.height * 0.5f, yoffset = v.originY + v.height * 0.5f;
    if (v.guardbandHorz != wireCalcGuardband(xoffset, xscale) ||
        v.guardbandVert != wireCalcGuardband(yoffset, yscale)) return WireError::InvalidViewport;
    return WireError::Ok;
}

// Reset without materializing a second ~20 KiB plan temporary on the stack.
inline void wireResetPlan(A690WirePlan &out) { __builtin_memset(&out, 0, sizeof(out)); out.view.chipId = kChipIdA690; }

// Decode/lower one complete authentic NMCB batch into caller-owned plan storage.
inline WireError lowerA690WireBatchInto(const uint8_t *bytes, size_t bytesSize, const A690WireRegistry &registry,
                                        const A690WireBridgeContext &ctx, A690WirePlan &out) {
    wireResetPlan(out);
    if (bytes == nullptr) return WireError::InvalidArgument;
    if (ctx.chipId != kChipIdA690) return WireError::UnsupportedChip;
    if ((registry.computeCount != 0U && registry.compute == nullptr) ||
        (registry.solidCount != 0U && registry.solid == nullptr) ||
        (registry.texturedCount != 0U && registry.textured == nullptr) ||
        registry.computeCount > kMaxWireRegistryEntries || registry.solidCount > kMaxWireRegistryEntries ||
        registry.texturedCount > kMaxWireRegistryEntries) return WireError::InvalidRegistry;
    if (bytesSize < kNmcbHeaderBytes) return WireError::Truncated;
    NmcbHeader h{}; wireLoad(h, bytes);
    if (h.magic != kNmcbMagic) return WireError::InvalidMagic;
    if (h.abiMajor != kNmcbAbiMajor || h.abiMinor != kNmcbAbiMinor) return WireError::UnsupportedVersion;
    if (h.backendKind != kNmcbBackendXnuAdreno) return WireError::UnsupportedBackend;
    if (h.featureBits != 0ULL) return WireError::UnsupportedFeatureBits;
    if (h.flags != 0U) return WireError::UnsupportedFlags;
    if (h.headerBytes != kNmcbHeaderBytes || h.reserved != 0U) return WireError::NonCanonicalLayout;
    if (h.totalBytes > kNmcbMaxBytes) return WireError::BoundsOverflow;
    if (static_cast<size_t>(h.totalBytes) < bytesSize) return WireError::TrailingBytes;
    if (static_cast<size_t>(h.totalBytes) > bytesSize) return WireError::Truncated;
    if (h.fenceCount != 1U) return WireError::InvalidFence;
    if (h.commandCount == 0U || h.commandCount > kMaxWireCommands)
        return h.commandCount > kMaxWireCommands ? WireError::TooManyCommands : WireError::InvalidArgument;
    if (h.resourceCount == 0U || h.resourceCount > kMaxWireResources)
        return h.resourceCount > kMaxWireResources ? WireError::TooManyResources : WireError::MissingResource;
    if (h.relocCount == 0U || h.relocCount > kMaxWireRelocs)
        return h.relocCount > kMaxWireRelocs ? WireError::TooManyRelocations : WireError::BadRelocation;
    if (h.payloadBytes > kMaxWirePayloadBytes) return WireError::BoundsOverflow;
    if (h.addressSpaceGeneration != ctx.addressSpaceGeneration) return WireError::GenerationMismatch;
    // Require the exact canonical section order/alignment produced by upstream
    // native_metal_schema::serialize_command_batch (all table strides are 8-aligned).
    const uint32_t resOff = kNmcbHeaderBytes + h.commandCount * kNmcbCommandBytes;
    const uint32_t relOff = resOff + h.resourceCount * kNmcbResourceBytes;
    const uint32_t fenOff = relOff + h.relocCount * kNmcbRelocBytes;
    const uint32_t payOff = fenOff + h.fenceCount * kNmcbFenceBytes;
    if (h.commandsOffset != kNmcbHeaderBytes || h.commandsBytes != h.commandCount * kNmcbCommandBytes ||
        h.resourcesOffset != resOff || h.resourcesBytes != h.resourceCount * kNmcbResourceBytes ||
        h.relocsOffset != relOff || h.relocsBytes != h.relocCount * kNmcbRelocBytes ||
        h.fencesOffset != fenOff || h.fencesBytes != h.fenceCount * kNmcbFenceBytes ||
        h.payloadOffset != payOff || h.totalBytes != payOff + h.payloadBytes)
        return WireError::NonCanonicalLayout;
    if (wireNmcbCrc32(bytes, bytesSize) != h.checksum) return WireError::ChecksumMismatch;
    if (ctx.addressSpaceGeneration == 0ULL) return WireError::GenerationMismatch;
    NmcbFence fence{};
    {
        const uint8_t *f = nullptr;
        WireError e = wireReadBank(bytes, bytesSize, h, h.fencesOffset, kNmcbFenceBytes, f); if (e != WireError::Ok) return e;
        wireLoad(fence, f);
        if (fence.backendKind != h.backendKind || fence.opKind != 2U || fence.stageMask != 0xffU ||
            fence.ctxId != ctx.fenceCtxId || fence.generation != ctx.fenceGeneration) return WireError::InvalidFence;
        if (fence.value == 0ULL || fence.value > 0xffffffffULL) return WireError::InvalidFence;
        if (ctx.fenceIova == 0ULL || ctx.fenceIova > kBatchIovaLimit - 8ULL || (ctx.fenceIova & 7ULL) != 0ULL) return WireError::InvalidFence;
        if (ctx.ccuScratchIova == 0ULL || ctx.ccuScratchIova > kBatchIovaLimit - 8ULL || (ctx.ccuScratchIova & 7ULL) != 0ULL) return WireError::InvalidFence;
        if (ctx.fenceIova == ctx.ccuScratchIova) return WireError::InvalidFence;
        out.view.chipId = ctx.chipId; out.view.ccuScratchIova = ctx.ccuScratchIova; out.view.fenceIova = ctx.fenceIova;
        out.view.fenceValue = static_cast<uint32_t>(fence.value); out.view.fenceIrq = ctx.fenceIrq;
    }
    WireError e = wireValidateResources(bytes, bytesSize, h); if (e != WireError::Ok) return e;
    e = wireValidateRelocs(bytes, bytesSize, h); if (e != WireError::Ok) return e;
    // The single final SignalFence is the in-band encoding of hdr.fences[0]
    // produced by upstream PlannedOp::FenceDep (not an MMIO fence address).
    uint32_t signalCount = 0U, signalIndex = 0U;
    for (uint32_t i = 0U; i < h.commandCount; ++i) {
        NmcbCommand &s=out.decode.scanCommand; WireError er = wireReadCommand(bytes, bytesSize, h, i, s); if (er != WireError::Ok) return er;
        if (s.opcode != 33U) continue;
        if (signalCount != 0U) return WireError::InvalidFence;
        if (s.flags != 2U || s.passId != 0U || s.resourceStart != 0U || s.resourceCount != 0U ||
            s.payloadOffset != 0U || s.payloadBytes != 0U || s.inlineArgs[0] != 0ULL ||
            s.inlineArgs[1] != fence.value || s.inlineArgs[2] != 0ULL || s.inlineArgs[3] != 0ULL ||
            s.inlineArgs[4] != static_cast<uint64_t>(fence.stageMask)) return WireError::InvalidFence;
        signalCount = 1U; signalIndex = i;
    }
    if (signalCount != 1U || signalIndex + 1U != h.commandCount) return WireError::InvalidFence;
    const uint32_t instructionCount = signalIndex;
    // Validate each command's payload extent and that nonzero spans do not overlap.
    for (uint32_t i = 0U; i < instructionCount; ++i) {
        NmcbCommand &c=out.decode.parityCommand; e = wireReadCommand(bytes, bytesSize, h, i, c); if (e != WireError::Ok) return e;
        if (c.opcode == 2U || c.opcode == 10U || c.opcode == 11U || c.opcode == 40U) {
            if (c.payloadBytes != 0U || c.payloadOffset != 0U) return WireError::UnsupportedPayload;
        } else if (c.payloadBytes == 0U) return WireError::UnsupportedPayload;
        if (c.payloadBytes != 0U) {
            if (c.payloadOffset > h.payloadBytes || c.payloadBytes > h.payloadBytes - c.payloadOffset) return WireError::BoundsOverflow;
            for (uint32_t j = 0U; j < i; ++j) {
                NmcbCommand &q=out.decode.previousCommand; WireError er = wireReadCommand(bytes, bytesSize, h, j, q); if (er != WireError::Ok) return er;
                if (q.payloadBytes != 0U && wireOverlaps(c.payloadOffset, c.payloadBytes, q.payloadOffset, q.payloadBytes))
                    return WireError::InvalidReservedPadding;
            }
        }
    }
    // No hidden nonzero padding sits in gaps not covered by any command payload.
    for (uint32_t i = 0U; i < h.payloadBytes; ++i) {
        bool covered = false;
        for (uint32_t c = 0U; c < instructionCount && !covered; ++c) {
            NmcbCommand &cmd=out.decode.payloadCommand; e = wireReadCommand(bytes, bytesSize, h, c, cmd); if (e != WireError::Ok) return e;
            covered = cmd.payloadBytes != 0U && i >= cmd.payloadOffset && i < cmd.payloadOffset + cmd.payloadBytes;
        }
        if (!covered && bytes[h.payloadOffset + i] != 0U) return WireError::InvalidReservedPadding;
    }

    uint8_t *roles=out.decode.roles; uint32_t relocCursor = 0U; uint32_t i = 0U;
    uint32_t *seenPassIds=out.decode.seenPassIds; uint32_t seenPassCount = 0U;
    while (i < instructionCount) {
        if (out.opCount >= kMaxBatchOps) return WireError::TooManyOps;
        NmcbCommand &first=out.decode.firstCommand; e = wireReadCommand(bytes, bytesSize, h, i, first); if (e != WireError::Ok) return e;
        if (first.opcode == 10U) { // BindComputePipeline -> DispatchCompute
            if (i + 1U >= h.commandCount) return WireError::UnsupportedOpcode;
            NmcbCommand &bind=out.decode.computeBindCommand,&disp=out.decode.computeDispatchCommand; bind=first; e = wireReadCommand(bytes, bytesSize, h, i + 1U, disp); if (e != WireError::Ok) return e;
            if (disp.opcode != 11U) return WireError::UnsupportedOpcode;
            if (bind.flags != 2U || disp.flags != 2U || bind.passId != 0U || disp.passId != 0U ||
                bind.resourceCount != 1U || bind.resourceStart >= h.resourceCount || disp.resourceCount != 0U ||
                disp.resourceStart != 0U)
                return WireError::UnsupportedOpcode;
            if (bind.inlineArgs[2] == 0ULL || bind.inlineArgs[2] > 0x3fULL || bind.inlineArgs[3] > 0x3fULL ||
                (bind.inlineArgs[4] & 1ULL) != 0ULL || bind.inlineArgs[4] > 126ULL ||
                disp.inlineArgs[4] != 0ULL || (disp.inlineArgs[1] >> 32U) != 0ULL || (disp.inlineArgs[3] >> 32U) != 0ULL)
                return WireError::UnsupportedPayload;
            // NativeMetal compute reflection bytes are not part of this A690
            // registry profile; no payload means no reflection extension.
            if (bind.payloadBytes != 0U || bind.payloadOffset != 0U) return WireError::UnsupportedPayload;
            const A690WireComputeEntry *ce = nullptr;
            for (uint32_t k = 0U; k < registry.computeCount; ++k) {
                if (registry.compute[k].shaderIova != bind.inlineArgs[0]) continue;
                if (ce != nullptr) return WireError::InvalidRegistry;
                ce = &registry.compute[k];
            }
            if (ce == nullptr) return WireError::UnsupportedPipeline;
            if (validateComputeShaderMeta(ce->meta) != TargetError::Ok) return WireError::UnsupportedShaderMeta;
            e = wireCheckCode(ce->code, ce->dwords, ce->meta.instrLen, ce->codeFnv1a64); if (e != WireError::Ok) return e;
            if (ce->descriptorTableIova == 0ULL || (ce->descriptorTableIova & 63ULL) != 0ULL) return WireError::InvalidRegistry;
            if (bind.inlineArgs[1] != ce->meta.constLenVec4 || bind.inlineArgs[2] != computeFullRegFootprint(ce->meta) ||
                bind.inlineArgs[3] != computeHalfRegFootprint(ce->meta) || bind.inlineArgs[4] != ce->meta.branchstackHw)
                return WireError::UnsupportedShaderMeta;
            NmcbResourceDescriptor &sd=out.decode.computeRes; uint32_t sr = 0U; uint64_t so = 0ULL, sv = 0ULL;
            e = wireTakeReloc(bytes, bytesSize, h, i, relocCursor, 4U, sd, sr, so, sv);
            if (e != WireError::Ok) return e;
            if (sd.token.kind != 9U || sv != bind.inlineArgs[0] || sd.gpuAddr.va + so != sv || sr != bind.resourceStart)
                return WireError::BadResource;
            if (sd.gpuAddr.va + so != ce->shaderIova) return WireError::InvalidRegistry;
            e = wireMarkRole(roles, sr, kRoleExec); if (e != WireError::Ok) return e;
            const uint32_t gx = static_cast<uint32_t>(disp.inlineArgs[0] & 0xffffffffULL);
            const uint32_t gy = static_cast<uint32_t>(disp.inlineArgs[0] >> 32U);
            const uint32_t gz = static_cast<uint32_t>(disp.inlineArgs[1] & 0xffffffffULL);
            const uint32_t lx = static_cast<uint32_t>(disp.inlineArgs[2] & 0xffffffffULL);
            const uint32_t ly = static_cast<uint32_t>(disp.inlineArgs[2] >> 32U);
            const uint32_t lz = static_cast<uint32_t>(disp.inlineArgs[3] & 0xffffffffULL);
            if (gx == 0U || gy == 0U || gz == 0U || lx != ce->meta.localX || ly != ce->meta.localY || lz != ce->meta.localZ)
                return WireError::UnsupportedShaderMeta;
            if (ce->meta.numUavs == 0U || ce->meta.numUavs > kMaxWireComputeSsbo) return WireError::UnsupportedPayload;
            ComputeSubmission &cs = out.compute[out.computeCount];
            __builtin_memset(&cs,0,sizeof(cs));
            cs.shader = ce->meta; cs.shaderCode = ce->code; cs.shaderDwords = ce->dwords; cs.shaderIova = bind.inlineArgs[0];
            cs.descriptorTableIova = ce->descriptorTableIova; cs.ssbos = out.ssbos[out.computeCount];
            cs.ssboCount = ce->meta.numUavs; cs.constantDstVec4 = 0U; cs.constantDwords = nullptr; cs.constantCountDwords = 0U;
            cs.groupsX = gx; cs.groupsY = gy; cs.groupsZ = gz;
            cs.fenceIova = ctx.fenceIova; cs.fenceValue = out.view.fenceValue; cs.fenceIrq = false;
            for (uint32_t k = 0U; k < cs.ssboCount; ++k) {
                NmcbResourceDescriptor &bd=out.decode.ssboRes; uint32_t ri = 0U; uint64_t off = 0ULL, ev = 0ULL;
                e = wireTakeReloc(bytes, bytesSize, h, i + 1U, relocCursor, 3U, bd, ri, off, ev);
                if (e != WireError::Ok) return e;
                if (bd.token.kind != 1U || off != 0ULL || ev != bd.gpuAddr.va) return WireError::BadRelocation;
                if (bd.gpuAddr.sizeBytes > 0xffffffffULL || bd.gpuAddr.sizeBytes > kA690MaxSsboBytes ||
                    (bd.gpuAddr.sizeBytes & 3ULL) != 0ULL) return WireError::UnsupportedDimensions;
                out.ssbos[out.computeCount][k].iova = bd.gpuAddr.va;
                out.ssbos[out.computeCount][k].sizeBytes = static_cast<uint32_t>(bd.gpuAddr.sizeBytes);
                e = wireMarkRole(roles, ri, kRoleSsbo); if (e != WireError::Ok) return e;
            }
            out.ops[out.opCount++] = batchComputeOp(cs); out.computeCount++; out.view.opCount = out.opCount;
            i += 2U; continue;
        }
        if (first.opcode == 1U) { // Canonical render pass -> one NM7 SolidTriangle or TexturedQuad op.
            NmcbCommand &begin=out.decode.beginCommand; begin=first;
            NmcbCommand &bind=out.decode.bindCommand, &vpCmd=out.decode.viewportCommand, &draw=out.decode.drawCommand;
            NmcbBeginPassPayload &bp=out.decode.begin;
            if (begin.flags != 2U || begin.passId == 0U || begin.inlineArgs[0] != begin.passId ||
                begin.inlineArgs[1] != 0ULL || begin.inlineArgs[2] != 0ULL || begin.inlineArgs[3] != 0ULL ||
                begin.inlineArgs[4] != 0ULL || begin.resourceStart != 0U || begin.resourceCount != 0U)
                return WireError::UnsupportedGraphicsOrder;
            for (uint32_t k = 0U; k < seenPassCount; ++k) if (seenPassIds[k] == begin.passId) return WireError::UnsupportedGraphicsOrder;
            if (seenPassCount >= kMaxBatchOps) return WireError::TooManyOps;
            seenPassIds[seenPassCount++] = begin.passId;
            const uint8_t *pp = nullptr; e = wireCommandPayload(bytes, bytesSize, h, begin, kNmcbBeginPassBytes, pp); if (e != WireError::Ok) return e;
            wireStore(bp, pp);
            uint32_t width = 0U, height = 0U, pitch = 0U; PixelFormat rtFormat = PixelFormat::Rgba8Unorm;
            e = wireValidateBegin(bp, width, height, pitch, &rtFormat); if (e != WireError::Ok) return e;
            const NmcbAttachment &att = bp.colors[0];
            NmcbResourceDescriptor &rtDesc=out.decode.renderTargetRes; uint32_t rtIdx = 0U; uint64_t rtOff = 0ULL, rtVa = 0ULL;
            e = wireTakeReloc(bytes, bytesSize, h, i, relocCursor, 3U, rtDesc, rtIdx, rtOff, rtVa);
            if (e != WireError::Ok) return e;
            if (rtDesc.token.kind != 2U || rtOff != 0ULL || rtVa != att.va || rtDesc.gpuAddr.va != att.va ||
                rtDesc.gpuAddr.sizeBytes != att.sizeBytes || rtDesc.width != width || rtDesc.height != height ||
                rtDesc.strideBytes != att.strideBytes) return WireError::BadResource;
            // NM11 triple consistency: render-target BO pixelFormat must equal
            // BeginPass attachment. Pipeline mrt0Format is checked below too.
            if (rtDesc.pixelFormat != static_cast<uint16_t>(rtFormat)) return WireError::UnsupportedFormat;
            e = wireMarkRole(roles, rtIdx, kRoleRt); if (e != WireError::Ok) return e;

            e = wireReadCommand(bytes, bytesSize, h, i + 1U, bind); if (e != WireError::Ok) return e;
            if (bind.opcode != 42U || bind.flags != 2U || bind.passId != begin.passId || bind.resourceStart != 0U ||
                bind.resourceCount != 0U) return WireError::UnsupportedGraphicsOrder;
            if (bind.inlineArgs[2] != 0ULL || bind.inlineArgs[3] != 0ULL || bind.inlineArgs[4] != 0ULL)
                return WireError::UnsupportedPayload;
            pp = nullptr; e = wireCommandPayload(bytes, bytesSize, h, bind, kNmcbRenderPipelineBytes, pp); if (e != WireError::Ok) return e;
            NmcbRenderPipelinePayload &pl=out.decode.pipeline; wireStore(pl, pp);
            if (bind.inlineArgs[0] != pl.vsVa || bind.inlineArgs[1] != pl.fsVa) return WireError::UnsupportedPipeline;
            // NM11 triple consistency is checked in wireCheckPipelineCore after
            // selecting only registry profiles declared for this attachment.
            const A690WireSolidPipeline *se = nullptr; const A690WireTexturedPipeline *te = nullptr;
            for (uint32_t k = 0U; k < registry.solidCount; ++k) {
                if (registry.solid[k].vsIova != pl.vsVa || registry.solid[k].fsIova != pl.fsVa) continue;
                if (registry.solid[k].rtFormat != rtFormat || !isSupportedPixelFormat(registry.solid[k].rtFormat)) continue;
                if (se != nullptr) return WireError::InvalidRegistry; se = &registry.solid[k];
            }
            // Descriptor profile selection is explicit in the wire blend encoding.
            // This supported subset has no SetGraphicsBindless/descriptor patch commands;
            // therefore (VS,FS,blend) must name exactly one precompiled descriptor entry.
            bool wireSrcOver = false;
            if (pl.rgbBlendOp != 0U || pl.alphaBlendOp != 0U) return WireError::UnsupportedBlend;
            const bool wireOpaque = pl.blendEnable == 0U && pl.srcRgbFactor == 1U && pl.dstRgbFactor == 0U &&
                                    pl.srcAlphaFactor == 1U && pl.dstAlphaFactor == 0U;
            const bool wireBlended = pl.blendEnable == 1U && pl.srcRgbFactor == 1U && pl.dstRgbFactor == 5U &&
                                     pl.srcAlphaFactor == 1U && pl.dstAlphaFactor == 5U;
            if (!wireOpaque && !wireBlended) return WireError::UnsupportedBlend;
            wireSrcOver = wireBlended;
            for (uint32_t k = 0U; k < registry.texturedCount; ++k) {
                if (registry.textured[k].vsIova != pl.vsVa || registry.textured[k].fsIova != pl.fsVa) continue;
                if (registry.textured[k].blend != (wireSrcOver ? WireBlend::SrcOver : WireBlend::Opaque)) continue;
                if (registry.textured[k].rtFormat != rtFormat || !isSupportedPixelFormat(registry.textured[k].rtFormat)) continue;
                if (te != nullptr) return WireError::InvalidRegistry; te = &registry.textured[k];
            }
            if ((se == nullptr) == (te == nullptr)) return se != nullptr ? WireError::InvalidRegistry : WireError::UnsupportedPipeline;
            const bool solid = se != nullptr;
            bool srcOver = false;
            if (solid) {
                if (se->vs.stage != GraphicsStage::Vertex || se->fs.stage != GraphicsStage::Fragment) return WireError::InvalidRegistry;
                if (validateGraphicsShaderMeta(se->vs) != TargetError::Ok || validateGraphicsShaderMeta(se->fs) != TargetError::Ok)
                    return WireError::UnsupportedShaderMeta;
                e = wireCheckCode(se->vsCode, se->vsDwords, se->vs.instrLen, se->vsFnv1a64); if (e != WireError::Ok) return e;
                e = wireCheckCode(se->fsCode, se->fsDwords, se->fs.instrLen, se->fsFnv1a64); if (e != WireError::Ok) return e;
            } else {
                if (te->vs.stage != GraphicsStage::Vertex || te->fs.stage != GraphicsStage::Fragment) return WireError::InvalidRegistry;
                if (validateTexturedQuadVertexMeta(te->vs, te->vertexInputs) != TargetError::Ok ||
                    validateTexturedShaderMeta(te->fs) != TargetError::Ok) return WireError::UnsupportedShaderMeta;
                e = wireCheckCode(te->vsCode, te->vsDwords, te->vs.instrLen, te->vsFnv1a64); if (e != WireError::Ok) return e;
                e = wireCheckCode(te->fsCode, te->fsDwords, te->fs.instrLen, te->fsFnv1a64); if (e != WireError::Ok) return e;
                if (!isSupportedPixelFormat(te->texture.format)) return WireError::UnsupportedFormat;
                if (te->texState == nullptr || te->texStateIova == 0ULL || validateTexture2DLinearRgba8(te->texture) != TargetError::Ok)
                    return WireError::InvalidRegistry;
                uint32_t *expected=out.decode.texStateExpected; encodeValidatedTexture2DLinearRgba8(expected, te->texture);
                if (encodeA690Sampler2D(expected + 16U, te->sampler) != TargetError::Ok) return WireError::InvalidRegistry;
                for (uint32_t k = 0U; k < 20U; ++k) if (te->texState[k] != expected[k]) return WireError::InvalidRegistry;
            }
            e = wireCheckPipelineCore(pl, solid, se, te, srcOver); if (e != WireError::Ok) return e;
            const uint32_t vsConst = solid ? se->vs.constLenVec4 : te->vs.constLenVec4;
            const uint32_t fsConst = solid ? se->fs.constLenVec4 : te->fs.constLenVec4;
            if (fsConst != 0U || vsConst == 0U || vsConst > kMaxWireConstVec4) return WireError::UnsupportedShaderMeta;
            const uint64_t vsVa = solid ? se->vsIova : te->vsIova, fsVa = solid ? se->fsIova : te->fsIova;
            NmcbResourceDescriptor &vsRes=out.decode.vsRes,&fsRes=out.decode.fsRes; uint32_t vsIdx = 0U, fsIdx = 0U; uint64_t vsOff = 0ULL, fsOff = 0ULL, ev = 0ULL;
            e = wireTakeReloc(bytes, bytesSize, h, i + 1U, relocCursor, 4U, vsRes, vsIdx, vsOff, ev); if (e != WireError::Ok) return e;
            if (vsRes.token.kind != 9U || ev != vsVa || vsRes.gpuAddr.va + vsOff != vsVa) return WireError::BadResource;
            e = wireMarkRole(roles, vsIdx, kRoleExec); if (e != WireError::Ok) return e;
            e = wireTakeReloc(bytes, bytesSize, h, i + 1U, relocCursor, 4U, fsRes, fsIdx, fsOff, ev); if (e != WireError::Ok) return e;
            if (fsRes.token.kind != 9U || ev != fsVa || fsRes.gpuAddr.va + fsOff != fsVa) return WireError::BadResource;
            e = wireMarkRole(roles, fsIdx, kRoleExec); if (e != WireError::Ok) return e;

            e = wireReadCommand(bytes, bytesSize, h, i + 2U, vpCmd); if (e != WireError::Ok) return e;
            if (vpCmd.opcode != 43U || vpCmd.flags != 2U || vpCmd.passId != begin.passId || vpCmd.resourceStart != 0U ||
                vpCmd.resourceCount != 0U || vpCmd.inlineArgs[0] != 0ULL || vpCmd.inlineArgs[1] != 1ULL ||
                vpCmd.inlineArgs[2] != 0ULL || vpCmd.inlineArgs[3] != 0ULL || vpCmd.inlineArgs[4] != 0ULL)
                return WireError::UnsupportedGraphicsOrder;
            pp = nullptr; e = wireCommandPayload(bytes, bytesSize, h, vpCmd, kNmcbViewportBytes, pp); if (e != WireError::Ok) return e;
            NmcbViewportScissorPayload &vp=out.decode.viewport; wireStore(vp, pp); e = wireValidateViewport(vp, width, height); if (e != WireError::Ok) return e;

            uint32_t at = i + 3U; uint64_t vboIova = 0ULL; uint32_t vboSize = 0U;
            if (!solid) {
                NmcbCommand &vbCmd=out.decode.vertexBindingCommand;
                if (at >= h.commandCount) return WireError::UnsupportedGraphicsOrder;
                e = wireReadCommand(bytes, bytesSize, h, at, vbCmd); if (e != WireError::Ok) return e;
                if (vbCmd.opcode != 44U || vbCmd.flags != 2U || vbCmd.passId != begin.passId || vbCmd.resourceStart != 0U ||
                    vbCmd.resourceCount != 0U || vbCmd.inlineArgs[0] != 1ULL || vbCmd.inlineArgs[1] != 2ULL ||
                    vbCmd.inlineArgs[2] != 0ULL || vbCmd.inlineArgs[3] != 0ULL || vbCmd.inlineArgs[4] != 0ULL)
                    return WireError::UnsupportedGraphicsOrder;
                pp = nullptr; e = wireCommandPayload(bytes, bytesSize, h, vbCmd, kNmcbVertexInputBytes, pp); if (e != WireError::Ok) return e;
                NmcbVertexInputPayload &vi=out.decode.vertexInput; wireStore(vi, pp);
                if (vi.bindingCount != 1U || vi.attrCount != 2U || vi.reserved0 != 0U || vi.reserved1 != 0U) return WireError::UnsupportedPayload;
                const NmcbVertexBinding &vb = vi.bindings[0];
                if (vb.stride != kQuadVertexStride || vb.stepFunction != 0U || vb.va == 0ULL || vb.sizeBytes == 0ULL) return WireError::UnsupportedPayload;
                for (uint32_t k = 1U; k < 16U; ++k) {
                    const uint8_t *q = reinterpret_cast<const uint8_t *>(&vi.bindings[k]);
                    for (uint32_t z = 0U; z < sizeof(NmcbVertexBinding); ++z) if (q[z] != 0U) return WireError::InvalidReservedPadding;
                }
                for (uint32_t k = 0U; k < 2U; ++k) {
                    const NmcbVertexAttr &a = vi.attrs[k];
                    if (a.bufferIndex != 0U || a.offset != k * 8U || a.vertexFormat != 2U || a.dstRegid != te->vertexInputs[k].regid)
                        return WireError::UnsupportedPayload;
                }
                for (uint32_t k = 2U; k < 16U; ++k) {
                    const uint8_t *q = reinterpret_cast<const uint8_t *>(&vi.attrs[k]);
                    for (uint32_t z = 0U; z < sizeof(NmcbVertexAttr); ++z) if (q[z] != 0U) return WireError::InvalidReservedPadding;
                }
                NmcbResourceDescriptor &vd=out.decode.vboRes; uint32_t vr = 0U; uint64_t vo = 0ULL, vv = 0ULL;
                e = wireTakeReloc(bytes, bytesSize, h, at, relocCursor, 1U, vd, vr, vo, vv); if (e != WireError::Ok) return e;
                if (vd.token.kind != 1U || vo != 0ULL || vv != vb.va || vd.gpuAddr.va != vb.va ||
                    vd.gpuAddr.sizeBytes != vb.sizeBytes || vb.sizeBytes > 0xffffffffULL) return WireError::BadResource;
                e = wireMarkRole(roles, vr, kRoleVbo); if (e != WireError::Ok) return e;
                vboIova = vb.va; vboSize = static_cast<uint32_t>(vb.sizeBytes); at++;
            }
            NmcbCommand &constantsCmd=out.decode.constantsCommand;
            if (at >= h.commandCount) return WireError::UnsupportedGraphicsOrder;
            e = wireReadCommand(bytes, bytesSize, h, at, constantsCmd); if (e != WireError::Ok) return e;
            const uint32_t constBytes = vsConst * 16U;
            if (constantsCmd.opcode != 47U || constantsCmd.flags != 2U || constantsCmd.passId != begin.passId ||
                constantsCmd.resourceStart != 0U || constantsCmd.resourceCount != 0U || constantsCmd.inlineArgs[0] != 0ULL ||
                constantsCmd.inlineArgs[1] != 0ULL || constantsCmd.inlineArgs[2] != 0ULL || constantsCmd.inlineArgs[3] != 0ULL ||
                constantsCmd.inlineArgs[4] != 0ULL) return WireError::UnsupportedGraphicsOrder;
            pp = nullptr; e = wireCommandPayload(bytes, bytesSize, h, constantsCmd, constBytes, pp); if (e != WireError::Ok) return e;
            if (out.constantCount >= kMaxBatchOps * 2U) return WireError::TooManyOps;
            uint32_t constSlot = out.constantCount++;
            __builtin_memcpy(out.constants[constSlot], pp, constBytes);
            at++;
            if (at >= h.commandCount) return WireError::UnsupportedGraphicsOrder;
            e = wireReadCommand(bytes, bytesSize, h, at, draw); if (e != WireError::Ok) return e;
            if (draw.opcode != 40U || draw.flags != 2U || draw.passId != begin.passId || draw.resourceStart != 0U ||
                draw.resourceCount != 0U || draw.inlineArgs[3] != 0ULL || draw.inlineArgs[4] != 0ULL) return WireError::UnsupportedGraphicsOrder;
            const uint32_t vertexStart = static_cast<uint32_t>(draw.inlineArgs[1] & 0xffffffffULL);
            const uint32_t vertexCount = static_cast<uint32_t>(draw.inlineArgs[1] >> 32U);
            if (vertexStart != 0U || (draw.inlineArgs[2] & 0xffffffffULL) != 1ULL || (draw.inlineArgs[2] >> 32U) != 0ULL)
                return WireError::UnsupportedPayload;
            QuadPrimitive qp = QuadPrimitive::TriangleStrip;
            if (solid) {
                if (draw.inlineArgs[0] != 3ULL || vertexCount != 3U) return WireError::UnsupportedTopology;
                GraphicsSubmission &gs = out.solid[out.solidCount]; __builtin_memset(&gs,0,sizeof(gs));
                gs.vs = se->vs; gs.fs = se->fs; gs.vsCode = se->vsCode; gs.fsCode = se->fsCode;
                gs.vsDwords = se->vsDwords; gs.fsDwords = se->fsDwords; gs.vsIova = vsVa; gs.fsIova = fsVa;
                gs.vsConstants = out.constants[constSlot]; gs.fsConstants = nullptr;
                gs.width = width; gs.height = height; gs.rtIova = att.va; gs.rtArrayPitchBytes = pitch;
                gs.fenceIova = ctx.fenceIova; gs.fenceValue = out.view.fenceValue; gs.ccuScratchIova = ctx.ccuScratchIova;
                gs.rtFormat = rtFormat;
                out.ops[out.opCount++] = batchSolidOp(gs); out.solidCount++;
            } else {
                if (draw.inlineArgs[0] == 3ULL) qp = QuadPrimitive::TriangleList;
                else if (draw.inlineArgs[0] == 4ULL) qp = QuadPrimitive::TriangleStrip;
                else return WireError::UnsupportedTopology;
                if (!texturedQuadValidVertexCount(qp, vertexCount)) return WireError::UnsupportedTopology;
                if (static_cast<uint64_t>(vertexCount) * kQuadVertexStride > vboSize) return WireError::UnsupportedDimensions;
                // The wire BO table must explicitly describe the registry's sample texture.
                NmcbResourceDescriptor td{};
                bool found = false;
                for (uint32_t k = 0U; k < h.resourceCount; ++k) {
                    e = wireReadResource(bytes, bytesSize, h, k, td); if (e != WireError::Ok) return e;
                    if (td.token.kind != 2U || td.gpuAddr.va != te->texture.iova) continue;
                    if (td.gpuAddr.sizeBytes < texturedTextureRegionBytes(te->texture) || td.width != te->texture.width ||
                        td.height != te->texture.height || td.strideBytes != te->texture.pitchBytes ||
                        td.pixelFormat != static_cast<uint16_t>(te->texture.format) || (td.visibility.gpuAccessMask & 1U) == 0U) return WireError::InvalidResource;
                    e = wireMarkRole(roles, k, kRoleSample); if (e != WireError::Ok) return e;
                    found = true; break;
                }
                if (!found) return WireError::MissingResource;
                TexturedQuadSubmission &qs = out.quad[out.quadCount]; __builtin_memset(&qs,0,sizeof(qs));
                qs.vs = te->vs; qs.fs = te->fs; qs.vsCode = te->vsCode; qs.fsCode = te->fsCode;
                qs.vsDwords = te->vsDwords; qs.fsDwords = te->fsDwords; qs.vsIova = vsVa; qs.fsIova = fsVa;
                qs.vsConstants = out.constants[constSlot]; qs.fsConstants = nullptr;
                qs.width = width; qs.height = height; qs.rtIova = att.va; qs.rtArrayPitchBytes = pitch;
                qs.fenceIova = ctx.fenceIova; qs.fenceValue = out.view.fenceValue; qs.ccuScratchIova = ctx.ccuScratchIova;
                qs.texStateIova = te->texStateIova; qs.texState = te->texState; qs.texture = te->texture; qs.sampler = te->sampler;
                for (uint32_t k = 0U; k < 2U; ++k) qs.vertexInputs[k] = te->vertexInputs[k];
                qs.vertexStride = kQuadVertexStride; qs.vboIova = vboIova; qs.vboSize = vboSize; qs.vertexCount = vertexCount;
                qs.primitive = qp; qs.blend = srcOver ? QuadBlendMode::PremultipliedSrcOver : QuadBlendMode::Opaque;
                qs.rtFormat = rtFormat;
                out.ops[out.opCount++] = batchQuadOp(qs); out.quadCount++;
            }
            at++;
            NmcbCommand &end=out.decode.endCommand;
            if (at >= h.commandCount) return WireError::UnsupportedGraphicsOrder;
            e = wireReadCommand(bytes, bytesSize, h, at, end); if (e != WireError::Ok) return e;
            if (end.opcode != 2U || end.flags != 2U || end.passId != begin.passId || end.resourceStart != 0U ||
                end.resourceCount != 0U || end.payloadBytes != 0U || end.payloadOffset != 0U ||
                end.inlineArgs[0] != begin.passId || end.inlineArgs[1] != 0ULL || end.inlineArgs[2] != 0ULL ||
                end.inlineArgs[3] != 0ULL || end.inlineArgs[4] != 0ULL) return WireError::UnsupportedGraphicsOrder;
            out.view.opCount = out.opCount; i = at + 1U; continue;
        }
        return WireError::UnsupportedOpcode;
    }
    if (i != instructionCount || out.opCount == 0U || out.view.opCount != out.opCount) return WireError::UnsupportedOpcode;
    if (relocCursor != h.relocCount) return WireError::BadRelocation;
    for (uint32_t k = 0U; k < h.resourceCount; ++k) if (roles[k] == 0U) return WireError::UnusedResource;
    return WireError::Ok;
}

inline WireError lowerA690WireBatch(const uint8_t *bytes, size_t bytesSize, const A690WireRegistry &registry,
                                    const A690WireBridgeContext &ctx, A690WirePlan &out) {
    WireError e = lowerA690WireBatchInto(bytes, bytesSize, registry, ctx, out);
    if (e != WireError::Ok) wireResetPlan(out);
    return e;
}

// Atomic PM4 entry point using caller-owned plan storage.  This is the kernel
// admission form: neither the plan nor NM7's batch workspace is on the stack.
inline WireError emitA690WireBatchPm4(const uint8_t *bytes, size_t bytesSize, const A690WireRegistry &registry,
                                      const A690WireBridgeContext &ctx, uint32_t *out, size_t capacity,
                                      size_t *outDwords, uint64_t *outDigest, A690WirePlan &plan) {
    if (out == nullptr || outDwords == nullptr) return WireError::InvalidArgument;
    WireError e = lowerA690WireBatchInto(bytes, bytesSize, registry, ctx, plan);
    if (e != WireError::Ok) { wireResetPlan(plan); return e; }
    A690BatchSubmission batch = plan.submission();
    size_t n = 0U; uint64_t digest = 0ULL;
    TargetError te = emitA690BatchSubmissionInto(batch, out, capacity, &n, &digest, plan.batchWorkspace);
    if (te != TargetError::Ok) { wireResetPlan(plan); return WireError::TargetRejected; }
    *outDwords = n;
    if (outDigest != nullptr) *outDigest = digest;
    return WireError::Ok;
}

// Compatibility wrapper.  The local plan/workspace make this host-only; use
// the external-plan overload above or admitA690WireBatch for bounded stacks.
inline WireError emitA690WireBatchPm4(const uint8_t *bytes, size_t bytesSize, const A690WireRegistry &registry,
                                      const A690WireBridgeContext &ctx, uint32_t *out, size_t capacity,
                                      size_t *outDwords, uint64_t *outDigest = nullptr) {
    if (out == nullptr || outDwords == nullptr) return WireError::InvalidArgument;
    A690WirePlan plan{};
    return emitA690WireBatchPm4(bytes, bytesSize, registry, ctx, out, capacity, outDwords, outDigest, plan);
}

// The bridge emits exactly NM7's stream: verification is delegated unchanged.
inline WireError verifyA690WireBatchStream(const uint32_t *stream, size_t dwords, const A690WirePlan &plan,
                                           A690BatchVerification *outReport = nullptr) {
    if (stream == nullptr || dwords == 0U) return WireError::InvalidArgument;
    return verifyA690BatchStream(stream, dwords, plan.submission(), outReport) == TargetError::Ok
        ? WireError::Ok : WireError::TargetRejected;
}

inline const char *wireErrorName(WireError e) {
    switch (e) {
    case WireError::Ok: return "Ok";
    case WireError::InvalidArgument: return "InvalidArgument";
    case WireError::UnsupportedChip: return "UnsupportedChip";
    case WireError::InvalidRegistry: return "InvalidRegistry";
    case WireError::Truncated: return "Truncated";
    case WireError::TrailingBytes: return "TrailingBytes";
    case WireError::InvalidMagic: return "InvalidMagic";
    case WireError::UnsupportedVersion: return "UnsupportedVersion";
    case WireError::UnsupportedBackend: return "UnsupportedBackend";
    case WireError::UnsupportedFeatureBits: return "UnsupportedFeatureBits";
    case WireError::UnsupportedFlags: return "UnsupportedFlags";
    case WireError::BoundsOverflow: return "BoundsOverflow";
    case WireError::NonCanonicalLayout: return "NonCanonicalLayout";
    case WireError::ChecksumMismatch: return "ChecksumMismatch";
    case WireError::GenerationMismatch: return "GenerationMismatch";
    case WireError::InvalidReservedPadding: return "InvalidReservedPadding";
    case WireError::InvalidResource: return "InvalidResource";
    case WireError::BadResource: return "BadResource";
    case WireError::DuplicateResourceToken: return "DuplicateResourceToken";
    case WireError::ResourceConflict: return "ResourceConflict";
    case WireError::MissingResource: return "MissingResource";
    case WireError::UnusedResource: return "UnusedResource";
    case WireError::AccessDenied: return "AccessDenied";
    case WireError::BadRelocation: return "BadRelocation";
    case WireError::UnsupportedOpcode: return "UnsupportedOpcode";
    case WireError::UnsupportedPayload: return "UnsupportedPayload";
    case WireError::UnsupportedGraphicsOrder: return "UnsupportedGraphicsOrder";
    case WireError::UnsupportedPipeline: return "UnsupportedPipeline";
    case WireError::UnsupportedShaderMeta: return "UnsupportedShaderMeta";
    case WireError::UnsupportedFormat: return "UnsupportedFormat";
    case WireError::UnsupportedBlend: return "UnsupportedBlend";
    case WireError::UnsupportedTopology: return "UnsupportedTopology";
    case WireError::UnsupportedDimensions: return "UnsupportedDimensions";
    case WireError::InvalidViewport: return "InvalidViewport";
    case WireError::InvalidFence: return "InvalidFence";
    case WireError::InvalidConstantUpload: return "InvalidConstantUpload";
    case WireError::TooManyOps: return "TooManyOps";
    case WireError::TooManyCommands: return "TooManyCommands";
    case WireError::TooManyResources: return "TooManyResources";
    case WireError::TooManyRelocations: return "TooManyRelocations";
    case WireError::TargetRejected: return "TargetRejected";
    }
    return "Unknown";
}

} // namespace gaokun::a690::wire
#endif
