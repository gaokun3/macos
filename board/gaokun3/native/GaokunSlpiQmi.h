// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding, integer-only (-mgeneral-regs-only), zero-alloc QMI 0x190
// (SNS_CLIENT_SVC) + minimal Protobuf codec for SC8280XP gaokun3 SLPI sensors.
//
// Same-board quirk enforced here:
//   gaokun3 TCS3701 advertises two "ambient_light" SUIDs. The ON_CHANGE SUID
//   {0xef49dfb91c177728, 0x57069a9c48dd76bd} errors/fails when enabled and is
//   always skipped in favor of the continuous streaming SUID (2 Hz = 0x40000000).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::slpi_qmi {

inline constexpr uint32_t kSscServiceId = 400u; // 0x0190 SNS_CLIENT_SVC
inline constexpr uint32_t kQmiHeaderBytes = 7u;
inline constexpr uint8_t kQmiTypeReq = 0u;
inline constexpr uint8_t kQmiTypeResp = 2u;
inline constexpr uint8_t kQmiTypeInd = 4u;

inline constexpr uint16_t kQmiMsgControl = 0x0020u;
inline constexpr uint16_t kQmiMsgRepSmall = 0x0021u;
inline constexpr uint16_t kQmiMsgRepLarge = 0x0022u;

inline constexpr uint32_t kMsgReqAttr = 1u;
inline constexpr uint32_t kMsgDisable = 10u;
inline constexpr uint32_t kMsgRspAttr = 128u;
inline constexpr uint32_t kMsgErrEvt = 130u;
inline constexpr uint32_t kMsgReqSuid = 512u;
inline constexpr uint32_t kMsgReqEnCont = 513u;
inline constexpr uint32_t kMsgReqOnChange = 514u;
inline constexpr uint32_t kMsgRspSuid = 768u;
inline constexpr uint32_t kMsgRepMeas = 1025u;

inline constexpr uint32_t kProcApss = 1u;
inline constexpr uint32_t kDeliveryWakeup = 0u;

inline constexpr uint32_t kRate2HzBits = 0x40000000u;  // 2.0f Hz
inline constexpr uint32_t kRate5HzBits = 0x40a00000u;  // 5.0f Hz
inline constexpr uint32_t kRate20HzBits = 0x41a00000u; // 20.0f Hz

inline constexpr uint32_t kMaxMilli = 100000000u;      // 100,000.000 units
inline constexpr uint32_t kMaxChannels = 6u;

struct Suid {
    uint64_t lo = 0;
    uint64_t hi = 0;
    bool valid() const { return lo != 0ULL || hi != 0ULL; }
    bool operator==(const Suid &o) const { return lo == o.lo && hi == o.hi; }
    bool operator!=(const Suid &o) const { return !(*this == o); }
};

inline constexpr Suid kSuidLookup{0xababababababababULL, 0xababababababababULL};
inline constexpr Suid kBuggyTcs3701Als{0xef49dfb91c177728ULL, 0x57069a9c48dd76bdULL};

inline uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(rd16(p)) | (static_cast<uint32_t>(rd16(p + 2)) << 16);
}
inline uint64_t rd64(const uint8_t *p) {
    return static_cast<uint64_t>(rd32(p)) | (static_cast<uint64_t>(rd32(p + 4)) << 32);
}
inline void wr16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>(v >> 8);
}
inline void wr32(uint8_t *p, uint32_t v) {
    wr16(p, static_cast<uint16_t>(v & 0xffffu));
    wr16(p + 2, static_cast<uint16_t>(v >> 16));
}
inline void wr64(uint8_t *p, uint64_t v) {
    wr32(p, static_cast<uint32_t>(v & 0xffffffffu));
    wr32(p + 4, static_cast<uint32_t>(v >> 32));
}

