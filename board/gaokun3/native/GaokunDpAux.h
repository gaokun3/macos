// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpAux.h: platform-independent QCOM MDSS DP AUX engine, DPCD parser
// and EDID (I2C-over-AUX / E-DDC) reader for Gaokun3 Milestone 1.
//
// The code is pure freestanding C++17 (no STL, no libc, no floating point,
// no RTTI/exceptions), compiled both into XNU (arm64e) and into the host
// mock-MMIO test in tests/test_gaokun_dp_aux.py.
//
// Sources for the register programming (all offsets live in GaokunDpRegs.h):
//   [DPAUX]  torvalds/linux v6.12 drivers/gpu/drm/msm/dp/dp_aux.c
//   [DPCAT]  torvalds/linux v6.12 drivers/gpu/drm/msm/dp/dp_catalog.c
//   [DPREG]  torvalds/linux v6.12 drivers/gpu/drm/msm/dp/dp_reg.h
//   [DRMDP]  torvalds/linux v6.12 drivers/gpu/drm/display/drm_dp_helper.c
//   [DRMDPH] torvalds/linux v6.12 include/drm/display/drm_dp.h
//   [EDID]   torvalds/linux v6.12 drivers/gpu/drm/drm_edid.c
//   [OB]     OpenBSD sys/dev/fdt/qcdpc.c (polled QCOM AUX reference)
//   [ELDEN]  unixnu-elden drivers/dp-altmode/EldenDpAux.c (prior SM8750
//            implementation; used only for the DP_AUX_STATUS[5:4] TODO(verify)
//            hint and as a field-naming sanity check, never as SC8280XP proof)
//
// Protocol facts used:
//   * A native AUX request has a 4-byte header (addr[19:16]+R/W, addr[15:8],
//     addr[7:0], len-1), is written through DP_AUX_DATA, and is launched with
//     DP_AUX_TRANS_CTRL.GO. Reads return a dummy word, then one word per byte
//     with the byte at bits[15:8] and the FIFO index at bits[23:16]
//     (dp_aux.c:147-263).
//   * I2C-over-AUX uses the same packing with DP_AUX_TRANS_CTRL.I2C and
//     NO_SEND_ADDR, and NO_SEND_STOP for writes (dp_aux.c:191-207,319-327;
//     coreboot edp_aux.c:90-100 explicitly says NO_SEND_STOP is only for
//     MOT). QCOM's Linux DP driver returns ACK for a zero-length bare-address
//     packet without touching hardware (dp_aux_transfer:280-285), so the E-DDC
//     sequence here is: 1-byte I2C write of the 0x50 offset, then a 16-byte
//     I2C read. NO_SEND_STOP is set on the write and not on the read.
//   * Linux DRM limits an I2C-over-AUX payload to DP_AUX_MAX_PAYLOAD_BYTES=16
//     by default (drm_dp_helper.c dp_aux_i2c_transfer_size); E-DDC is therefore
//     read in 16-byte chunks, with the EDID offset byte written before each
//     chunk (drm_edid.c drm_do_probe_ddc_edid()).
//   * Completion/error bits are in the AHB REG_DP_INTR_STATUS register at
//     0x20, not in the HPD/AUX block. Bit N is ACKed at N+1 and enabled at
//     N+2 (dp_catalog.c:23-38,316-331). Before GO we clear stale AUX status
//     and the PHY AUX interrupt latch (CLEAR 0x1f,0x9f,0; dp_catalog.c:206-216).
//   * Completion is polled; there is no ISR dependency in this file. Each
//     wait is bounded by config.pollTimeoutUs (default 250 ms, equal to the
//     Linux wait_for_completion_timeout in dp_aux_cmd_fifo_tx()).
//   * Error handling follows dp_aux_isr()/dp_aux_transfer():
//       AUX_ERROR -> PHY error; NACK_DEFER -> NACK (DEFER only if the
//       optional DP_AUX_STATUS[5:4] hint says 2; TODO(verify)); WRONG_ADDR ->
//       NACK; TIMEOUT -> timeout; I2C_NACK -> NACK; I2C_DEFER without DONE ->
//       DEFER, with DONE -> NACK; DONE -> ACK.
//     Transient DEFER/NACK/TIMEOUT are retried with bounded counts and
//     delays (DPAUX's 250 ms hardware wait; DRMDP AUX_RETRY_INTERVAL=500 us;
//     drm_dp_i2c_do_msg requires >=7 retries for I2C DEFER).
//
// Milestone 1 scope: native AUX read of DPCD 0x000..0x00F and I2C-over-AUX
// read of the 128-byte EDID base block plus optional first 128-byte extension.
// No link training, no DPCD writes, no DPU programming, no HPD IRQ handling.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "GaokunDpRegs.h"
#include "GaokunDpPort.h"

namespace GaokunDp {

// --------------------------------------------------------------------------
// Tiny MMIO abstraction. A kernel adapter maps the required windows and
// dispatches by address; a host test supplies a mock device. read32 returns
// kMmioReadInvalid when the address cannot be read (the kernel Window uses
// UINT32_MAX for an unmapped/invalid window).
// ALL addresses passed to MmioBus are ABSOLUTE physical MMIO addresses:
// the DP AHB window (kDp0AhbBase) and DP AUX window (kDp0AuxBase) are distinct
// in SC8280XP (0x0ae90000 and 0x0ae90200), and QMP/GCC/DISPCC/TLMM are also
// addressed by their physical bases. The adapter can therefore map each
// window in kDpProbeWindows[] and dispatch by range.
// --------------------------------------------------------------------------
constexpr uint32_t kMmioReadInvalid = 0xffffffffu;

struct MmioBus {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t address);
    void (*write32)(void *ctx, uint32_t address, uint32_t value);
    void (*delayUs)(void *ctx, uint32_t microseconds);
    // The port map has static lifetime and is pinned for each probe/session.
    const DpPortMap *port = &kDpPortC0;
};

// --------------------------------------------------------------------------
// Status / diagnostics
// --------------------------------------------------------------------------
enum class DpAuxStatus : int32_t {
    Ok = 0,
    InvalidArgument = -1,
    NotInitialized = -2,
    BusError = -3,
    Timeout = -4,
    Defer = -5,
    Nack = -6,
    PhyError = -7,
    WrongAddr = -8,
    ProtocolError = -9,
    FifoIndexError = -10,
};

