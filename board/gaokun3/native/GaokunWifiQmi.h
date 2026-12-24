// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiQmi.h: W4 QRTR v1 + QMI WLFW protocol engine for WCN6855 hw2.1
// (17cb:1103) on Huawei MateBook E Go (SC8280XP), bridging AMSS Mission Mode
// over MHI IPCR channels 20/21 to BDF (qmi-chip-id=18, HW_GK3), regdb, m3.bin,
// target memory allocation, and WLAN Mission Mode bringup.
//
// Grounded in:
//   - .local/refs/gaokun3-linux/net/qrtr/af_qrtr.c (struct qrtr_hdr_v1)
//   - .local/refs/gaokun3-linux/include/uapi/linux/qrtr.h (QRTR_TYPE_*, ctrl)
//   - .local/refs/gaokun3-linux/include/linux/soc/qcom/qmi.h (struct qmi_header)
//   - .local/refs/gaokun3-linux/drivers/net/wireless/ath/ath11k/qmi.{h,c}
//
// Pure freestanding header: zero STL, zero dynamic allocation, safe in both
// XNU kernel C++ and host ASan/UBSan tests.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::wifi::qmi {

// ============================================================================
// 1. QRTR v1 wire framing (af_qrtr.c + uapi/linux/qrtr.h)
// ============================================================================

constexpr uint32_t kQrtrVersion1 = 1U;
constexpr uint32_t kQrtrPortCtrl = 0xFFFFFFFEU;
constexpr uint32_t kQrtrNodeBroadcast = 0xFFFFFFFFU;
constexpr uint32_t kQrtrHostNode = 1U;
constexpr uint32_t kQrtrHostClientPort = 0x4001U;

enum QrtrType : uint32_t {
    QrtrData = 1,
    QrtrHello = 2,
    QrtrBye = 3,
    QrtrNewServer = 4,
    QrtrDelServer = 5,
    QrtrDelClient = 6,
    QrtrResumeTx = 7,
    QrtrExit = 8,
    QrtrPing = 9,
    QrtrNewLookup = 10,
    QrtrDelLookup = 11,
};

struct QrtrHdrV1 {
    uint32_t version;
    uint32_t type;
    uint32_t srcNode;
    uint32_t srcPort;
    uint32_t confirmRx;
    uint32_t size;
    uint32_t dstNode;
    uint32_t dstPort;
};

constexpr size_t kQrtrHdrBytes = 32U;
constexpr size_t kQrtrCtrlBytes = 20U;

struct QrtrCtrlPkt {
    uint32_t cmd;
    uint32_t service;
    uint32_t instance;
    uint32_t node;
    uint32_t port;
};