// Pure-integer IEEE-754 binary32 -> signed milli-units (0.001 resolution).
// Rejects NaN/Inf. Exact round-to-nearest; clamps to [-100,000,000, +100,000,000].
inline bool f32BitsToMilli(uint32_t bits, int32_t &outMilli) {
    const uint32_t sign = bits >> 31;
    const uint32_t expRaw = (bits >> 23) & 0xffu;
    const uint32_t frac = bits & 0x7fffffu;
    if (expRaw == 0xffu) return false; // NaN or Inf
    if (expRaw == 0u) {
        outMilli = 0; // +/-0 or subnormal (< 1.2e-38)
        return true;
    }
    const int e = static_cast<int>(expRaw) - 127;
    if (e < -12) {
        outMilli = 0; // < 0.000244 -> rounds to 0 milli
        return true;
    }
    uint64_t mag = 0;
    if (e >= 17) {
        mag = kMaxMilli; // >= 131072.0 -> clamp at 100,000.000
    } else {
        const uint64_t sig = (UINT64_C(0x800000) | frac) * 1000ULL;
        const int shift = 23 - e; // in [7..35]
        const uint64_t half = UINT64_C(1) << (shift - 1);
        mag = (sig + half) >> shift;
        if (mag > kMaxMilli) mag = kMaxMilli;
    }
    const int32_t v = static_cast<int32_t>(mag);
    outMilli = sign ? -v : v;
    return true;
}

// Pure-integer IEEE-754 binary32 -> non-negative millilux [0, 100,000,000].
inline bool f32BitsToMilliLux(uint32_t bits, uint32_t &outMilliLux) {
    int32_t v = 0;
    if (!f32BitsToMilli(bits, v)) return false;
    if (v < 0) return false;
    outMilliLux = static_cast<uint32_t>(v);
    return true;
}

// ---- Minimal Protobuf Writer / Reader ----
struct PbWriter {
    uint8_t *buf = nullptr;
    uint32_t pos = 0;
    uint32_t cap = 0;
    bool err = false;

    void putByte(uint8_t b) {
        if (pos < cap) buf[pos++] = b;
        else err = true;
    }
    void putVarint(uint64_t v) {
        do {
            uint8_t b = static_cast<uint8_t>(v & 0x7fu);
            v >>= 7;
            if (v) b |= 0x80u;
            putByte(b);
        } while (v);
    }
    void putTag(uint32_t field, uint32_t wire) {
        putVarint((static_cast<uint64_t>(field) << 3) | (wire & 7u));
    }
    void putFixed32(uint32_t v) {
        for (unsigned i = 0; i < 4u; ++i) putByte(static_cast<uint8_t>(v >> (8u * i)));
    }
    void putFixed64(uint64_t v) {
        for (unsigned i = 0; i < 8u; ++i) putByte(static_cast<uint8_t>(v >> (8u * i)));
    }
    void putBytes(uint32_t field, const void *data, uint32_t len) {
        putTag(field, 2u);
        putVarint(len);
        if (len > cap - pos) {
            err = true;
            return;
        }
        if (len && data) memcpy(buf + pos, data, len);
        pos += len;
    }
};

struct PbReader {
    const uint8_t *buf = nullptr;
    uint32_t pos = 0;
    uint32_t len = 0;

    bool readVarint(uint64_t &out) {
        out = 0;
        for (unsigned shift = 0; shift < 64u && pos < len; shift += 7u) {
            const uint8_t b = buf[pos++];
            out |= static_cast<uint64_t>(b & 0x7fu) << shift;
            if (!(b & 0x80u)) return true;
        }
        return false;
    }
    bool readFixed32(uint32_t &out) {
        if (4u > len - pos) return false;
        out = rd32(buf + pos);
        pos += 4u;
        return true;
    }
    bool readFixed64(uint64_t &out) {
        if (8u > len - pos) return false;
        out = rd64(buf + pos);
        pos += 8u;
        return true;
    }
    bool readBytes(const uint8_t *&outPtr, uint32_t &outLen) {
        uint64_t n = 0;
        if (!readVarint(n) || n > len - pos) return false;
        outPtr = buf + pos;
        outLen = static_cast<uint32_t>(n);
        pos += outLen;
        return true;
    }
    bool skip(uint32_t wire) {
        uint64_t v = 0;
        switch (wire) {
        case 0u: return readVarint(v);
        case 1u: if (8u > len - pos) return false; pos += 8u; return true;
        case 2u: if (!readVarint(v) || v > len - pos) return false; pos += static_cast<uint32_t>(v); return true;
        case 5u: if (4u > len - pos) return false; pos += 4u; return true;
        default: return false;
        }
    }
};