inline const char *dpAuxStatusName(DpAuxStatus s) {
    switch (s) {
        case DpAuxStatus::Ok: return "ok";
        case DpAuxStatus::InvalidArgument: return "invalid_argument";
        case DpAuxStatus::NotInitialized: return "not_initialized";
        case DpAuxStatus::BusError: return "bus_error";
        case DpAuxStatus::Timeout: return "timeout";
        case DpAuxStatus::Defer: return "defer";
        case DpAuxStatus::Nack: return "nack";
        case DpAuxStatus::PhyError: return "phy_error";
        case DpAuxStatus::WrongAddr: return "wrong_addr";
        case DpAuxStatus::ProtocolError: return "protocol_error";
        case DpAuxStatus::FifoIndexError: return "fifo_index_error";
    }
    return "unknown";
}

struct DpAuxConfig {
    // Polling cadence and total wait for one AUX command. Linux waits 250 ms
    // for the interrupt completion; 100 us polling is the local bound.
    uint32_t pollStepUs = 100u;
    uint32_t pollTimeoutUs = 250000u;

    // Retry budgets count retries AFTER the first attempt.
    // DEFER >= 7 is required by DP compliance for I2C DEFER (DRMDP
    // drm_dp_i2c_do_msg note). DRM's native DPCD path retries NACK/DEFER up
    // to 32 times; we use a smaller bounded per-transaction budget and leave
    // any whole-operation retry to the caller.
    uint8_t maxDeferRetries = 8u;
    uint8_t maxNackRetries  = 3u;
    uint8_t maxTimeoutRetries = 2u;
    uint8_t maxPhyErrorRetries = 0u;

    uint32_t deferBackoffUs = 500u;   // DRMDP AUX_RETRY_INTERVAL (500 us)
    uint32_t nackBackoffUs = 500u;
    uint32_t timeoutBackoffUs = 1000u;
    uint32_t phyErrorBackoffUs = 1000u;

    // Keep AHB AUX interrupt masks at their pre-existing value by default.
    // If the silicon only latches status when masked on (TODO(verify on live
    // SC8280XP)), set this true; it writes the AUX mask bits before GO. No
    // ISR is installed by this file in either case (polling only).
    bool enableAuxIrqMasks = false;

    // Optional, disabled by default: treat DP_AUX_STATUS[5:4] as a reply code
    // when DP_INTR_NACK_DEFER fires (prior unixnu-elden/SM8750 hint). This is
    // NOT documented in Linux dp_reg.h/dp_aux.c, and coreboot reads AUX+0x44
    // as an 8-bit event mirror (DONE=bit0..AUX_ERR=bit7), which conflicts
    // with [5:4]=reply. Leave false on SC8280XP until a live trace verifies
    // it; Linux's observable mapping is NACK_DEFER -> NACK. Both replies are
    // retried either way, so only the diagnostic label changes.
    bool readAuxStatusForReply = false;
};

struct DpAuxStats {
    uint32_t attempts = 0;
    uint32_t acks = 0;
    uint32_t defers = 0;
    uint32_t nacks = 0;
    uint32_t timeouts = 0;
    uint32_t phyErrors = 0;
    uint32_t wrongAddr = 0;
    uint32_t wrongDataCount = 0;
    uint32_t protocolErrors = 0;
    uint32_t fifoIndexErrors = 0;
    uint32_t busErrors = 0;
    uint32_t resets = 0;
    uint32_t nativeReads = 0;
    uint32_t i2cReads = 0;
    uint32_t i2cWrites = 0;
    uint32_t bytesRead = 0;
    uint32_t retries = 0;
};

// --------------------------------------------------------------------------
// DPCD 0x000..0x00F parsing ([DRMDPH] drm_dp.h definitions)
// --------------------------------------------------------------------------
struct DpDpcdInfo {
    uint8_t raw[16] = {};
    uint8_t dpcdMajor = 0;
    uint8_t dpcdMinor = 0;
    uint8_t maxLinkRateRaw = 0;
    uint32_t maxLinkRateKbps = 0;   // 0 when raw is not a known DP rate
    uint8_t maxLaneCount = 0;
    bool tps3Supported = false;      // MAX_LANE_COUNT bit6
    bool enhancedFramingCap = false; // MAX_LANE_COUNT bit7
    bool tps4Supported = false;      // MAX_DOWNSPREAD bit7
    bool downspread05 = false;       // MAX_DOWNSPREAD bit0
    uint8_t mainLinkCodingRaw = 0;
    bool ansi8b10b = false;
    bool ansi128b132b = false;
    uint8_t downStreamPortCount = 0;
    bool msaTimingParIgnored = false;
    bool ouiSupport = false;
    uint8_t receivePort0Cap0 = 0;
    uint8_t receivePort0BufferSize = 0;
    uint8_t receivePort1Cap0 = 0;
    uint8_t receivePort1BufferSize = 0;
    uint8_t i2cSpeedCapRaw = 0;
    uint8_t edpConfigCap = 0;
    uint8_t trainingAuxReadIntervalRaw = 0;
    bool extendedReceiverCap = false;
    uint8_t adapterCap = 0;
    bool valid = false;
};

inline uint32_t dpLinkRateKbps(uint8_t raw) {
    // [DRMDPH] DP_LINK_BW_* values. 8b/10b rates plus DP 2.0 128b/132b
    // encodings (10/13.5/20 Gbps) which share the same MAX_LINK_RATE byte.
    switch (raw) {
        case 0x06u: return 1620000u;   // DP_LINK_BW_1_62
        case 0x0au: return 2700000u;   // DP_LINK_BW_2_7
        case 0x14u: return 5400000u;   // DP_LINK_BW_5_4
        case 0x1eu: return 8100000u;   // DP_LINK_BW_8_1
        case 0x01u: return 10000000u;  // DP_LINK_BW_10
        case 0x04u: return 13500000u;  // DP_LINK_BW_13_5
        case 0x02u: return 20000000u;  // DP_LINK_BW_20
        default: return 0u;
    }
}