inline uint16_t getLe16(const uint8_t *p) {
    return static_cast<uint16_t>(uint32_t(p[0]) | (uint32_t(p[1]) << 8U));
}
inline uint32_t getLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t getLe64(const uint8_t *p) {
    return static_cast<uint64_t>(getLe32(p)) |
           (static_cast<uint64_t>(getLe32(p + 4)) << 32);
}
inline void putLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
}
inline void putLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}
inline void putLe64(uint8_t *p, uint64_t v) {
    putLe32(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    putLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

constexpr size_t align4(size_t n) { return (n + 3U) & ~size_t(3U); }

inline size_t encodeQrtrFrame(const QrtrHdrV1 &h, const uint8_t *payload,
                              size_t payloadLen, uint8_t *out, size_t outCap) {
    const size_t padded = align4(payloadLen);
    if (!out || (payloadLen && !payload) || payloadLen > 0xFFFFU || kQrtrHdrBytes + padded > outCap) return 0U;
    putLe32(out + 0, h.version);
    putLe32(out + 4, h.type);
    putLe32(out + 8, h.srcNode);
    putLe32(out + 12, h.srcPort);
    putLe32(out + 16, h.confirmRx);
    putLe32(out + 20, static_cast<uint32_t>(payloadLen));
    putLe32(out + 24, h.dstNode);
    putLe32(out + 28, h.dstPort);
    if (payloadLen && payload) memcpy(out + kQrtrHdrBytes, payload, payloadLen);
    if (padded > payloadLen) memset(out + kQrtrHdrBytes + payloadLen, 0, padded - payloadLen);
    return kQrtrHdrBytes + padded;
}

inline bool decodeQrtrFrame(const uint8_t *in, size_t inLen, QrtrHdrV1 &h,
                            const uint8_t **payloadOut, size_t *payloadLenOut) {
    if(!in || inLen<16U)return false;
    size_t header=kQrtrHdrBytes;
    if(in[0]==3U) {
        // Linux af_qrtr.c calls wire version 3 qrtr_hdr_v2.
        header=16U+in[3];
        h.version=3U;h.type=in[1];h.confirmRx=in[2]&1U;
        h.size=getLe32(in+4);
        h.srcNode=getLe16(in+8);h.srcPort=getLe16(in+10);
        h.dstNode=getLe16(in+12);h.dstPort=getLe16(in+14);
        if(h.srcPort==0xfffeU)h.srcPort=kQrtrPortCtrl;
        if(h.dstPort==0xfffeU)h.dstPort=kQrtrPortCtrl;
    } else {
        if(inLen<header || getLe32(in)!=kQrtrVersion1)return false;
        h.version=kQrtrVersion1; h.type=getLe32(in+4);
        h.srcNode=getLe32(in+8); h.srcPort=getLe32(in+12);
        h.confirmRx=getLe32(in+16); h.size=getLe32(in+20);
        h.dstNode=getLe32(in+24); h.dstPort=getLe32(in+28);
    }
    if(!h.size || header>inLen || h.size>inLen-header || align4(h.size)!=inLen-header)
        return false;
    if (payloadOut) *payloadOut = in + header;
    if (payloadLenOut) *payloadLenOut = h.size;
    return true;
}

inline size_t encodeQrtrCtrl(uint32_t srcNode, uint32_t dstNode,
                             const QrtrCtrlPkt &ctrl, uint8_t *out, size_t outCap) {
    uint8_t body[kQrtrCtrlBytes];
    putLe32(body + 0, ctrl.cmd);
    putLe32(body + 4, ctrl.service);
    putLe32(body + 8, ctrl.instance);
    putLe32(body + 12, ctrl.node);
    putLe32(body + 16, ctrl.port);
    QrtrHdrV1 h{};
    h.version = kQrtrVersion1;
    h.type = ctrl.cmd;
    h.srcNode = srcNode;
    h.srcPort = kQrtrPortCtrl;
    h.confirmRx = 0U;
    h.size = kQrtrCtrlBytes;
    h.dstNode = dstNode;
    h.dstPort = kQrtrPortCtrl;
    return encodeQrtrFrame(h, body, kQrtrCtrlBytes, out, outCap);
}

inline bool decodeQrtrCtrl(const uint8_t *payload, size_t len, QrtrCtrlPkt &ctrl) {
    if (!payload || len < kQrtrCtrlBytes) return false;
    ctrl.cmd = getLe32(payload + 0);
    ctrl.service = getLe32(payload + 4);
    ctrl.instance = getLe32(payload + 8);
    ctrl.node = getLe32(payload + 12);
    ctrl.port = getLe32(payload + 16);
    return true;
}

// ============================================================================
// 2. QMI header + TLV wire codec (include/linux/soc/qcom/qmi.h)
// ============================================================================

constexpr uint8_t kQmiRequest = 0U;
constexpr uint8_t kQmiResponse = 2U;
constexpr uint8_t kQmiIndication = 4U;
constexpr size_t kQmiHdrBytes = 7U;

// ath11k WLFW service constants (qmi.h)
constexpr uint32_t kWlfwServiceId = 0x45U; // 69 (QMI_WLFW_SERVICE_ID_V01)
constexpr uint32_t kWlfwServiceVers = 0x01U;
constexpr uint32_t kWlfwInstanceQca6390 = 0x01U; // WCN6855 / QCA6390
constexpr uint32_t kWlfwClientId = 0x4B4E454CU;  // "LENK" (QMI_WLANFW_CLIENT_ID)
constexpr uint32_t kBdfMaxChunkBytes = 6144U;    // QMI_WLANFW_MAX_DATA_SIZE_V01
constexpr uint32_t kMaxMemSegs = 52U;            // ATH11K_QMI_WLANFW_MAX_NUM_MEM_SEG_V01
constexpr char kWlanHostVersion[] = "WIN";       // ATH11K_HOST_VERSION_STRING
// qmi.c ath11k_qmi_host_cap_send(): WCN6855 hw2.1 (internal_sleep_clock=true,
// global_reset=true, m3_fw_support=true) ORs these into nm_modem. Linux always
// ORs PME_D3COLD; WCN6855 is a non-Qualcomm platform using the internal sleep
// clock and needs the PCIe global reset capability.
constexpr uint8_t kNmModemSleepClockInternal = 0x02U; // SLEEP_CLOCK_SELECT_INTERNAL_BIT
constexpr uint8_t kNmModemHostCstate = 0x04U;         // HOST_CSTATE_BIT (non-QCOM host)
constexpr uint8_t kNmModemPcieGlobalReset = 0x08U;    // PLATFORM_CAP_PCIE_GLOBAL_RESET
constexpr uint8_t kNmModemPciePmeD3Cold = 0x10U;      // PLATFORM_CAP_PCIE_PME_D3COLD
constexpr uint8_t kWcn6855NmModem = kNmModemSleepClockInternal | kNmModemHostCstate |
                                    kNmModemPcieGlobalReset | kNmModemPciePmeD3Cold; // 0x1E

enum WlfwMsgId : uint16_t {
    MsgIndRegister = 0x0020U,
    MsgFwReadyInd = 0x0021U,
    MsgWlanMode = 0x0022U,
    MsgWlanCfg = 0x0023U,
    MsgCap = 0x0024U,
    MsgBdfDownload = 0x0025U,
    MsgWlanIni = 0x002FU,
    MsgHostCap = 0x0034U,
    MsgRequestMemInd = 0x0035U,
    MsgRespondMem = 0x0036U,
    MsgFwMemReadyInd = 0x0037U,
    MsgFwInitDoneInd = 0x0038U,
    MsgM3Info = 0x003CU,
    MsgColdBootCalDoneInd = 0x003EU,
};

enum BdfType : uint8_t {
    BdfTypeBin = 0U,
    BdfTypeElf = 1U,
    BdfTypeRegdb = 4U,
};

enum WlanMode : uint32_t {
    ModeMission = 0U,
    ModeOff = 4U,
};

enum MemType : uint32_t {
    MemTypeMsa = 0U,
    MemTypeDdr = 1U,
    MemTypeBdf = 2U,
    MemTypeM3 = 3U,
    MemTypeCal = 4U,
    MemTypeDpd = 5U,
    MemTypePageable = 9U,
};

struct QmiHdr {
    uint8_t type;
    uint16_t txnId;
    uint16_t msgId;
    uint16_t msgLen;
};

struct QmiResult {
    bool present;
    uint16_t result; // 0 = QMI_RESULT_SUCCESS_V01
    uint16_t error;  // 0 = QMI_ERR_NONE_V01
    bool ok() const { return present && result == 0U && error == 0U; }
};

class TlvWriter {
public:
    TlvWriter(uint8_t *buf, size_t cap) : buf_(buf), cap_(cap) {}

    bool ok() const { return !overflow_; }
    size_t size() const { return pos_; }

    bool putRaw(uint8_t tlvType, const void *data, uint16_t len) {
        if (overflow_ || !buf_ || pos_ + 3U + len > cap_) {
            overflow_ = true;
            return false;
        }
        buf_[pos_++] = tlvType;
        putLe16(buf_ + pos_, len);
        pos_ += 2U;
        if (len && data) memcpy(buf_ + pos_, data, len);
        pos_ += len;
        return true;
    }

    bool putU8(uint8_t tlvType, uint8_t v) { return putRaw(tlvType, &v, 1U); }
    bool putU32(uint8_t tlvType, uint32_t v) {
        uint8_t b[4];
        putLe32(b, v);
        return putRaw(tlvType, b, 4U);
    }
    bool putU64(uint8_t tlvType, uint64_t v) {
        uint8_t b[8];
        putLe64(b, v);
        return putRaw(tlvType, b, 8U);
    }

    // QMI VAR_LEN_ARRAY with 2-byte element count prefix (e.g., BDF data TLV 0x13).
    bool putVarBytes16(uint8_t tlvType, const uint8_t *data, uint16_t len) {
        if (overflow_ || !buf_ || pos_ + 5U + len > cap_) {
            overflow_ = true;
            return false;
        }
        buf_[pos_++] = tlvType;
        putLe16(buf_ + pos_, static_cast<uint16_t>(len + 2U));
        pos_ += 2U;
        putLe16(buf_ + pos_, len);
        pos_ += 2U;
        if (len && data) memcpy(buf_ + pos_, data, len);
        pos_ += len;
        return true;
    }

private:
    uint8_t *buf_;
    size_t cap_;
    size_t pos_ = 0U;
    bool overflow_ = false;
};

struct TlvView {
    uint8_t type;
    uint16_t len;
    const uint8_t *data;
};

class TlvReader {
public:
    TlvReader(const uint8_t *buf, size_t len) : buf_(buf), len_(len) {}

    bool next(TlvView &out) {
        if (!buf_ || pos_ >= len_) return false;
        if (len_ - pos_ < 3U) {
            malformed_ = true;
            pos_ = len_;
            return false;
        }
        const uint8_t t = buf_[pos_];
        const uint16_t l = getLe16(buf_ + pos_ + 1U);
        pos_ += 3U;
        if (l > len_ - pos_) {
            malformed_ = true;
            pos_ = len_;
            return false;
        }
        out.type = t;
        out.len = l;
        out.data = buf_ + pos_;
        pos_ += l;
        return true;
    }

    bool malformed() const { return malformed_; }

private:
    const uint8_t *buf_;
    size_t len_;
    size_t pos_ = 0U;
    bool malformed_ = false;
};

inline size_t finalizeQmi(uint8_t type, uint16_t txnId, uint16_t msgId,
                          uint8_t *buf, size_t bodyLen, size_t cap) {
    if (!buf || bodyLen > 0xFFFFU || kQmiHdrBytes + bodyLen > cap) return 0U;
    buf[0] = type;
    putLe16(buf + 1, txnId);
    putLe16(buf + 3, msgId);
    putLe16(buf + 5, static_cast<uint16_t>(bodyLen));
    return kQmiHdrBytes + bodyLen;
}

inline bool decodeQmiHdr(const uint8_t *in, size_t inLen, QmiHdr &h,
                         const uint8_t **bodyOut, size_t *bodyLenOut) {
    if (!in || inLen < kQmiHdrBytes) return false;
    h.type = in[0];
    h.txnId = getLe16(in + 1);
    h.msgId = getLe16(in + 3);
    h.msgLen = getLe16(in + 5);
    if (h.msgLen > inLen - kQmiHdrBytes) return false;
    if (bodyOut) *bodyOut = in + kQmiHdrBytes;
    if (bodyLenOut) *bodyLenOut = h.msgLen;
    return true;
}

inline QmiResult parseQmiResult(const uint8_t *body, size_t bodyLen) {
    QmiResult r{};
    TlvReader rd(body, bodyLen);
    TlvView tv{};
    while (rd.next(tv)) {
        if (tv.type == 0x02U && tv.len == 4U) {
            r.present = true;
            r.result = getLe16(tv.data);
            r.error = getLe16(tv.data + 2);
            return r;
        }
    }
    return r;
}

// ============================================================================
// 3. WCN6855 / ath11k WLFW message encoders & decoders (qmi.c)
// ============================================================================

inline size_t encodeIndRegisterReq(uint16_t txnId, uint8_t *out, size_t cap) {
    if (!out || cap < kQmiHdrBytes) return 0U;
    TlvWriter w(out + kQmiHdrBytes, cap - kQmiHdrBytes);
    w.putU8(0x10U, 1U);              // fw_ready_enable
    w.putU32(0x15U, kWlfwClientId);  // client_id = "LENK"
    w.putU8(0x16U, 1U);              // request_mem_enable
    w.putU8(0x17U, 1U);              // fw_mem_ready_enable
    w.putU8(0x18U, 1U);              // fw_init_done_enable
    w.putU8(0x1BU, 1U);              // cal_done_enable
    return w.ok() ? finalizeQmi(kQmiRequest, txnId, MsgIndRegister, out, w.size(), cap) : 0U;
}

inline size_t encodeHostCapReq(uint16_t txnId, uint8_t memCfgMode, uint8_t *out, size_t cap) {
    if (!out || cap < kQmiHdrBytes) return 0U;
    TlvWriter w(out + kQmiHdrBytes, cap - kQmiHdrBytes);
    // TLV numbers and valid flags mirror qmi_wlanfw_host_cap_req_msg_v01_ei
    // (drivers/net/wireless/ath/ath11k/qmi.c) and ath11k_qmi_host_cap_send().
    w.putU32(0x10U, 1U);            // num_clients = 1
    w.putU8(0x13U, kWcn6855NmModem); // nm_modem = 0x1E (valid)
    w.putU8(0x14U, 1U);             // bdf_support = 1
    w.putU8(0x16U, 1U);             // m3_support = 1
    w.putU8(0x17U, 1U);             // m3_cache_support = 1
    w.putU8(0x1AU, 0U);             // cal_done = 0
    // WCN6855 hw2.0/hw2.1: fw_mem_mode = 0. Linux sets mem_cfg_mode_valid = 1
    // unconditionally, so the zero value MUST be sent as an explicit TLV.
    w.putU8(0x1CU, memCfgMode);     // mem_cfg_mode = 0 (valid)
    return w.ok() ? finalizeQmi(kQmiRequest, txnId, MsgHostCap, out, w.size(), cap) : 0U;
}

struct MemSegReq {
    uint32_t size;
    uint32_t type;
};

struct RequestMemInd {
    unsigned count;
    MemSegReq segs[kMaxMemSegs];
    uint64_t totalBytes;
};

// Decodes QMI_WLFW_REQUEST_MEM_IND_V01 (0x0035) TLV 0x01:
//   [u8 count] followed by count * (u32 size, u32 type, u8 cfg_len, cfg_len * 13B).
// ATH11K_QMI_WLANFW_MAX_NUM_MEM_SEG_V01 == 52.  The firmware request is the
// allow-list for the host response: zero-length entries cannot be mapped and a
// count above 52 is an invalid indication (qmi.c checks the same upper bound).
inline bool decodeRequestMemInd(const uint8_t *body, size_t bodyLen, RequestMemInd &out) {
    out = {};
    TlvReader rd(body, bodyLen);
    TlvView tv{};
    bool found = false;
    while (rd.next(tv)) {
        if (tv.type != 0x01U) continue;
        if (found) return false; // only one mem_seg array is defined
        if (tv.len < 1U) return false;
        const unsigned n = tv.data[0];
        if (n == 0U || n > kMaxMemSegs) return false;
        size_t p = 1U;
        uint64_t total = 0U;
        for (unsigned i = 0; i < n; ++i) {
            if (tv.len - p < 9U) return false;
            const uint32_t sz = getLe32(tv.data + p);
            const uint32_t ty = getLe32(tv.data + p + 4U);
            const uint8_t cfgLen = tv.data[p + 8U];
            p += 9U;
            if (sz == 0U) return false; // zero-length requested segment
            // Each qmi_wlanfw_mem_cfg_s_v01 is u64 offset + u32 size + u8 secure_flag = 13B.
            if (cfgLen > 2U || size_t(cfgLen) * 13U > tv.len - p) return false;
            p += size_t(cfgLen) * 13U;
            out.segs[i].size = sz;
            out.segs[i].type = ty;
            total += sz;
        }
        if (p != tv.len) return false; // trailing bytes inside the array TLV
        out.count = n;
        out.totalBytes = total;
        found = true;
    }
    return found && !rd.malformed();
}

struct MemSegResp {
    uint64_t iova; // Must be < 4 GiB and 4 KiB aligned for WCN6855
    uint32_t size;
    uint32_t type;
    uint8_t restore;
};

inline size_t encodeRespondMemReq(uint16_t txnId, const MemSegResp *segs, unsigned count,
                                  uint8_t *out, size_t cap) {
    if (!out || !segs || count == 0U || count > kMaxMemSegs || cap < kQmiHdrBytes) return 0U;
    // TLV 0x01: 1B count + count * (u64 addr + u32 size + u32 type + u8 restore = 17B).
    uint8_t buf[1U + kMaxMemSegs * 17U];
    buf[0] = static_cast<uint8_t>(count);
    size_t p = 1U;
    for (unsigned i = 0; i < count; ++i) {
        // Every response entry must name a distinct, 4 KiB-aligned, non-null
        // SMMU IOVA in the lower 4 GiB and the whole [iova, iova+size) window
        // must stay below 4 GiB.  Unmapped/invalid/out-of-range entries are
        // never emitted to firmware.
        if (segs[i].size == 0U || segs[i].iova == 0ULL ||
            (segs[i].iova & 4095ULL) != 0ULL ||
            segs[i].iova >= 0x100000000ULL ||
            segs[i].size > (0x100000000ULL - segs[i].iova)) {
            return 0U;
        }
        for (unsigned j = 0U; j < i; ++j) {
            const uint64_t a0 = segs[j].iova;
            const uint64_t a1 = a0 + segs[j].size;
            const uint64_t b0 = segs[i].iova;
            const uint64_t b1 = b0 + segs[i].size;
            if (b0 < a1 && a0 < b1) return 0U; // aliased/overlapping mapping
        }
        putLe64(buf + p, segs[i].iova);
        putLe32(buf + p + 8U, segs[i].size);
        putLe32(buf + p + 12U, segs[i].type);
        buf[p + 16U] = segs[i].restore;
        p += 17U;
    }
    TlvWriter w(out + kQmiHdrBytes, cap - kQmiHdrBytes);
    w.putRaw(0x01U, buf, static_cast<uint16_t>(p));
    return w.ok() ? finalizeQmi(kQmiRequest, txnId, MsgRespondMem, out, w.size(), cap) : 0U;
}

inline size_t encodeCapReq(uint16_t txnId, uint8_t *out, size_t cap) {
    return finalizeQmi(kQmiRequest, txnId, MsgCap, out, 0U, cap);
}

struct TargetCap {
    QmiResult resp;
    bool hasChipInfo;
    uint32_t chipId;
    uint32_t chipFamily;
    bool hasBoardInfo;
    uint32_t boardId;
    bool hasSocInfo;
    uint32_t socId;
    bool hasFwVersion;
    uint32_t fwVersion;
    uint8_t numMacs;
};

inline bool decodeCapResp(const uint8_t *body, size_t bodyLen, TargetCap &out) {
    out = {};
    TlvReader rd(body, bodyLen);
    TlvView tv{};
    while (rd.next(tv)) {
        switch (tv.type) {
        case 0x02U:
            if (tv.len == 4U) {
                out.resp.present = true;
                out.resp.result = getLe16(tv.data);
                out.resp.error = getLe16(tv.data + 2U);
            }
            break;
        case 0x10U: // chip_info: u32 chip_id, u32 chip_family
            if (tv.len >= 8U) {
                out.hasChipInfo = true;
                out.chipId = getLe32(tv.data);
                out.chipFamily = getLe32(tv.data + 4U);
            }
            break;
        case 0x11U: // board_info: u32 board_id
            if (tv.len >= 4U) {
                out.hasBoardInfo = true;
                out.boardId = getLe32(tv.data);
            }
            break;
        case 0x12U: // soc_info: u32 soc_id
            if (tv.len >= 4U) {
                out.hasSocInfo = true;
                out.socId = getLe32(tv.data);
            }
            break;
        case 0x13U: // fw_version_info: u32 fw_version + timestamp
            if (tv.len >= 4U) {
                out.hasFwVersion = true;
                out.fwVersion = getLe32(tv.data);
            }
            break;
        case 0x15U: // num_macs
            if (tv.len >= 1U) out.numMacs = tv.data[0];
            break;
        default:
            break;
        }
    }
    return !rd.malformed() && out.resp.present;
}

// Formats the Gaokun3 board-2.bin lookup key matching GaokunWifiMhi.h::findBoardDataInBlob:
//   "bus=pci,qmi-chip-id=<chipId>,qmi-board-id=<boardId>,variant=<variant>"
inline size_t formatBdfName(uint32_t chipId, uint32_t boardId, const char *variant,
                            char *out, size_t cap) {
    if (!out || cap < 48U) return 0U;
    auto appendStr = [&](size_t &p, const char *s) -> bool {
        while (*s) {
            if (p + 1U >= cap) return false;
            out[p++] = *s++;
        }
        return true;
    };
    auto appendDec = [&](size_t &p, uint32_t v) -> bool {
        char tmp[12];
        unsigned n = 0U;
        do {
            tmp[n++] = static_cast<char>('0' + (v % 10U));
            v /= 10U;
        } while (v && n < sizeof(tmp));
        while (n--) {
            if (p + 1U >= cap) return false;
            out[p++] = tmp[n];
        }
        return true;
    };
    size_t p = 0U;
    if (!appendStr(p, "bus=pci,qmi-chip-id=") || !appendDec(p, chipId) ||
        !appendStr(p, ",qmi-board-id=") || !appendDec(p, boardId)) {
        out[0] = '\0';
        return 0U;
    }
    if (variant && *variant) {
        if (!appendStr(p, ",variant=") || !appendStr(p, variant)) {
            out[0] = '\0';
            return 0U;
        }
    }
    out[p] = '\0';
    return p;
}

// Encodes one chunk (<= 6144 B) of QMI_WLANFW_BDF_DOWNLOAD_REQ_V01 (0x0025).
inline size_t encodeBdfDownloadChunk(uint16_t txnId, uint32_t fileId,
                                     uint32_t totalSize, uint32_t segId,
                                     const uint8_t *chunk, uint16_t chunkLen,
                                     bool isEnd, BdfType bdfType,
                                     uint8_t *out, size_t cap) {
    if (!out || !chunk || chunkLen == 0U || chunkLen > kBdfMaxChunkBytes || cap < kQmiHdrBytes) {
        return 0U;
    }
    TlvWriter w(out + kQmiHdrBytes, cap - kQmiHdrBytes);
    w.putU8(0x01U, 1U);                          // valid = 1
    w.putU32(0x10U, fileId);                     // file_id
    w.putU32(0x11U, totalSize);                  // total_size
    w.putU32(0x12U, segId);                      // seg_id
    w.putVarBytes16(0x13U, chunk, chunkLen);     // data
    w.putU8(0x14U, isEnd ? 1U : 0U);             // end
    w.putU8(0x15U, static_cast<uint8_t>(bdfType)); // bdf_type
    return w.ok() ? finalizeQmi(kQmiRequest, txnId, MsgBdfDownload, out, w.size(), cap) : 0U;
}

inline size_t encodeM3InfoReq(uint16_t txnId, uint64_t m3Iova, uint32_t m3Bytes,
                              uint8_t *out, size_t cap) {
    if (!out || m3Bytes == 0U || (m3Iova & 4095ULL) != 0ULL ||
        m3Iova >= 0x100000000ULL || m3Bytes > (0x100000000ULL - m3Iova) ||
        cap < kQmiHdrBytes) {
        return 0U;
    }
    TlvWriter w(out + kQmiHdrBytes, cap - kQmiHdrBytes);
    w.putU64(0x01U, m3Iova);
    w.putU32(0x02U, m3Bytes);
    return w.ok() ? finalizeQmi(kQmiRequest, txnId, MsgM3Info, out, w.size(), cap) : 0U;
}

// ---- WLAN_INI (0x002F) and WLAN_CFG (0x0023) for WCN6855 hw2.0/hw2.1 ----
//
// qmi_wlanfw_wlan_ini_req_msg_v01_ei: TLV 0x10 = u8 enablefwlog.  Linux
// ath11k_qmi_firmware_start() calls ath11k_qmi_wlanfw_wlan_ini_send(ab, true)
// when hw_params.fw_wmi_diag_event is set (true for WCN6855 hw2.0/hw2.1).
// The request is sent after FW_INIT_DONE (0x0038), before WLAN_CFG, and its
// response must succeed before WLAN_CFG is emitted.
inline size_t encodeWlanIniReq(uint16_t txnId, bool enablefwlog, uint8_t *out, size_t cap) {
    if (!out || cap < kQmiHdrBytes) return 0U;
    TlvWriter w(out + kQmiHdrBytes, cap - kQmiHdrBytes);
    w.putU8(0x10U, enablefwlog ? 1U : 0U); // enablefwlog (valid)
    return w.ok() ? finalizeQmi(kQmiRequest, txnId, MsgWlanIni, out, w.size(), cap) : 0U;
}

constexpr unsigned kMaxNumCeV01 = 12U;          // QMI_WLANFW_MAX_NUM_CE_V01
constexpr unsigned kMaxNumSvcV01 = 24U;         // QMI_WLANFW_MAX_NUM_SVC_V01
constexpr unsigned kMaxNumShadowRegV2V01 = 36U; // QMI_WLANFW_MAX_NUM_SHADOW_REG_V2_V01
constexpr unsigned kMaxWlanHostVersionLenV01 = 16U; // QMI_WLANFW_MAX_STR_LEN_V01
constexpr uint32_t kPipeDirIn = 1U;       // QMI_WLFW_PIPEDIR_IN_V01
constexpr uint32_t kPipeDirOut = 2U;      // QMI_WLFW_PIPEDIR_OUT_V01
constexpr uint32_t kPipeDirInout = 3U;    // QMI_WLFW_PIPEDIR_INOUT_V01
constexpr uint32_t kPipeDirH2h = 4U;      // PIPEDIR_INOUT_H2H (qca6390/wcn6855 target table)
constexpr uint32_t kCeAttrNoInterrupt = 8U; // CE_ATTR_DIS_INTR (ce.h)

// qmi_wlanfw_ce_tgt_pipe_cfg_s_v01: five little-endian u32 fields.
struct CeTgtPipeCfg {
    uint32_t pipeNum;
    uint32_t pipeDir;
    uint32_t nentries;
    uint32_t nbytesMax;
    uint32_t flags;
};

// qmi_wlanfw_ce_svc_pipe_cfg_s_v01: three little-endian u32 fields.
struct CeSvcPipeCfg {
    uint32_t serviceId;
    uint32_t pipeDir;
    uint32_t pipeNum;
};

struct WlanCfgParams {
    const char *hostVersion; // NUL-terminated, 1..16 bytes on the wire (no NUL)
    const CeTgtPipeCfg *tgtCfg;
    uint8_t tgtCfgCount;
    const CeSvcPipeCfg *svcCfg;
    uint8_t svcCfgCount;
    const uint32_t *shadowRegV2;
    uint8_t shadowRegV2Count;
};

// WCN6855 hw2.0/hw2.1 target Copy Engine configuration:
// drivers/net/wireless/ath/ath11k/hw.c ath11k_target_ce_config_wlan_qca6390[].
// pipedir values are from ce.h PIPEDIR_{IN,OUT,INOUT,INOUT_H2H} = 1,2,3,4;
// CE_ATTR_FLAGS == 0 on little-endian; CE4/CE7 clear interrupts (flags 8).
// CE0..CE8 are programmed, CE9..CE11 belong to the MHI driver.  CE7 uses
// nentries/nbytes_max 0 (host-only ring), CE6/CE8 are target-autonomous.
inline constexpr CeTgtPipeCfg kWcn6855TgtCeCfg[] = {
    {0U, kPipeDirOut, 32U, 2048U, 0U},
    {1U, kPipeDirIn, 32U, 2048U, 0U},
    {2U, kPipeDirIn, 32U, 2048U, 0U},
    {3U, kPipeDirOut, 32U, 2048U, 0U},
    {4U, kPipeDirOut, 256U, 256U, kCeAttrNoInterrupt},
    {5U, kPipeDirIn, 32U, 2048U, 0U},
    {6U, kPipeDirInout, 32U, 16384U, 0U},
    {7U, kPipeDirH2h, 0U, 0U, kCeAttrNoInterrupt},
    {8U, kPipeDirInout, 32U, 16384U, 0U},
};

// HTC service IDs (htc.h SVC(group, idx) = (group << 8) | idx).
constexpr uint32_t kHtcSvcRsvdCtrl = 0x0001U;
constexpr uint32_t kHtcSvcWmiControl = 0x0100U;
constexpr uint32_t kHtcSvcWmiDataBe = 0x0101U;
constexpr uint32_t kHtcSvcWmiDataBk = 0x0102U;
constexpr uint32_t kHtcSvcWmiDataVi = 0x0103U;
constexpr uint32_t kHtcSvcWmiDataVo = 0x0104U;
constexpr uint32_t kHtcSvcHttDataMsg = 0x0300U;

// WCN6855 hw2.0/hw2.1 service-to-CE map:
// hw.c ath11k_target_service_to_ce_map_wlan_qca6390[] (14 entries; the
// {0,0,0} terminator is NOT sent and svc_to_ce_map_len == 14 in core.c).
// Order is preserved exactly: VO, BK, BE, VI (OUT to CE3 then IN from CE2),
// WMI_CONTROL (OUT CE3 / IN CE2), RSVD_CTRL (OUT CE0 / IN CE2),
// HTT_DATA_MSG (OUT CE4 / IN CE1).
inline constexpr CeSvcPipeCfg kWcn6855SvcToCeMap[] = {
    {kHtcSvcWmiDataVo, kPipeDirOut, 3U},
    {kHtcSvcWmiDataVo, kPipeDirIn, 2U},
    {kHtcSvcWmiDataBk, kPipeDirOut, 3U},
    {kHtcSvcWmiDataBk, kPipeDirIn, 2U},
    {kHtcSvcWmiDataBe, kPipeDirOut, 3U},
    {kHtcSvcWmiDataBe, kPipeDirIn, 2U},
    {kHtcSvcWmiDataVi, kPipeDirOut, 3U},
    {kHtcSvcWmiDataVi, kPipeDirIn, 2U},
    {kHtcSvcWmiControl, kPipeDirOut, 3U},
    {kHtcSvcWmiControl, kPipeDirIn, 2U},
    {kHtcSvcRsvdCtrl, kPipeDirOut, 0U},
    {kHtcSvcRsvdCtrl, kPipeDirIn, 2U},
    {kHtcSvcHttDataMsg, kPipeDirOut, 4U},
    {kHtcSvcHttDataMsg, kPipeDirIn, 1U},
};

// WLAN_CFG TLV 0x14 (shadow_reg_v2) target register addresses for WCN6855.
//
// Derived solely from the public Linux/GPL source (no firmware blob data):
//   hal.c:ath11k_hal_srng_update_shadow_config() computes
//     target = reg_start[HAL_HP_OFFSET_IN_REG_START]
//            + reg_size[HAL_HP_OFFSET_IN_REG_START] * ring_num
//            (+ HAL_OFFSET_FROM_HP_TO_TP == 4 for destination rings)
//   hal.c:ath11k_hal_srng_shadow_config() emits all non-CE, non-LMAC rings
//     in enum hal_ring_type order: REO_DST x4, REO_EXCEPTION, REO_REINJECT,
//     REO_CMD, REO_STATUS, TCL_DATA x3, TCL_CMD, TCL_STATUS, WBM_IDLE_LINK,
//     SW2WBM_RELEASE, WBM2SW_RELEASE x5  -> 20 entries (indices 0..19).
//   ce.c:ath11k_ce_shadow_config() then walks ath11k_host_ce_config_qca6390:
//     CE_SRC for i in {0,3,4,7}; CE_DST then CE_DST_STATUS for i in {1,2,5}
//     -> 10 entries (indices 20..29).  Total 30 <= HAL_SHADOW_NUM_REGS(36).
// Register inputs from hw.c:wcn6855_regs: hal_reo1_ring_hp=0x3030,
// hal_reo2_ring_hp=0x3038, hal_reo_tcl_ring_hp=0x3060, hal_sw2reo_ring_hp=0x3028,
// hal_reo_cmd_ring_hp=0x3020, hal_reo_status_hp=0x3078, hal_tcl1_ring_hp=0x2000,
// hal_tcl2_ring_hp=0x2008, hal_tcl_ring_hp=0x2018, hal_tcl_status_ring_hp=0x2030,
// hal_wbm_idle_link_ring_hp=0x30b0, hal_wbm_release_ring_hp=0x3018,
// hal_wbm0_ring_hp=0x30c0, hal_wbm1_ring_hp=0x30c8,
// hal_seq_wcss_umac_ce0_src_reg=0x1b80000, ce0_dst=0x1b81000,
// ce1_src=0x1b82000, ce1_dst=0x1b83000; WCSS bases REO 0xa38000, TCL 0xa44000,
// WBM 0xa34000; CE ring HP offset 0x400, DST_STATUS HP offset 0x408.
// First 20 entries (with decoding) are the same formula qwz.c uses.
//
//  0..3   REO_DST[0..3]       0x00a3b034 + 8*i (DST, ring_size 8)
//  4      REO_EXCEPTION       0x00a3b064 (0xa38000 + 0x3060 + 4)
//  5      REO_REINJECT        0x00a3b028 (0xa38000 + 0x3028)
//  6      REO_CMD             0x00a3b020 (0xa38000 + 0x3020)
//  7      REO_STATUS          0x00a3b07c (0xa38000 + 0x3078 + 4)
//  8..10  TCL_DATA[0..2]      0x00a46000 + 8*i
//  11     TCL_CMD             0x00a46018 (0xa44000 + 0x2018)
//  12     TCL_STATUS          0x00a46034 (0xa44000 + 0x2030 + 4)
//  15..19 WBM2SW_RELEASE[0..4] 0x00a370c4 + 8*i (DST, size 8)
//  20     CE_SRC[0]           0x01b80400
//  21/22  CE_DST[1] / DST_STATUS[1] 0x01b83400 / 0x01b8340c
//  23/24  CE_DST[2] / DST_STATUS[2] 0x01b85400 / 0x01b8540c
//  25     CE_SRC[3]           0x01b86400
//  26     CE_SRC[4]           0x01b88400
//  27/28  CE_DST[5] / DST_STATUS[5] 0x01b8b400 / 0x01b8b40c
//  29     CE_SRC[7]           0x01b8e400
inline constexpr uint32_t kWcn6855ShadowRegV2[] = {
    0x00A3B034U, 0x00A3B03CU, 0x00A3B044U, 0x00A3B04CU, // REO_DST[0..3]
    0x00A3B064U,                                        // REO_EXCEPTION
    0x00A3B028U,                                        // REO_REINJECT
    0x00A3B020U,                                        // REO_CMD
    0x00A3B07CU,                                        // REO_STATUS
    0x00A46000U, 0x00A46008U, 0x00A46010U,              // TCL_DATA[0..2]
    0x00A46018U,                                        // TCL_CMD
    0x00A46034U,                                        // TCL_STATUS
    0x00A370B0U,                                        // WBM_IDLE_LINK
    0x00A37018U,                                        // SW2WBM_RELEASE
    0x00A370C4U, 0x00A370CCU, 0x00A370D4U, 0x00A370DCU, 0x00A370E4U, // WBM2SW_RELEASE[0..4]
    0x01B80400U,                                        // CE_SRC[0]
    0x01B83400U, 0x01B8340CU,                           // CE_DST[1], CE_DST_STATUS[1]
    0x01B85400U, 0x01B8540CU,                           // CE_DST[2], CE_DST_STATUS[2]
    0x01B86400U,                                        // CE_SRC[3]
    0x01B88400U,                                        // CE_SRC[4]
    0x01B8B400U, 0x01B8B40CU,                           // CE_DST[5], CE_DST_STATUS[5]
    0x01B8E400U,                                        // CE_SRC[7]
};

// hal.c:ath11k_hal_srng_update_shadow_config: HOST writes TP for DST status.
// Keep the #13588 WLAN_CFG byte stream intact unless CE is explicitly selected.
struct W4Shadow {
    uint32_t words[30]{};
    constexpr W4Shadow() {
        for(unsigned i=0;i<30;++i)words[i]=kWcn6855ShadowRegV2[i];
        words[22]-=4;words[24]-=4;words[28]-=4;
    }
};
inline constexpr W4Shadow kLegacyW4Shadow{};
inline constexpr WlanCfgParams wcn6855WlanCfgParams(bool ce=false) {
    return WlanCfgParams{
        kWlanHostVersion,
        kWcn6855TgtCeCfg,
        static_cast<uint8_t>(sizeof(kWcn6855TgtCeCfg) / sizeof(kWcn6855TgtCeCfg[0])),
        kWcn6855SvcToCeMap,
        static_cast<uint8_t>(sizeof(kWcn6855SvcToCeMap) / sizeof(kWcn6855SvcToCeMap[0])),
        ce ? kWcn6855ShadowRegV2 : kLegacyW4Shadow.words,
        static_cast<uint8_t>(sizeof(kWcn6855ShadowRegV2) / sizeof(kWcn6855ShadowRegV2[0])),
    };
}

constexpr size_t kMaxWlanCfgQmiBytes =
    kQmiHdrBytes + (3U + kMaxWlanHostVersionLenV01) +
    (3U + 1U + kMaxNumCeV01 * 20U) + (3U + 1U + kMaxNumSvcV01 * 12U) +
    (3U + 1U + kMaxNumShadowRegV2V01 * 4U);

// Encodes QMI_WLANFW_WLAN_CFG_REQ_V01 (0x0023) per
// qmi_wlanfw_wlan_cfg_req_msg_v01_ei:
//   TLV 0x10 QMI_STRING host_version: only strlen bytes, no NUL/len prefix
//           (qmi_encdec.c qmi_encode_string_elem at enc_level 1)
//   TLV 0x11 u8 count + count * qmi_wlanfw_ce_tgt_pipe_cfg_s_v01 (20 B each)
//   TLV 0x12 u8 count + count * qmi_wlanfw_ce_svc_pipe_cfg_s_v01 (12 B each)
//   TLV 0x14 u8 count + count * qmi_wlanfw_shadow_reg_v2_cfg_s_v01 (u32 addr)
// shadow_reg (v1, TLV 0x13) is not used by WCN6855 (shadow_reg_valid = 0).
inline size_t encodeWlanCfgReq(uint16_t txnId, const WlanCfgParams &cfg,
                               uint8_t *out, size_t cap) {
    if (!out || cap < kQmiHdrBytes || !cfg.hostVersion) return 0U;
    size_t hvLen = 0U;
    while (hvLen <= kMaxWlanHostVersionLenV01 && cfg.hostVersion[hvLen] != '\0') ++hvLen;
    if (hvLen == 0U || hvLen > kMaxWlanHostVersionLenV01) return 0U;
    if (!cfg.tgtCfg || cfg.tgtCfgCount == 0U || cfg.tgtCfgCount > kMaxNumCeV01) return 0U;
    if (!cfg.svcCfg || cfg.svcCfgCount == 0U || cfg.svcCfgCount > kMaxNumSvcV01) return 0U;
    if (cfg.shadowRegV2Count > kMaxNumShadowRegV2V01) return 0U;
    if (cfg.shadowRegV2Count != 0U && !cfg.shadowRegV2) return 0U;

    TlvWriter w(out + kQmiHdrBytes, cap - kQmiHdrBytes);
    w.putRaw(0x10U, cfg.hostVersion, static_cast<uint16_t>(hvLen));

    uint8_t tgt[1U + kMaxNumCeV01 * 20U];
    tgt[0] = cfg.tgtCfgCount;
    size_t p = 1U;
    for (unsigned i = 0U; i < cfg.tgtCfgCount; ++i) {
        putLe32(tgt + p, cfg.tgtCfg[i].pipeNum);
        putLe32(tgt + p + 4U, cfg.tgtCfg[i].pipeDir);
        putLe32(tgt + p + 8U, cfg.tgtCfg[i].nentries);
        putLe32(tgt + p + 12U, cfg.tgtCfg[i].nbytesMax);
        putLe32(tgt + p + 16U, cfg.tgtCfg[i].flags);
        p += 20U;
    }
    w.putRaw(0x11U, tgt, static_cast<uint16_t>(p));

    uint8_t svc[1U + kMaxNumSvcV01 * 12U];
    svc[0] = cfg.svcCfgCount;
    p = 1U;
    for (unsigned i = 0U; i < cfg.svcCfgCount; ++i) {
        putLe32(svc + p, cfg.svcCfg[i].serviceId);
        putLe32(svc + p + 4U, cfg.svcCfg[i].pipeDir);
        putLe32(svc + p + 8U, cfg.svcCfg[i].pipeNum);
        p += 12U;
    }
    w.putRaw(0x12U, svc, static_cast<uint16_t>(p));

    if (cfg.shadowRegV2Count != 0U) {
        uint8_t shadow[1U + kMaxNumShadowRegV2V01 * 4U];
        shadow[0] = cfg.shadowRegV2Count;
        p = 1U;
        for (unsigned i = 0U; i < cfg.shadowRegV2Count; ++i) {
            putLe32(shadow + p, cfg.shadowRegV2[i]);
            p += 4U;
        }
        w.putRaw(0x14U, shadow, static_cast<uint16_t>(p));
    }
    return w.ok() ? finalizeQmi(kQmiRequest, txnId, MsgWlanCfg, out, w.size(), cap) : 0U;
}

inline size_t encodeWlanModeReq(uint16_t txnId, WlanMode mode, bool hwDebug,
                                uint8_t *out, size_t cap) {
    if (!out || cap < kQmiHdrBytes) return 0U;
    TlvWriter w(out + kQmiHdrBytes, cap - kQmiHdrBytes);
    w.putU32(0x01U, static_cast<uint32_t>(mode));
    w.putU8(0x10U, hwDebug ? 1U : 0U);
    return w.ok() ? finalizeQmi(kQmiRequest, txnId, MsgWlanMode, out, w.size(), cap) : 0U;
}

// ============================================================================
// 4. Deterministic W4 QRTR/QMI Handshake State Machine
// ============================================================================

// WCN6855 hw2.0/hw2.1 bring-up order (no cold-boot calibration):
//   NEW_SERVER -> IND_REGISTER -> HOST_CAP -> REQUEST_MEM -> RESPOND_MEM ->
//   FW_MEM_READY -> CAP -> BDF -> REGDB -> M3_INFO -> FW_INIT_DONE (0x0038) ->
//   WLAN_INI (0x002F) -> WLAN_CFG (0x0023) -> WLAN_MODE (0x0022, NORMAL) -> Ready.
// FW_READY (0x0021) is NOT the Ready gate for this chip: upstream commit
// 6fe62a8/b3ca323 routes non-cold-boot chips by FW_INIT_DONE -> MODE_ON.
enum class W4Stage : uint8_t {
    Idle = 0,
    WaitServer,
    WaitIndRegResp,
    WaitHostCapResp,
    WaitReqMemInd,
    NeedMemAlloc,
    WaitRespMemResp,
    WaitFwMemReady,
    WaitCapResp,
    SendBdf,
    WaitBdfResp,
    SendRegdb,
    WaitRegdbResp,
    WaitM3Resp,
    WaitFwInitDone,
    WaitWlanIniResp,
    WaitWlanCfgResp,
    WaitModeResp,
    Ready,
    Failed,
};

struct W4TxPacket {
    size_t len;
    uint8_t bytes[kQrtrHdrBytes + kQmiHdrBytes + 64U + kBdfMaxChunkBytes];
};

class W4QmiSession {
    bool ce_=false;
public:
    void reset() {
        stage_ = W4Stage::Idle;
        serverNode_ = 0U;
        serverPort_ = 0U;
        nextTxn_ = 1U;
        pendingTxn_ = 0U;
        pendingMsg_ = 0U;
        lastError_ = 0U;
        resumeTxCount_ = 0U;
        reqMem_ = {};
        cap_ = {};
        bdfData_ = nullptr;
        bdfSize_ = 0U;
        bdfOff_ = 0U;
        bdfSeg_ = 0U;
        regdbData_ = nullptr;
        regdbSize_ = 0U;
        regdbOff_ = 0U;
        regdbSeg_ = 0U;
        m3Iova_ = 0ULL;
        m3Size_ = 0U;
        fwInitDoneSeen_ = false;
        fwReadySeen_ = false;
    }

    W4Stage stage() const { return stage_; }
    uint32_t serverNode() const { return serverNode_; }
    uint32_t serverPort() const { return serverPort_; }
    uint16_t lastError() const { return lastError_; }
    uint32_t resumeTxCount() const { return resumeTxCount_; }
    const RequestMemInd &requestedMem() const { return reqMem_; }
    const TargetCap &targetCap() const { return cap_; }
    // FW_READY_IND (0x0021) is only recorded: on WCN6855 (cbcal_restart_fw=false,
    // no cold boot calibration) it is not the gate for the normal bring-up.
    bool fwReadySeen() const { return fwReadySeen_; }
    // FW_INIT_DONE_IND (0x0038) is the gate that starts INI -> CFG -> MODE.
    bool fwInitDoneSeen() const { return fwInitDoneSeen_; }

    // Emit initial QRTR HELLO + NEW_LOOKUP for WLFW service (0x45).
    bool start(W4TxPacket &helloOut, W4TxPacket &lookupOut, bool ce=false) {
        reset();
        ce_=ce;
        QrtrCtrlPkt hello{};
        hello.cmd = QrtrHello;
        helloOut.len = encodeQrtrCtrl(kQrtrHostNode, kQrtrNodeBroadcast, hello,
                                      helloOut.bytes, sizeof(helloOut.bytes));
        QrtrCtrlPkt lookup{};
        lookup.cmd = QrtrNewLookup;
        lookup.service = kWlfwServiceId;
        lookup.instance = kWlfwInstanceQca6390;
        lookup.node = kQrtrHostNode;
        lookup.port = kQrtrHostClientPort;
        lookupOut.len = encodeQrtrCtrl(kQrtrHostNode, kQrtrNodeBroadcast, lookup,
                                       lookupOut.bytes, sizeof(lookupOut.bytes));
        if (!helloOut.len || !lookupOut.len) {
            stage_ = W4Stage::Failed;
            return false;
        }
        stage_ = W4Stage::WaitServer;
        return true;
    }

    // Feed an inbound QRTR frame from MHI IPCR RX (channel 21).
    // If an outbound reply is produced, `txOut.len > 0`.
    // If the firmware requested confirm_rx, `resumeOut.len > 0` must also be sent.
    bool onRxFrame(const uint8_t *frame, size_t len, W4TxPacket &txOut, W4TxPacket &resumeOut) {
        txOut.len = 0U;
        resumeOut.len = 0U;
        if (stage_ == W4Stage::Failed || stage_ == W4Stage::Idle) return false;

        QrtrHdrV1 h{};
        const uint8_t *payload = nullptr;
        size_t payloadLen = 0U;
        if (!decodeQrtrFrame(frame, len, h, &payload, &payloadLen)) {
            return false;
        }

        if (h.type == QrtrData && (!serverPort_ || h.srcNode != serverNode_ ||
            h.srcPort != serverPort_ || h.dstNode != kQrtrHostNode ||
            h.dstPort != kQrtrHostClientPort)) return true;
        if (h.confirmRx) {
            QrtrCtrlPkt rtx{};
            rtx.cmd = QrtrResumeTx;
            rtx.service = h.dstNode; // client.node in union
            rtx.instance = h.dstPort; // client.port in union
            resumeOut.len = encodeQrtrCtrl(kQrtrHostNode, h.srcNode, rtx,
                                           resumeOut.bytes, sizeof(resumeOut.bytes));
            if (!resumeOut.len) return false;
            // Linux af_qrtr.c qrtr_send_resume_tx: local client -> remote
            // endpoint. Control socket addresses do not identify this flow.
            putLe32(resumeOut.bytes + 12, h.dstPort);
            putLe32(resumeOut.bytes + 28, h.srcPort);
            ++resumeTxCount_;
        }

        if (h.type == QrtrNewServer) {
            QrtrCtrlPkt ctrl{};
            if (!decodeQrtrCtrl(payload, payloadLen, ctrl)) return false;
            if (ctrl.cmd == QrtrNewServer && ctrl.service == kWlfwServiceId &&
                ctrl.node && ctrl.node == h.srcNode && ctrl.node != kQrtrNodeBroadcast &&
                ctrl.port && ctrl.port != kQrtrPortCtrl &&
                ((ctrl.instance >> 8) == kWlfwInstanceQca6390 || !(ctrl.instance >> 8)) &&
                (ctrl.instance & 0xFFU) == kWlfwServiceVers &&
                stage_ == W4Stage::WaitServer) {
                serverNode_ = ctrl.node;
                serverPort_ = ctrl.port;
                return sendIndRegister(txOut);
            }
            return true;
        }
        if(h.type==QrtrDelServer) {
            QrtrCtrlPkt ctrl{};
            if(!decodeQrtrCtrl(payload,payloadLen,ctrl))return false;
            if(!serverPort_ || ctrl.service!=kWlfwServiceId || ctrl.node!=serverNode_ ||
               ctrl.port!=serverPort_)return true;
        }
        if (h.type == QrtrBye || h.type == QrtrDelServer) {
            stage_ = W4Stage::Failed;
            lastError_ = 0xFFFFU;
            return false;
        }
        if (h.type != QrtrData) return true;

        QmiHdr qh{};
        const uint8_t *body = nullptr;
        size_t bodyLen = 0U;
        if (!decodeQmiHdr(payload, payloadLen, qh, &body, &bodyLen)) return false;

        if (qh.type == kQmiIndication) {
            return handleIndication(qh.msgId, body, bodyLen, txOut);
        }
        if (qh.type == kQmiResponse) {
            return handleResponse(qh, body, bodyLen, txOut);
        }
        return true;
    }

    // Called by host after allocating SMMU IOVA buffers for requestedMem().
    bool supplyMemSegments(const MemSegResp *segs, unsigned count, W4TxPacket &txOut) {
        txOut.len = 0U;
        if (stage_ != W4Stage::NeedMemAlloc || !segs || count == 0U ||
            count != reqMem_.count) {
            return false;
        }
        // The response must mirror exactly the requested segments: same count,
        // order, size and type.  Responding with fewer/more/other segments is
        // rejected before anything is queued to firmware.
        for (unsigned i = 0U; i < count; ++i) {
            if (segs[i].size != reqMem_.segs[i].size ||
                segs[i].type != reqMem_.segs[i].type) {
                return false;
            }
        }
        // 1B count + 52 * 17B + QMI header + TLVs fits here.
        uint8_t qmiBuf[kQmiHdrBytes + 3U + 1U + kMaxMemSegs * 17U];
        const uint16_t txn = nextTxn_;
        const size_t qLen = encodeRespondMemReq(txn, segs, count, qmiBuf, sizeof(qmiBuf));
        // encodeRespondMemReq rejects zero-length, null/unaligned/out-of-range
        // IOVAs, aliased mappings and >52 entries.  A bad host response is a
        // caller error: leave NeedMemAlloc intact so a valid map can be retried.
        if (!qLen) return false;
        if (!wrapData(qmiBuf, qLen, txOut)) return false;
        (void)allocTxn(); // commit the peeked txn only after successful encode
        pendingTxn_ = txn;
        pendingMsg_ = MsgRespondMem;
        stage_ = W4Stage::WaitRespMemResp;
        return true;
    }

    // Called by host after TargetCap arrives and host resolves board-2.bin + regdb.bin + m3.bin.
    bool supplyFirmwareBlobs(const uint8_t *bdfData, uint32_t bdfSize,
                             const uint8_t *regdbData, uint32_t regdbSize,
                             uint64_t m3Iova, uint32_t m3Size,
                             W4TxPacket &txOut) {
        txOut.len = 0U;
        if (stage_ != W4Stage::SendBdf || !bdfData || !bdfSize || !m3Size ||
            !m3Iova || m3Iova >= 0x100000000ULL || m3Size > 0x100000000ULL-m3Iova || (m3Iova & 4095ULL) != 0ULL) {
            return false;
        }
        bdfData_ = bdfData;
        bdfSize_ = bdfSize;
        bdfOff_ = 0U;
        bdfSeg_ = 0U;
        regdbData_ = regdbData;
        regdbSize_ = regdbSize;
        regdbOff_ = 0U;
        regdbSeg_ = 0U;
        m3Iova_ = m3Iova;
        m3Size_ = m3Size;
        // ath11k_qmi_event_load_bdf: regulatory data precedes board data.
        return regdbData_ && regdbSize_ ? sendNextRegdbChunk(txOut) : sendNextBdfChunk(txOut);
    }

private:
    uint16_t allocTxn() {
        const uint16_t t = nextTxn_++;
        if (nextTxn_ == 0U) nextTxn_ = 1U;
        return t;
    }

    bool wrapData(const uint8_t *qmi, size_t qLen, W4TxPacket &txOut) {
        QrtrHdrV1 h{};
        h.version = kQrtrVersion1;
        h.type = QrtrData;
        h.srcNode = kQrtrHostNode;
        h.srcPort = kQrtrHostClientPort;
        h.confirmRx = 0U;
        h.size = static_cast<uint32_t>(qLen);
        h.dstNode = serverNode_;
        h.dstPort = serverPort_;
        txOut.len = encodeQrtrFrame(h, qmi, qLen, txOut.bytes, sizeof(txOut.bytes));
        if (!txOut.len) {
            stage_ = W4Stage::Failed;
            return false;
        }
        return true;
    }

    bool sendIndRegister(W4TxPacket &txOut) {
        const uint16_t txn = allocTxn();
        uint8_t qmi[128];
        const size_t qLen = encodeIndRegisterReq(txn, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        pendingTxn_ = txn;
        pendingMsg_ = MsgIndRegister;
        stage_ = W4Stage::WaitIndRegResp;
        return true;
    }

    bool sendHostCap(W4TxPacket &txOut) {
        const uint16_t txn = allocTxn();
        uint8_t qmi[128];
        const size_t qLen = encodeHostCapReq(txn, 0U, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        pendingTxn_ = txn;
        pendingMsg_ = MsgHostCap;
        stage_ = W4Stage::WaitHostCapResp;
        return true;
    }

    bool sendCapReq(W4TxPacket &txOut) {
        const uint16_t txn = allocTxn();
        uint8_t qmi[16];
        const size_t qLen = encodeCapReq(txn, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        pendingTxn_ = txn;
        pendingMsg_ = MsgCap;
        stage_ = W4Stage::WaitCapResp;
        return true;
    }

    bool sendNextBdfChunk(W4TxPacket &txOut) {
        const uint32_t rem = bdfSize_ - bdfOff_;
        const uint16_t n = static_cast<uint16_t>(rem > kBdfMaxChunkBytes ? kBdfMaxChunkBytes : rem);
        const bool isEnd = (bdfOff_ + n >= bdfSize_);
        const uint16_t txn = allocTxn();
        auto &qmi=chunk_;
        const BdfType bdfType =
            (bdfSize_ >= 4U && bdfData_[0] == 0x7fU && bdfData_[1] == static_cast<uint8_t>('E') &&
             bdfData_[2] == static_cast<uint8_t>('L') && bdfData_[3] == static_cast<uint8_t>('F'))
                ? BdfTypeElf
                : BdfTypeBin;
        const size_t qLen = encodeBdfDownloadChunk(txn, cap_.hasBoardInfo ? cap_.boardId : 255U, rem, bdfSeg_,
                                                   bdfData_ + bdfOff_, n, isEnd,
                                                   bdfType, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        bdfOff_ += n;
        ++bdfSeg_;
        pendingTxn_ = txn;
        pendingMsg_ = MsgBdfDownload;
        stage_ = W4Stage::WaitBdfResp;
        return true;
    }

    bool sendNextRegdbChunk(W4TxPacket &txOut) {
        const uint32_t rem = regdbSize_ - regdbOff_;
        const uint16_t n = static_cast<uint16_t>(rem > kBdfMaxChunkBytes ? kBdfMaxChunkBytes : rem);
        const bool isEnd = (regdbOff_ + n >= regdbSize_);
        const uint16_t txn = allocTxn();
        auto &qmi=chunk_;
        const size_t qLen = encodeBdfDownloadChunk(txn, cap_.hasBoardInfo ? cap_.boardId : 255U, rem, regdbSeg_,
                                                   regdbData_ + regdbOff_, n, isEnd,
                                                   BdfTypeRegdb, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        regdbOff_ += n;
        ++regdbSeg_;
        pendingTxn_ = txn;
        pendingMsg_ = MsgBdfDownload;
        stage_ = W4Stage::WaitRegdbResp;
        return true;
    }

    bool sendM3Info(W4TxPacket &txOut) {
        const uint16_t txn = allocTxn();
        uint8_t qmi[64];
        const size_t qLen = encodeM3InfoReq(txn, m3Iova_, m3Size_, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        pendingTxn_ = txn;
        pendingMsg_ = MsgM3Info;
        stage_ = W4Stage::WaitM3Resp;
        return true;
    }

    bool sendWlanMode(W4TxPacket &txOut) {
        const uint16_t txn = allocTxn();
        uint8_t qmi[64];
        // WLAN_MODE (0x0022) is sent only after FW_INIT_DONE and a successful
        // WLAN_INI + WLAN_CFG exchange.  ModeMission == 0 == NORMAL.
        const size_t qLen = encodeWlanModeReq(txn, ModeMission, false, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        pendingTxn_ = txn;
        pendingMsg_ = MsgWlanMode;
        stage_ = W4Stage::WaitModeResp;
        return true;
    }

    bool sendWlanIni(W4TxPacket &txOut) {
        const uint16_t txn = allocTxn();
        uint8_t qmi[32];
        const size_t qLen = encodeWlanIniReq(txn, true, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        pendingTxn_ = txn;
        pendingMsg_ = MsgWlanIni;
        stage_ = W4Stage::WaitWlanIniResp;
        return true;
    }

    bool sendWlanCfg(W4TxPacket &txOut) {
        const uint16_t txn = allocTxn();
        uint8_t qmi[kMaxWlanCfgQmiBytes];
        const WlanCfgParams cfg = wcn6855WlanCfgParams(ce_);
        const size_t qLen = encodeWlanCfgReq(txn, cfg, qmi, sizeof(qmi));
        if (!qLen || !wrapData(qmi, qLen, txOut)) return false;
        pendingTxn_ = txn;
        pendingMsg_ = MsgWlanCfg;
        stage_ = W4Stage::WaitWlanCfgResp;
        return true;
    }

    bool handleIndication(uint16_t msgId, const uint8_t *body, size_t bodyLen, W4TxPacket &txOut) {
        if (msgId == MsgRequestMemInd && stage_ == W4Stage::WaitReqMemInd) {
            if (!decodeRequestMemInd(body, bodyLen, reqMem_)) {
                stage_ = W4Stage::Failed;
                return false;
            }
            stage_ = W4Stage::NeedMemAlloc;
            return true;
        }
        if (msgId == MsgFwMemReadyInd && stage_ == W4Stage::WaitFwMemReady) {
            return sendCapReq(txOut);
        }
        // FW_READY (0x0021) is NOT the final Ready trigger.  Per upstream
        // qmi.c (after commit b3ca323) and commit 6fe62a8, chips without cold
        // boot calibration finish as: FW_INIT_DONE -> MODE_ON.  WCN6855 hw2.0/
        // hw2.1 has coldboot_cal_*=false and cbcal_restart_fw=false.  Record it
        // for diagnostics only; it never changes stage or emits a request.
        if (msgId == MsgFwReadyInd) {
            fwReadySeen_ = true;
            return true;
        }
        // FW_INIT_DONE (0x0038) gates WLAN_INI -> WLAN_CFG -> WLAN_MODE.
        // It may race with the M3_INFO response: if it arrives while WaitM3Resp
        // buffer the fact and send INI once the M3 response is accepted.
        if (msgId == MsgFwInitDoneInd && !fwInitDoneSeen_ &&
            (stage_ == W4Stage::WaitM3Resp || stage_ == W4Stage::WaitFwInitDone)) {
            fwInitDoneSeen_ = true;
            if (stage_ == W4Stage::WaitFwInitDone) return sendWlanIni(txOut);
            return true;
        }
        return true;
    }

    bool handleResponse(const QmiHdr &qh, const uint8_t *body, size_t bodyLen, W4TxPacket &txOut) {
        if (qh.txnId != pendingTxn_ || qh.msgId != pendingMsg_) return false;
        const QmiResult res = parseQmiResult(body, bodyLen);
        if (!res.ok()) {
            lastError_ = res.present ? res.error : 0xFFFEU;
            stage_ = W4Stage::Failed;
            return false;
        }
        switch (stage_) {
        case W4Stage::WaitIndRegResp:
            return sendHostCap(txOut);
        case W4Stage::WaitHostCapResp:
            stage_ = W4Stage::WaitReqMemInd;
            return true;
        case W4Stage::WaitRespMemResp:
            stage_ = W4Stage::WaitFwMemReady;
            return true;
        case W4Stage::WaitCapResp:
            if (!decodeCapResp(body, bodyLen, cap_)) {
                stage_ = W4Stage::Failed;
                return false;
            }
            stage_ = W4Stage::SendBdf;
            return true;
        case W4Stage::WaitBdfResp:
            if (bdfOff_ < bdfSize_) return sendNextBdfChunk(txOut);

            return sendM3Info(txOut);
        case W4Stage::WaitRegdbResp:
            if (regdbOff_ < regdbSize_) return sendNextRegdbChunk(txOut);
            return sendNextBdfChunk(txOut);
        case W4Stage::WaitM3Resp:
            if (fwInitDoneSeen_) return sendWlanIni(txOut);
            stage_ = W4Stage::WaitFwInitDone;
            return true;
        case W4Stage::WaitWlanIniResp:
            return sendWlanCfg(txOut);
        case W4Stage::WaitWlanCfgResp:
            return sendWlanMode(txOut);
        case W4Stage::WaitModeResp:
            // Normal mode was accepted after FW_INIT_DONE; QMI bring-up is done.
            stage_ = W4Stage::Ready;
            return true;
        default:
            return false;
        }
    }

    // One worker owns this session. Never put 6 KiB chunks on the XNU stack.
    uint8_t chunk_[kQmiHdrBytes + 64U + kBdfMaxChunkBytes]{};
    W4Stage stage_ = W4Stage::Idle;
    uint32_t serverNode_ = 0U;
    uint32_t serverPort_ = 0U;
    uint16_t nextTxn_ = 1U;
    uint16_t pendingTxn_ = 0U;
    uint16_t pendingMsg_ = 0U;
    uint16_t lastError_ = 0U;
    uint32_t resumeTxCount_ = 0U;
    RequestMemInd reqMem_{};
    TargetCap cap_{};
    const uint8_t *bdfData_ = nullptr;
    uint32_t bdfSize_ = 0U;
    uint32_t bdfOff_ = 0U;
    uint32_t bdfSeg_ = 0U;
    const uint8_t *regdbData_ = nullptr;
    uint32_t regdbSize_ = 0U;
    uint32_t regdbOff_ = 0U;
    uint32_t regdbSeg_ = 0U;
    uint64_t m3Iova_ = 0ULL;
    uint32_t m3Size_ = 0U;
    bool fwInitDoneSeen_ = false;
    bool fwReadySeen_ = false;
};

} // namespace gaokun::wifi::qmi