// ---- QMI 0x0020 Control Request Encoders ----
inline uint32_t encodeControlQmi(uint8_t *out, uint32_t cap, uint16_t txn,
                                 Suid suid, uint32_t msgId,
                                 const uint8_t *inner, uint32_t innerLen,
                                 uint32_t batchPeriodUs = 0u) {
    if (!out) return 0u;
    uint8_t suidBuf[24];
    PbWriter ws{suidBuf, 0, sizeof(suidBuf), false};
    ws.putTag(1u, 1u); ws.putFixed64(suid.lo);
    ws.putTag(2u, 1u); ws.putFixed64(suid.hi);

    uint8_t suspBuf[16];
    PbWriter wsu{suspBuf, 0, sizeof(suspBuf), false};
    wsu.putTag(1u, 0u); wsu.putVarint(kProcApss);
    wsu.putTag(2u, 0u); wsu.putVarint(kDeliveryWakeup);

    uint8_t bodyBuf[160];
    PbWriter wb{bodyBuf, 0, sizeof(bodyBuf), false};
    if (batchPeriodUs > 0u) {
        uint8_t batch[16];
        PbWriter wbp{batch, 0, sizeof(batch), false};
        wbp.putTag(1u, 0u); wbp.putVarint(batchPeriodUs);
        wb.putBytes(1u, batch, wbp.pos);
    }
    if (inner && innerLen > 0u) wb.putBytes(2u, inner, innerLen);

    uint8_t pb[256];
    PbWriter w{pb, 0, sizeof(pb), false};
    w.putBytes(1u, suidBuf, ws.pos);
    w.putTag(2u, 5u); w.putFixed32(msgId);
    w.putBytes(3u, suspBuf, wsu.pos);
    w.putBytes(4u, bodyBuf, wb.pos);
    if (ws.err || wsu.err || wb.err || w.err) return 0u;

    // 7B QMI hdr + TLV 0x01 ([u16 pbLen][pb]) + TLV 0x10 ([u8 report_type=0])
    const uint32_t tlv1ValLen = 2u + w.pos;
    const uint32_t tlvTotal = (3u + tlv1ValLen) + 4u;
    const uint32_t total = kQmiHeaderBytes + tlvTotal;
    if (total > cap || tlvTotal > 0xffffu) return 0u;

    out[0] = kQmiTypeReq;
    wr16(out + 1u, txn ? txn : 1u);
    wr16(out + 3u, kQmiMsgControl);
    wr16(out + 5u, static_cast<uint16_t>(tlvTotal));
    uint32_t off = kQmiHeaderBytes;
    out[off++] = 0x01u;
    wr16(out + off, static_cast<uint16_t>(tlv1ValLen)); off += 2u;
    wr16(out + off, static_cast<uint16_t>(w.pos)); off += 2u;
    memcpy(out + off, pb, w.pos); off += w.pos;
    out[off++] = 0x10u;
    wr16(out + off, 1u); off += 2u;
    out[off++] = 0x00u; // SNS_CLIENT_REPORT_TYPE_SMALL
    return off;
}

inline uint32_t encodeSuidLookup(uint8_t *out, uint32_t cap, uint16_t txn,
                                 const char *dataType, bool defaultOnly = false,
                                 bool registerUpdates = false) {
    if (!dataType) return 0u;
    const size_t slen = strlen(dataType);
    if (slen > 48u) return 0u;
    uint8_t sub[64];
    PbWriter wi{sub, 0, sizeof(sub), false};
    wi.putBytes(1u, dataType, static_cast<uint32_t>(slen));
    if (registerUpdates) {
        wi.putTag(2u, 0u); wi.putVarint(1u);
    }
    wi.putTag(3u, 0u); wi.putVarint(defaultOnly ? 1u : 0u);
    if (wi.err) return 0u;
    return encodeControlQmi(out, cap, txn, kSuidLookup, kMsgReqSuid, sub, wi.pos);
}

inline uint32_t encodeAttrReq(uint8_t *out, uint32_t cap, uint16_t txn, Suid suid) {
    return encodeControlQmi(out, cap, txn, suid, kMsgReqAttr, nullptr, 0u);
}