inline void parseDpcd(const uint8_t raw[16], DpDpcdInfo &out) {
    for (uint32_t i = 0; i < 16u; ++i) out.raw[i] = raw[i];
    out.dpcdMajor = (uint8_t)((raw[0] >> 4) & 0x0fu);
    out.dpcdMinor = (uint8_t)(raw[0] & 0x0fu);
    out.maxLinkRateRaw = raw[1];
    out.maxLinkRateKbps = dpLinkRateKbps(raw[1]);
    out.maxLaneCount = (uint8_t)(raw[2] & 0x1fu);
    out.tps3Supported = (raw[2] & 0x40u) != 0u;
    out.enhancedFramingCap = (raw[2] & 0x80u) != 0u;
    out.downspread05 = (raw[3] & 0x01u) != 0u;
    out.tps4Supported = (raw[3] & 0x80u) != 0u;
    out.mainLinkCodingRaw = raw[6];
    out.ansi8b10b = (raw[6] & 0x01u) != 0u;
    out.ansi128b132b = (raw[6] & 0x02u) != 0u;
    out.downStreamPortCount = (uint8_t)(raw[7] & 0x0fu);
    out.msaTimingParIgnored = (raw[7] & 0x40u) != 0u;
    out.ouiSupport = (raw[7] & 0x80u) != 0u;
    out.receivePort0Cap0 = raw[8];
    out.receivePort0BufferSize = raw[9];
    out.receivePort1Cap0 = raw[10];
    out.receivePort1BufferSize = raw[11];
    out.i2cSpeedCapRaw = raw[12];
    out.edpConfigCap = raw[13];
    out.trainingAuxReadIntervalRaw = (uint8_t)(raw[14] & 0x7fu);
    out.extendedReceiverCap = (raw[14] & 0x80u) != 0u;
    out.adapterCap = raw[15];
    // DPCD_REV 1.0..1.4 in the low nibble/major nibble; zero means a sink
    // that returned an all-zero block (e.g. unpowered/unaddressed).
    out.valid = (out.dpcdMajor >= 1u && out.dpcdMajor <= 1u && out.dpcdMinor <= 4u);
}

// --------------------------------------------------------------------------
// EDID (base block + optional first extension) and integer-only parsing
// --------------------------------------------------------------------------
constexpr uint32_t kEdidBlockBytes = 128u;
// Base + up to 3 extensions. The live E Go monitor (HKC Warship S7W) declares
// two extensions; M1 only read base+first and a strict provider check then
// rejected that EDID. readEdidBlock() already supports E-DDC segment 1.
constexpr uint32_t kEdidMaxBlocks = 4u;
constexpr uint32_t kEdidChunkBytes = 16u; // DP_AUX_MAX_PAYLOAD_BYTES
constexpr uint32_t kEdidMaxModes = 8u;
constexpr uint8_t kEdidI2cAddr = 0x50u;
constexpr uint8_t kEdidSegmentI2cAddr = 0x30u;

enum class EdidError : uint8_t {
    Ok = 0,
    Length = 1,
    BaseHeader = 2,
    BaseChecksum = 3,
    ExtensionChecksum = 4,
};

inline const char *edidErrorName(EdidError e) {
    switch (e) {
        case EdidError::Ok: return "ok";
        case EdidError::Length: return "length";
        case EdidError::BaseHeader: return "base_header";
        case EdidError::BaseChecksum: return "base_checksum";
        case EdidError::ExtensionChecksum: return "extension_checksum";
    }
    return "unknown";
}

struct DpVideoMode {
    uint32_t pixelClockKHz = 0;
    uint16_t hActive = 0;
    uint16_t hBlank = 0;
    uint16_t hFrontPorch = 0;
    uint16_t hSyncWidth = 0;
    uint16_t hBackPorch = 0;
    uint16_t hTotal = 0;
    uint16_t vActive = 0;
    uint16_t vBlank = 0;
    uint16_t vFrontPorch = 0;
    uint16_t vSyncWidth = 0;
    uint16_t vBackPorch = 0;
    uint16_t vTotal = 0;
    uint32_t refreshMilliHz = 0; // e.g. 60000 for 60.000 Hz
    uint16_t refreshHz = 0;      // rounded integer Hz
    bool hSyncPositive = false;
    bool vSyncPositive = false;
    bool interlaced = false;
};

struct DpEdidInfo {
    bool valid = false;
    char manufacturer[4] = {}; // 3-letter PNP ID + NUL
    char monitorName[14] = {}; // up to 13 ASCII chars from 0xFC + NUL
    uint16_t productCode = 0;
    uint32_t serialNumber = 0;
    uint8_t mfgWeek = 0;
    uint16_t mfgYear = 0;
    uint8_t edidVersion = 0;
    uint8_t edidRevision = 0;
    bool digitalInput = false;
    uint8_t widthCm = 0;
    uint8_t heightCm = 0;
    uint8_t extensionCount = 0; // raw base[126]
    uint8_t blocksParsed = 0;
    bool extensionIncluded = false;
    uint8_t extensionTag = 0;
    uint8_t extensionRevision = 0;
    uint8_t modeCount = 0;
    uint8_t preferredModeIndex = 0;
    bool hasPreferredMode = false;
    DpVideoMode modes[kEdidMaxModes] = {};
    DpVideoMode preferredMode = {};
};

struct DpEdidReadResult {
    DpAuxStatus transport = DpAuxStatus::NotInitialized;
    EdidError parse = EdidError::Ok;
    bool extensionRequested = false;
    bool extensionAttempted = false;
    bool extensionDeclared = false;
    uint8_t declaredExtensions = 0;
    uint8_t blocksRead = 0;
    uint8_t raw[kEdidMaxBlocks * kEdidBlockBytes] = {};
    DpEdidInfo info = {};
};

inline bool edidReadOk(const DpEdidReadResult &r) {
    return r.transport == DpAuxStatus::Ok && r.parse == EdidError::Ok;
}

inline bool edidChecksumOk(const uint8_t block[kEdidBlockBytes]) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < kEdidBlockBytes; ++i) sum += block[i];
    return (sum & 0xffu) == 0u;
}

