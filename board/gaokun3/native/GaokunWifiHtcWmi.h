/*
 * GaokunWifiHtcWmi.h — W5 WCN6855 HTC/WMI host wire model + minimal 802.11
 * Beacon/Probe-Response scanner. HOST-VERIFIED ONLY: no hardware driver lives here.
 *
 * Pure freestanding C++17 header (zero STL, zero heap allocation).
 * Grounded verbatim in Linux ath11k:
 *   - .local/refs/gaokun3-linux/drivers/net/wireless/ath/ath11k/{ce.c,htc.c,htc.h,wmi.c,wmi.h,hw.c,hw.h,core.c}
 *   - .local/refs/WCN6855-macOS/wifi/qwz/qwzreg.h (cross-check of packed WMI structs)
 *
 * Used by the opt-in W5a CE transport after the W4 WLAN_MODE response.
 * No network association or packet data path.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "GaokunWifiData.h"

namespace gaokun::wifi::w5 {

// ============================================================================
// 1. WCN6855 / QCA6390 Copy Engine (CE) Pipe Table (ath11k/ce.c)
// ============================================================================

// Linux pipe inventory. GaokunWifiCe.h binds only CE0, CE2 and CE3,
// with a smaller, 64-slot CE2 pair. No HTT data ring is created.
enum CeDirection : uint8_t {
    CeHostToTarget = 0U,
    CeTargetToHost = 1U,
};

struct CePipeSpec {
    uint8_t pipeId;
    CeDirection dir;
    uint16_t nEntries;
    uint16_t maxBufBytes;
    bool disableIntr;
};

static constexpr unsigned kWcn6855CePipeCount = 6U; // Active control/data pipes CE0..CE5
static constexpr CePipeSpec kWcn6855CePipes[kWcn6855CePipeCount] = {
    {0U, CeHostToTarget,   16U, 2048U, false}, // CE0: HTC ctrl TX
    {1U, CeTargetToHost,  512U, 2048U, false}, // CE1: HTT RX
    {2U, CeTargetToHost,  512U, 2048U, false}, // CE2: HTC ctrl + WMI RX
    {3U, CeHostToTarget,   32U, 2048U, false}, // CE3: WMI TX (mac0)
    {4U, CeHostToTarget, 2048U,  256U, true }, // CE4: HTT TX
    {5U, CeTargetToHost,  512U, 2048U, false}, // CE5: pktlog RX
};

// Simple lock-free power-of-two CE ring head/tail tracker (matches SRNG index math).
struct CeRingState {
    uint16_t size = 0U; // power of two
    uint16_t writeIdx = 0U;
    uint16_t readIdx = 0U;

    bool init(uint16_t nEntries) {
        if (nEntries < 2U || (nEntries & (nEntries - 1U)) != 0U) {
            return false;
        }
        size = nEntries;
        writeIdx = 0U;
        readIdx = 0U;
        return true;
    }

    uint16_t used() const { return static_cast<uint16_t>((writeIdx - readIdx) & (size - 1U)); }
    uint16_t freeSlots() const { return static_cast<uint16_t>((size - 1U) - used()); }

    bool (enqueue)(uint16_t *slotOut) {
        if (freeSlots() == 0U) return false;
        if (slotOut) *slotOut = writeIdx;
        writeIdx = static_cast<uint16_t>((writeIdx + 1U) & (size - 1U));
        return true;
    }

    bool (dequeue)(uint16_t *slotOut) {
        if (used() == 0U) return false;
        if (slotOut) *slotOut = readIdx;
        readIdx = static_cast<uint16_t>((readIdx + 1U) & (size - 1U));
        return true;
    }
};

// ============================================================================
// 2. Little-endian helpers
// ============================================================================

inline uint16_t getLe16(const uint8_t *p) {
    return static_cast<uint16_t>(uint32_t(p[0]) | (uint32_t(p[1]) << 8U));
}
inline uint32_t getLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) |
           (static_cast<uint32_t>(p[3]) << 24U);
}
inline void putLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
}
inline void putLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
}

// ============================================================================
// 3. HTC Framing & Control Messages (ath11k/htc.h)
// ============================================================================

static constexpr size_t kHtcHdrBytes = 8U;
static constexpr uint8_t kHtcEpCtrl = 0U;
static constexpr uint8_t kHtcMaxEndpoints = 9U; //EP0..EP8 (ath11k_htc_ep_id)
static constexpr uint8_t kHtcRxFlagTrailerPresent = 0x02U;
static constexpr uint8_t kHtcTxFlagNeedCreditUpdate = 0x01U;
static constexpr uint8_t kHtcRecordCredits = 1U;
static constexpr size_t kHtcRecordHdrBytes = 4U;
static constexpr size_t kHtcCreditReportBytes = 4U;
static constexpr uint16_t kHtcConnFlagRecvAllocMask = 0xFF00U;
static constexpr uint8_t kHtcConnFlagDisableCreditFlow = 0x08U;

// WCN6855 (qca6390-style) HTC parameters from Linux ath11k.
// htc.c forces total_transmit_credits to 1 when supports_shadow_regs is set
// (WCN6855/QCA6390) to prevent back-to-back WMI writes; the single WMI
// endpoint (WMI_HOST_HW_MODE_SINGLE, single_pdev_only) then receives its full
// allocation from ath11k_htc_setup_target_buffer_assignments().
static constexpr bool kWcn6855SupportsShadowRegs = true;
static constexpr uint32_t kWcn6855WmiEndpointCount = 1U;
static constexpr uint8_t kHtcCtrlTxCePipe = 0U;
static constexpr uint8_t kWmiTxCePipe = 3U;

inline uint16_t htcConnFlagsWithRecvAlloc(uint8_t txAlloc) {
    return static_cast<uint16_t>(static_cast<uint16_t>(txAlloc) << 8U);
}

enum HtcMsgId : uint16_t {
    HtcMsgReady = 1U,
    HtcMsgConnectService = 2U,
    HtcMsgConnectServiceResp = 3U,
    HtcMsgSetupComplete = 4U,
    HtcMsgSetupCompleteEx = 5U,
};

enum HtcSvcId : uint16_t {
    HtcSvcRsvdCtrl = 0x0001U,
    HtcSvcWmiControl = 0x0100U,
    HtcSvcHttData = 0x0300U,
};

enum HtcConnStatus : uint8_t {
    HtcConnSuccess = 0U,
    HtcConnNotFound = 1U,
    HtcConnFailed = 2U,
    HtcConnNoResources = 3U,
    HtcConnNoMoreEp = 4U,
};

struct HtcHdr {
    uint8_t endpointId;
    uint8_t flags;
    uint16_t payloadLen;
    uint8_t controlBytes0; // trailerLen on RX when kHtcRxFlagTrailerPresent is set
    uint8_t controlBytes1;
    uint16_t reserved;
};

inline size_t encodeHtcFrame(const HtcHdr &h, const uint8_t *payload,
                             size_t payloadLen, uint8_t *out, size_t outCap) {
    if (!out || payloadLen > 0xFFFFU || kHtcHdrBytes + payloadLen > outCap) {
        return 0U;
    }
    const uint32_t htcInfo = static_cast<uint32_t>(h.endpointId) |
                             (static_cast<uint32_t>(h.flags) << 8U) |
                             (static_cast<uint32_t>(payloadLen) << 16U);
    const uint32_t ctrlInfo = static_cast<uint32_t>(h.controlBytes0) |
                              (static_cast<uint32_t>(h.controlBytes1) << 8U) |
                              (static_cast<uint32_t>(h.reserved) << 16U);
    putLe32(out + 0U, htcInfo);
    putLe32(out + 4U, ctrlInfo);
    if (payloadLen > 0U && payload) {
        memcpy(out + kHtcHdrBytes, payload, payloadLen);
    }
    return kHtcHdrBytes + payloadLen;
}

inline bool decodeHtcFrame(const uint8_t *in, size_t inLen, HtcHdr &h,
                           const uint8_t **payloadOut, size_t *payloadLenOut,
                           const uint8_t **trailerOut, size_t *trailerLenOut) {
    if (!in || inLen < kHtcHdrBytes) return false;
    const uint32_t htcInfo = getLe32(in + 0U);
    const uint32_t ctrlInfo = getLe32(in + 4U);
    h.endpointId = static_cast<uint8_t>(htcInfo & 0xFFU);
    h.flags = static_cast<uint8_t>((htcInfo >> 8U) & 0xFFU);
    h.payloadLen = static_cast<uint16_t>((htcInfo >> 16U) & 0xFFFFU);
    h.controlBytes0 = static_cast<uint8_t>(ctrlInfo & 0xFFU);
    h.controlBytes1 = static_cast<uint8_t>((ctrlInfo >> 8U) & 0xFFU);
    h.reserved = static_cast<uint16_t>((ctrlInfo >> 16U) & 0xFFFFU);

    if (static_cast<size_t>(h.payloadLen) > inLen - kHtcHdrBytes) {
        return false;
    }
    size_t trLen = 0U;
    if ((h.flags & kHtcRxFlagTrailerPresent) != 0U) {
        trLen = h.controlBytes0;
        // Linux htc.c rejects trailers smaller than one record header or
        // larger than the payload (RX flag is ATH11K_HTC_FLAG_TRAILER_PRESENT).
        if (trLen < kHtcRecordHdrBytes || trLen > h.payloadLen) {
            return false;
        }
    } else if (h.controlBytes0 != 0U) {
        // controlBytes0 is only meaningful as trailer length when flagged.
        return false;
    }
    const size_t bodyLen = static_cast<size_t>(h.payloadLen) - trLen;
    if (payloadOut) *payloadOut = in + kHtcHdrBytes;
    if (payloadLenOut) *payloadLenOut = bodyLen;
    if (trailerOut) *trailerOut = (trLen > 0U) ? (in + kHtcHdrBytes + bodyLen) : nullptr;
    if (trailerLenOut) *trailerLenOut = trLen;
    return true;
}

struct HtcReadyInfo {
    uint16_t creditCount;
    uint16_t creditSize;
    uint8_t maxEndpoints;
    uint8_t htcVersion;
    uint8_t maxMsgsPerBundle;
};

inline bool decodeHtcReady(const uint8_t *body, size_t len, HtcReadyInfo &out) {
    if (!body || len < 8U) return false;
    const uint32_t w0 = getLe32(body + 0U);
    const uint32_t w1 = getLe32(body + 4U);
    if ((w0 & 0xFFFFU) != HtcMsgReady) return false;
    out = {};
    out.creditCount = static_cast<uint16_t>((w0 >> 16U) & 0xFFFFU);
    out.creditSize = static_cast<uint16_t>(w1 & 0xFFFFU);
    out.maxEndpoints = static_cast<uint8_t>((w1 >> 16U) & 0xFFU);
    if (len >= 12U) {
        const uint32_t w2 = getLe32(body + 8U);
        out.htcVersion = static_cast<uint8_t>(w2 & 0xFFU);
        out.maxMsgsPerBundle = static_cast<uint8_t>((w2 >> 8U) & 0xFFU);
    }
    return true;
}

inline size_t encodeHtcConnectService(uint16_t svcId, uint16_t connFlags,
                                      uint8_t *out, size_t outCap,
                                      uint8_t controlSeq = 0U) {
    uint8_t body[8];
    putLe32(body + 0U, static_cast<uint32_t>(HtcMsgConnectService) |
                       (static_cast<uint32_t>(svcId) << 16U));
    putLe32(body + 4U, static_cast<uint32_t>(connFlags));
    HtcHdr h{};
    h.endpointId = kHtcEpCtrl;
    h.controlBytes1 = controlSeq;
    return encodeHtcFrame(h, body, sizeof(body), out, outCap);
}

struct HtcConnectResp {
    uint16_t svcId;
    uint8_t status;
    uint8_t endpointId;
    uint16_t maxMsgSize;
};

inline bool decodeHtcConnectResp(const uint8_t *body, size_t len, HtcConnectResp &out) {
    if (!body || len < 12U) return false; // sizeof(ath11k_htc_conn_svc_resp)
    const uint32_t w0 = getLe32(body + 0U);
    const uint32_t w1 = getLe32(body + 4U);
    if ((w0 & 0xFFFFU) != HtcMsgConnectServiceResp) return false;
    out.svcId = static_cast<uint16_t>((w0 >> 16U) & 0xFFFFU);
    out.status = static_cast<uint8_t>(w1 & 0xFFU);
    out.endpointId = static_cast<uint8_t>((w1 >> 8U) & 0xFFU);
    out.maxMsgSize = static_cast<uint16_t>((w1 >> 16U) & 0xFFFFU);
    return true;
}

inline size_t encodeHtcSetupCompleteEx(uint32_t setupFlags, uint8_t maxBundleRecv,
                                       uint8_t *out, size_t outCap,
                                       uint8_t controlSeq = 0U) {
    uint8_t body[12];
    putLe32(body + 0U, static_cast<uint32_t>(HtcMsgSetupCompleteEx));
    putLe32(body + 4U, setupFlags);
    putLe32(body + 8U, static_cast<uint32_t>(maxBundleRecv));
    HtcHdr h{};
    h.endpointId = kHtcEpCtrl;
    h.controlBytes1 = controlSeq;
    return encodeHtcFrame(h, body, sizeof(body), out, outCap);
}

// Build an HTC frame for send. Linux sets NEED_CREDIT_UPDATE only on endpoints
// whose TX credit flow is enabled, and always stamps controlBytes1 with the
// endpoint's u8 seq_no (including credit-flow-disabled EP0).
inline size_t encodeHtcTxFrame(uint8_t endpointId, bool creditFlowEnabled,
                               uint8_t seqNo, const uint8_t *payload,
                               size_t payloadLen, uint8_t *out, size_t outCap) {
    HtcHdr h{};
    h.endpointId = endpointId;
    h.flags = creditFlowEnabled ? kHtcTxFlagNeedCreditUpdate : 0U;
    h.controlBytes1 = seqNo;
    return encodeHtcFrame(h, payload, payloadLen, out, outCap);
}

// Number of HTC credits for the complete frame (header included), rounded up.
// Linux ath11k_htc_send(): DIV_ROUND_UP(skb->len, target_credit_size).
inline bool htcCreditsNeeded(size_t frameBytes, uint32_t creditSizeBytes,
                             uint32_t &creditsOut) {
    if (creditSizeBytes == 0U || frameBytes == 0U) return false;
    const size_t q = frameBytes / creditSizeBytes;
    const uint32_t r = static_cast<uint32_t>(frameBytes % creditSizeBytes);
    if (q > 0xFFFFFFFFU) return false;
    const size_t total = q + (r != 0U ? 1U : 0U);
    if (total > 0xFFFFFFFFU) return false;
    creditsOut = static_cast<uint32_t>(total);
    return true;
}

// ============================================================================
// 4. WMI Unified TLV Codec & Control Messages (ath11k/wmi.h)
// ============================================================================

static constexpr size_t kWmiCmdHdrBytes = 4U;
static constexpr size_t kWmiTlvHdrBytes = 4U;

constexpr uint32_t wmiGrpCmd(uint32_t grp) { return (grp << 12U) | 0x1U; }

enum WmiCmdId : uint32_t {
    WmiCmdInit = 0x0001U,
    WmiCmdStartScan = wmiGrpCmd(0x3U),  // 0x3001
    WmiCmdStopScan = wmiGrpCmd(0x3U) + 1U,
    WmiCmdVdevCreate = wmiGrpCmd(0x5U), // 0x5001
};

enum WmiEventId : uint32_t {
    WmiEvtServiceReady = 0x0001U,
    WmiEvtReady = 0x0002U,
    WmiEvtServiceAvailable = 0x0003U,
    WmiEvtScan = wmiGrpCmd(0x3U),         // 0x3001
    WmiEvtServiceReadyExt = wmiGrpCmd(0x4U) + 8U,
    // Enum wmi_tlv_event_id: ... RAP_INFO(0x4020), CHAN_RF_CHARACTERIZATION_INFO
    // (0x4021), SERVICE_READY_EXT2(0x4022). wmiGrpCmd(4) is 0x4001, so the
    // EXT2 offset is +0x21; do not emit 0x4021 or 0x4023.
    WmiEvtServiceReadyExt2 = wmiGrpCmd(0x4U) + 0x21U, // 0x4022 / 16418
    WmiEvtMgmtRx = wmiGrpCmd(0x7U),       // 0x7001
};

enum WmiTlvTag : uint16_t {
    WmiTagArrayUint32 = 16U,
    WmiTagArrayByte = 17U,
    WmiTagArrayStruct = 18U,
    WmiTagArrayFixedStruct = 19U,
    WmiTagServiceReadyEvent = 32U,
    WmiTagReadyEvent = 35U,
    WmiTagScanEvent = 36U,
    WmiTagMgmtRxHdr = 44U,
    WmiTagInitCmd = 74U,
    WmiTagResourceConfig = 75U,
    WmiTagStartScanCmd = 77U,
    WmiTagServiceReadyExtEvent = 428U,
    WmiTagServiceAvailableEvent = 559U,
};

// Wire sizes from ath11k wmi.h; these are the minimum accepted TLV lengths.
static constexpr size_t kWmiServiceReadyBytes = 128U;
static constexpr size_t kWmiServiceBitmapBytes = 128U;
static constexpr size_t kWmiServiceReadyExtBytes = 76U;
static constexpr size_t kWmiServiceAvailableBytes = 20U;
static constexpr size_t kWmiReadyMinBytes = 52U;
static constexpr size_t kWmiMgmtRxHdrBytes = 68U;
static constexpr size_t kWmiScanEventBytes = 28U;
static constexpr size_t kWmiResourceConfigBytes = 292U;
static constexpr uint16_t kWmiResourceConfigLen = 288U; // excludes TLV header

// Service bitmap indices (ath11k wmi.h WMI_TLV_SERVICE_*).
static constexpr uint32_t kWmiServiceBssChannelInfo64 = 88U;
static constexpr uint32_t kWmiServiceExtMsg = 77U;
static constexpr uint32_t kWmiServiceExt2Msg = 220U;
static constexpr uint32_t kWmiServiceRegCcExt = 281U;

inline bool wmiServiceAdvertised(const bool (&services)[384], uint32_t service) {
    return service < 384U && services[service];
}

inline uint32_t makeWmiTlvHdr(uint16_t tag, uint16_t len) {
    return (static_cast<uint32_t>(tag) << 16U) | static_cast<uint32_t>(len);
}

class WmiTlvWriter {
public:
    WmiTlvWriter(uint8_t *buf, size_t cap) : buf_(buf), cap_(cap) {}

    bool ok() const { return !overflow_; }
    size_t size() const { return pos_; }

    bool putTlv(uint16_t tag, const void *payload, uint16_t len) {
        // ath11k_wmi_tlv_iter() advances header+len exactly; there is no
        // implicit 4-byte padding between TLVs (e.g. a 6-byte BSSID array is
        // followed immediately by the extra-IE TLV).
        if (overflow_ || !buf_ || pos_ + kWmiTlvHdrBytes + len > cap_) {
            overflow_ = true;
            return false;
        }
        putLe32(buf_ + pos_, makeWmiTlvHdr(tag, len));
        pos_ += kWmiTlvHdrBytes;
        if (len > 0U && payload) {
            memcpy(buf_ + pos_, payload, len);
        }
        pos_ += len;
        return true;
    }

private:
    uint8_t *buf_;
    size_t cap_;
    size_t pos_ = 0U;
    bool overflow_ = false;
};

struct WmiTlvView {
    uint16_t tag;
    uint16_t len;
    const uint8_t *data;
};

class WmiTlvReader {
public:
    WmiTlvReader(const uint8_t *buf, size_t len) : buf_(buf), len_(len) {}

    bool next(WmiTlvView &out) {
        if (!buf_ || pos_ >= len_) return false;
        if (len_ - pos_ < kWmiTlvHdrBytes) {
            malformed_ = true;
            pos_ = len_;
            return false;
        }
        const uint32_t hdr = getLe32(buf_ + pos_);
        pos_ += kWmiTlvHdrBytes;
        const uint16_t tag = static_cast<uint16_t>((hdr >> 16U) & 0xFFFFU);
        const uint16_t len = static_cast<uint16_t>(hdr & 0xFFFFU);
        if (static_cast<size_t>(len) > len_ - pos_) {
            malformed_ = true;
            pos_ = len_;
            return false;
        }
        out.tag = tag;
        out.len = len;
        out.data = buf_ + pos_;
        pos_ += len;
        return true;
    }

    bool malformed() const { return malformed_; }

private:
    const uint8_t *buf_;
    size_t len_;
    size_t pos_ = 0U;
    bool malformed_ = false;
};

// Build the exact 292-byte struct wmi_resource_config from the WCN6855/QCA6390
// defaults in ath11k_init_wmi_config_qca6390() + ath11k_wmi_copy_resource_config().
// numRfChains comes from wmi_service_ready_event::num_rf_chains. This is only a
// byte-layout codec: no WMI_INIT is claimable as hardware-valid until the real
// target caps have been observed and the firmware is actually accepting WMI.
inline bool buildWmiResourceConfig(uint32_t numRfChains, bool regCcExtSupported,
                                   uint8_t *out, size_t outCap) {
    if (!out || outCap < kWmiResourceConfigBytes || numRfChains == 0U || numRfChains > 31U) {
        return false;
    }
    memset(out, 0, kWmiResourceConfigBytes);
    putLe32(out + 0U, makeWmiTlvHdr(WmiTagResourceConfig, kWmiResourceConfigLen));
    uint8_t *cfg = out + kWmiTlvHdrBytes; // 288-byte TLV payload
    const uint32_t chainMask = (1U << numRfChains) - 1U;
    putLe32(cfg + 0U, 4U);       // num_vdevs (WCN6855 hw_params.num_vdevs)
    putLe32(cfg + 4U, 16U);      // num_peers (qca6390 init config, not hw_params.num_peers)
    putLe32(cfg + 8U, 3U);       // num_offload_peers
    putLe32(cfg + 12U, 3U);      // num_offload_reorder_buffs
    putLe32(cfg + 16U, 2U);      // num_peer_keys = TARGET_NUM_PEER_KEYS
    putLe32(cfg + 20U, 32U);     // num_tids
    putLe32(cfg + 24U, 16U);     // ast_skid_limit = TARGET_AST_SKID_LIMIT
    putLe32(cfg + 28U, chainMask);
    putLe32(cfg + 32U, chainMask);
    putLe32(cfg + 36U, 100U);    // rx_timeout_pri[0] = TARGET_RX_TIMEOUT_LO_PRI
    putLe32(cfg + 40U, 100U);
    putLe32(cfg + 44U, 100U);
    putLe32(cfg + 48U, 40U);     // rx_timeout_pri[3] = TARGET_RX_TIMEOUT_HI_PRI
    putLe32(cfg + 52U, 1U);      // rx_decap_mode = TARGET_DECAP_MODE_NATIVE_WIFI
    putLe32(cfg + 56U, 4U);      // scan_max_pending_req
    putLe32(cfg + 60U, 3U);      // bmiss_offload_max_vdev
    putLe32(cfg + 64U, 3U);      // roam_offload_max_vdev
    putLe32(cfg + 68U, 8U);      // roam_offload_max_ap_profiles
    // num_mcast_groups, num_mcast_table_elems, mcast2ucast_mode = 0
    putLe32(cfg + 84U, 1024U);   // tx_dbg_log_size
    // num_wds_entries, dma_burst_size, mac_aggr_delim, rx_skip_defrag..., vow_config = 0
    putLe32(cfg + 108U, 2U);     // gtk_offload_max_vdev
    putLe32(cfg + 112U, 0x400U); // num_msdu_desc
    putLe32(cfg + 116U, 0xAU);   // max_frag_entries
    putLe32(cfg + 120U, 1U);     // num_tdls_vdevs
    putLe32(cfg + 124U, 8U);     // num_tdls_conn_table_entries
    putLe32(cfg + 128U, 2U);     // beacon_tx_offload_max_vdev
    putLe32(cfg + 132U, 0x20U);  // num_multicast_filter_entries
    putLe32(cfg + 136U, 0x16U);  // num_wow_filters
    // num_keep_alive_pattern and the remaining qca6390-default fields stay 0.
    putLe32(cfg + 172U, 0x20U);  // flag1 = WMI_RSRC_CFG_FLAG1_BSS_CHANNEL_INFO_64
    putLe32(cfg + 212U, 1U);     // use_pdev_id
    putLe32(cfg + 268U, 0x200U); // flags2 = WMI_RSRC_CFG_FLAG2_CALC_NEXT_DTIM_COUNT_SET
    putLe32(cfg + 272U, regCcExtSupported ? 0x10U : 0U); // host_service_flags bit4
    return true;
}

// ============================================================================
// 5. 802.11 Beacon / Probe-Response Frame Parser (Zero-Allocation)
// ============================================================================

struct BssEntry {
    uint8_t bssid[6];
    char ssid[33];
    uint8_t ssidLen;
    uint8_t channel;
    uint16_t freqMhz;
    int16_t rssiDbm;
    bool privacy;
    bool hasRsn; // WPA2/WPA3 RSN IE (tag 48)
};

inline bool parseBeaconOrProbeResp(const uint8_t *frame, size_t frameLen,
                                   uint16_t freqMhz, int16_t rssiDbm,
                                   BssEntry &out) {
    // 802.11 Mgmt header = 24 B, Fixed params (timestamp 8 + interval 2 + capab 2) = 12 B
    if (!frame || frameLen < 36U) return false;
    const uint16_t fc = getLe16(frame + 0U);
    const uint8_t ftype = static_cast<uint8_t>((fc >> 2U) & 0x3U);
    const uint8_t subtype = static_cast<uint8_t>((fc >> 4U) & 0xFU);
    // Management frame (type=0): Beacon (subtype=8) or Probe Response (subtype=5)
    if (ftype != 0U || (subtype != 8U && subtype != 5U)) return false;

    out = {};
    memcpy(out.bssid, frame + 16U, 6U); // Addr3 = BSSID
    out.freqMhz = freqMhz;
    out.rssiDbm = rssiDbm;
    // A 5 GHz beacon need not include a DS Parameter Set IE.
    if ((freqMhz>=5180 && freqMhz<=5240) || freqMhz==5745) out.channel=uint8_t((freqMhz-5000)/5);
    if (freqMhz>=2412 && freqMhz<=2462) out.channel=uint8_t((freqMhz-2407)/5);
    const uint16_t capInfo = getLe16(frame + 34U);
    out.privacy = ((capInfo & 0x0010U) != 0U);

    // Parse tagged Information Elements starting at offset 36
    size_t pos = 36U;
    while (pos + 2U <= frameLen) {
        const uint8_t ieId = frame[pos];
        const uint8_t ieLen = frame[pos + 1U];
        pos += 2U;
        if (ieLen > frameLen - pos) {
            return false; // truncated IE
        }
        if (ieId == 0U) { // SSID
            if (ieLen > 32U) return false;
            const uint8_t copyLen = ieLen;
            if (copyLen > 0U) {
                memcpy(out.ssid, frame + pos, copyLen);
            }
            out.ssid[copyLen] = '\0';
            out.ssidLen = copyLen;
        } else if (ieId == 3U && ieLen == 1U) { // DS Parameter Set (channel)
            out.channel = frame[pos];
        } else if (ieId == 48U && ieLen >= 2U) { // RSN (WPA2/WPA3)
            out.hasRsn = true;
        }
        pos += ieLen;
    }
    return true;
}

// ============================================================================
// 6. Deterministic W5 HTC + WMI Control Session State Machine
// ============================================================================

enum class W5Stage : uint8_t {
    Idle = 0,
    WaitHtcReady,
    WaitHttConnectResp,
    WaitWmiConnectResp,
    WaitWmiServiceReady,
    WaitWmiServiceReadyExt,
    WaitWmiServiceReadyExt2,
    WaitWmiReady,
    Ready,
    Failed,
};

struct W5Packet {
    uint8_t cePipe = 0U;
    size_t len = 0U;
    uint8_t bytes[2048] = {};
};

inline uint32_t htcCreditsAddSaturating(uint32_t credits, uint32_t delta) {
    return (delta > 0xFFFFFFFFU - credits) ? 0xFFFFFFFFU : credits + delta;
}

// Deterministic HTC/WMI control-plane model for WCN6855. It encodes and checks
// protocol bytes only. CE SRNG/DMA programming, QMI memory and
// AUTH are outside this header; WMI Ready does NOT mean a usable interface.
class W5ControlSession {
public:
    // The caller copies validated fields synchronously, before CE2 reuse.
    void (*heard)(const uint8_t *,const char *,unsigned,unsigned,int,unsigned,unsigned,
                  const uint8_t *,unsigned)=nullptr;
    static constexpr size_t kMaxScanResults = 32U;
    static constexpr uint32_t kHtcMaxLen = 4096U;

    // supportsShadowRegs=true is the real WCN6855 profile. false is only for
    // exercising the generic multi-credit arithmetic against a fake target.
    void reset(bool supportsShadowRegs = true) {
        stage_ = W5Stage::WaitHtcReady;
        shadowRegs_ = supportsShadowRegs;
        wmiEp_ = httEp_ = 0U;
        htc_ = {};
        wmiMax_ = 0;
        scanStarted_ = false;
        scanReason_ = UINT32_MAX;
        readyStatus_ = UINT32_MAX;
        hdrDrops_ = 0;
        ext_ = ext2_ = false;
        phyPdev_ = UINT32_MAX;
        txCredits_ = 0U;
        creditSize_ = 0U;
        numRfChains_ = 0U;
        numMemReqs_ = 0U;
        fwBuildVer_ = 0U;
        memset(macAddr_, 0, sizeof(macAddr_));
        memset(txSeq_, 0, sizeof(txSeq_));
        memset(services_, 0, sizeof(services_));
        pendingKind_ = PendingKind::None;
        pendingCredits_ = 0U;
        initReady_ = false;
        scanCount_ = 0U;
        scanActive_ = false;
        scanCompleted_ = false;
        activeScanId_ = 0U;
        activeScanVdevId_ = 0U;
        activeScanReqId_ = 0U;
        memset(scanResults_, 0, sizeof(scanResults_));
    }

    W5Stage stage() const { return stage_; }
    const HtcReadyInfo &htc() const { return htc_; }
    uint8_t httEndpoint() const { return httEp_; }
    uint16_t wmiMax() const { return wmiMax_; }
    bool extSeen() const { return ext_; }
    bool ext2Seen() const { return ext2_; }
    uint32_t phyPdev() const { return phyPdev_; }
    bool scanStarted() const { return scanStarted_; }
    uint32_t scanReason() const { return scanReason_; }
    uint32_t readyStatus() const { return readyStatus_; }
    uint32_t hdrDrops() const { return hdrDrops_; }
    uint8_t wmiEndpoint() const { return wmiEp_; }
    uint32_t txCredits() const { return txCredits_; }
    uint32_t creditSize() const { return creditSize_; }
    uint32_t numRfChains() const { return numRfChains_; }
    uint32_t hostMemReqsReported() const { return numMemReqs_; }
    uint32_t fwBuildVersion() const { return fwBuildVer_; }
    const uint8_t *macAddr() const { return macAddr_; }
    uint8_t txSeq(uint8_t endpointId) const {
        return endpointId < kHtcMaxEndpoints ? txSeq_[endpointId] : 0U;
    }
    bool serviceAdvertised(uint32_t service) const { return wmiServiceAdvertised(services_, service); }
    bool txPending() const { return pendingKind_ != PendingKind::None; }
    bool scanActive() const { return scanActive_; }
    bool scanCompleted() const { return scanCompleted_; }
    uint32_t activeScanId() const { return activeScanId_; }
    uint32_t activeScanVdevId() const { return activeScanVdevId_; }
    uint32_t activeScanReqId() const { return activeScanReqId_; }
    size_t scanResultCount() const { return scanCount_; }
    const BssEntry &scanResult(size_t i) const { return scanResults_[i]; }

    // Feed a complete inbound HTC frame from CE1 (HTC ctrl) or CE2 (WMI RX).
    // Trailer-only frames are valid. Malformed trailers are rejected atomically,
    // without applying any credit record from that trailer.
    // The observer borrows the validated HTC payload until CE2 recycles it.
    struct Received { const uint8_t *wmi=nullptr; size_t len=0; };
    bool onRxHtcFrame(const uint8_t *frame, size_t len, W5Packet &txOut, Received *event=nullptr) {
        if(event)*event={};
        txOut.len = 0U;
        if (stage_ == W5Stage::Failed) return false;

        HtcHdr h{};
        const uint8_t *payload = nullptr;
        size_t payloadLen = 0U;
        const uint8_t *trailer = nullptr;
        size_t trailerLen = 0U;
        if (!decodeHtcFrame(frame, len, h, &payload, &payloadLen, &trailer, &trailerLen)) {
            return false;
        }
        if (h.endpointId >= kHtcMaxEndpoints) return false;
        if (static_cast<size_t>(h.payloadLen) + kHtcHdrBytes > kHtcMaxLen) return false;

        if (trailer && trailerLen > 0U) {
            if (!processTrailerCredits(trailer, trailerLen)) return false;
        }
        // Linux trims the trailer and drops a zero-length packet that carried
        // only trailer records. No empty control/event payload is dispatched.
        if (payloadLen == 0U) return true;

        if (h.endpointId == kHtcEpCtrl) {
            return handleHtcCtrl(payload, payloadLen, txOut);
        }
        if (h.endpointId == wmiEp_ && wmiEp_ != 0U) {
            const bool eligible=event && stage_==W5Stage::Ready;
            if(!handleWmiEvent(payload,payloadLen,txOut))return false;
            if(eligible)*event={payload,payloadLen};
            return true;
        }
        return true;
    }

    // Report the CE enqueue result for the last packet produced by this
    // session. Unreported packets stay pending so another command cannot
    // overwrite the reservation. Failure restores credits but, like Linux
    // ath11k_htc_send(), does NOT roll back the already incremented seq_no.
    bool completeTx(bool queuedSuccessfully) {
        if (pendingKind_ == PendingKind::None) return false;
        const PendingKind kind = pendingKind_;
        const uint32_t reserved = pendingCredits_;
        pendingKind_ = PendingKind::None;
        pendingCredits_ = 0U;
        if (!queuedSuccessfully) {
            txCredits_ = htcCreditsAddSaturating(txCredits_, reserved);
            if (kind == PendingKind::HtcControl) {
                stage_ = W5Stage::Failed;
            } else if (kind == PendingKind::WmiInit) {
                // HTC rolled its reservation back; the outer WMI command may be
                // retried manually while borrowing the already parsed caps.
                stage_ = W5Stage::WaitWmiServiceReady;
                initReady_ = true;
            } else if (kind == PendingKind::WmiStartScan) {
                scanActive_ = false;
                scanCompleted_ = false;
            }
        }
        return true;
    }

    // Retry WMI_INIT after a reported TX failure (or insufficient credits).
    bool retryWmiInit(W5Packet &txOut) {
        if (!initReady_ || txPending() ||
            !(stage_ == W5Stage::WaitWmiServiceReady || stage_ == W5Stage::WaitWmiServiceReadyExt ||
              stage_ == W5Stage::WaitWmiServiceReadyExt2)) return false;
        txOut.len = 0U;
        return sendWmiInit(txOut);
    }

    // ath11k_wmi_set_hw_mode, single_pdev_only WCN6855 with two RX MACs.
    bool buildDbs(W5Packet &out) {
        if(stage_!=W5Stage::Ready || !httEp_ || scanActive_ || scanCompleted_)return false;
        uint8_t cmd[20]{};
        putLe32(cmd,0x401e);
        putLe32(cmd+4,(515U<<16)|12U);
        putLe32(cmd+12,1U); // WMI_HOST_HW_MODE_DBS, pdev=SOC, no band map
        return emitWmi(cmd,sizeof(cmd),out,PendingKind::WmiConfig);
    }

    bool stationCommand(const uint8_t *cmd,size_t len,W5Packet &out) {
        if(stage_!=W5Stage::Ready || !scanCompleted_ || scanActive_ || scanReason_ ||
           !cmd || len<4)return false;
        switch (getLe32(cmd)) {
        case GkWifiData::kWmiCmdVdevInstallKey:
            return len==128 && emitWmi(cmd,len,out,PendingKind::WmiConfig);
        case GkWifiData::kWmiCmdPeerSetParam:
            return len==28 && getLe32(cmd+20)==3 && getLe32(cmd+24)==1 &&
                   emitWmi(cmd,len,out,PendingKind::WmiConfig);
        case GkWifiData::kWmiCmdVdevSetParam:
        case GkWifiData::kWmiCmdPeerCreate:
        case GkWifiData::kWmiCmdVdevStartRequest:
        case GkWifiData::kWmiCmdPeerAssoc:
        case GkWifiData::kWmiCmdVdevUp:
        case 0x7008:
            return emitWmi(cmd,len,out,PendingKind::WmiConfig);
        default: return false;
        }
    }

    // Only passive, non-DFS channels are admitted by this control path.
    bool buildChannelList(const uint32_t *freq, unsigned count, W5Packet &out) {
        if (stage_ != W5Stage::Ready || scanActive_ || !freq || !count || count > 32) return false;
        uint8_t buf[24+28*32]{};
        putLe32(buf, 0x3003);
        putLe32(buf+4, makeWmiTlvHdr(79, 12));
        putLe32(buf+8, count); // flags=0, pdev_id=0 (WMI_PDEV_ID_SOC)
        // wmi.c ath11k_wmi_send_scan_chan_list_cmd subtracts TLV_HDR_SIZE.
        putLe32(buf+20, makeWmiTlvHdr(WmiTagArrayStruct, uint16_t(count*28-4)));
        for (unsigned i=0; i<count; ++i) {
            const uint32_t f=freq[i];
            const bool low=f>=2412 && f<=2462 && (f-2412)%5==0;
            if (!low && f!=5745 && !(f>=5180 && f<=5240 && (f-5180)%20==0)) return false;
            uint8_t *c=buf+24+28*i;
            putLe32(c, makeWmiTlvHdr(80,24));
            putLe32(c+4,f);
            putLe32(c+8,f);
            putLe32(c+16,0x80U | unsigned(low)); // passive 20 MHz
            putLe32(c+20,0x00141400);
            putLe32(c+24,0x00001400);
        }
        return emitWmi(buf,24+28*count,out,PendingKind::WmiConfig);
    }

    bool buildSta(W5Packet &out) {
        if (stage_ != W5Stage::Ready || scanActive_ || (macAddr_[0]&1)) return false;
        uint8_t any=0;
        for (auto v : macAddr_) any |= v;
        if (!any) return false;
        uint8_t buf[80];
        const auto len=GkWifiData::buildVdevCreateCmd(buf,sizeof(buf),0,0,macAddr_,numRfChains_>1?2:1);
        return len==sizeof(buf) && emitWmi(buf,len,out,PendingKind::WmiConfig);
    }

    bool buildStartScan(uint32_t scanId, uint32_t vdevId,
                        const uint32_t *chanFreqsMhz, uint32_t numChans,
                        W5Packet &txOut, bool activeProbe = false) {
#if defined(KERNEL) || defined(GK3_MAIN)
        // Preserve the legacy wire fixture on hosts only.
        if (activeProbe) return false;
#endif
        if (stage_ != W5Stage::Ready || txPending() || scanActive_ ||
            numChans == 0U || numChans > 32U || !chanFreqsMhz) {
            return false;
        }
        for (uint32_t i = 0U; i < numChans; ++i) {
            if (chanFreqsMhz[i] == 0U || chanFreqsMhz[i] > 0xFFFFU) return false;
        }
        txOut.len = 0U; // do not clobber a still-pending output packet on precondition failure

        uint8_t wmiBuf[512];
        putLe32(wmiBuf + 0U, WmiCmdStartScan);
        WmiTlvWriter tw(wmiBuf + kWmiCmdHdrBytes, sizeof(wmiBuf) - kWmiCmdHdrBytes);

        // struct wmi_start_scan_cmd (ath11k wmi.h:3278, QWZ qwzreg.h:3293) is
        // packed and contains its own 4-byte tlv_header, so the TLV payload is
        // exactly 156 bytes and the wire TLV is 160 bytes (header + payload).
        // Offsets below are relative to the TLV payload (after its 4-byte
        // header). num_chan is payload +64 = wire +68. The critical detail is
        // wmi_mac_addr: union { u8 addr[6]; struct { u32 word0; u32 word1; }; }
        // is 8 bytes, not 6. mac_addr/mac_mask therefore occupy +84..+99,
        // ie_bitmap starts at +100, num_vendor_oui is +132 and
        // scan_ctrl_flags_ext is +136, followed by the dwell fields at
        // +140/+144/+148 and scan_start_offset at +152. The earlier 152-B
        // payload layout (ext at +132) overwrote num_vendor_oui; the 120-B
        // review summary also matches no local upstream struct and is not used.
        uint8_t fixed[156] = {};
        const uint32_t reqId = 1U; // ath11k_wmi_start_scan_init(): scan_req_id = 1
        const uint32_t ctrlFlags = 0x10U | 0x20U | (activeProbe ? 0U : 0x01U);
        putLe32(fixed + 0U, scanId);
        putLe32(fixed + 4U, reqId);
        putLe32(fixed + 8U, vdevId);
        putLe32(fixed + 12U, 1U);       // WMI_SCAN_PRIORITY_LOW
        putLe32(fixed + 16U, 0x1FU);    // STARTED|COMPLETED|BSS_CHANNEL|FOREIGN_CHAN|DEQUEUED
        putLe32(fixed + 20U, 50U);      // dwell_time_active
        putLe32(fixed + 24U, 150U);     // dwell_time_passive
        putLe32(fixed + 28U, 50U);      // min_rest_time
        putLe32(fixed + 32U, 500U);     // max_rest_time
        // repeat_probe_time, probe_spacing_time, idle_time = 0
        putLe32(fixed + 48U, 20000U);   // max_scan_time
        putLe32(fixed + 52U, 5U);       // probe_delay
        putLe32(fixed + 56U, ctrlFlags); // scan_ctrl_flags
        // burst_duration = 0
        putLe32(fixed + 64U, numChans);
        putLe32(fixed + 68U, 1U);       // num_bssid (broadcast wildcard below)
        putLe32(fixed + 72U, activeProbe ? 1U : 0U); // num_ssids
        // ie_len (+76), n_probes (+80), mac_addr (+84..91), mac_mask (+92..99)
        // and ie_bitmap[8] (+100..131) stay zero.
        putLe32(fixed + 132U, 0U);      // num_vendor_oui (must not be overwritten by ext flags)
        putLe32(fixed + 136U, serviceAdvertised(263U) ? 0x800U : 0U); // scan_ctrl_flags_ext
        putLe32(fixed + 140U, 0U);      // dwell_time_active_2g
        putLe32(fixed + 144U, 40U);     // dwell_time_active_6g
        putLe32(fixed + 148U, 30U);     // dwell_time_passive_6g
        putLe32(fixed + 152U, 0U);      // scan_start_offset
        if (!tw.putTlv(WmiTagStartScanCmd, fixed, sizeof(fixed))) return false;

        uint8_t chanBytes[32U * 4U] = {};
        for (uint32_t i = 0U; i < numChans; ++i) {
            putLe32(chanBytes + i * 4U, chanFreqsMhz[i]);
        }
        if (!tw.putTlv(WmiTagArrayUint32, chanBytes, static_cast<uint16_t>(numChans * 4U))) {
            return false;
        }
        uint8_t ssidBytes[36] = {};
        if (!tw.putTlv(WmiTagArrayFixedStruct, ssidBytes, activeProbe ? sizeof(ssidBytes) : 0U)) {
            return false;
        }
        // wmi_mac_addr is 8 bytes: six 0xFF address bytes followed by two zero
        // union bytes. A 6-byte array would also misalign the following TLV.
        const uint8_t bcast[8] = {0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x00U, 0x00U};
        if (!tw.putTlv(WmiTagArrayFixedStruct, bcast, sizeof(bcast))) return false;
        if (!tw.putTlv(WmiTagArrayByte, nullptr, 0U)) return false;
        if (!tw.ok()) return false;

        if (!emitWmi(wmiBuf, kWmiCmdHdrBytes + tw.size(), txOut, PendingKind::WmiStartScan)) {
            return false;
        }
        activeScanId_ = scanId;
        activeScanVdevId_ = vdevId;
        activeScanReqId_ = reqId;
        scanStarted_ = false;
        scanReason_ = UINT32_MAX;
        scanActive_ = true;
        scanCompleted_ = false;
        return true;
    }

private:
    enum class PendingKind : uint8_t { None = 0, HtcControl, WmiInit, WmiConfig, WmiStartScan };

    // Validate the complete trailer before touching credit state. Upstream
    // applies earlier records then rejects a later malformed record; failing
    // closed here is stricter and makes rejection atomic.
    bool processTrailerCredits(const uint8_t *tr, size_t trLen) {
        size_t pos = 0U;
        while (pos < trLen) {
            if (trLen - pos < kHtcRecordHdrBytes) return false;
            const uint8_t recId = tr[pos];
            const uint8_t recLen = tr[pos + 1U];
            pos += kHtcRecordHdrBytes;
            if (recLen > trLen - pos) return false;
            if (recId == kHtcRecordCredits) {
                if (recLen < kHtcCreditReportBytes || (recLen % kHtcCreditReportBytes) != 0U) {
                    return false;
                }
                for (size_t off = 0U; off < recLen; off += kHtcCreditReportBytes) {
                    if (tr[pos + off] >= kHtcMaxEndpoints) return false;
                }
            }
            pos += recLen;
        }
        if (pos != trLen) return false;

        pos = 0U;
        while (pos < trLen) {
            const uint8_t recId = tr[pos];
            const uint8_t recLen = tr[pos + 1U];
            pos += kHtcRecordHdrBytes;
            if (recId == kHtcRecordCredits) {
                for (size_t off = 0U; off < recLen; off += kHtcCreditReportBytes) {
                    const uint8_t eid = tr[pos + off];
                    const uint8_t credits = tr[pos + off + 1U];
                    // Reports for other endpoints are valid but do not add WMI
                    // credits. EP0 has flow disabled; before WMI connect there
                    // is no WMI endpoint whose credits can be incremented.
                    if (wmiEp_ != 0U && eid == wmiEp_) {
                        txCredits_ = htcCreditsAddSaturating(txCredits_, credits);
                    }
                }
            }
            pos += recLen;
        }
        return true;
    }

    bool emitControl(const uint8_t *body, size_t bodyLen, W5Packet &txOut) {
        if (txPending()) return false;
        const uint8_t seq = txSeq_[kHtcEpCtrl];
        txOut.cePipe = kHtcCtrlTxCePipe;
        txOut.len = encodeHtcTxFrame(kHtcEpCtrl, false, seq, body, bodyLen,
                                     txOut.bytes, sizeof(txOut.bytes));
        if (txOut.len == 0U) return false;
        txSeq_[kHtcEpCtrl] = static_cast<uint8_t>(seq + 1U);
        pendingKind_ = PendingKind::HtcControl;
        pendingCredits_ = 0U;
        return true;
    }

    bool emitWmi(const uint8_t *wmi, size_t wmiLen, W5Packet &txOut, PendingKind kind) {
        if (txPending() || wmiEp_ == 0U || !wmi || wmiLen == 0U || wmiLen > wmiMax_) return false;
        const size_t frameLen = kHtcHdrBytes + wmiLen;
        if (frameLen > sizeof(txOut.bytes) || frameLen > 0xFFFFU) return false;
        uint32_t needed = 0U;
        if (!htcCreditsNeeded(frameLen, creditSize_, needed) || needed == 0U) return false;
        if (txCredits_ < needed) return false; // -EAGAIN: no consume, no seq bump
        const uint8_t seq = txSeq_[wmiEp_];
        txOut.cePipe = kWmiTxCePipe;
        txOut.len = encodeHtcTxFrame(wmiEp_, true, seq, wmi, wmiLen,
                                     txOut.bytes, sizeof(txOut.bytes));
        if (txOut.len == 0U) return false;
        txSeq_[wmiEp_] = static_cast<uint8_t>(seq + 1U);
        txCredits_ -= needed;
        pendingKind_ = kind;
        pendingCredits_ = needed;
        return true;
    }

    bool handleHtcCtrl(const uint8_t *body, size_t len, W5Packet &txOut) {
        if (stage_ == W5Stage::WaitHtcReady) {
            HtcReadyInfo ri{};
            if (!decodeHtcReady(body, len, ri)) return false;
            if (ri.creditCount == 0U || ri.creditSize == 0U || ri.maxEndpoints < 3U) {
                stage_ = W5Stage::Failed;
                return false;
            }
            creditSize_ = ri.creditSize;
            // wait_target rejects zero, then forces ONE total credit for
            // WCN6855/QCA6390 (supports_shadow_regs). Assignment divides it by
            // the single WMI endpoint: RECV_ALLOC is therefore 1 here.
            uint32_t total = shadowRegs_ ? 1U : ri.creditCount;
            uint32_t allocation = total / kWcn6855WmiEndpointCount;
            if (allocation == 0U || allocation > 0xFFU) {
                stage_ = W5Stage::Failed;
                return false;
            }
            htc_ = ri;
            txCredits_ = allocation;
            // core.c: connect HTT on EP0 before WMI. Never use its endpoint.
            uint8_t connect[8]{};
            putLe32(connect, (uint32_t(HtcSvcHttData) << 16) | HtcMsgConnectService);
            putLe32(connect + 4, kHtcConnFlagDisableCreditFlow);
            if (!emitControl(connect, sizeof(connect), txOut)) return false;
            stage_ = W5Stage::WaitHttConnectResp;
            return true;
        }
        if (stage_ == W5Stage::WaitHttConnectResp) {
            HtcConnectResp resp{};
            if (!decodeHtcConnectResp(body, len, resp) || resp.svcId != HtcSvcHttData ||
                resp.status || !resp.endpointId || resp.endpointId >= kHtcMaxEndpoints ||
                resp.endpointId >= htc_.maxEndpoints || !resp.maxMsgSize) {
                stage_ = W5Stage::Failed;
                return false;
            }
            httEp_ = resp.endpointId;
            uint8_t bodyOut[8] = {};
            putLe32(bodyOut + 0U, static_cast<uint32_t>(HtcMsgConnectService) |
                                       (static_cast<uint32_t>(HtcSvcWmiControl) << 16U));
            putLe32(bodyOut + 4U, htcConnFlagsWithRecvAlloc(static_cast<uint8_t>(txCredits_)));
            if (!emitControl(bodyOut, sizeof(bodyOut), txOut)) {
                stage_ = W5Stage::Failed;
                return false;
            }
            stage_ = W5Stage::WaitWmiConnectResp;
            return true;
        }
        if (stage_ == W5Stage::WaitWmiConnectResp) {
            HtcConnectResp resp{};
            if (!decodeHtcConnectResp(body, len, resp)) return false;
            if (resp.svcId != HtcSvcWmiControl || resp.status != HtcConnSuccess ||
                resp.endpointId == 0U || resp.endpointId >= kHtcMaxEndpoints ||
                resp.endpointId == httEp_ || resp.endpointId >= htc_.maxEndpoints ||
                resp.maxMsgSize == 0U || wmiEp_ != 0U) {
                stage_ = W5Stage::Failed;
                return false;
            }
            wmiEp_ = resp.endpointId;
            wmiMax_ = resp.maxMsgSize;
            uint8_t setup[12] = {};
            // htc_start(): SETUP_COMPLETE_EX has msg id only; flags and
            // max_msgs_per_bundled_recv stay zero.
            putLe32(setup + 0U, HtcMsgSetupCompleteEx);
            if (!emitControl(setup, sizeof(setup), txOut)) {
                stage_ = W5Stage::Failed;
                return false;
            }
            stage_ = W5Stage::WaitWmiServiceReady;
            return true;
        }
        // HTC ctrl messages other than the expected handshake are ignored.
        return true;
    }

    bool sendWmiInit(W5Packet &txOut) {
        if (txPending() || wmiEp_ == 0U || numRfChains_ == 0U ||
            !(stage_ == W5Stage::WaitWmiServiceReady || stage_ == W5Stage::WaitWmiServiceReadyExt ||
              stage_ == W5Stage::WaitWmiServiceReadyExt2)) {
            return false;
        }
        uint8_t wmiBuf[512];
        putLe32(wmiBuf + 0U, WmiCmdInit);
        WmiTlvWriter tw(wmiBuf + kWmiCmdHdrBytes, sizeof(wmiBuf) - kWmiCmdHdrBytes);
        // wmi_init_cmd: tag INIT_CMD=74, payload 28 = 24-byte zero host ABI
        // version + num_host_mem_chunks = 0. The local ath11k tree has no
        // assignment to wmi_ab->num_mem_chunks, so no chunks are fabricated.
        // The live owner completes QMI target-memory provisioning before CE.
        uint8_t initBody[28] = {};
        if (!tw.putTlv(WmiTagInitCmd, initBody, sizeof(initBody))) return false;
        // A separate 292-byte RESOURCE_CONFIG TLV, not payload nested inside
        // INIT_CMD. Its LEN=288 excludes its own header.
        uint8_t cfg[kWmiResourceConfigBytes];
        const bool regCcExt = serviceAdvertised(kWmiServiceRegCcExt);
        if (!buildWmiResourceConfig(numRfChains_, regCcExt, cfg, sizeof(cfg))) return false;
        if (!tw.putTlv(WmiTagResourceConfig, cfg + kWmiTlvHdrBytes,
                       static_cast<uint16_t>(kWmiResourceConfigLen))) {
            return false;
        }
        // Always present, even with zero chunks: ARRAY_STRUCT tag18, LEN=0.
        if (!tw.putTlv(WmiTagArrayStruct, nullptr, 0U)) return false;
        if (!tw.ok()) return false;
        const size_t wmiLen = kWmiCmdHdrBytes + tw.size();
        if (wmiLen != 332U) return false;
        if (!emitWmi(wmiBuf, wmiLen, txOut, PendingKind::WmiInit)) return false;
        initReady_ = false;
        stage_ = W5Stage::WaitWmiReady;
        return true;
    }

    bool handleWmiEvent(const uint8_t *body, size_t len, W5Packet &txOut) {
        if (len < kWmiCmdHdrBytes) return false;
        const uint32_t evtId = getLe32(body + 0U) & 0x00FFFFFFU;
        WmiTlvReader rd(body + kWmiCmdHdrBytes, len - kWmiCmdHdrBytes);
        WmiTlvView tv{};

        // Service-ready bitmaps can omit EXT_MSG/EXT2_MSG or advertise the
        // extended segment later; service available carries bits 128..383.
        if (evtId == WmiEvtServiceAvailable &&
            (stage_ == W5Stage::WaitWmiServiceReady || stage_ == W5Stage::WaitWmiServiceReadyExt ||
             stage_ == W5Stage::WaitWmiServiceReadyExt2 || stage_ == W5Stage::WaitWmiReady)) {
            bool updated[384];
            memcpy(updated, services_, sizeof(updated));
            bool sawFixed = false;
            bool sawArray = false;
            while (rd.next(tv)) {
                if (tv.tag == WmiTagServiceAvailableEvent) {
                    if (sawFixed || tv.len < kWmiServiceAvailableBytes) return false;
                    for (uint32_t w = 0U; w < 4U; ++w) {
                        const uint32_t bits = getLe32(tv.data + 4U + w * 4U);
                        for (uint32_t b = 0U; b < 32U; ++b) {
                            if ((bits & (1U << b)) != 0U) updated[128U + w * 32U + b] = true;
                        }
                    }
                    sawFixed = true;
                } else if (tv.tag == WmiTagArrayUint32) {
                    if (sawArray || tv.len < 16U) return false;
                    for (uint32_t w = 0U; w < 4U; ++w) {
                        const uint32_t bits = getLe32(tv.data + w * 4U);
                        for (uint32_t b = 0U; b < 32U; ++b) {
                            if ((bits & (1U << b)) != 0U) updated[256U + w * 32U + b] = true;
                        }
                    }
                    sawArray = true;
                }
            }
            if (rd.malformed() || !sawFixed) return false;
            memcpy(services_, updated, sizeof(services_));
            return true;
        }

        if (evtId == WmiEvtServiceReady && stage_ == W5Stage::WaitWmiServiceReady) {
            bool sawFixed = false;
            bool sawBitmap = false;
            uint32_t fwBuild = 0U;
            uint32_t numRf = 0U;
            uint32_t numMemReqs = 0U;
            while (rd.next(tv)) {
                if (tv.tag == WmiTagServiceReadyEvent) {
                    if (sawFixed || tv.len < kWmiServiceReadyBytes) return false;
                    fwBuild = getLe32(tv.data + 0U);
                    numRf = getLe32(tv.data + 36U);
                    numMemReqs = getLe32(tv.data + 72U);
                    if (numRf == 0U || numRf > 31U) return false;
                    sawFixed = true;
                } else if (tv.tag == WmiTagArrayUint32 && !sawBitmap) {
                    if (tv.len < kWmiServiceBitmapBytes) return false;
                    for (uint32_t j = 0U; j < 128U; ++j) {
                        const uint32_t word = getLe32(tv.data + (j / 4U) * 4U);
                        if ((word & (1U << (j % 4U))) != 0U) services_[j] = true;
                    }
                    sawBitmap = true;
                }
            }
            if (rd.malformed() || !sawFixed || !sawBitmap) return false;
            fwBuildVer_ = fwBuild;
            numRfChains_ = numRf;
            numMemReqs_ = numMemReqs;
            stage_ = W5Stage::WaitWmiServiceReadyExt;
            return true; // WMI_INIT must wait for ext (and maybe ext2).
        }

        if (evtId == WmiEvtServiceReadyExt && stage_ == W5Stage::WaitWmiServiceReadyExt) {
            bool sawFixed = false;
            while (rd.next(tv)) {
                if (tv.tag == WmiTagServiceReadyExtEvent) {
                    if (sawFixed || tv.len < kWmiServiceReadyExtBytes) return false;
                    sawFixed = true;
                } else if (tv.tag == WmiTagArrayStruct && tv.len >= 12 &&
                           getLe32(tv.data)>>16 == 528 && phyPdev_ == UINT32_MAX) {
                    // First MAC_PHY_CAPABILITIES is diagnostic only. Host pdev stays SOC.
                    const size_t size=getLe16(tv.data);
                    if (size<8 || size+4>tv.len) return false;
                    phyPdev_=getLe32(tv.data+8);
                }
            }
            if (rd.malformed() || !sawFixed) return false;
            ext_ = true;
            if (serviceAdvertised(kWmiServiceExt2Msg)) {
                stage_ = W5Stage::WaitWmiServiceReadyExt2;
                return true;
            }
            initReady_ = true;
            return sendWmiInit(txOut);
        }

        if (evtId == WmiEvtServiceReadyExt2 && stage_ == W5Stage::WaitWmiServiceReadyExt2) {
            while (rd.next(tv)) {}
            if (rd.malformed()) return false;
            ext2_ = true;
            // Upstream completes service_ready after ext2 regardless of the
            // number of optional DMA-ring capability arrays.
            initReady_ = true;
            return sendWmiInit(txOut);
        }

        if (evtId == WmiEvtServiceReadyExt && stage_ == W5Stage::WaitWmiServiceReadyExt2) return true; // duplicate ext is not completion
        if (evtId == WmiEvtServiceReadyExt2 && stage_ == W5Stage::WaitWmiServiceReadyExt) return false; // out of order

        if (evtId == WmiEvtReady && stage_ == W5Stage::WaitWmiReady) {
            bool sawFixed = false;
            uint8_t mac[6] = {};
            while (rd.next(tv)) {
                if (tv.tag == WmiTagReadyEvent) {
                    if (sawFixed || tv.len < kWmiReadyMinBytes) return false;
                    readyStatus_ = getLe32(tv.data + 32U);
                    if (readyStatus_ != 0U) return false;
                    memcpy(mac, tv.data + 24U, 6U);
                    sawFixed = true;
                }
            }
            if (rd.malformed() || !sawFixed) return false;
            memcpy(macAddr_, mac, 6U);
            stage_ = W5Stage::Ready;
            return true;
        }

        if (evtId == WmiEvtScan && stage_ == W5Stage::Ready) {
            bool sawFixed = false;
            while (rd.next(tv)) {
                if (tv.tag != WmiTagScanEvent) continue;
                if (sawFixed || tv.len < kWmiScanEventBytes) return false;
                sawFixed = true;
                const uint32_t eventType = getLe32(tv.data + 0U);
                const uint32_t reason = getLe32(tv.data + 4U);
                const uint32_t reqId = getLe32(tv.data + 12U);
                const uint32_t scanId = getLe32(tv.data + 16U);
                const uint32_t vdevId = getLe32(tv.data + 20U);
                // Exact COMPLETED event, reason COMPLETED, matching active
                // request + scan_id + vdev_id. A stray other event bit does
                // not qualify as completion.
                if (scanActive_ &&
                    scanId == activeScanId_ && vdevId == activeScanVdevId_ &&
                    reqId == activeScanReqId_) {
                    if (eventType == 1) scanStarted_ = true;
                    if (eventType == 2 || eventType == 16 || eventType == 64) {
                        scanActive_ = false;
                        scanReason_ = reason;
                        scanCompleted_ = eventType == 2 && reason == 0;
                    }
                }
            }
            if (rd.malformed()) return false;
            return sawFixed;
        }

        if (evtId == WmiEvtMgmtRx && stage_ == W5Stage::Ready) {
            bool sawHdr = false;
            int16_t rssiDbm = -100;
            uint16_t freqMhz = 0U;
            uint32_t bufLen = 0U;
            const uint8_t *frameBuf = nullptr;
            size_t frameTlvLen = 0U;
            while (rd.next(tv)) {
                if (tv.tag == WmiTagMgmtRxHdr) {
                    if (sawHdr || tv.len < kWmiMgmtRxHdrBytes) { ++hdrDrops_; return false; }
                    rssiDbm = static_cast<int16_t>(static_cast<int32_t>(getLe32(tv.data + 44U)));
                    const uint32_t freq = getLe32(tv.data + 64U);
                    if (freq > 0xFFFFU) return false;
                    freqMhz = static_cast<uint16_t>(freq);
                    bufLen = getLe32(tv.data + 16U);
                    sawHdr = true;
                } else if (tv.tag == WmiTagArrayByte && !frameBuf) {
                    frameBuf = tv.data;
                    frameTlvLen = tv.len;
                }
            }
            if (rd.malformed() || !sawHdr) return false;
            if (frameBuf && bufLen > 0U) {
                if (bufLen > frameTlvLen) return false;
                if ((scanActive_ || heard) && bufLen >= 36U) {
                    BssEntry entry{};
                    if (parseBeaconOrProbeResp(frameBuf, bufLen, freqMhz, rssiDbm, entry)) {
                        if(scanActive_)upsertScanResult(entry);
                        if(heard && !memcmp(frameBuf+10,entry.bssid,6))
                            heard(entry.bssid,entry.ssid,entry.ssidLen,freqMhz,rssiDbm,
                                  getLe16(frameBuf+32),getLe16(frameBuf+34),frameBuf+36,bufLen-36);
                    }
                }
            }
            return true;
        }

        return true;
    }

    void upsertScanResult(const BssEntry &e) {
        for (size_t i = 0U; i < scanCount_; ++i) {
            if (memcmp(scanResults_[i].bssid, e.bssid, 6U) == 0) {
                scanResults_[i] = e;
                return;
            }
        }
        if (scanCount_ < kMaxScanResults) {
            scanResults_[scanCount_] = e;
            ++scanCount_;
        }
    }

    W5Stage stage_ = W5Stage::Idle;
    uint32_t readyStatus_ = UINT32_MAX;
    bool shadowRegs_ = true;
    uint8_t wmiEp_ = 0U, httEp_ = 0U;
    HtcReadyInfo htc_{};
    uint16_t wmiMax_ = 0;
    bool scanStarted_ = false, ext_ = false, ext2_ = false;
    uint32_t scanReason_ = UINT32_MAX, hdrDrops_ = 0, phyPdev_ = UINT32_MAX;
    uint32_t txCredits_ = 0U;
    uint32_t creditSize_ = 0U;
    uint32_t numRfChains_ = 0U;
    uint32_t fwBuildVer_ = 0U;
    uint32_t numMemReqs_ = 0U;
    uint8_t macAddr_[6] = {};
    uint8_t txSeq_[kHtcMaxEndpoints] = {};
    bool services_[384] = {};
    PendingKind pendingKind_ = PendingKind::None;
    uint32_t pendingCredits_ = 0U;
    bool initReady_ = false;
    bool scanActive_ = false;
    bool scanCompleted_ = false;
    uint32_t activeScanId_ = 0U;
    uint32_t activeScanVdevId_ = 0U;
    uint32_t activeScanReqId_ = 0U;
    size_t scanCount_ = 0U;
    BssEntry scanResults_[kMaxScanResults] = {};
};

} // namespace gaokun::wifi::w5