inline uint32_t encodeEnableCont(uint8_t *out, uint32_t cap, uint16_t txn, Suid suid,
                                 uint32_t rateBits = kRate2HzBits, uint32_t batchPeriodUs = 0u) {
    if (suid == kBuggyTcs3701Als) return 0u;
    uint8_t sub[8];
    PbWriter wi{sub, 0, sizeof(sub), false};
    wi.putTag(1u, 5u); wi.putFixed32(rateBits);
    if (wi.err) return 0u;
    return encodeControlQmi(out, cap, txn, suid, kMsgReqEnCont, sub, wi.pos, batchPeriodUs);
}

inline uint32_t encodeEnableOnChange(uint8_t *out, uint32_t cap, uint16_t txn, Suid suid) {
    if (suid == kBuggyTcs3701Als) return 0u;
    return encodeControlQmi(out, cap, txn, suid, kMsgReqOnChange, nullptr, 0u);
}

inline uint32_t encodeDisable(uint8_t *out, uint32_t cap, uint16_t txn, Suid suid) {
    return encodeControlQmi(out, cap, txn, suid, kMsgDisable, nullptr, 0u);
}

// ---- QMI Framing Helpers ----
struct QmiView {
    uint8_t type = 0;
    uint16_t txn = 0;
    uint16_t msgId = 0;
    uint16_t tlvLen = 0;
    const uint8_t *tlvs = nullptr;
};

inline bool parseQmiHeader(const uint8_t *data, uint32_t len, QmiView &m) {
    m = {};
    if (!data || len < kQmiHeaderBytes) return false;
    m.type = data[0];
    m.txn = rd16(data + 1u);
    m.msgId = rd16(data + 3u);
    m.tlvLen = rd16(data + 5u);
    if (m.tlvLen != len - kQmiHeaderBytes) return false;
    m.tlvs = data + kQmiHeaderBytes;
    for (uint32_t at = 0; at < m.tlvLen;) {
        if (m.tlvLen - at < 3u) return false;
        const uint32_t sz = rd16(m.tlvs + at + 1u);
        if (sz > m.tlvLen - at - 3u) return false;
        at += 3u + sz;
    }
    return true;
}

inline const uint8_t *findQmiTlv(const QmiView &m, uint8_t tag, uint32_t &outSize) {
    outSize = 0;
    for (uint32_t at = 0; at + 3u <= m.tlvLen;) {
        const uint32_t sz = rd16(m.tlvs + at + 1u);
        if (sz > m.tlvLen - at - 3u) return nullptr;
        if (m.tlvs[at] == tag) {
            outSize = sz;
            return m.tlvs + at + 3u;
        }
        at += 3u + sz;
    }
    return nullptr;
}

inline bool decodeSuid(const uint8_t *buf, uint32_t len, Suid &out) {
    PbReader r{buf, 0, len};
    bool gotLo = false, gotHi = false;
    while (r.pos < r.len) {
        uint64_t tag = 0;
        if (!r.readVarint(tag)) return false;
        const uint32_t f = static_cast<uint32_t>(tag >> 3);
        const uint32_t w = static_cast<uint32_t>(tag & 7u);
        if (f == 1u && w == 1u) { if (!r.readFixed64(out.lo)) return false; gotLo = true; }
        else if (f == 1u && w == 0u) { if (!r.readVarint(out.lo)) return false; gotLo = true; }
        else if (f == 2u && w == 1u) { if (!r.readFixed64(out.hi)) return false; gotHi = true; }
        else if (f == 2u && w == 0u) { if (!r.readVarint(out.hi)) return false; gotHi = true; }
        else if (!r.skip(w)) return false;
    }
    return gotLo && gotHi;
}

struct SuidEvent {
    char dataType[32]{};
    Suid suids[8]{};
    uint32_t count = 0;
};