// EDID 1.4 Detailed Timing Descriptor -> integer timings + refresh.
// Byte layout: EDID 1.4 section 3.10.2 (18 bytes, 10 kHz pixel clock).
inline bool parseDtd(const uint8_t *d, DpVideoMode &m) {
    const uint32_t pclk10 = (uint32_t)d[0] | ((uint32_t)d[1] << 8);
    if (pclk10 == 0u) return false;
    const uint16_t hActive = (uint16_t)((uint32_t)d[2] | (((uint32_t)(d[4] >> 4) & 0x0fu) << 8));
    const uint16_t hBlank  = (uint16_t)((uint32_t)d[3] | (((uint32_t)d[4] & 0x0fu) << 8));
    const uint16_t vActive = (uint16_t)((uint32_t)d[5] | (((uint32_t)(d[7] >> 4) & 0x0fu) << 8));
    const uint16_t vBlank  = (uint16_t)((uint32_t)d[6] | (((uint32_t)d[7] & 0x0fu) << 8));
    const uint16_t hFront  = (uint16_t)((uint32_t)d[8] | (((uint32_t)(d[11] >> 6) & 0x03u) << 8));
    const uint16_t hSync   = (uint16_t)((uint32_t)d[9] | (((uint32_t)(d[11] >> 4) & 0x03u) << 8));
    const uint16_t vFront  = (uint16_t)(((uint32_t)(d[10] >> 4) & 0x0fu) | (((uint32_t)(d[11] >> 2) & 0x03u) << 4));
    const uint16_t vSync   = (uint16_t)(((uint32_t)d[10] & 0x0fu) | (((uint32_t)d[11] & 0x03u) << 4));

    if (hActive == 0u || vActive == 0u || hBlank == 0u || vBlank == 0u) return false;
    if ((uint32_t)hFront + (uint32_t)hSync > (uint32_t)hBlank) return false;
    if ((uint32_t)vFront + (uint32_t)vSync > (uint32_t)vBlank) return false;
    const uint32_t hTotal = (uint32_t)hActive + hBlank;
    const uint32_t vTotal = (uint32_t)vActive + vBlank;
    const uint64_t totalPx = (uint64_t)hTotal * (uint64_t)vTotal;
    if (totalPx == 0u) return false;

    DpVideoMode out{};
    out.pixelClockKHz = pclk10 * 10u;
    out.hActive = hActive;
    out.hBlank = hBlank;
    out.hFrontPorch = hFront;
    out.hSyncWidth = hSync;
    out.hBackPorch = (uint16_t)(hBlank - hFront - hSync);
    out.hTotal = (uint16_t)hTotal;
    out.vActive = vActive;
    out.vBlank = vBlank;
    out.vFrontPorch = vFront;
    out.vSyncWidth = vSync;
    out.vBackPorch = (uint16_t)(vBlank - vFront - vSync);
    out.vTotal = (uint16_t)vTotal;

    // Hz = (pixel_clock_Hz) / (h_total * v_total). Store milli-Hz; the
    // 64-bit multiply by 1,000,000 keeps this exact without floating point.
    const uint64_t pclkHz = (uint64_t)out.pixelClockKHz;
    const uint64_t milli = (pclkHz * 1000000ull + totalPx / 2ull) / totalPx;
    out.refreshMilliHz = (milli > 0xffffffffull) ? 0xffffffffu : (uint32_t)milli;
    out.refreshHz = (uint16_t)((milli + 500ull) / 1000ull);
    out.interlaced = (d[17] & 0x80u) != 0u;
    // EDID 1.4 digital separate sync: bits[4:3]==3, bit1 H+, bit2 V+.
    if ((d[17] & 0x18u) == 0x18u) {
        out.hSyncPositive = (d[17] & 0x02u) != 0u;
        out.vSyncPositive = (d[17] & 0x04u) != 0u;
    } else {
        out.hSyncPositive = true;
        out.vSyncPositive = true;
    }
    m = out;
    return true;
}

inline EdidError parseEdid(const uint8_t *raw, size_t len, DpEdidInfo &out) {
    out = DpEdidInfo{};
    if (raw == nullptr || len < kEdidBlockBytes || (len % kEdidBlockBytes) != 0u) {
        return EdidError::Length;
    }
    static const uint8_t kHeader[8] = {0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u};
    for (uint32_t i = 0; i < 8u; ++i) {
        if (raw[i] != kHeader[i]) return EdidError::BaseHeader;
    }
    if (!edidChecksumOk(raw)) return EdidError::BaseChecksum;

    const uint32_t blocks = (uint32_t)(len / kEdidBlockBytes);
    const uint32_t parseBlocks = (blocks > kEdidMaxBlocks) ? kEdidMaxBlocks : blocks;
    for (uint32_t b = 1u; b < parseBlocks; ++b) {
        if (!edidChecksumOk(raw + b * kEdidBlockBytes))
            return EdidError::ExtensionChecksum;
    }

    uint16_t mfg = (uint16_t)(((uint16_t)raw[8] << 8) | raw[9]);
    out.manufacturer[0] = (char)('@' + ((mfg >> 10) & 0x1fu));
    out.manufacturer[1] = (char)('@' + ((mfg >> 5) & 0x1fu));
    out.manufacturer[2] = (char)('@' + (mfg & 0x1fu));
    out.manufacturer[3] = '\0';
    for (uint32_t i = 0; i < 3u; ++i) {
        if (out.manufacturer[i] < 'A' || out.manufacturer[i] > 'Z') out.manufacturer[i] = '?';
    }
    out.productCode = (uint16_t)((uint32_t)raw[10] | ((uint32_t)raw[11] << 8));
    out.serialNumber = (uint32_t)raw[12] | ((uint32_t)raw[13] << 8) |
                       ((uint32_t)raw[14] << 16) | ((uint32_t)raw[15] << 24);
    out.mfgWeek = raw[16];
    out.mfgYear = (uint16_t)(1990u + raw[17]);
    out.edidVersion = raw[18];
    out.edidRevision = raw[19];
    out.digitalInput = (raw[20] & 0x80u) != 0u;
    out.widthCm = raw[21];
    out.heightCm = raw[22];
    out.extensionCount = raw[126];

    bool nameFound = false;
    for (uint32_t idx = 0; idx < 4u; ++idx) {
        const uint8_t *d = raw + 54u + idx * 18u;
        if (d[0] != 0u || d[1] != 0u) {
            DpVideoMode m{};
            if (parseDtd(d, m) && out.modeCount < kEdidMaxModes) {
                out.modes[out.modeCount++] = m;
            }
        } else if (d[2] == 0u && d[3] == 0xfcu && !nameFound) {
            // Monitor Name descriptor: 13 ASCII bytes at d[5..17], 0x0a end,
            // space padded. Copy printable bytes only.
            uint32_t n = 0;
            for (uint32_t c = 0; c < 13u; ++c) {
                uint8_t ch = d[5u + c];
                if (ch == 0x0au || ch == 0x00u) break;
                out.monitorName[n++] = (char)((ch >= 0x20u && ch < 0x7fu) ? ch : ' ');
            }
            while (n > 0u && out.monitorName[n - 1u] == ' ') --n;
            out.monitorName[n] = '\0';
            nameFound = n > 0u;
        }
    }

    if (parseBlocks >= 2u) {
        out.extensionIncluded = true;
        out.extensionTag = raw[kEdidBlockBytes];
        out.extensionRevision = raw[kEdidBlockBytes + 1u];
        // Parse DTDs from every CTA-861 extension (monitors commonly declare
        // two: CTA + another CTA/DisplayID). CTA VIC-only blocks are handled
        // by the display layer; DpEdidInfo carries only DTDs.
        for (uint32_t b = 1u; b < parseBlocks; ++b) {
            const uint8_t *ext = raw + b * kEdidBlockBytes;
            if (ext[0] != 0x02u) continue;
            const uint32_t dtdOff = ext[2];
            if (dtdOff >= 4u && dtdOff + 18u <= kEdidBlockBytes) {
                for (uint32_t off = dtdOff; off + 18u <= kEdidBlockBytes; off += 18u) {
                    DpVideoMode m{};
                    if (!parseDtd(ext + off, m)) {
                        if (ext[off] == 0u && ext[off + 1u] == 0u) break;
                        continue;
                    }
                    if (out.modeCount < kEdidMaxModes) out.modes[out.modeCount++] = m;
                }
            }
        }
    }

    out.blocksParsed = (uint8_t)parseBlocks;
    out.valid = true;
    if (out.modeCount > 0u) {
        out.hasPreferredMode = true;
        out.preferredModeIndex = 0u;
        out.preferredMode = out.modes[0];
    } else {
        out.hasPreferredMode = false;
        out.preferredModeIndex = 0u;
        out.preferredMode = DpVideoMode{};
    }
    return EdidError::Ok;
}

