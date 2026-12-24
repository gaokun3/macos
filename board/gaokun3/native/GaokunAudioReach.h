// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunAudioReach.h: SC8280XP AudioReach (ADSP GPR + APM + Pull-Mode DMA Ring
// + WSA883x Amplifier Safety Guard) grounded in same-board gaokun3-linux
// (sound/soc/qcom/qdsp6/{audioreach.h,audioreach.c,q6apm.c}).
//
// Covers:
//   1. Exact wire-format GPR header (24 B) + APM command header (16 B) +
//      APM module param data (16 B) + 8-byte aligned payload builders
//   2. Graph Open 5-section TLV builder (SubGraph/Container/ModuleList/Prop/Conn)
//      and Graph Mgmt SubGraph-List commands (PREPARE/START/STOP/FLUSH/CLOSE)
//   3. ShMem Pull/Push mode config (PARAM_ID_SH_MEM_PULL_PUSH_MODE_CFG),
//      multi-level watermark events (1..32 levels, destPort=shm_iid),
//      ShMem MediaFormat (PARAM_ID_MEDIA_FORMAT), and Codec DMA 4-block setup
//   4. Lock-free host-to-ADSP PCM PullRing with seqlock position buffer,
//      watermark tracking, underrun silence-fill, and overrun guard
//   5. WSA883x dual-speaker amplifier safety policy guard (protection init,
//      uncalibrated gain caps, 3 ms DRE sequence, idle-only thermal lockout)
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::audio {

// ---------------------------------------------------------------------------
// Alignment Helper
// ---------------------------------------------------------------------------
constexpr uint32_t alignUp(uint32_t value, uint32_t align) {
    return (value + (align - 1U)) & ~(align - 1U);
}

// ---------------------------------------------------------------------------
// Exact GPR & AudioReach Opcodes (gaokun3-linux/sound/soc/qcom/qdsp6/audioreach.h)
// ---------------------------------------------------------------------------
constexpr uint8_t  kGprDomainModem = 1U;
constexpr uint8_t  kGprDomainAdsp  = 2U;
constexpr uint8_t  kGprDomainApps  = 3U;

constexpr uint32_t kApmModuleInstanceId = 0x00000001U;
constexpr uint32_t kPrmModuleInstanceId = 0x00000002U;
constexpr uint32_t kAmdbModuleInstanceId = 0x00000003U;
constexpr uint32_t kVcpmModuleInstanceId = 0x00000004U;

// Module IDs
constexpr uint32_t kModuleIdWrSharedMemEp     = 0x07001000U;
constexpr uint32_t kModuleIdRdSharedMemEp     = 0x07001001U;
constexpr uint32_t kModuleIdGain              = 0x07001002U;
constexpr uint32_t kModuleIdPcmCnv            = 0x07001003U;
constexpr uint32_t kModuleIdPcmEnc            = 0x07001004U;
constexpr uint32_t kModuleIdPcmDec            = 0x07001005U;
constexpr uint32_t kModuleIdShMemPullMode     = 0x07001006U;
constexpr uint32_t kModuleIdShMemPushMode     = 0x07001007U;
constexpr uint32_t kModuleIdCodecDmaSink      = 0x07001023U;
constexpr uint32_t kModuleIdCodecDmaSource    = 0x07001024U;

// APM Commands & Responses
constexpr uint32_t kApmCmdGraphOpen             = 0x01001000U;
constexpr uint32_t kApmCmdGraphPrepare          = 0x01001001U;
constexpr uint32_t kApmCmdGraphStart            = 0x01001002U;
constexpr uint32_t kApmCmdGraphStop             = 0x01001003U;
constexpr uint32_t kApmCmdGraphClose            = 0x01001004U;
constexpr uint32_t kApmCmdGraphFlush            = 0x01001005U;
constexpr uint32_t kApmCmdSetCfg                = 0x01001006U;
constexpr uint32_t kApmCmdGetCfg                = 0x01001007U;
constexpr uint32_t kApmCmdSharedMemMapRegions   = 0x0100100CU;
constexpr uint32_t kApmCmdSharedMemUnmapRegions = 0x0100100DU;
constexpr uint32_t kApmCmdRegisterModuleEvents  = 0x0100100EU;
constexpr uint32_t kApmCmdCloseAll              = 0x01001013U;
constexpr uint32_t kApmCmdGetSpfState           = 0x01001021U;

constexpr uint32_t kApmCmdRspGetCfg              = 0x02001000U;
constexpr uint32_t kApmCmdRspSharedMemMapRegions = 0x02001001U;
constexpr uint32_t kGprBasicRspResult            = 0x02001005U;
constexpr uint32_t kGprBasicEvtAccepted          = 0x02001006U;
constexpr uint32_t kApmCmdRspGetSpfState         = 0x02001007U;
constexpr uint32_t kApmEventModuleToClient       = 0x03001000U;

// APM Graph & Module Parameter IDs
constexpr uint32_t kApmParamIdContainerConfig          = 0x08001000U;
constexpr uint32_t kApmParamIdSubGraphConfig           = 0x08001001U;
constexpr uint32_t kApmParamIdModuleList               = 0x08001002U;
constexpr uint32_t kApmParamIdModuleProp               = 0x08001003U;
constexpr uint32_t kApmParamIdModuleConn               = 0x08001004U;
constexpr uint32_t kApmParamIdSubGraphList             = 0x08001005U;
constexpr uint32_t kApmParamIdGain                     = 0x08001006U;
constexpr uint32_t kParamIdPcmOutputFormatCfg          = 0x08001008U;
constexpr uint32_t kParamIdShMemPullPushModeCfg        = 0x0800100AU;
constexpr uint32_t kParamIdMediaFormat                 = 0x0800100CU;
constexpr uint32_t kApmSubGraphPropIdPerfMode          = 0x0800100EU;
constexpr uint32_t kApmSubGraphPropIdDirection         = 0x0800100FU;
constexpr uint32_t kApmSubGraphPropIdScenarioId        = 0x08001010U;
constexpr uint32_t kApmContainerPropIdCapabilityList   = 0x08001011U;
constexpr uint32_t kApmContainerPropIdGraphPos         = 0x08001012U;
constexpr uint32_t kApmContainerPropIdStackSize        = 0x08001013U;
constexpr uint32_t kApmContainerPropIdProcDomain       = 0x08001014U;
constexpr uint32_t kApmModulePropIdPortInfo            = 0x08001015U;
constexpr uint32_t kParamIdHwEpMfCfg                   = 0x08001017U;
constexpr uint32_t kParamIdHwEpFrameSizeFactor         = 0x08001018U;
constexpr uint32_t kEventIdShMemPullPushModeWatermark  = 0x0800101CU;
constexpr uint32_t kParamIdModuleEnable                = 0x08001026U;
constexpr uint32_t kParamIdVolCtrlMasterGain           = 0x08001035U;
constexpr uint32_t kParamIdCodecDmaIntfCfg             = 0x08001063U;
constexpr uint32_t kParamIdHwEpPowerModeCfg            = 0x08001176U;

constexpr uint32_t kApmMemoryMapShmem8_4kPool          = 3U;
constexpr uint32_t kApmMmapTokenMapTypePosBuf          = 1U << 16;

// Media Format & Hardware Interface Constants
constexpr uint32_t kDataFormatFixedPoint  = 1U;
constexpr uint32_t kMediaFmtIdPcm         = 0x09001000U;
constexpr uint16_t kPcmLsbAligned         = 1U;
constexpr uint16_t kPcmMsbAligned         = 2U;
constexpr uint16_t kPcmLittleEndian       = 1U;
constexpr uint16_t kPcmBigEndian          = 2U;
constexpr uint8_t  kPcmChannelFl          = 1U;
constexpr uint8_t  kPcmChannelFr          = 2U;
constexpr uint8_t  kPcmChannelLs          = 4U;
constexpr uint8_t  kPcmChannelRs          = 5U;

constexpr uint32_t kLpaifTypeRxTx         = 1U;
constexpr uint32_t kLpaifTypeWsa          = 2U;
constexpr uint32_t kLpaifTypeVa           = 3U;
constexpr uint32_t kLpaifTypeAxi          = 4U;
constexpr uint32_t kCodecDmaIntfRx0       = 1U;
constexpr uint32_t kCodecDmaIntfRx1       = 2U;

constexpr uint32_t kMaxWatermarkLevels    = 32U;
constexpr uint32_t kMaxSubGraphs          = 8U;
constexpr uint32_t kMaxPcmChannels        = 4U;

// ---------------------------------------------------------------------------
// Wire-Format Packet Structures (matching Linux __packed layouts)
// ---------------------------------------------------------------------------
struct __attribute__((packed)) GprHeader {
    uint32_t verHdrPkt; // [3:0] version, [7:4] hdr_size (in 32-bit words), [31:8] pkt_size (bytes)
    uint8_t  destDomain;
    uint8_t  srcDomain;
    uint16_t reserved;
    uint32_t srcPort;
    uint32_t destPort;
    uint32_t token;
    uint32_t opcode;

    static GprHeader make(uint32_t bodyBytes, uint32_t op, uint32_t tok,
                          uint32_t srcP, uint32_t dstP,
                          uint8_t dstDom = kGprDomainAdsp, uint8_t srcDom = kGprDomainApps) {
        GprHeader h{};
        const uint32_t totalBytes = uint32_t(sizeof(GprHeader)) + bodyBytes;
        const uint32_t hdrWords = uint32_t(sizeof(GprHeader)) / 4U; // 6 words = 24 bytes
        h.verHdrPkt = (0U & 0xfU) | ((hdrWords & 0xfU) << 4) | ((totalBytes & 0xffffffU) << 8);
        h.destDomain = dstDom;
        h.srcDomain = srcDom;
        h.reserved = 0U;
        h.srcPort = srcP;
        h.destPort = dstP;
        h.token = tok;
        h.opcode = op;
        return h;
    }

    uint32_t hdrSizeBytes() const { return ((verHdrPkt >> 4) & 0xfU) * 4U; }
    uint32_t pktSizeBytes() const { return (verHdrPkt >> 8) & 0xffffffU; }
};
static_assert(sizeof(GprHeader) == 24);

struct __attribute__((packed)) ApmCmdHeader {
    uint32_t payloadAddressLsw;
    uint32_t payloadAddressMsw;
    uint32_t memMapHandle;
    uint32_t payloadSize;

    static ApmCmdHeader makeInBand(uint32_t payloadBytes) {
        ApmCmdHeader h{};
        h.payloadSize = payloadBytes;
        return h;
    }
};
static_assert(sizeof(ApmCmdHeader) == 16);

struct __attribute__((packed)) ApmModuleParamData {
    uint32_t moduleInstanceId;
    uint32_t paramId;
    uint32_t paramSize;
    uint32_t errorCode;
};
static_assert(sizeof(ApmModuleParamData) == 16);

struct __attribute__((packed)) ApmPropData {
    uint32_t propId;
    uint32_t propSize;
};
static_assert(sizeof(ApmPropData) == 8);

struct __attribute__((packed)) ApmModuleObj {
    uint32_t moduleId;
    uint32_t instanceId;
};
static_assert(sizeof(ApmModuleObj) == 8);

struct __attribute__((packed)) ApmModuleConnObj {
    uint32_t srcModInstId;
    uint32_t srcModOpPortId;
    uint32_t dstModInstId;
    uint32_t dstModIpPortId;
};
static_assert(sizeof(ApmModuleConnObj) == 16);

struct __attribute__((packed)) ApmSubGraphData {
    uint32_t    subGraphId;
    uint32_t    numSubGraphProp;
    ApmPropData perfData;
    uint32_t    perfMode;
    ApmPropData dirData;
    uint32_t    direction;
    ApmPropData sidData;
    uint32_t    scenarioId;
};
static_assert(sizeof(ApmSubGraphData) == 44);

struct __attribute__((packed)) ApmContainerObj {
    uint32_t    containerId;
    uint32_t    numProp;
    ApmPropData capData;
    uint32_t    numCapabilityId;
    uint32_t    capabilityId;
    ApmPropData posData;
    uint32_t    graphPos;
    ApmPropData stackData;
    uint32_t    stackSize;
    ApmPropData domainData;
    uint32_t    procDomain;
};
static_assert(sizeof(ApmContainerObj) == 60);

struct __attribute__((packed)) ApmModPropObj {
    uint32_t    instanceId;
    uint32_t    numProps;
    ApmPropData propData;
    uint32_t    maxIpPort;
    uint32_t    maxOpPort;
};
static_assert(sizeof(ApmModPropObj) == 24);

struct __attribute__((packed)) GprBasicRsp {
    uint32_t opcode;
    uint32_t status;
};
static_assert(sizeof(GprBasicRsp) == 8);

struct __attribute__((packed)) ParamShMemPullPushModeCfg {
    uint32_t sharedCircBufAddrLsw;
    uint32_t sharedCircBufAddrMsw;
    uint32_t sharedCircBufSize;
    uint32_t circBufMemMapHandle;
    uint32_t sharedPosBufAddrLsw;
    uint32_t sharedPosBufAddrMsw;
    uint32_t posBufMemMapHandle;
};
static_assert(sizeof(ParamShMemPullPushModeCfg) == 28);

struct __attribute__((packed)) ApmModuleRegisterEvents {
    uint32_t moduleInstanceId;
    uint32_t eventId;
    uint32_t isRegister;
    uint32_t errorCode;
    uint32_t eventConfigPayloadSize;
    uint32_t reserved;
};
static_assert(sizeof(ApmModuleRegisterEvents) == 24);

struct __attribute__((packed)) MediaFormatHeader {
    uint32_t dataFormat;
    uint32_t fmtId;
    uint32_t payloadSize;
};
static_assert(sizeof(MediaFormatHeader) == 12);

struct __attribute__((packed)) PayloadMediaFmtPcm {
    uint32_t sampleRate;
    uint16_t bitWidth;
    uint16_t alignment;
    uint16_t bitsPerSample;
    uint16_t qFactor;
    uint16_t endianness;
    uint16_t numChannels;
};
static_assert(sizeof(PayloadMediaFmtPcm) == 16);

struct __attribute__((packed)) PayloadPcmOutputFormatCfg {
    uint16_t bitWidth;
    uint16_t alignment;
    uint16_t bitsPerSample;
    uint16_t qFactor;
    uint16_t endianness;
    uint16_t interleaved;
    uint16_t reserved;
    uint16_t numChannels;
};
static_assert(sizeof(PayloadPcmOutputFormatCfg) == 16);

struct __attribute__((packed)) ParamHwEpMf {
    uint32_t sampleRate;
    uint16_t bitWidth;
    uint16_t numChannels;
    uint32_t dataFormat;
};
static_assert(sizeof(ParamHwEpMf) == 12);

struct __attribute__((packed)) ParamHwEpFrameSizeFactor {
    uint32_t frameSizeFactor;
};
static_assert(sizeof(ParamHwEpFrameSizeFactor) == 4);

struct __attribute__((packed)) ParamCodecDmaIntfCfg {
    uint32_t lpaifType;
    uint32_t intfIndex;
    uint32_t activeChannelsMask;
};
static_assert(sizeof(ParamCodecDmaIntfCfg) == 12);

struct __attribute__((packed)) ParamHwEpPowerModeCfg {
    uint32_t powerMode;
};
static_assert(sizeof(ParamHwEpPowerModeCfg) == 4);

struct __attribute__((packed)) ParamModuleEnable {
    uint32_t enable;
};
static_assert(sizeof(ParamModuleEnable) == 4);

struct __attribute__((packed)) ParamVolCtrlMasterGain {
    uint16_t masterGain;
    uint16_t reserved;
};
static_assert(sizeof(ParamVolCtrlMasterGain) == 4);

// Shared position buffer updated by ADSP (same-board Linux #35).
// frameCounter must be read before and after index/timestamp to detect torn reads.
struct alignas(16) SharedPositionBuffer {
    volatile uint32_t frameCounter;
    volatile uint32_t indexBytes;
    volatile uint32_t timestampUsLsw;
    volatile uint32_t timestampUsMsw;
};
static_assert(sizeof(SharedPositionBuffer) == 16);

struct PositionSnapshot {
    uint32_t frameCounter = 0;
    uint32_t indexBytes = 0;
    uint64_t timestampUs = 0;
    bool     consistent = false;
};

// Lock-free seqlock reader matching Linux audioreach.h contract.
inline PositionSnapshot readDspPosition(const SharedPositionBuffer &pos, unsigned maxRetries = 8U) {
    PositionSnapshot snap{};
    for (unsigned i = 0; i < maxRetries; ++i) {
        const uint32_t fc1 = __atomic_load_n(&pos.frameCounter, __ATOMIC_ACQUIRE);
        const uint32_t idx = __atomic_load_n(&pos.indexBytes, __ATOMIC_RELAXED);
        const uint32_t lo  = __atomic_load_n(&pos.timestampUsLsw, __ATOMIC_RELAXED);
        const uint32_t hi  = __atomic_load_n(&pos.timestampUsMsw, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t fc2 = __atomic_load_n(&pos.frameCounter, __ATOMIC_RELAXED);
        if (fc1 == fc2) {
            snap.frameCounter = fc1;
            snap.indexBytes = idx;
            snap.timestampUs = (uint64_t(hi) << 32) | uint64_t(lo);
            snap.consistent = true;
            return snap;
        }
    }
    return snap;
}

// ---------------------------------------------------------------------------
// Graph Open 5-Section TLV Builder (matching audioreach_alloc_graph_pkt)
// ---------------------------------------------------------------------------
struct SubGraphDesc {
    uint32_t subGraphId = 0;
    uint32_t perfMode = 0;
    uint32_t direction = 0;
    uint32_t scenarioId = 1U; // APM_SUB_GRAPH_SID_AUDIO_PLAYBACK
};

struct ContainerDesc {
    uint32_t subGraphId = 0;
    uint32_t containerId = 0;
    uint32_t capabilityId = 1U; // APM_CONTAINER_CAP_ID_PP
    uint32_t graphPos = 0;
    uint32_t stackSize = 2048U;
    uint32_t procDomain = kGprDomainAdsp;
};

struct ModuleDesc {
    uint32_t subGraphId = 0;
    uint32_t containerId = 0;
    uint32_t moduleId = 0;
    uint32_t instanceId = 0;
    uint32_t maxIpPort = 1U;
    uint32_t maxOpPort = 1U;
};

// Serializes the 5-section APM_CMD_GRAPH_OPEN payload (after ApmCmdHeader)
// with exact 8-byte section alignment matching Linux audioreach_alloc_graph_pkt.
// Returns total payload bytes written, or 0 on invalid input / buffer too small.
inline uint32_t buildGraphOpenPayload(uint8_t *outBuf, uint32_t outCap,
                                      const SubGraphDesc *sgs, uint32_t numSgs,
                                      const ContainerDesc *conts, uint32_t numConts,
                                      const ModuleDesc *mods, uint32_t numMods,
                                      const ApmModuleConnObj *conns, uint32_t numConns) {
    if (!outBuf || !sgs || numSgs == 0U || !conts || numConts == 0U || !mods || numMods == 0U) {
        return 0U;
    }
    if (numConns > 0U && !conns) return 0U;

    const uint32_t sgSz   = alignUp(uint32_t(sizeof(ApmModuleParamData)) + 4U + numSgs * uint32_t(sizeof(ApmSubGraphData)), 8U);
    const uint32_t contSz = alignUp(uint32_t(sizeof(ApmModuleParamData)) + 4U + numConts * uint32_t(sizeof(ApmContainerObj)), 8U);

    uint32_t mlRaw = uint32_t(sizeof(ApmModuleParamData)) + 4U;
    for (uint32_t c = 0; c < numConts; ++c) {
        uint32_t cMods = 0U;
        for (uint32_t m = 0; m < numMods; ++m) {
            if (mods[m].containerId == conts[c].containerId && mods[m].subGraphId == conts[c].subGraphId) {
                ++cMods;
            }
        }
        mlRaw += 12U + cMods * uint32_t(sizeof(ApmModuleObj));
    }
    const uint32_t mlSz = alignUp(mlRaw, 8U);
    const uint32_t mpSz = alignUp(uint32_t(sizeof(ApmModuleParamData)) + 4U + numMods * uint32_t(sizeof(ApmModPropObj)), 8U);
    const uint32_t mcSz = alignUp(uint32_t(sizeof(ApmModuleParamData)) + 4U + numConns * uint32_t(sizeof(ApmModuleConnObj)), 8U);

    const uint32_t totalSz = sgSz + contSz + mlSz + mpSz + mcSz;
    if (totalSz > outCap) return 0U;
    memset(outBuf, 0, totalSz);

    auto writeParamHdr = [](uint8_t *p, uint32_t paramId, uint32_t sectionSz) {
        ApmModuleParamData pd{};
        pd.moduleInstanceId = kApmModuleInstanceId;
        pd.paramId = paramId;
        pd.paramSize = sectionSz - uint32_t(sizeof(ApmModuleParamData));
        pd.errorCode = 0U;
        memcpy(p, &pd, sizeof(pd));
    };

    uint8_t *p = outBuf;

    // 1. SubGraph Config
    writeParamHdr(p, kApmParamIdSubGraphConfig, sgSz);
    memcpy(p + sizeof(ApmModuleParamData), &numSgs, 4U);
    for (uint32_t i = 0; i < numSgs; ++i) {
        ApmSubGraphData d{};
        d.subGraphId = sgs[i].subGraphId;
        d.numSubGraphProp = 3U;
        d.perfData = {kApmSubGraphPropIdPerfMode, 4U};
        d.perfMode = sgs[i].perfMode;
        d.dirData = {kApmSubGraphPropIdDirection, 4U};
        d.direction = sgs[i].direction;
        d.sidData = {kApmSubGraphPropIdScenarioId, 4U};
        d.scenarioId = sgs[i].scenarioId;
        memcpy(p + sizeof(ApmModuleParamData) + 4U + i * sizeof(ApmSubGraphData), &d, sizeof(d));
    }
    p += sgSz;

    // 2. Container Config
    writeParamHdr(p, kApmParamIdContainerConfig, contSz);
    memcpy(p + sizeof(ApmModuleParamData), &numConts, 4U);
    for (uint32_t i = 0; i < numConts; ++i) {
        ApmContainerObj obj{};
        obj.containerId = conts[i].containerId;
        obj.numProp = 4U;
        obj.capData = {kApmContainerPropIdCapabilityList, 8U};
        obj.numCapabilityId = 1U;
        obj.capabilityId = conts[i].capabilityId;
        obj.posData = {kApmContainerPropIdGraphPos, 4U};
        obj.graphPos = conts[i].graphPos;
        obj.stackData = {kApmContainerPropIdStackSize, 4U};
        obj.stackSize = conts[i].stackSize;
        obj.domainData = {kApmContainerPropIdProcDomain, 4U};
        obj.procDomain = conts[i].procDomain;
        memcpy(p + sizeof(ApmModuleParamData) + 4U + i * sizeof(ApmContainerObj), &obj, sizeof(obj));
    }
    p += contSz;

    // 3. Module List
    writeParamHdr(p, kApmParamIdModuleList, mlSz);
    memcpy(p + sizeof(ApmModuleParamData), &numConts, 4U);
    uint8_t *mlCursor = p + sizeof(ApmModuleParamData) + 4U;
    for (uint32_t c = 0; c < numConts; ++c) {
        uint32_t cMods = 0U;
        for (uint32_t m = 0; m < numMods; ++m) {
            if (mods[m].containerId == conts[c].containerId && mods[m].subGraphId == conts[c].subGraphId) {
                ++cMods;
            }
        }
        const uint32_t listHdr[3] = {conts[c].subGraphId, conts[c].containerId, cMods};
        memcpy(mlCursor, listHdr, sizeof(listHdr));
        mlCursor += sizeof(listHdr);
        for (uint32_t m = 0; m < numMods; ++m) {
            if (mods[m].containerId == conts[c].containerId && mods[m].subGraphId == conts[c].subGraphId) {
                const ApmModuleObj mo{mods[m].moduleId, mods[m].instanceId};
                memcpy(mlCursor, &mo, sizeof(mo));
                mlCursor += sizeof(mo);
            }
        }
    }
    p += mlSz;

    // 4. Module Properties
    writeParamHdr(p, kApmParamIdModuleProp, mpSz);
    memcpy(p + sizeof(ApmModuleParamData), &numMods, 4U);
    for (uint32_t i = 0; i < numMods; ++i) {
        ApmModPropObj prop{};
        prop.instanceId = mods[i].instanceId;
        prop.numProps = 1U;
        prop.propData = {kApmModulePropIdPortInfo, 8U};
        prop.maxIpPort = mods[i].maxIpPort;
        prop.maxOpPort = mods[i].maxOpPort;
        memcpy(p + sizeof(ApmModuleParamData) + 4U + i * sizeof(ApmModPropObj), &prop, sizeof(prop));
    }
    p += mpSz;

    // 5. Module Connections
    writeParamHdr(p, kApmParamIdModuleConn, mcSz);
    memcpy(p + sizeof(ApmModuleParamData), &numConns, 4U);
    if (numConns > 0U) {
        memcpy(p + sizeof(ApmModuleParamData) + 4U, conns, numConns * sizeof(ApmModuleConnObj));
    }

    return totalSz;
}

// ---------------------------------------------------------------------------
// PCM Pull-Ring Engine (Host IOAudio2 Producer <-> ADSP Pull Consumer)
// ---------------------------------------------------------------------------
struct PcmFormat {
    uint32_t sampleRateHz = 48000U;
    uint16_t channels = 2U;
    uint16_t bitsPerSample = 16U;

    uint32_t frameBytes() const {
        const uint16_t containerBits = (bitsPerSample == 24U) ? 32U : bitsPerSample;
        return uint32_t(channels) * uint32_t(containerBits / 8U);
    }
};

struct PullRingStats {
    uint64_t totalWrittenFrames = 0;
    uint64_t totalConsumedFrames = 0;
    uint32_t underruns = 0;
    uint32_t overruns = 0;
    uint32_t lowWatermarkHits = 0;
    uint32_t silenceFilledFrames = 0;
};

class PullRing {
public:
    bool init(uint8_t *circBuf, uint32_t circBytes, SharedPositionBuffer *posBuf,
              PcmFormat fmt, uint32_t periodFrames, uint32_t lowWatermarkFrames) {
        if (!circBuf || !posBuf || fmt.frameBytes() == 0U || periodFrames == 0U) return false;
        const uint32_t frameSz = fmt.frameBytes();
        if (circBytes < periodFrames * frameSz * 2U || (circBytes % frameSz) != 0U) return false;

        buf_ = circBuf;
        bufBytes_ = circBytes;
        bufFrames_ = circBytes / frameSz;
        frameBytes_ = frameSz;
        periodFrames_ = periodFrames;
        lowWatermarkFrames_ = lowWatermarkFrames < bufFrames_ ? lowWatermarkFrames : periodFrames;
        pos_ = posBuf;
        fmt_ = fmt;

        reset();
        return true;
    }

    void reset() {
        if (buf_) memset(buf_, 0, bufBytes_);
        if (pos_) {
            __atomic_store_n(&pos_->frameCounter, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&pos_->indexBytes, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&pos_->timestampUsLsw, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&pos_->timestampUsMsw, 0U, __ATOMIC_RELEASE);
        }
        writePosFrames_ = 0U;
        lastDspByteIdx_ = 0U;
        stats_ = {};
    }

    // Reconcile host state with ADSP hardware position buffer.
    // Detects underrun (DSP overtook host write pointer) and updates wrap-safe totalConsumedFrames.
    bool syncFromDsp(PositionSnapshot *outSnap = nullptr) {
        if (!pos_ || !buf_) return false;
        const PositionSnapshot snap = readDspPosition(*pos_);
        if (!snap.consistent || snap.indexBytes >= bufBytes_ || (snap.indexBytes % frameBytes_) != 0U) {
            return false;
        }
        if (outSnap) *outSnap = snap;

        const uint32_t deltaBytes = (snap.indexBytes >= lastDspByteIdx_)
                                        ? (snap.indexBytes - lastDspByteIdx_)
                                        : (bufBytes_ - lastDspByteIdx_ + snap.indexBytes);
        lastDspByteIdx_ = snap.indexBytes;
        const uint32_t deltaFrames = deltaBytes / frameBytes_;
        stats_.totalConsumedFrames += deltaFrames;

        if (stats_.totalConsumedFrames > stats_.totalWrittenFrames) {
            // Underrun: DSP consumed past valid audio. Zero-fill ahead & snap write cursor safely.
            ++stats_.underruns;
            const uint32_t deficit = uint32_t(stats_.totalConsumedFrames - stats_.totalWrittenFrames);
            stats_.silenceFilledFrames += deficit;
            writeSilenceFrames(deficit + periodFrames_);
        }
        if (bufferedFrames() <= lowWatermarkFrames_) {
            ++stats_.lowWatermarkHits;
        }
        return true;
    }

    uint32_t bufferedFrames() const {
        if (stats_.totalWrittenFrames <= stats_.totalConsumedFrames) return 0U;
        const uint64_t diff = stats_.totalWrittenFrames - stats_.totalConsumedFrames;
        return diff > bufFrames_ ? bufFrames_ : uint32_t(diff);
    }

    uint32_t freeFrames() const {
        const uint32_t used = bufferedFrames();
        return used >= bufFrames_ ? 0U : (bufFrames_ - used);
    }

    // Host IOAudio2 producer writes interleaved PCM frames into circular DMA buffer.
    uint32_t writeFrames(const uint8_t *srcPcm, uint32_t frames) {
        if (!buf_ || !srcPcm || frames == 0U) return 0U;
        const uint32_t avail = freeFrames();
        if (frames > avail) {
            ++stats_.overruns;
            frames = avail;
        }
        if (frames == 0U) return 0U;

        const uint32_t firstChunk = (writePosFrames_ + frames <= bufFrames_)
                                        ? frames
                                        : (bufFrames_ - writePosFrames_);
        memcpy(buf_ + writePosFrames_ * frameBytes_, srcPcm, firstChunk * frameBytes_);
        const uint32_t secondChunk = frames - firstChunk;
        if (secondChunk > 0U) {
            memcpy(buf_, srcPcm + firstChunk * frameBytes_, secondChunk * frameBytes_);
        }
        writePosFrames_ = (writePosFrames_ + frames) % bufFrames_;
        stats_.totalWrittenFrames += frames;
        return frames;
    }

    void writeSilenceFrames(uint32_t frames) {
        if (!buf_ || frames == 0U) return;
        const uint32_t capped = frames > bufFrames_ ? bufFrames_ : frames;
        const uint32_t firstChunk = (writePosFrames_ + capped <= bufFrames_)
                                        ? capped
                                        : (bufFrames_ - writePosFrames_);
        memset(buf_ + writePosFrames_ * frameBytes_, 0, firstChunk * frameBytes_);
        const uint32_t secondChunk = capped - firstChunk;
        if (secondChunk > 0U) {
            memset(buf_, 0, secondChunk * frameBytes_);
        }
        writePosFrames_ = (writePosFrames_ + capped) % bufFrames_;
        stats_.totalWrittenFrames += capped;
    }

    const PullRingStats &stats() const { return stats_; }
    uint32_t capacityFrames() const { return bufFrames_; }
    uint32_t writePosBytes() const { return writePosFrames_ * frameBytes_; }

private:
    uint8_t *buf_ = nullptr;
    uint32_t bufBytes_ = 0;
    uint32_t bufFrames_ = 0;
    uint32_t frameBytes_ = 0;
    uint32_t periodFrames_ = 0;
    uint32_t lowWatermarkFrames_ = 0;
    SharedPositionBuffer *pos_ = nullptr;
    PcmFormat fmt_{};
    uint32_t writePosFrames_ = 0;
    uint32_t lastDspByteIdx_ = 0;
    PullRingStats stats_{};
};

// ---------------------------------------------------------------------------
// WSA883x Dual-Speaker Amplifier Safety Policy Guard
// (Enforces all 6 hardware safety redlines from board/gaokun3/research/AUDIO_REACH_AUDIT.md)
// ---------------------------------------------------------------------------
struct Wsa883xRegWrite {
    uint16_t reg;
    uint8_t  val;
};

// Mandatory protection registers to program BEFORE GLOBAL_PA_ENABLE.
constexpr Wsa883xRegWrite kWsa883xProtectionInitSeq[] = {
    {0x3416U, 0x00U}, // PA_FSM_BYP = 0x00 (never bypass protection FSM)
    {0x3044U, 0xC4U}, // CURRENT_LIMIT = 0xC4
    {0x303DU, 0xE2U}, // SPKR_OCP_CTL = 0xE2
    {0x347CU, 0x01U}, // VAGC_CTL = 0x01
    {0x3478U, 0x1AU}, // TAGC_CTL step 1 = 0x1A
    {0x3478U, 0x1BU}, // TAGC_CTL step 2 = 0x1B
    {0x344BU, 0x01U}, // PDM_WD_CTL = BIT(0)
};

enum class WsaGainTier : uint8_t {
    BringupSafe = 0,       // First-bringup: Digital <= 81 (-3 dB), PA <= 17 (0 dB)
    UncalibratedRedline,   // Hard redline without VI-sense: Digital <= 84 (0 dB), PA <= 23 (+9 dB)
};

enum class WsaPaState : uint8_t {
    Shutdown = 0,          // TLMM 178/179 LOW (safe default)
    IdleProtected,         // Protection regs loaded, PA off
    DreArmedPreEnable,     // DRE_GAIN_EN = 1 before GLOBAL_PA_EN
    PaEnablingDreWait,     // GLOBAL_PA_EN = 1, waiting 3000..3100 us
    Active,                // DRE_GAIN_EN = 0, PA safely unmuted
    FaultLocked,           // Thermal/fault lockout; PA forced off
};

class Wsa883xSafetyGuard {
public:
    static constexpr uint8_t  kBringupMaxDigitalGain      = 81U; // -3 dB
    static constexpr uint8_t  kBringupMaxPaGain           = 17U; //  0 dB
    static constexpr uint8_t  kUncalibratedMaxDigitalGain = 84U; //  0 dB
    static constexpr uint8_t  kUncalibratedMaxPaGain      = 23U; // +9 dB
    static constexpr uint32_t kDreUnmuteMinDelayUs        = 3000U;
    static constexpr int16_t  kMinValidTempC              = -10;
    static constexpr int16_t  kMaxValidTempC              = 150;
    static constexpr int16_t  kThermalLockoutC            = 95;

    bool markProtectionInitApplied(bool ckwdConfigured) {
        if (!ckwdConfigured || state_ == WsaPaState::FaultLocked) return false;
        protectionApplied_ = true;
        if (state_ == WsaPaState::Shutdown) state_ = WsaPaState::IdleProtected;
        return true;
    }

    void markPullRingPrepared(bool zeroFilled, bool cacheCleaned) {
        ringZeroFilled_ = zeroFilled;
        ringCacheCleaned_ = cacheCleaned;
    }

    // Idle-only temperature read (-10..150 C). Must NOT be called while PA is active.
    bool recordIdleTemperatureC(int16_t tempC) {
        if (paEnabled_) return false;
        if (tempC < kMinValidTempC || tempC > kMaxValidTempC) {
            emergencyShutdown();
            state_ = WsaPaState::FaultLocked;
            return false;
        }
        lastTempC_ = tempC;
        if (tempC >= kThermalLockoutC) {
            emergencyShutdown();
            state_ = WsaPaState::FaultLocked;
            return false;
        }
        return true;
    }

    // Validates and clamps gains against active safety tier. Returns false if requested
    // gain exceeds the hard uncalibrated redline (never silently allow over-redline).
    bool validateGain(WsaGainTier tier, uint8_t reqDigital, uint8_t reqPa,
                      uint8_t &outDigital, uint8_t &outPa) const {
        if (reqDigital > kUncalibratedMaxDigitalGain || reqPa > kUncalibratedMaxPaGain) {
            return false;
        }
        const uint8_t capDig = (tier == WsaGainTier::BringupSafe)
                                   ? kBringupMaxDigitalGain
                                   : kUncalibratedMaxDigitalGain;
        const uint8_t capPa  = (tier == WsaGainTier::BringupSafe)
                                   ? kBringupMaxPaGain
                                   : kUncalibratedMaxPaGain;
        outDigital = reqDigital > capDig ? capDig : reqDigital;
        outPa = reqPa > capPa ? capPa : reqPa;
        return true;
    }

    bool canArmUnmute() const {
        return state_ == WsaPaState::IdleProtected &&
               protectionApplied_ &&
               ringZeroFilled_ &&
               ringCacheCleaned_ &&
               !paEnabled_;
    }

    // Step 1: DRE_GAIN_EN = 1
    bool beginDreUnmute() {
        if (!canArmUnmute()) return false;
        dreGainEn_ = true;
        state_ = WsaPaState::DreArmedPreEnable;
        return true;
    }

    // Step 2: GLOBAL_PA_EN = 1 (with TLMM 178/179 released)
    bool enableGlobalPa(uint64_t nowUs) {
        if (state_ != WsaPaState::DreArmedPreEnable || !dreGainEn_) return false;
        pdnGpioHigh_ = true;
        paEnabled_ = true;
        paEnableTimestampUs_ = nowUs;
        state_ = WsaPaState::PaEnablingDreWait;
        return true;
    }

    // Step 3: Wait >= 3000 us, then DRE_GAIN_EN = 0
    bool finishDreUnmute(uint64_t nowUs) {
        if (state_ != WsaPaState::PaEnablingDreWait || !paEnabled_) return false;
        if (nowUs < paEnableTimestampUs_ || (nowUs - paEnableTimestampUs_) < kDreUnmuteMinDelayUs) {
            return false;
        }
        dreGainEn_ = false;
        state_ = WsaPaState::Active;
        return true;
    }

    // Reverse mute sequence: DRE_GAIN_EN = 0 -> GLOBAL_PA_EN = 0
    void muteAndDisablePa() {
        dreGainEn_ = false;
        paEnabled_ = false;
        if (state_ != WsaPaState::FaultLocked) {
            state_ = protectionApplied_ ? WsaPaState::IdleProtected : WsaPaState::Shutdown;
        }
    }

    // Immediate fault/sleep shutdown: pulls TLMM 178/179 LOW
    void emergencyShutdown() {
        dreGainEn_ = false;
        paEnabled_ = false;
        pdnGpioHigh_ = false;
        protectionApplied_ = false;
        ringZeroFilled_ = false;
        ringCacheCleaned_ = false;
        if (state_ != WsaPaState::FaultLocked) state_ = WsaPaState::Shutdown;
    }

    WsaPaState state() const { return state_; }
    bool isPaEnabled() const { return paEnabled_; }
    bool isPdnReleased() const { return pdnGpioHigh_; }
    bool isDreEnabled() const { return dreGainEn_; }
    int16_t lastTempC() const { return lastTempC_; }

private:
    WsaPaState state_ = WsaPaState::Shutdown;
    bool protectionApplied_ = false;
    bool ringZeroFilled_ = false;
    bool ringCacheCleaned_ = false;
    bool pdnGpioHigh_ = false;
    bool paEnabled_ = false;
    bool dreGainEn_ = false;
    uint64_t paEnableTimestampUs_ = 0;
    int16_t lastTempC_ = 25;
};

// ---------------------------------------------------------------------------
// APM Graph Lifecycle State Machine (wire-exact against gaokun3-linux q6apm.c)
// ---------------------------------------------------------------------------
enum class GraphState : uint8_t {
    Idle = 0,
    SpfReady,
    GraphOpen,
    MemMapped,
    Prepared,
    Running,
    Stopped,
    Faulted,
};

template <typename GprTransport>
class ApmSession {
public:
    explicit ApmSession(GprTransport &tx) : tx_(tx) {}

    // Fix #1: APM_CMD_GET_SPF_STATE carries 16 B ApmCmdHeader (40 B total packet).
    bool querySpfReady(uint32_t srcPort) {
        if (state_ != GraphState::Idle) return false;
        const ApmCmdHeader cmdHdr = ApmCmdHeader::makeInBand(0U);
        const auto hdr = GprHeader::make(uint32_t(sizeof(ApmCmdHeader)), kApmCmdGetSpfState,
                                         nextToken_++, srcPort, kApmModuleInstanceId);
        uint32_t rspStatus = 1U;
        if (!tx_.sendSync(hdr, &cmdHdr, uint32_t(sizeof(cmdHdr)), kApmCmdRspGetSpfState, rspStatus) ||
            rspStatus != 0U) {
            return false;
        }
        srcPort_ = srcPort;
        state_ = GraphState::SpfReady;
        return true;
    }

    // Fix #2: APM_CMD_GRAPH_OPEN prepends 16 B ApmCmdHeader (payloadSize = blobBytes)
    // and records active sub-graph IDs for subsequent PREPARE/START/STOP/FLUSH/CLOSE.
    bool openGraph(uint32_t graphId, const uint8_t *graphPayload, uint32_t payloadBytes,
                   const uint32_t *subGraphIds = nullptr, uint32_t numSubGraphs = 0U) {
        if (state_ != GraphState::SpfReady || !graphPayload || payloadBytes == 0U) return false;
        if (payloadBytes > kMaxCmdPayloadBytes) return false;

        if (subGraphIds && numSubGraphs > 0U) {
            if (numSubGraphs > kMaxSubGraphs) return false;
            numSubGraphs_ = numSubGraphs;
            for (uint32_t i = 0; i < numSubGraphs; ++i) subGraphIds_[i] = subGraphIds[i];
        } else {
            numSubGraphs_ = 1U;
            subGraphIds_[0] = graphId;
        }

        uint8_t buf[sizeof(ApmCmdHeader) + kMaxCmdPayloadBytes]{};
        const ApmCmdHeader cmdHdr = ApmCmdHeader::makeInBand(payloadBytes);
        memcpy(buf, &cmdHdr, sizeof(cmdHdr));
        memcpy(buf + sizeof(cmdHdr), graphPayload, payloadBytes);

        const uint32_t bodyBytes = uint32_t(sizeof(cmdHdr)) + payloadBytes;
        const auto hdr = GprHeader::make(bodyBytes, kApmCmdGraphOpen, nextToken_++,
                                         srcPort_, kApmModuleInstanceId);
        uint32_t rspStatus = 1U;
        if (!tx_.sendSync(hdr, buf, bodyBytes, kGprBasicRspResult, rspStatus) || rspStatus != 0U) {
            numSubGraphs_ = 0U;
            return false;
        }
        graphId_ = graphId;
        state_ = GraphState::GraphOpen;
        return true;
    }

    bool mapPullBuffers(uint64_t circDma, uint32_t circBytes,
                        uint64_t posDma, uint32_t posBytes,
                        uint32_t &outCircHandle, uint32_t &outPosHandle) {
        if (state_ != GraphState::GraphOpen || !circDma || !posDma ||
            (circDma & 0xfffULL) || (posDma & 0xfffULL)) {
            return false;
        }
        if (!tx_.mapSharedMem(srcPort_, graphId_, circDma, circBytes, false, outCircHandle)) {
            return false;
        }
        if (!tx_.mapSharedMem(srcPort_, graphId_ | kApmMmapTokenMapTypePosBuf,
                              posDma, posBytes, true, outPosHandle)) {
            (void)tx_.unmapSharedMem(srcPort_, outCircHandle);
            return false;
        }
        circHandle_ = outCircHandle;
        posHandle_ = outPosHandle;
        state_ = GraphState::MemMapped;
        return true;
    }

    // Matches audioreach_shmem_set_media_format(): destPort = shMemEpInstanceId,
    // ApmCmdHeader + ApmModuleParamData(PARAM_ID_MEDIA_FORMAT) + MediaFormatHeader +
    // PayloadMediaFmtPcm + channelMapping[] (8-byte aligned).
    bool setShMemMediaFormat(uint32_t shMemEpInstanceId, PcmFormat fmt,
                             const uint8_t *channelMap = nullptr) {
        if (state_ < GraphState::GraphOpen || fmt.channels == 0U || fmt.channels > kMaxPcmChannels ||
            fmt.sampleRateHz == 0U || fmt.bitsPerSample == 0U) {
            return false;
        }
        const uint32_t fmtSz = alignUp(uint32_t(sizeof(MediaFormatHeader)) +
                                           uint32_t(sizeof(PayloadMediaFmtPcm)) + fmt.channels,
                                       8U);
        const uint32_t payloadSz = uint32_t(sizeof(ApmModuleParamData)) + fmtSz;
        const uint32_t bodyBytes = uint32_t(sizeof(ApmCmdHeader)) + payloadSz;

        uint8_t buf[sizeof(ApmCmdHeader) + sizeof(ApmModuleParamData) + 40U]{};
        const ApmCmdHeader cmdHdr = ApmCmdHeader::makeInBand(payloadSz);
        ApmModuleParamData pd{};
        pd.moduleInstanceId = shMemEpInstanceId;
        pd.paramId = kParamIdMediaFormat;
        pd.paramSize = fmtSz;
        pd.errorCode = 0U;

        MediaFormatHeader mfHdr{};
        mfHdr.dataFormat = kDataFormatFixedPoint;
        mfHdr.fmtId = kMediaFmtIdPcm;
        mfHdr.payloadSize = uint32_t(sizeof(PayloadMediaFmtPcm)) + fmt.channels;

        PayloadMediaFmtPcm pcm{};
        pcm.sampleRate = fmt.sampleRateHz;
        pcm.bitWidth = fmt.bitsPerSample;
        pcm.alignment = kPcmLsbAligned;
        pcm.bitsPerSample = (fmt.bitsPerSample == 24U) ? 32U : fmt.bitsPerSample;
        pcm.qFactor = uint16_t(fmt.bitsPerSample - 1U);
        pcm.endianness = kPcmLittleEndian;
        pcm.numChannels = fmt.channels;

        uint8_t *p = buf;
        memcpy(p, &cmdHdr, sizeof(cmdHdr)); p += sizeof(cmdHdr);
        memcpy(p, &pd, sizeof(pd)); p += sizeof(pd);
        memcpy(p, &mfHdr, sizeof(mfHdr)); p += sizeof(mfHdr);
        memcpy(p, &pcm, sizeof(pcm)); p += sizeof(pcm);

        if (channelMap) {
            memcpy(p, channelMap, fmt.channels);
        } else {
            static constexpr uint8_t kDefaultMap[4] = {
                kPcmChannelFl, kPcmChannelFr, kPcmChannelLs, kPcmChannelRs
            };
            memcpy(p, kDefaultMap, fmt.channels);
        }

        const auto hdr = GprHeader::make(bodyBytes, kApmCmdSetCfg, nextToken_++,
                                         srcPort_, shMemEpInstanceId);
        uint32_t st = 1U;
        return tx_.sendSync(hdr, buf, bodyBytes, kGprBasicRspResult, st) && st == 0U;
    }

    // Matches audioreach_codec_dma_set_media_format(): single APM_CMD_SET_CFG to APM (0x1)
    // packing 4 8-byte-aligned blocks: HW_EP_MF_CFG (32 B) + FRAME_SIZE_FACTOR (24 B) +
    // CODEC_DMA_INTF_CFG (32 B) + HW_EP_POWER_MODE_CFG (24 B) = 112 B payload.
    bool setCodecDmaMediaFormat(uint32_t codecDmaInstanceId, PcmFormat fmt,
                                uint32_t lpaifType, uint32_t intfIndex,
                                uint32_t activeChannelsMask,
                                uint32_t dataFormat = kDataFormatFixedPoint,
                                uint32_t powerMode = 0U) {
        if (state_ < GraphState::GraphOpen || fmt.channels == 0U || fmt.channels > kMaxPcmChannels ||
            activeChannelsMask == 0U) {
            return false;
        }
        constexpr uint32_t kEpSz = alignUp(uint32_t(sizeof(ApmModuleParamData) + sizeof(ParamHwEpMf)), 8U); // 32
        constexpr uint32_t kFsSz = alignUp(uint32_t(sizeof(ApmModuleParamData) + sizeof(ParamHwEpFrameSizeFactor)), 8U); // 24
        constexpr uint32_t kIcSz = alignUp(uint32_t(sizeof(ApmModuleParamData) + sizeof(ParamCodecDmaIntfCfg)), 8U); // 32
        constexpr uint32_t kPmSz = alignUp(uint32_t(sizeof(ApmModuleParamData) + sizeof(ParamHwEpPowerModeCfg)), 8U); // 24
        constexpr uint32_t kPayloadSz = kEpSz + kFsSz + kIcSz + kPmSz; // 112
        constexpr uint32_t kBodyBytes = uint32_t(sizeof(ApmCmdHeader)) + kPayloadSz; // 128

        uint8_t buf[kBodyBytes]{};
        const ApmCmdHeader cmdHdr = ApmCmdHeader::makeInBand(kPayloadSz);
        uint8_t *p = buf;
        memcpy(p, &cmdHdr, sizeof(cmdHdr)); p += sizeof(cmdHdr);

        // Block 1: PARAM_ID_HW_EP_MF_CFG
        const ApmModuleParamData epPd{codecDmaInstanceId, kParamIdHwEpMfCfg, kEpSz - 16U, 0U};
        const ParamHwEpMf mf{fmt.sampleRateHz, fmt.bitsPerSample, fmt.channels, dataFormat};
        memcpy(p, &epPd, sizeof(epPd));
        memcpy(p + sizeof(epPd), &mf, sizeof(mf));
        p += kEpSz;

        // Block 2: PARAM_ID_HW_EP_FRAME_SIZE_FACTOR
        const ApmModuleParamData fsPd{codecDmaInstanceId, kParamIdHwEpFrameSizeFactor, kFsSz - 16U, 0U};
        const ParamHwEpFrameSizeFactor fs{1U};
        memcpy(p, &fsPd, sizeof(fsPd));
        memcpy(p + sizeof(fsPd), &fs, sizeof(fs));
        p += kFsSz;

        // Block 3: PARAM_ID_CODEC_DMA_INTF_CFG
        const ApmModuleParamData icPd{codecDmaInstanceId, kParamIdCodecDmaIntfCfg, kIcSz - 16U, 0U};
        const ParamCodecDmaIntfCfg ic{lpaifType, intfIndex, activeChannelsMask};
        memcpy(p, &icPd, sizeof(icPd));
        memcpy(p + sizeof(icPd), &ic, sizeof(ic));
        p += kIcSz;

        // Block 4: PARAM_ID_HW_EP_POWER_MODE_CFG
        const ApmModuleParamData pmPd{codecDmaInstanceId, kParamIdHwEpPowerModeCfg, kPmSz - 16U, 0U};
        const ParamHwEpPowerModeCfg pm{powerMode};
        memcpy(p, &pmPd, sizeof(pmPd));
        memcpy(p + sizeof(pmPd), &pm, sizeof(pm));

        const auto hdr = GprHeader::make(kBodyBytes, kApmCmdSetCfg, nextToken_++,
                                         srcPort_, kApmModuleInstanceId);
        uint32_t st = 1U;
        return tx_.sendSync(hdr, buf, kBodyBytes, kGprBasicRspResult, st) && st == 0U;
    }

    // Matches audioreach_send_u32_param(): destPort = APM (0x1), payload = 16 B param_data + 4 B u32.
    bool sendU32Param(uint32_t moduleInstanceId, uint32_t paramId, uint32_t paramVal) {
        if (state_ < GraphState::GraphOpen) return false;
        struct __attribute__((packed)) U32SetCfgBody {
            ApmCmdHeader       cmdHdr;
            ApmModuleParamData paramData;
            uint32_t           value;
        } body{};
        body.cmdHdr = ApmCmdHeader::makeInBand(uint32_t(sizeof(ApmModuleParamData) + sizeof(uint32_t)));
        body.paramData = {moduleInstanceId, paramId, uint32_t(sizeof(uint32_t)), 0U};
        body.value = paramVal;

        const auto hdr = GprHeader::make(uint32_t(sizeof(body)), kApmCmdSetCfg, nextToken_++,
                                         srcPort_, kApmModuleInstanceId);
        uint32_t st = 1U;
        return tx_.sendSync(hdr, &body, uint32_t(sizeof(body)), kGprBasicRspResult, st) && st == 0U;
    }

    bool setModuleEnable(uint32_t moduleInstanceId, bool enable) {
        return sendU32Param(moduleInstanceId, kParamIdModuleEnable, enable ? 1U : 0U);
    }

    bool setVolCtrlMasterGain(uint32_t moduleInstanceId, uint16_t gainQ13) {
        return sendU32Param(moduleInstanceId, kParamIdVolCtrlMasterGain, uint32_t(gainQ13));
    }

    // Fixes #3, #4, #5:
    //   - Pull/Push SET_CFG -> destPort = APM (0x1), ApmCmdHeader + ApmModuleParamData + 28 B cfg
    //   - Watermark REGISTER_MODULE_EVENTS -> destPort = shMemEpInstanceId, ApmCmdHeader + 1..32 levels
    //   - GRAPH_PREPARE -> destPort = APM (0x1), ApmCmdHeader + SUB_GRAPH_LIST (8-byte aligned)
    bool configurePullModeAndPrepare(uint32_t shMemEpInstanceId,
                                     uint64_t circDma, uint32_t circBytes,
                                     uint64_t posDma, uint32_t watermarkBytes,
                                     uint32_t numWatermarkLevels = 1U) {
        if (state_ != GraphState::MemMapped || watermarkBytes == 0U ||
            numWatermarkLevels == 0U || numWatermarkLevels > kMaxWatermarkLevels) {
            return false;
        }

        // 1. APM_CMD_SET_CFG (PARAM_ID_SH_MEM_PULL_PUSH_MODE_CFG) -> destPort = 0x1 (APM)
        struct __attribute__((packed)) PullPushSetCfgBody {
            ApmCmdHeader              cmdHdr;
            ApmModuleParamData        paramData;
            ParamShMemPullPushModeCfg cfg;
        } ppBody{};
        constexpr uint32_t kPpPayload = uint32_t(sizeof(ApmModuleParamData) + sizeof(ParamShMemPullPushModeCfg));
        ppBody.cmdHdr = ApmCmdHeader::makeInBand(kPpPayload);
        ppBody.paramData.moduleInstanceId = shMemEpInstanceId;
        ppBody.paramData.paramId = kParamIdShMemPullPushModeCfg;
        ppBody.paramData.paramSize = uint32_t(sizeof(ParamShMemPullPushModeCfg));
        ppBody.paramData.errorCode = 0U;
        ppBody.cfg.sharedCircBufAddrLsw = uint32_t(circDma & 0xffffffffULL);
        ppBody.cfg.sharedCircBufAddrMsw = uint32_t(circDma >> 32);
        ppBody.cfg.sharedCircBufSize = circBytes;
        ppBody.cfg.circBufMemMapHandle = circHandle_;
        ppBody.cfg.sharedPosBufAddrLsw = uint32_t(posDma & 0xffffffffULL);
        ppBody.cfg.sharedPosBufAddrMsw = uint32_t(posDma >> 32);
        ppBody.cfg.posBufMemMapHandle = posHandle_;

        const auto setCfgHdr = GprHeader::make(uint32_t(sizeof(ppBody)), kApmCmdSetCfg,
                                               nextToken_++, srcPort_, kApmModuleInstanceId);
        uint32_t st = 1U;
        if (!tx_.sendSync(setCfgHdr, &ppBody, uint32_t(sizeof(ppBody)), kGprBasicRspResult, st) ||
            st != 0U) {
            return false;
        }

        // 2. APM_CMD_REGISTER_MODULE_EVENTS (multi-level watermark) -> destPort = shMemEpInstanceId
        const uint32_t wmCfgSz = 4U + numWatermarkLevels * 4U;
        const uint32_t wmPayloadSz = uint32_t(sizeof(ApmModuleRegisterEvents)) + wmCfgSz;
        const uint32_t wmBodyBytes = uint32_t(sizeof(ApmCmdHeader)) + wmPayloadSz;
        uint8_t wmBuf[sizeof(ApmCmdHeader) + sizeof(ApmModuleRegisterEvents) + 4U + kMaxWatermarkLevels * 4U]{};

        const ApmCmdHeader wmCmdHdr = ApmCmdHeader::makeInBand(wmPayloadSz);
        ApmModuleRegisterEvents reg{};
        reg.moduleInstanceId = shMemEpInstanceId;
        reg.eventId = kEventIdShMemPullPushModeWatermark;
        reg.isRegister = 1U;
        reg.errorCode = 0U;
        reg.eventConfigPayloadSize = wmCfgSz;
        reg.reserved = 0U;

        uint8_t *wp = wmBuf;
        memcpy(wp, &wmCmdHdr, sizeof(wmCmdHdr)); wp += sizeof(wmCmdHdr);
        memcpy(wp, &reg, sizeof(reg)); wp += sizeof(reg);
        memcpy(wp, &numWatermarkLevels, 4U); wp += 4U;
        for (uint32_t i = 0; i < numWatermarkLevels; ++i) {
            const uint32_t lvl = (i + 1U) * watermarkBytes;
            memcpy(wp, &lvl, 4U);
            wp += 4U;
        }

        const auto wmHdr = GprHeader::make(wmBodyBytes, kApmCmdRegisterModuleEvents,
                                           nextToken_++, srcPort_, shMemEpInstanceId);
        if (!tx_.sendSync(wmHdr, wmBuf, wmBodyBytes, kGprBasicRspResult, st) || st != 0U) {
            return false;
        }

        // 3. APM_CMD_GRAPH_PREPARE (with SUB_GRAPH_LIST)
        if (!sendGraphMgmt(kApmCmdGraphPrepare)) {
            return false;
        }
        state_ = GraphState::Prepared;
        return true;
    }

    bool start() {
        if (state_ != GraphState::Prepared && state_ != GraphState::Stopped) return false;
        if (!sendGraphMgmt(kApmCmdGraphStart)) return false;
        state_ = GraphState::Running;
        return true;
    }

    bool stopAndFlush() {
        if (state_ != GraphState::Running) return false;
        if (!sendGraphMgmt(kApmCmdGraphStop)) {
            state_ = GraphState::Faulted;
            return false;
        }
        (void)sendGraphMgmt(kApmCmdGraphFlush);
        state_ = GraphState::Stopped;
        return true;
    }

    void close() {
        if (state_ == GraphState::Running) (void)stopAndFlush();
        if (circHandle_) {
            (void)tx_.unmapSharedMem(srcPort_, circHandle_);
            circHandle_ = 0U;
        }
        if (posHandle_) {
            (void)tx_.unmapSharedMem(srcPort_, posHandle_);
            posHandle_ = 0U;
        }
        if (state_ >= GraphState::GraphOpen) {
            (void)sendGraphMgmt(kApmCmdGraphClose);
        }
        numSubGraphs_ = 0U;
        state_ = GraphState::Idle;
    }

    GraphState state() const { return state_; }

private:
    static constexpr uint32_t kMaxCmdPayloadBytes = 2048U;

    // Matches audioreach_graph_mgmt_cmd() in gaokun3-linux/sound/soc/qcom/qdsp6/q6apm.c
    bool sendGraphMgmt(uint32_t opcode) {
        if (numSubGraphs_ == 0U || numSubGraphs_ > kMaxSubGraphs) return false;
        const uint32_t payloadSz = alignUp(uint32_t(sizeof(ApmModuleParamData)) + 4U + numSubGraphs_ * 4U, 8U);
        const uint32_t bodyBytes = uint32_t(sizeof(ApmCmdHeader)) + payloadSz;
        uint8_t buf[sizeof(ApmCmdHeader) + sizeof(ApmModuleParamData) + 4U + kMaxSubGraphs * 4U + 8U]{};

        const ApmCmdHeader cmdHdr = ApmCmdHeader::makeInBand(payloadSz);
        ApmModuleParamData pd{};
        pd.moduleInstanceId = kApmModuleInstanceId;
        pd.paramId = kApmParamIdSubGraphList;
        pd.paramSize = payloadSz - uint32_t(sizeof(ApmModuleParamData));
        pd.errorCode = 0U;

        uint8_t *p = buf;
        memcpy(p, &cmdHdr, sizeof(cmdHdr)); p += sizeof(cmdHdr);
        memcpy(p, &pd, sizeof(pd)); p += sizeof(pd);
        memcpy(p, &numSubGraphs_, 4U); p += 4U;
        memcpy(p, subGraphIds_, numSubGraphs_ * 4U);

        const auto hdr = GprHeader::make(bodyBytes, opcode, nextToken_++,
                                         srcPort_, kApmModuleInstanceId);
        uint32_t st = 1U;
        return tx_.sendSync(hdr, buf, bodyBytes, kGprBasicRspResult, st) && st == 0U;
    }

    GprTransport &tx_;
    GraphState state_ = GraphState::Idle;
    uint32_t srcPort_ = 0;
    uint32_t graphId_ = 0;
    uint32_t subGraphIds_[kMaxSubGraphs]{};
    uint32_t numSubGraphs_ = 0;
    uint32_t circHandle_ = 0;
    uint32_t posHandle_ = 0;
    uint32_t nextToken_ = 1;
};

} // namespace gaokun::audio