inline bool decodeSuidEvent(const uint8_t *buf, uint32_t len, SuidEvent &out) {
    out = {};
    PbReader r{buf, 0, len};
    bool hasName = false;
    while (r.pos < r.len) {
        uint64_t tag = 0;
        if (!r.readVarint(tag)) return false;
        const uint32_t f = static_cast<uint32_t>(tag >> 3);
        const uint32_t w = static_cast<uint32_t>(tag & 7u);
        if (f == 1u && w == 2u) {
            const uint8_t *p = nullptr;
            uint32_t n = 0;
            if (!r.readBytes(p, n)) return false;
            while (n > 0u && p[n - 1u] == 0u) --n;
            const uint32_t cn = (n < sizeof(out.dataType) - 1u) ? n : static_cast<uint32_t>(sizeof(out.dataType) - 1u);
            if (cn) memcpy(out.dataType, p, cn);
            out.dataType[cn] = '\0';
            hasName = true;
        } else if (f == 2u && w == 2u) {
            const uint8_t *p = nullptr;
            uint32_t n = 0;
            if (!r.readBytes(p, n)) return false;
            Suid u{};
            if (decodeSuid(p, n, u) && out.count < 8u) {
                out.suids[out.count++] = u;
            }
        } else if (!r.skip(w)) {
            return false;
        }
    }
    return hasName || out.count > 0u;
}

struct SensorAttr {
    char name[32]{};
    int32_t available = -1;
    int32_t streamType = -1; // 0 = STREAMING, 1 = ON_CHANGE
    uint32_t rateBits = 0;
};

inline void decodeAttrValue(int32_t attrId, const uint8_t *buf, uint32_t len, SensorAttr &out) {
    PbReader r{buf, 0, len};
    while (r.pos < r.len) {
        uint64_t tag = 0;
        if (!r.readVarint(tag)) return;
        const uint32_t f = static_cast<uint32_t>(tag >> 3);
        const uint32_t w = static_cast<uint32_t>(tag & 7u);
        if (f == 2u && w == 2u) { // str
            const uint8_t *p = nullptr;
            uint32_t n = 0;
            if (!r.readBytes(p, n)) return;
            if (attrId == 0 && n > 0u) {
                while (n > 0u && p[n - 1u] == 0u) --n;
                const uint32_t cn = (n < sizeof(out.name) - 1u) ? n : static_cast<uint32_t>(sizeof(out.name) - 1u);
                memcpy(out.name, p, cn);
                out.name[cn] = '\0';
            }
        } else if (f == 3u && w == 5u) { // flt
            uint32_t bits = 0;
            if (!r.readFixed32(bits)) return;
            if (attrId == 6 && (!out.rateBits || bits == kRate2HzBits)) out.rateBits = bits;
        } else if (f == 4u && (w == 0u || w == 1u)) { // sint (zigzag varint or fixed64)
            int32_t iv = 0;
            if (w == 0u) {
                uint64_t v = 0;
                if (!r.readVarint(v)) return;
                iv = static_cast<int32_t>((v >> 1) ^ static_cast<uint64_t>(-static_cast<int64_t>(v & 1u)));
            } else {
                uint64_t v = 0;
                if (!r.readFixed64(v)) return;
                iv = static_cast<int32_t>(v);
            }
            if (attrId == 16) out.streamType = iv;
        } else if (f == 5u && w == 0u) { // boolean
            uint64_t b = 0;
            if (!r.readVarint(b)) return;
            if (attrId == 3) out.available = (b != 0u) ? 1 : 0;
        } else if (!r.skip(w)) {
            return;
        }
    }
}