// --------------------------------------------------------------------------
// DpAux: QCOM MDSS DP AUX controller engine (polling)
// --------------------------------------------------------------------------
class DpAux {
public:
    explicit DpAux(const MmioBus &bus, const DpAuxConfig &cfg = DpAuxConfig{})
        : bus_(bus), cfg_(cfg) {}

    const DpAuxConfig &config() const { return cfg_; }
    const DpAuxStats &stats() const { return stats_; }
    uint32_t lastIsr() const { return lastIsr_; }
    uint32_t lastAuxStatus() const { return lastAuxStatus_; }
    bool initialized() const { return initialized_; }
    // Bounded microsecond wait through the same MmioBus (used by link
    // training's DP-specified CR/EQ delays; no busy loop in the caller).
    void idleUs(uint32_t us) const { delayUs(us); }

    // Program AUX controller: clear old state, reset (1 ms), TIMEOUT_COUNT/
    // AUX_LIMITS = 0xffff, enable AUX + HPD reference timer, clear latched
    // AUX status. Must be called only after AHB/AUX clocks are running.
    DpAuxStatus init() {
        if (!busValid()) return DpAuxStatus::InvalidArgument;
        if (resetController() != DpAuxStatus::Ok) return DpAuxStatus::BusError;

        auxWrite(kDpAuxRegTimeoutCount, kDpAuxTimeoutCountVal);
        auxWrite(kDpAuxRegLimits, kDpAuxLimitsVal);

        uint32_t ctrl = auxRead(kDpAuxRegCtrl);
        if (ctrl == kMmioReadInvalid) { stats_.busErrors++; return DpAuxStatus::BusError; }
        auxWrite(kDpAuxRegCtrl, ctrl | kDpAuxCtrlEnable);

        // [DPAUX fork] msm_dp_aux_enable(): keep the 1 us AUX/HPD ref timer
        // running without enabling internal HPD. Best effort; REf timer is
        // not an AUX completion condition.
        const uint32_t ref = auxRead(kDpAuxRegHpdRefTimer);
        if (ref != kMmioReadInvalid) {
            auxWrite(kDpAuxRegHpdRefTimer, ref | kDpAuxHpdRefTimerEnable);
        }

        const DpAuxStatus clr = clearPhyAuxInterrupts();
        if (clr != DpAuxStatus::Ok) return clr;
        const DpAuxStatus ack = acknowledgeAuxInterrupts(kDpIntrAuxAll);
        if (ack != DpAuxStatus::Ok) return ack;

        initialized_ = true;
        return DpAuxStatus::Ok;
    }

    // Disable AUX and stop the reference timer. Leaves AHB clocks untouched;
    // the caller owns clock rollback.
    DpAuxStatus disable() {
        if (!busValid()) return DpAuxStatus::InvalidArgument;
        uint32_t ctrl = auxRead(kDpAuxRegCtrl);
        if (ctrl == kMmioReadInvalid) { stats_.busErrors++; return DpAuxStatus::BusError; }
        auxWrite(kDpAuxRegCtrl, ctrl & ~kDpAuxCtrlEnable);
        const uint32_t ref = auxRead(kDpAuxRegHpdRefTimer);
        if (ref != kMmioReadInvalid) {
            auxWrite(kDpAuxRegHpdRefTimer, ref & ~kDpAuxHpdRefTimerEnable);
        }
        initialized_ = false;
        return DpAuxStatus::Ok;
    }

    // Native AUX read of DPCD, automatically split into <=16-byte AUX
    // transactions. Transient DEFER/NACK/timeout are retried per config.
    DpAuxStatus nativeRead(uint32_t dpcdAddr, uint8_t *buf, size_t len) {
        if (!initialized_) return DpAuxStatus::NotInitialized;
        if (buf == nullptr || len == 0u || len > 0x100000u ||
            dpcdAddr > 0x0fffffu || len > (size_t)(0x100000u - dpcdAddr)) {
            return DpAuxStatus::InvalidArgument;
        }
        size_t done = 0;
        while (done < len) {
            const size_t remain = len - done;
            const uint32_t chunk = (uint32_t)((remain > kDpAuxMaxNativePayload) ? kDpAuxMaxNativePayload : remain);
            const DpAuxStatus rc = transferWithRetry(true, true, dpcdAddr + (uint32_t)done,
                                                     buf + done, nullptr, chunk);
            if (rc != DpAuxStatus::Ok) return rc;
            done += chunk;
        }
        return DpAuxStatus::Ok;
    }

    // Native AUX write of DPCD, split into <=16-byte commands. Used for link
    // training registers (LINK_BW_SET / LANE_COUNT_SET / TRAINING_* / ...),
    // not for E-DDC (which uses the I2C helpers below). No native link
    // configuration in dp_link/dp_ctrl writes more than a couple of bytes.
    DpAuxStatus nativeWrite(uint32_t dpcdAddr, const uint8_t *buf, size_t len) {
        if (!initialized_) return DpAuxStatus::NotInitialized;
        if (buf == nullptr || len == 0u || len > 0x100000u ||
            dpcdAddr > 0x0fffffu || len > (size_t)(0x100000u - dpcdAddr)) {
            return DpAuxStatus::InvalidArgument;
        }
        size_t done = 0;
        while (done < len) {
            const size_t remain = len - done;
            const uint32_t chunk = (uint32_t)((remain > kDpAuxMaxNativePayload) ? kDpAuxMaxNativePayload : remain);
            const DpAuxStatus rc = transferWithRetry(true, false, dpcdAddr + (uint32_t)done,
                                                     nullptr, buf + done, chunk);
            if (rc != DpAuxStatus::Ok) return rc;
            done += chunk;
        }
        return DpAuxStatus::Ok;
    }

    // Read/parse DPCD 0x000..0x00F. The parse result is always populated on
    // transport success; info.valid tells whether the version field is usable.
    DpAuxStatus readDpcd(DpDpcdInfo &out) {
        uint8_t raw[16] = {};
        out = DpDpcdInfo{};
        const DpAuxStatus rc = nativeRead(0x000u, raw, sizeof(raw));
        if (rc != DpAuxStatus::Ok) return rc;
        parseDpcd(raw, out);
        return DpAuxStatus::Ok;
    }

    // I2C-over-AUX 1-byte write (used for E-DDC segment/offset pointers).
    // QCOM Linux sets NO_SEND_ADDR and NO_SEND_STOP for I2C writes so a
    // following read forms the combined transaction; no bare-address message
    // is issued by the hardware path.
    DpAuxStatus i2cWrite(uint8_t i2cAddr, const uint8_t *buf, size_t len) {
        if (!initialized_) return DpAuxStatus::NotInitialized;
        if (buf == nullptr || len == 0u || len > kDpAuxMaxI2cWritePayload ||
            i2cAddr > 0x7fu) return DpAuxStatus::InvalidArgument;
        return transferWithRetry(false, false, i2cAddr, nullptr, buf, len);
    }

    // I2C-over-AUX read. For E-DDC we call this in 16-byte chunks; the API
    // accepts up to the QCOM FIFO's 128-byte I2C read capability.
    DpAuxStatus i2cRead(uint8_t i2cAddr, uint8_t *buf, size_t len) {
        if (!initialized_) return DpAuxStatus::NotInitialized;
        if (buf == nullptr || len == 0u || len > kDpAuxMaxI2cPayload ||
            i2cAddr > 0x7fu) return DpAuxStatus::InvalidArgument;
        return transferWithRetry(false, true, i2cAddr, buf, nullptr, len);
    }

    // E-DDC: read one 128-byte EDID block. Block1 (offset 128..255) needs no
    // segment pointer; blocks >=2 would write segment=block>>1 to 0x30.
    // The offset byte is written to 0x50 before each 16-byte read, mirroring
    // drm_edid.c drm_do_probe_ddc_edid() with 16-byte AUX I2C payloads.
    DpAuxStatus readEdidBlock(uint8_t blockIndex, uint8_t outBlock[kEdidBlockBytes]) {
        if (!initialized_) return DpAuxStatus::NotInitialized;
        if (outBlock == nullptr || blockIndex >= 4u) return DpAuxStatus::InvalidArgument;
        const uint8_t segment = (uint8_t)(blockIndex >> 1);
        const uint32_t baseOffset = ((blockIndex & 1u) != 0u) ? 128u : 0u;
        // Per VESA E-DDC 1.3, I2C STOP at the end of each 16-byte chunk read
        // resets the sink's segment pointer back to 0. Re-assert segment != 0
        // before every chunk (i2cWrite uses MOT/NoSendStop), and explicitly
        // write segment 0 once if returning from a high-segment block for
        // sinks/mocks whose segment pointer persists across STOPs.
        if (segment == 0u && edidSegment_ != 0u) {
            const DpAuxStatus zrc = i2cWrite(kEdidSegmentI2cAddr, &segment, 1u);
            if (zrc != DpAuxStatus::Ok) return zrc;
            edidSegment_ = 0u;
        }
        for (uint32_t pos = 0; pos < kEdidBlockBytes; pos += kEdidChunkBytes) {
            if (segment != 0u) {
                const DpAuxStatus src = i2cWrite(kEdidSegmentI2cAddr, &segment, 1u);
                if (src != DpAuxStatus::Ok) return src;
                edidSegment_ = segment;
            }
            const uint8_t offset = (uint8_t)(baseOffset + pos);
            DpAuxStatus rc = i2cWrite(kEdidI2cAddr, &offset, 1u);
            if (rc != DpAuxStatus::Ok) return rc;
            const size_t remain = (size_t)(kEdidBlockBytes - pos);
            const size_t chunk = (remain > kEdidChunkBytes) ? kEdidChunkBytes : remain;
            rc = i2cRead(kEdidI2cAddr, outBlock + pos, chunk);
            if (rc != DpAuxStatus::Ok) return rc;
        }
        return DpAuxStatus::Ok;
    }

    // Read EDID base block and, if declared by base[126] and readExtension is
    // true, every declared extension up to kEdidMaxBlocks. Transport and parse results are kept
    // separately so diagnostics can distinguish "no AUX answer" from "bad
    // checksum/header". On a transport failure the partially filled raw
    // buffer and block count are still returned.
    DpAuxStatus readEdid(bool readExtension, DpEdidReadResult &out) {
        out = DpEdidReadResult{};
        if (!initialized_) { out.transport = DpAuxStatus::NotInitialized; return out.transport; }
        out.transport = readEdidBlock(0u, out.raw);
        if (out.transport != DpAuxStatus::Ok) return out.transport;
        out.blocksRead = 1u;

        // Only trust base[126] after the base header + checksum validate.
        // parseEdid() is called again after an extension is read; parsing the
        // 128-byte base now is just to classify base errors and read the count.
        DpEdidInfo baseInfo{};
        const EdidError baseErr = parseEdid(out.raw, kEdidBlockBytes, baseInfo);
        out.declaredExtensions = (baseErr == EdidError::Ok) ? out.raw[126] : 0u;
        out.extensionDeclared = out.declaredExtensions > 0u;

        if (readExtension && baseErr == EdidError::Ok && out.declaredExtensions > 0u) {
            out.extensionRequested = true;
            out.extensionAttempted = true;
            uint32_t want = (uint32_t)out.declaredExtensions + 1u;
            if (want > kEdidMaxBlocks) want = kEdidMaxBlocks;
            for (uint32_t b = 1u; b < want; ++b) {
                out.transport = readEdidBlock((uint8_t)b, out.raw + b * kEdidBlockBytes);
                if (out.transport != DpAuxStatus::Ok) return out.transport;
                out.blocksRead = (uint8_t)(b + 1u);
            }
        }

        out.parse = parseEdid(out.raw, (size_t)out.blocksRead * kEdidBlockBytes, out.info);
        return DpAuxStatus::Ok;
    }

private:
    MmioBus bus_{};
    DpAuxConfig cfg_{};
    DpAuxStats stats_{};
    bool initialized_ = false;
    uint8_t edidSegment_ = 0;
    uint32_t lastIsr_ = 0;
    uint32_t lastAuxStatus_ = 0;