inline bool decodeAttrEvent(const uint8_t *buf, uint32_t len, SensorAttr &out) {
    out = {};
    PbReader r{buf, 0, len};
    bool gotAny = false;
    while (r.pos < r.len) {
        uint64_t tag = 0;
        if (!r.readVarint(tag)) return false;
        const uint32_t f = static_cast<uint32_t>(tag >> 3);
        const uint32_t w = static_cast<uint32_t>(tag & 7u);
        if (f == 1u && w == 2u) {
            const uint8_t *ab = nullptr;
            uint32_t alen = 0;
            if (!r.readBytes(ab, alen)) return false;
            PbReader ar{ab, 0, alen};
            int32_t attrId = -1;
            const uint8_t *vb = nullptr;
            uint32_t vlen = 0;
            while (ar.pos < ar.len) {
                uint64_t at = 0;
                if (!ar.readVarint(at)) break;
                const uint32_t af = static_cast<uint32_t>(at >> 3);
                const uint32_t aw = static_cast<uint32_t>(at & 7u);
                if (af == 1u && aw == 0u) {
                    uint64_t v = 0;
                    if (!ar.readVarint(v)) break;
                    attrId = static_cast<int32_t>(v);
                } else if (af == 2u && aw == 2u) {
                    if (!ar.readBytes(vb, vlen)) break;
                } else if (!ar.skip(aw)) break;
            }
            if (attrId >= 0 && vb && vlen > 0u) {
                gotAny = true;
                PbReader vr{vb, 0, vlen};
                while (vr.pos < vr.len) {
                    uint64_t vt = 0;
                    if (!vr.readVarint(vt)) break;
                    const uint32_t vf = static_cast<uint32_t>(vt >> 3);
                    const uint32_t vw = static_cast<uint32_t>(vt & 7u);
                    if (vf == 1u && vw == 2u) {
                        const uint8_t *db = nullptr;
                        uint32_t dlen = 0;
                        if (!vr.readBytes(db, dlen)) break;
                        decodeAttrValue(attrId, db, dlen, out);
                    } else if (!vr.skip(vw)) break;
                }
            }
        } else if (!r.skip(w)) {
            return false;
        }
    }
    return gotAny;
}

struct SensorSample {
    int32_t valMilli[kMaxChannels]{};
    uint32_t rawBits[kMaxChannels]{};
    uint32_t count = 0;
    uint32_t status = 0;
};

inline bool decodeStdSensorEvent(const uint8_t *buf, uint32_t len, SensorSample &out) {
    out = {};
    PbReader r{buf, 0, len};
    while (r.pos < r.len) {
        uint64_t tag = 0;
        if (!r.readVarint(tag)) return false;
        const uint32_t f = static_cast<uint32_t>(tag >> 3);
        const uint32_t w = static_cast<uint32_t>(tag & 7u);
        if (f == 1u && w == 5u) {
            uint32_t bits = 0;
            if (!r.readFixed32(bits)) return false;
            if (out.count < kMaxChannels) {
                int32_t mv = 0;
                if (!f32BitsToMilli(bits, mv)) return false;
                out.rawBits[out.count] = bits;
                out.valMilli[out.count] = mv;
                out.count++;
            }
        } else if (f == 1u && w == 2u) { // packed repeated float
            const uint8_t *pb = nullptr;
            uint32_t plen = 0;
            if (!r.readBytes(pb, plen) || (plen & 3u) != 0u) return false;
            for (uint32_t k = 0; k < plen; k += 4u) {
                if (out.count < kMaxChannels) {
                    const uint32_t bits = rd32(pb + k);
                    int32_t mv = 0;
                    if (!f32BitsToMilli(bits, mv)) return false;
                    out.rawBits[out.count] = bits;
                    out.valMilli[out.count] = mv;
                    out.count++;
                }
            }
        } else if (f == 2u && w == 0u) {
            uint64_t st = 0;
            if (!r.readVarint(st)) return false;
            out.status = static_cast<uint32_t>(st);
        } else if (!r.skip(w)) {
            return false;
        }
    }
    return out.count > 0u;
}

// ---- High-level QMI 0x190 SDU Parser & TCS3701 ALS/RGB State Tracker ----
struct SscTracker {
    uint32_t respCnt = 0;
    uint32_t respErrCnt = 0;
    uint32_t lastQmiResult = 0;
    uint64_t clientId = 0;

    uint32_t indCnt = 0;
    uint32_t lastIndMsgId = 0;
    uint32_t errEvtCnt = 0;
    uint32_t lastErrCode = 0;

    uint32_t regFound = 0;

    // Ambient Light Sensor (TCS3701 continuous SUID; buggy ON_CHANGE SUID skipped)
    bool alsFound = false;
    uint32_t alsSuidTotal = 0;
    uint32_t alsSkippedBuggy = 0;
    Suid alsSuid{};
    bool alsAttrGot = false;
    SensorAttr alsAttr{};
    uint32_t alsMeasCnt = 0;
    uint32_t alsLux = 0;
    int32_t alsMilliLux = -1;
    uint32_t alsRaw = 0;
    uint32_t alsStatus = 0;
    uint32_t alsChannelCount = 0;
    int32_t alsChannels[kMaxChannels]{};

    // Optional passive RGBC & Accel discovery telemetry
    bool rgbFound = false;
    Suid rgbSuid{};
    uint32_t rgbMeasCnt = 0;
    uint32_t rgbChannelCount = 0;
    int32_t rgbChannels[kMaxChannels]{};

    bool accelFound = false;
    Suid accelSuid{};

    void reset() { *this = {}; }

    bool canEnableAls() const {
        return alsFound && alsSuid.valid() && alsSuid != kBuggyTcs3701Als;
    }

    uint32_t recommendedAlsRateBits() const {
        return alsAttr.rateBits ? alsAttr.rateBits : kRate2HzBits;
    }

    void handleSuidEvent(const uint8_t *payload, uint32_t len) {
        SuidEvent ev{};
        if (!decodeSuidEvent(payload, len, ev)) return;
        if (strcmp(ev.dataType, "registry") == 0) {
            regFound = ev.count ? ev.count : 1u;
            return;
        }
        if (strcmp(ev.dataType, "ambient_light") == 0 && ev.count > 0u) {
            alsSuidTotal = ev.count;
            for (uint32_t i = 0; i < ev.count; ++i) {
                if (ev.suids[i] == kBuggyTcs3701Als) {
                    alsSkippedBuggy++;
                    continue;
                }
                if (!alsFound) {
                    alsSuid = ev.suids[i];
                    alsFound = true;
                }
            }
            return;
        }
        if (strcmp(ev.dataType, "rgb") == 0 && ev.count > 0u && !rgbFound) {
            rgbSuid = ev.suids[0];
            rgbFound = true;
            return;
        }
        if (strcmp(ev.dataType, "accel") == 0 && ev.count > 0u && !accelFound) {
            accelSuid = ev.suids[0];
            accelFound = true;
        }
    }