    bool busValid() const {
        return bus_.read32 != nullptr && bus_.write32 != nullptr && bus_.delayUs != nullptr;
    }
    uint32_t read32(uint32_t a) const { return bus_.read32(bus_.ctx, a); }
    void write32(uint32_t a, uint32_t v) const { bus_.write32(bus_.ctx, a, v); }
    void delayUs(uint32_t us) const { if (us != 0u) bus_.delayUs(bus_.ctx, us); }
    // DP0 has two distinct AHB (0x0ae90000) and AUX (0x0ae90200) windows.
    // DpAux register constants are block-relative offsets; every MMIO access
    // must carry the absolute physical address so a kernel adapter can map
    // windows and dispatch unambiguously.
    uint32_t ahbRead(uint32_t off) const { return read32(bus_.port->dpAhbBase + off); }
    void ahbWrite(uint32_t off, uint32_t v) const { write32(bus_.port->dpAhbBase + off, v); }
    uint32_t auxRead(uint32_t off) const { return read32(bus_.port->dpAuxBase + off); }
    void auxWrite(uint32_t off, uint32_t v) const { write32(bus_.port->dpAuxBase + off, v); }

    DpAuxStatus clearPhyAuxInterrupts() {
        if (auxRead(kDpAuxRegPhyIntStatus) == kMmioReadInvalid) {
            stats_.busErrors++;
            return DpAuxStatus::BusError;
        }
        auxWrite(kDpAuxRegPhyIntClear, kDpAuxPhyIntClearSeq0);
        auxWrite(kDpAuxRegPhyIntClear, kDpAuxPhyIntClearSeq1);
        auxWrite(kDpAuxRegPhyIntClear, 0u);
        return DpAuxStatus::Ok;
    }

    // ACK status bits in AHB INTR_STATUS while preserving the existing AUX
    // mask bits (and optionally enabling them). Writing ACK=N+1 and MASK=N+2
    // is the format documented in dp_catalog.c:23-38.
    DpAuxStatus acknowledgeAuxInterrupts(uint32_t statusBits) {
        const uint32_t cur = ahbRead(kDpAhbRegIntrStatus);
        if (cur == kMmioReadInvalid) { stats_.busErrors++; return DpAuxStatus::BusError; }
        uint32_t masks = cur & kDpIntrAuxMaskBits;
        if (cfg_.enableAuxIrqMasks) masks |= kDpIntrAuxMaskBits;
        const uint32_t ack = (statusBits & kDpIntrAuxAll) << kDpIntrAckShift;
        ahbWrite(kDpAhbRegIntrStatus, ack | masks);
        return DpAuxStatus::Ok;
    }

    DpAuxStatus resetController() {
        auxWrite(kDpAuxRegTransCtrl, 0u);
        const uint32_t ctrl = auxRead(kDpAuxRegCtrl);
        if (ctrl == kMmioReadInvalid) { stats_.busErrors++; return DpAuxStatus::BusError; }
        auxWrite(kDpAuxRegCtrl, ctrl | kDpAuxCtrlReset);
        delayUs(kDpAuxResetDelayUs);
        auxWrite(kDpAuxRegCtrl, ctrl & ~kDpAuxCtrlReset);
        ++stats_.resets;
        return DpAuxStatus::Ok;
    }

    // Read one byte from the RX FIFO. Linux clears GO, writes INDEX_WRITE|
    // READ, discards one dummy word, then reads data words whose bits[15:8]
    // are payload and bits[23:16] are the FIFO index.
    DpAuxStatus readFifo(uint8_t *buf, size_t len) {
        const uint32_t tc = auxRead(kDpAuxRegTransCtrl);
        if (tc == kMmioReadInvalid) { stats_.busErrors++; return DpAuxStatus::BusError; }
        auxWrite(kDpAuxRegTransCtrl, tc & ~kDpAuxTransCtrlGo);
        auxWrite(kDpAuxRegData, kDpAuxDataIndexWrite | kDpAuxDataRead);
        if (auxRead(kDpAuxRegData) == kMmioReadInvalid) { stats_.busErrors++; return DpAuxStatus::BusError; }
        for (size_t i = 0; i < len; ++i) {
            const uint32_t word = auxRead(kDpAuxRegData);
            if (word == kMmioReadInvalid) { stats_.busErrors++; return DpAuxStatus::BusError; }
            buf[i] = (uint8_t)((word & kDpAuxDataMask) >> kDpAuxDataOffset);
            const uint32_t actual = (word & kDpAuxDataIndexMask) >> kDpAuxDataIndexOffset;
            if (actual != (uint32_t)i) {
                ++stats_.fifoIndexErrors;
                return DpAuxStatus::FifoIndexError;
            }
        }
        stats_.bytesRead += (uint32_t)len;
        return DpAuxStatus::Ok;
    }

    static DpAuxStatus noteOutcome(DpAuxStats &st, DpAuxStatus s) {
        switch (s) {
            case DpAuxStatus::Ok: ++st.acks; break;
            case DpAuxStatus::Defer: ++st.defers; break;
            case DpAuxStatus::Nack: ++st.nacks; break;
            case DpAuxStatus::Timeout: ++st.timeouts; break;
            case DpAuxStatus::PhyError: ++st.phyErrors; break;
            case DpAuxStatus::WrongAddr: ++st.wrongAddr; ++st.nacks; break;
            case DpAuxStatus::ProtocolError: ++st.protocolErrors; break;
            case DpAuxStatus::FifoIndexError: break;
            case DpAuxStatus::BusError: ++st.busErrors; break;
            default: break;
        }
        return s;
    }