    void handleClientEvent(const uint8_t *pb, uint32_t len) {
        // Pass 1: locate SUID (field 1) regardless of wire ordering.
        Suid suid{};
        bool hasSuid = false;
        {
            PbReader r1{pb, 0, len};
            while (r1.pos < r1.len) {
                uint64_t tag = 0;
                if (!r1.readVarint(tag)) break;
                const uint32_t f = static_cast<uint32_t>(tag >> 3);
                const uint32_t w = static_cast<uint32_t>(tag & 7u);
                if (f == 1u && w == 2u) {
                    const uint8_t *sb = nullptr;
                    uint32_t sl = 0;
                    if (!r1.readBytes(sb, sl)) break;
                    hasSuid = decodeSuid(sb, sl, suid);
                } else if (!r1.skip(w)) {
                    break;
                }
            }
        }
        if (!hasSuid) return;

        // Pass 2: decode each sns_client_event (field 2).
        PbReader r{pb, 0, len};
        while (r.pos < r.len) {
            uint64_t tag = 0;
            if (!r.readVarint(tag)) return;
            const uint32_t f = static_cast<uint32_t>(tag >> 3);
            const uint32_t w = static_cast<uint32_t>(tag & 7u);
            if (f == 2u && w == 2u) {
                const uint8_t *eb = nullptr;
                uint32_t elen = 0;
                if (!r.readBytes(eb, elen)) return;
                PbReader er{eb, 0, elen};
                uint32_t msgId = 0;
                const uint8_t *payload = nullptr;
                uint32_t payLen = 0;
                while (er.pos < er.len) {
                    uint64_t et = 0;
                    if (!er.readVarint(et)) break;
                    const uint32_t ef = static_cast<uint32_t>(et >> 3);
                    const uint32_t ew = static_cast<uint32_t>(et & 7u);
                    if (ef == 1u && ew == 5u) { if (!er.readFixed32(msgId)) break; }
                    else if (ef == 1u && ew == 0u) {
                        uint64_t v = 0;
                        if (!er.readVarint(v)) break;
                        msgId = static_cast<uint32_t>(v);
                    } else if (ef == 3u && ew == 2u) {
                        if (!er.readBytes(payload, payLen)) break;
                    } else if (!er.skip(ew)) break;
                }
                if (msgId) lastIndMsgId = msgId;
                if (!payload || !payLen) continue;
                if (suid == kSuidLookup && (msgId == kMsgRspSuid || msgId == 1024u)) {
                    handleSuidEvent(payload, payLen);
                } else if (msgId == kMsgRspAttr && alsFound && suid == alsSuid) {
                    SensorAttr attr{};
                    if (decodeAttrEvent(payload, payLen, attr)) {
                        alsAttr = attr;
                        alsAttrGot = true;
                    }
                } else if (msgId == kMsgErrEvt) {
                    errEvtCnt++;
                    PbReader pr{payload, 0, payLen};
                    uint64_t et = 0, code = 0;
                    if (pr.readVarint(et) && (et >> 3) == 1u && (et & 7u) == 0u && pr.readVarint(code)) {
                        lastErrCode = static_cast<uint32_t>(code);
                    }
                } else if (msgId == kMsgRepMeas && alsFound && suid == alsSuid) {
                    SensorSample s{};
                    if (decodeStdSensorEvent(payload, payLen, s)) {
                        const int32_t mlux = s.valMilli[0];
                        if (mlux >= 0) {
                            alsMilliLux = mlux;
                            uint32_t lux = static_cast<uint32_t>(mlux) / 1000u;
                            if (lux > 100000u) lux = 100000u;
                            alsLux = lux;
                            alsRaw = (s.count >= 2u && s.valMilli[1] > 0)
                                         ? (static_cast<uint32_t>(s.valMilli[1]) / 1000u)
                                         : (lux * 4u);
                            alsStatus = s.status;
                            alsChannelCount = s.count;
                            for (uint32_t c = 0; c < s.count && c < kMaxChannels; ++c) {
                                alsChannels[c] = s.valMilli[c];
                            }
                            alsMeasCnt++;
                        }
                    }
                } else if (msgId == kMsgRepMeas && rgbFound && suid == rgbSuid) {
                    SensorSample s{};
                    if (decodeStdSensorEvent(payload, payLen, s)) {
                        rgbChannelCount = s.count;
                        for (uint32_t c = 0; c < s.count && c < kMaxChannels; ++c) {
                            rgbChannels[c] = s.valMilli[c];
                        }
                        rgbMeasCnt++;
                    }
                }
            } else if (!r.skip(w)) {
                return;
            }
        }
    }

    // Feed any received QMI SDU from QRTR on the SSC client port(s).
    bool parseSdu(const uint8_t *data, uint32_t len) {
        QmiView m{};
        if (!parseQmiHeader(data, len, m)) return false;
        if (m.type == kQmiTypeResp && m.msgId == kQmiMsgControl) {
            respCnt++;
            uint32_t sz = 0;
            if (const uint8_t *cid = findQmiTlv(m, 0x10u, sz); cid && sz == 8u) {
                clientId = rd64(cid);
            }
            if (const uint8_t *st = findQmiTlv(m, 0x11u, sz); st && sz == 4u) {
                lastQmiResult = rd32(st);
                if (lastQmiResult != 0u) respErrCnt++;
            } else if (const uint8_t *res = findQmiTlv(m, 0x02u, sz); res && sz == 4u) {
                lastQmiResult = rd32(res);
                if (lastQmiResult != 0u) respErrCnt++;
            }
            return true;
        }
        if (m.type == kQmiTypeInd && (m.msgId == kQmiMsgRepSmall || m.msgId == kQmiMsgRepLarge)) {
            indCnt++;
            uint32_t sz = 0;
            if (const uint8_t *cid = findQmiTlv(m, 0x01u, sz); cid && sz == 8u) {
                clientId = rd64(cid);
            }
            const uint8_t *arr = findQmiTlv(m, 0x02u, sz);
            if (!arr || sz < 2u) return false;
            const uint16_t pbLen = rd16(arr);
            if (static_cast<uint32_t>(pbLen) + 2u != sz) return false;
            handleClientEvent(arr + 2u, pbLen);
            return true;
        }
        return false;
    }
};

} // namespace gaokun::slpi_qmi