    // Issue one command (no retries) and poll AHB status to completion.
    DpAuxStatus transferOnce(bool native, bool isRead, uint32_t address,
                             uint8_t *readBuf, const uint8_t *writeBuf, size_t len) {
        if (!initialized_ || !busValid()) return DpAuxStatus::NotInitialized;
        if (len == 0u) return DpAuxStatus::InvalidArgument;
        if (native) {
            if (len > kDpAuxMaxNativePayload || address > 0x0fffffu) return DpAuxStatus::InvalidArgument;
        } else {
            if (address > 0x7fu || len > kDpAuxMaxI2cPayload) return DpAuxStatus::InvalidArgument;
            if (!isRead && len > kDpAuxMaxI2cWritePayload) return DpAuxStatus::InvalidArgument;
        }
        if (isRead && readBuf == nullptr) return DpAuxStatus::InvalidArgument;
        if (!isRead && writeBuf == nullptr) return DpAuxStatus::InvalidArgument;

        const uint32_t h0 = ((address >> 16) & 0x0fu) | (isRead ? 0x10u : 0u);
        const uint32_t h1 = (address >> 8) & 0xffu;
        const uint32_t h2 = address & 0xffu;
        const uint32_t h3 = (uint32_t)((len - 1u) & 0xffu);
        const uint8_t hdr[4] = {(uint8_t)h0, (uint8_t)h1, (uint8_t)h2, (uint8_t)h3};
        const size_t cmdBytes = 4u + (isRead ? 0u : len);
        for (size_t i = 0; i < cmdBytes; ++i) {
            const uint32_t byte = (i < 4u) ? hdr[i] : (uint32_t)writeBuf[i - 4u];
            uint32_t word = (byte << kDpAuxDataOffset) & kDpAuxDataMask;
            word |= kDpAuxDataWrite;
            if (i == 0u) word |= kDpAuxDataIndexWrite;
            auxWrite(kDpAuxRegData, word);
        }

        auxWrite(kDpAuxRegTransCtrl, 0u);
        if (clearPhyAuxInterrupts() != DpAuxStatus::Ok) return noteOutcome(stats_, DpAuxStatus::BusError);
        if (acknowledgeAuxInterrupts(kDpIntrAuxAll) != DpAuxStatus::Ok) {
            return noteOutcome(stats_, DpAuxStatus::BusError);
        }

        uint32_t trans = kDpAuxTransCtrlGo;
        if (!native) {
            trans |= kDpAuxTransCtrlI2c | kDpAuxTransCtrlNoSendAddr;
            // QCOM Linux dp_aux_transfer(): no_send_addr=true for both
            // directions; no_send_stop=true for writes, false for reads.
            if (!isRead) trans |= kDpAuxTransCtrlNoSendStop;
        }
        auxWrite(kDpAuxRegTransCtrl, trans);
        ++stats_.attempts;
        if (native) { if (isRead) ++stats_.nativeReads; }
        else { if (isRead) ++stats_.i2cReads; else ++stats_.i2cWrites; }

        uint32_t status = 0;
        bool got = false;
        uint32_t elapsed = 0;
        for (;;) {
            const uint32_t raw = ahbRead(kDpAhbRegIntrStatus);
            if (raw == kMmioReadInvalid) return noteOutcome(stats_, DpAuxStatus::BusError);
            status = raw & kDpIntrAuxAll;
            if (status != 0u) { got = true; break; }
            if (elapsed >= cfg_.pollTimeoutUs) break;
            uint32_t step = (cfg_.pollStepUs == 0u) ? 1u : cfg_.pollStepUs;
            if (step > cfg_.pollTimeoutUs - elapsed) step = cfg_.pollTimeoutUs - elapsed;
            delayUs(step);
            elapsed += step;
        }
        if (!got) return noteOutcome(stats_, DpAuxStatus::Timeout);

        lastIsr_ = status;
        if (acknowledgeAuxInterrupts(status) != DpAuxStatus::Ok) {
            return noteOutcome(stats_, DpAuxStatus::BusError);
        }

        DpAuxStatus result = DpAuxStatus::ProtocolError;
        if ((status & kDpIntrAuxError) != 0u) {
            (void)clearPhyAuxInterrupts();
            result = DpAuxStatus::PhyError;
        } else if ((status & kDpIntrNackDefer) != 0u) {
            result = DpAuxStatus::Nack;
            if (cfg_.readAuxStatusForReply) {
                const uint32_t st = auxRead(kDpAuxRegStatus);
                if (st != kMmioReadInvalid) {
                    lastAuxStatus_ = st;
                    if ((st & kDpAuxStatusReplyMask) == kDpAuxStatusReplyDefer) result = DpAuxStatus::Defer;
                }
            }
        } else if ((status & kDpIntrWrongAddr) != 0u) {
            // Linux dp_aux_isr() maps WRONG_ADDR to DP_AUX_ERR_ADDR, which
            // dp_aux_transfer() reports as NACK. Keep the specific counter
            // but return the retryable NACK outcome.
            ++stats_.wrongAddr;
            result = DpAuxStatus::Nack;
        } else if ((status & kDpIntrTimeout) != 0u) {
            result = DpAuxStatus::Timeout;
        } else if (!native && (status & kDpIntrI2cNack) != 0u) {
            result = DpAuxStatus::Nack;
        } else if (!native && (status & kDpIntrI2cDefer) != 0u) {
            result = ((status & kDpIntrAuxXferDone) != 0u) ? DpAuxStatus::Nack : DpAuxStatus::Defer;
        } else if ((status & kDpIntrWrongDataCnt) != 0u) {
            ++stats_.wrongDataCount;
            result = DpAuxStatus::ProtocolError;
        } else if ((status & kDpIntrAuxXferDone) != 0u) {
            result = DpAuxStatus::Ok;
        }
        noteOutcome(stats_, result);

        if (result == DpAuxStatus::Ok && isRead) {
            return readFifo(readBuf, len);
        }
        return result;
    }

    // Bounded retry loop around transferOnce().
    DpAuxStatus transferWithRetry(bool native, bool isRead, uint32_t address,
                                  uint8_t *readBuf, const uint8_t *writeBuf, size_t len) {
        uint32_t deferLeft = cfg_.maxDeferRetries;
        uint32_t nackLeft = cfg_.maxNackRetries;
        uint32_t timeoutLeft = cfg_.maxTimeoutRetries;
        uint32_t phyLeft = cfg_.maxPhyErrorRetries;
        for (;;) {
            const DpAuxStatus rc = transferOnce(native, isRead, address, readBuf, writeBuf, len);
            if (rc == DpAuxStatus::Ok) return rc;
            if (rc == DpAuxStatus::Defer && deferLeft > 0u) {
                --deferLeft; ++stats_.retries;
                delayUs(cfg_.deferBackoffUs);
                continue;
            }
            if (rc == DpAuxStatus::Nack && nackLeft > 0u) {
                --nackLeft; ++stats_.retries;
                delayUs(cfg_.nackBackoffUs);
                continue;
            }
            if (rc == DpAuxStatus::Timeout && timeoutLeft > 0u) {
                --timeoutLeft; ++stats_.retries;
                if (resetController() != DpAuxStatus::Ok) return DpAuxStatus::BusError;
                (void)clearPhyAuxInterrupts();
                delayUs(cfg_.timeoutBackoffUs);
                continue;
            }
            if (rc == DpAuxStatus::PhyError && phyLeft > 0u) {
                --phyLeft; ++stats_.retries;
                if (resetController() != DpAuxStatus::Ok) return DpAuxStatus::BusError;
                (void)clearPhyAuxInterrupts();
                delayUs(cfg_.phyErrorBackoffUs);
                continue;
            }
            return rc;
        }
    }
};

// Convenience: parse helpers (pure, no bus).
inline bool dpDpcdLooksUsable(const DpDpcdInfo &d) {
    return d.valid && d.maxLaneCount != 0u;
}

} // namespace GaokunDp
