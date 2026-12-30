// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Based on OPD2515 QcomIris VtWire.h, 6c9074a0. The frame ring owns
// its own snapshots. No incoming guest address or surface ID is echoed.
#pragma once
#include "VtWire.h"

namespace gkrt {
using namespace vtwire;
// Bounds-checked, pure-integer reader for Apple binary property lists (bplist00).
// Kernel code builds with -mgeneral-regs-only, so IEEE 754 float32/float64 objects
// are converted to scaled int64_t with integer arithmetic only.
struct BplistView {
    const uint8_t *p = nullptr;
    uint32_t bodyEnd = 0, tableEnd = 0;
    uint32_t offsetSize = 0, refSize = 0;
    uint64_t objects = 0, top = 0, table = 0;

    bool init(const uint8_t *data, uint32_t n) {
        if (!data || n < 40 || memcmp(data, "bplist00", 8) != 0) return false;
        const uint8_t *trailer = data + n - 32;
        offsetSize = trailer[6];
        refSize = trailer[7];
        objects = be64(trailer + 8);
        top = be64(trailer + 16);
        table = be64(trailer + 24);
        tableEnd = bodyEnd = n - 32;
        if (!offsetSize || offsetSize > 8 || !refSize || refSize > 8) return false;
        if (!objects || objects>4096 || top >= objects) return false;
        if (table < 8 || table > bodyEnd) return false;
        if (objects > (bodyEnd - table) / offsetSize) return false;
        bodyEnd = uint32_t(table);
        p = data;
        return true;
    }

    bool readBe(uint64_t at, uint32_t size, uint64_t &out) const {
        if (!size || size > 8 || at > bodyEnd || size > bodyEnd - at) return false;
        uint64_t v = 0;
        for (uint32_t i = 0; i < size; ++i) v = (v << 8) | p[at + i];
        out = v;
        return true;
    }

    bool objectOffset(uint64_t idx, uint64_t &off) const {
        if (idx >= objects) return false;
        const auto start=table+idx*offsetSize;
        if (start > tableEnd || offsetSize>tableEnd-start) return false;
        off=0;
        for (uint32_t i=0;i<offsetSize;++i) off=(off<<8)|p[start+i];
        return off >= 8 && off < bodyEnd;
    }

    bool readCount(uint64_t off, uint64_t &count, uint64_t &payload) const {
        if (off >= bodyEnd) return false;
        uint64_t low = p[off] & 0x0fu;
        uint64_t at = off + 1;
        if (low == 0x0fu) {
            if (at >= bodyEnd || (p[at] & 0xf0u) != 0x10u) return false;
            const uint32_t sz = 1u << (p[at] & 0x0fu);
            if (sz > 8 || !readBe(at + 1, sz, low)) return false;
            at += 1 + sz;
        }
        if (at > bodyEnd) return false;
        count = low;
        payload = at;
        return true;
    }

    bool readString(uint64_t idx, char *out, uint32_t outSize) const {
        uint64_t off = 0, len = 0, at = 0;
        if (!out || !outSize || !objectOffset(idx, off)) return false;
        if ((p[off] & 0xf0u) != 0x50u) return false;
        if (!readCount(off, len, at)) return false;
        if (len > bodyEnd - at || len >= outSize) return false;
        for (uint64_t i=0;i<len;++i) if (!p[at+i]) return false;
        memcpy(out, p + at, len);
        out[len] = 0;
        return true;
    }

    static bool ieee64ToScaledInt(uint64_t bits, uint64_t scaleNum, int64_t &out) {
        const bool neg = (bits >> 63) != 0;
        const int32_t expRaw = int32_t((bits >> 52) & 0x7ffu);
        const uint64_t frac = bits & 0x000fffffffffffffull;
        if (expRaw == 0x7ff) return false;   // NaN / Inf
        if (expRaw == 0 && frac == 0) { out = 0; return true; }
        const int32_t shift = (expRaw == 0 ? 1 : expRaw) - 1023 - 52;
        const uint64_t mant = (expRaw == 0 ? 0ull : (1ull << 52)) | frac;
        unsigned __int128 val = (unsigned __int128)mant * (unsigned __int128)scaleNum;
        if (shift >= 0) {
            if (shift >= 63) return false;
            if (val > ((unsigned __int128)0x7fffffffffffffffull >> shift)) return false;
            val <<= shift;
        } else {
            const int32_t rshift = -shift;
            if (rshift >= 128) {
                val = 0;
            } else {
                const unsigned __int128 half = (unsigned __int128)1 << (rshift - 1);
                val = (val + half) >> rshift;
            }
        }
        if (val > 0x7fffffffffffffffull) return false;
        out = neg ? -int64_t(val) : int64_t(val);
        return true;
    }

    static bool ieee32ToScaledInt(uint32_t bits, uint64_t scaleNum, int64_t &out) {
        const uint64_t sign = uint64_t(bits >> 31) << 63;
        const uint32_t exp = (bits >> 23) & 0xffu;
        const uint32_t frac = bits & 0x7fffffu;
        if (exp == 0xff) return false;
        if (exp == 0) { out = 0; return true; }
        const uint64_t d = sign | (uint64_t(exp - 127 + 1023) << 52) | (uint64_t(frac) << 29);
        return ieee64ToScaledInt(d, scaleNum, out);
    }

    bool readScaledNumber(uint64_t idx, uint64_t scaleNum, int64_t &out) const {
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        const uint8_t m = p[off];
        if (m == 0x08) { out = 0; return true; }
        if (m == 0x09) { out = int64_t(scaleNum); return true; }
        if ((m & 0xf0u) == 0x10u) {
            const uint32_t sz = 1u << (m & 0x0fu);
            uint64_t raw = 0;
            if (sz > 8 || !readBe(off + 1, sz, raw)) return false;
            const int64_t sv = int64_t(raw);
            if (scaleNum == 1) { out = sv; return true; }
            const __int128 prod = (__int128)sv * (__int128)scaleNum;
            constexpr int64_t kMax64 = 0x7fffffffffffffffll;
            constexpr int64_t kMin64 = -kMax64 - 1;
            if (prod > kMax64 || prod < kMin64) return false;
            out = int64_t(prod);
            return true;
        }
        if (m == 0x22) {
            uint64_t raw = 0;
            if (!readBe(off + 1, 4, raw)) return false;
            return ieee32ToScaledInt(uint32_t(raw), scaleNum, out);
        }
        if (m == 0x23) {
            uint64_t raw = 0;
            if (!readBe(off + 1, 8, raw)) return false;
            return ieee64ToScaledInt(raw, scaleNum, out);
        }
        return false;
    }

    bool readInt64(uint64_t idx, int64_t &out) const { return readScaledNumber(idx, 1, out); }

    bool readBool(uint64_t idx, bool &out) const {
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        const uint8_t m = p[off];
        if (m == 0x08) { out = false; return true; }
        if (m == 0x09) { out = true; return true; }
        int64_t iv = 0;
        if (readInt64(idx, iv)) { out = iv != 0; return true; }
        return false;
    }

    template <typename Fn>
    bool forEachArray(uint64_t idx, Fn &&fn) const {
        uint64_t off = 0, count = 0, at = 0;
        if (!objectOffset(idx, off) || (p[off] & 0xf0u) != 0xa0u) return false;
        if (!readCount(off, count, at)) return false;
        if (count > 256 || count * refSize > bodyEnd - at) return false;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t eref = 0;
            if (!readBe(at + i * refSize, refSize, eref)) return false;
            if (eref>=objects) return false;
            fn(uint32_t(i), eref);
        }
        return true;
    }

    template <typename Fn>
    bool forEachDict(uint64_t idx, Fn &&fn) const {
        uint64_t off = 0, count = 0, at = 0;
        if (!objectOffset(idx, off) || (p[off] & 0xf0u) != 0xd0u) return false;
        if (!readCount(off, count, at)) return false;
        if (count > 256 || count * 2u * refSize > bodyEnd - at) return false;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t kref = 0, vref = 0;
            if (!readBe(at + i * refSize, refSize, kref)) return false;
            if (!readBe(at + (count + i) * refSize, refSize, vref)) return false;
            char key[96];
            if (vref>=objects || !readString(kref, key, sizeof key)) return false;
            fn(key, vref);
        }
        return true;
    }
};

struct ProfileLevelSpec {
    const char *canonical;
    uint32_t profile;
    int32_t level;
};

inline constexpr ProfileLevelSpec kH264ProfileLevels[] = {
    {"H264_Baseline_1_3", 0, 4},
    {"H264_Baseline_3_0", 0, 8},
    {"H264_Baseline_3_1", 0, 9},
    {"H264_Baseline_3_2", 0, 10},
    {"H264_Baseline_4_0", 0, 11},
    {"H264_Baseline_4_1", 0, 12},
    {"H264_Baseline_4_2", 0, 13},
    {"H264_Baseline_5_0", 0, 14},
    {"H264_Baseline_5_1", 0, 15},
    {"H264_Baseline_5_2", 0, 16},
    {"H264_Main_3_0", 2, 8},
    {"H264_Main_3_1", 2, 9},
    {"H264_Main_3_2", 2, 10},
    {"H264_Main_4_0", 2, 11},
    {"H264_Main_4_1", 2, 12},
    {"H264_Main_4_2", 2, 13},
    {"H264_Main_5_0", 2, 14},
    {"H264_Main_5_1", 2, 15},
    {"H264_Main_5_2", 2, 16},
    {"H264_High_3_0", 4, 8},
    {"H264_High_3_1", 4, 9},
    {"H264_High_3_2", 4, 10},
    {"H264_High_4_0", 4, 11},
    {"H264_High_4_1", 4, 12},
    {"H264_High_4_2", 4, 13},
    {"H264_High_5_0", 4, 14},
    {"H264_High_5_1", 4, 15},
    {"H264_High_5_2", 4, 16},
    {"H264_Baseline_AutoLevel", 0, -1},
    {"H264_Main_AutoLevel", 2, -1},
    {"H264_High_AutoLevel", 4, -1},
};

inline constexpr ProfileLevelSpec kHevcProfileLevels[] = {
    {"HEVC_Main_AutoLevel", 0, -1},
};

inline bool parseProfileLevel(const char *name, bool hevc, ProfileLevelSpec &out) {
    if (!name || !name[0]) return false;
    const ProfileLevelSpec *table = hevc ? kHevcProfileLevels : kH264ProfileLevels;
    const uint32_t count = hevc ? uint32_t(sizeof(kHevcProfileLevels) / sizeof(kHevcProfileLevels[0]))
                                : uint32_t(sizeof(kH264ProfileLevels) / sizeof(kH264ProfileLevels[0]));
    for (uint32_t i = 0; i < count; ++i) {
        if (strcmp(name, table[i].canonical) == 0) {
            out = table[i];
            return true;
        }
    }
    return false;
}

__attribute__((noinline)) inline int buildProfileLevelArray(Plist &p, bool hevc) {
    const ProfileLevelSpec *table = hevc ? kHevcProfileLevels : kH264ProfileLevels;
    const uint32_t count = hevc ? uint32_t(sizeof(kHevcProfileLevels) / sizeof(kHevcProfileLevels[0]))
                                : uint32_t(sizeof(kH264ProfileLevels) / sizeof(kH264ProfileLevels[0]));
    int items[34];
    for (uint32_t i = 0; i < count; ++i) items[i] = p.string(table[i].canonical);
    return p.array(items, count);
}

// VideoProcessing VCPRateControlSessionCreate hardcodes Apple AVE encoder IDs
// (with or without "paravirtualized:" prefix) as the only accepted hardware encoders
// for kVTVideoEncoderSpecification_EnableLowLatencyRateControl, and
// VTVPParavirtualized{H264,HEVC}VideoEncoder_CreateInstance requests those same IDs.
inline constexpr const char *kAvcEncoderId = "com.apple.videotoolbox.videoencoder.ave.avc";
inline constexpr const char *kHevcEncoderId = "com.apple.videotoolbox.videoencoder.ave.hevc";

// VCPRealtimeEncoder.bundle isVirtualizableInterface() checks IODeviceTree:/arm-io
// "compatible" prefix (14 bytes: "arm-io,vmapple"). Must remain exactly 14 chars + NUL
// so it NEVER matches AppleVirtualPlatform.kext's IONameMatch ("arm-io,vmapple1").
inline constexpr char kArmIoVmappleCompat[15] = "arm-io,vmapple";

// Standard 1024-byte AVCC/HVCC Filler Data NAL (H.264 NAL=12, HEVC FD_NUT=38) appended after the
// last VCL NAL so macOS VCPRealtimeEncoder (h264.rtvc / hevc.rtvc) has trailing CMBlockBuffer
// headroom for its in-place extension trailer and avoids kCMBlockBufferBadOffsetParameterErr (-12703).
inline constexpr uint32_t kFillerNalPayloadBytes = 1024u;
inline constexpr uint32_t kFillerNalTotalBytes = 4u + kFillerNalPayloadBytes;

inline uint32_t appendFillerNal(uint8_t *buf, uint32_t size, uint32_t capacity, bool hevc) {
    if (!buf || size == 0u || capacity < size || capacity - size < kFillerNalTotalBytes) return size;
    uint8_t *f = buf + size;
    put32(f, kFillerNalPayloadBytes);
    if (hevc) {
        f[4] = 0x4cu;  // HEVC NAL type 38 (FD_NUT), non-VCL
        f[5] = 0x01u;  // nuh_layer_id=0, nuh_temporal_id_plus1=1
        memset(f + 6, 0xff, kFillerNalPayloadBytes - 3u);
        f[4 + kFillerNalPayloadBytes - 1u] = 0x80u;  // rbsp_trailing_bits
    } else {
        f[4] = 0x0cu;  // H.264 NAL type 12 (Filler Data), non-VCL
        memset(f + 5, 0xff, kFillerNalPayloadBytes - 2u);
        f[4 + kFillerNalPayloadBytes - 1u] = 0x80u;  // rbsp_trailing_bits
    }
    return size + kFillerNalTotalBytes;
}

// Atoms written as FigAtomWriter does: 32-bit big-endian size, type, body.
// Virtual AVE DPB state mirrored for VCPRealtimeEncoder (h264.rtvc / hevc.rtvc) when
// EnableLowLatencyRateControl=true runs VCP_H264 / VCP_HEVC on arm-io,vmapple with
// "DPB allocation in AVE" (DPBRequirements + AttachDPB + SetDPB -> DecodedPictureBuffer).
struct DpbEntry {
    int32_t frameNumber = 0;
    int32_t frameNumberFromIdr = 0;
    int32_t referenceType = 0;       // 0 = current/non-ref, 1 = short-term, 2 = long-term
    int64_t ptsValue = 0;
    int32_t ptsTimescale = 0;
    uint32_t order = 0;
};

struct DpbState {
    // VCPRealtimeEncoder GetDPB validates NumberOfReferenceFrames < 17 (H.264) and <= 15 (HEVC),
    // and reads indices [0 .. NumberOfReferenceFrames] inclusive (count = NumberOfReferenceFrames + 1).
    static constexpr uint32_t MaxEntries = 16;
    uint32_t maxEntries = 4;
    int32_t nextFrameNumber = 1;     // FrameNumber 0 is no frame: SetDPB entries carrying it are dropped
    int32_t frameNumberFromIdr = 0;
    int32_t longTermFromIdr = 0;
    int32_t howManyShortTermFromIdr = 0;
    uint32_t count = 0;
    DpbEntry entries[MaxEntries] = {};

    int32_t numberOfReferenceFrames() const { return count > 0 ? int32_t(count - 1) : 0; }
};

// Disallow unbounded guest counts and truncated arrays. A malformed
// SetDPB must not reuse a previous frame's reference set.
inline bool parseDpbDict(const BplistView &bp, uint64_t idx, DpbState &out) {
    out.count=0;
    out.longTermFromIdr=out.frameNumberFromIdr=out.howManyShortTermFromIdr=0;
    bool good=true,refs=false;
    int64_t count=-1;
    auto integer=[&](uint64_t v,int32_t &dst) {
        int64_t value=0;
        if (!bp.readInt64(v,value) || value<0 || value>INT32_MAX-2) good=false;
        else dst=int32_t(value);
    };
    const bool parsed=bp.forEachDict(idx,[&](const char *key,uint64_t v) {
        if (!strcmp(key,"FrameNumberFromIDR")) integer(v,out.frameNumberFromIdr);
        else if (!strcmp(key,"LongTermFrameNumberFromIDR")) integer(v,out.longTermFromIdr);
        else if (!strcmp(key,"HowManyShortTermFromIDR")) integer(v,out.howManyShortTermFromIdr);
        else if (!strcmp(key,"NumberOfReferenceFrames")) {
            if (!bp.readInt64(v,count) || count<0 || count>=DpbState::MaxEntries) good=false;
        } else if (!strcmp(key,"DPBReferenceFrames")) {
            if (refs) {good=false;return;}
            refs=true;
            if (!bp.forEachArray(v,[&](uint32_t j,uint64_t item) {
                if (j>=DpbState::MaxEntries || !good) {good=false;return;}
                DpbEntry e{};
                const bool ok=bp.forEachDict(item,[&](const char *k,uint64_t r) {
                    if (!strcmp(k,"FrameNumber")) integer(r,e.frameNumber);
                    else if (!strcmp(k,"ReferenceType")) integer(r,e.referenceType);
                    else if (!strcmp(k,"FrameNumberFromIDR")) integer(r,e.frameNumberFromIdr);
                    else if (!strcmp(k,"PresentationTimestamp")) {
                        if (!bp.readInt64(r,e.ptsValue)) good=false;
                    } else if (!strcmp(k,"PTSTimescale")) integer(r,e.ptsTimescale);
                });
                if (!ok || e.referenceType>2) good=false;
                if (good && e.frameNumber && e.referenceType) out.entries[out.count++]=e;
            })) good=false;
        }
    });
    return parsed && good && (refs || count==0) && (count<0 || out.count<=uint64_t(count)+1);
}

// Writes kVTSampleAttachment_GetDPB ("DecodedPictureBuffer") into the Eemt sample attachments dict
// for VCPRealtimeEncoder (h264.rtvc / hevc.rtvc) running in "DPB allocation in AVE" mode.
template<class AtomOut> __attribute__((noinline)) inline void appendDpbAttachment(AtomOut &a, const DpbState &dpb,
                                                          uint32_t width, uint32_t height) {
    auto addInt = [&](const char *k, int64_t v) {
        const uint32_t kv = a.begin(cc("keyv"));
        stringKey(a, k);
        uint8_t plist[50]={'b','p','l','i','s','t','0','0',0x13};
        put64(plist+9,uint64_t(v));
        plist[17]=8; plist[24]=1; plist[25]=1;
        put64(plist+26,1); put64(plist+42,17);
        a.leaf(cc("nmbv"),plist,sizeof(plist));
        a.end(kv);
    };
    const uint32_t topKv = a.begin(cc("keyv"));
    stringKey(a, "DecodedPictureBuffer");
    const uint32_t dpbDict = a.begin(cc("dict"));
    addInt("FrameNumberFromIDR", dpb.frameNumberFromIdr);
    addInt("LongTermFrameNumberFromIDR", dpb.longTermFromIdr);
    addInt("HowManyShortTermFromIDR", dpb.howManyShortTermFromIdr);
    addInt("NumberOfReferenceFrames", dpb.numberOfReferenceFrames());

    const uint32_t refsKv = a.begin(cc("keyv"));
    stringKey(a, "DPBReferenceFrames");
    const uint32_t refsArr = a.begin(cc("aray"));
    for (uint32_t i = 0; i < dpb.count; ++i) {
        const DpbEntry &e = dpb.entries[i];
        const uint32_t item = a.begin(cc("dict"));
        addInt("FrameNumber", e.frameNumber);
        addInt("FrameNumberFromIDR", e.frameNumberFromIdr);
        addInt("ReferenceType", e.referenceType);
        addInt("PresentationTimestamp", e.ptsValue);
        addInt("PTSTimescale", e.ptsTimescale);

        const uint32_t swrcKv = a.begin(cc("keyv"));
        stringKey(a, "SWRCMetaData");
        const uint32_t swrcDict = a.begin(cc("dict"));
        addInt("Acknowledged", 0);
        addInt("Reserved", 0);
        addInt("CadenceIndex", 0);
        addInt("CadenceAnchor", 0);
        addInt("RefFrameNum", 0);
        a.end(swrcDict);
        a.end(swrcKv);

        const uint32_t origKv = a.begin(cc("keyv"));
        stringKey(a, "OriginalBuffer");
        const uint32_t origDict = a.begin(cc("dict"));
        addInt("Width", int64_t(width));
        addInt("Height", int64_t(height));
        addInt("IOSurfaceID", 0);
        a.end(origDict);
        a.end(origKv);

        const uint32_t rvraKv = a.begin(cc("keyv"));
        stringKey(a, "RVRABuffer");
        const uint32_t rvraDict = a.begin(cc("dict"));
        addInt("Width", 0);
        addInt("Height", 0);
        addInt("IOSurfaceID", 0);
        a.end(rvraDict);
        a.end(rvraKv);

        a.end(item);
    }
    a.end(refsArr);
    a.end(refsKv);
    a.end(dpbDict);
    a.end(topKv);
}


// Builds the VideoToolbox `esup` supported-properties dictionary for H.264 or HEVC hardware encode.
__attribute__((noinline)) inline int properties(Plist &p, bool encode, bool hevc) {
    const int kPropType = p.string("PropertyType");
    const int kRwStatus = p.string("ReadWriteStatus");
    const int kSupList = p.string("SupportedValueList");
    const int vBool = p.string("Boolean");
    const int vNum = p.string("Number");
    const int vEnum = p.string("Enumeration");
    const int vReadOnly = p.string("ReadOnly");
    const int vReadWrite = p.string("ReadWrite");
    const int twoKeys[2] = {kPropType, kRwStatus};
    const int roBoolVals[2] = {vBool, vReadOnly};
    const int rwBoolVals[2] = {vBool, vReadWrite};
    const int roNumVals[2] = {vNum, vReadOnly};
    const int rwNumVals[2] = {vNum, vReadWrite};
    const int roBool = p.dict(twoKeys, roBoolVals, 2);
    const int rwBool = p.dict(twoKeys, rwBoolVals, 2);
    const int roNum = p.dict(twoKeys, roNumVals, 2);
    const int rwNum = p.dict(twoKeys, rwNumVals, 2);
    const int rwOnlyKeys[1] = {kRwStatus};
    const int rwOnlyVals[1] = {vReadWrite};
    const int rwOnly = p.dict(rwOnlyKeys, rwOnlyVals, 1);
    const int profList = buildProfileLevelArray(p, hevc);
    const int profKeys[3] = {kPropType, kRwStatus, kSupList};
    const int profVals[3] = {vEnum, vReadWrite, profList};
    const int profDict = p.dict(profKeys, profVals, 3);

    int names[18];
    int values[18];
    uint32_t n = 0;
    auto add = [&](const char *name, int desc) {
        names[n] = p.string(name);
        values[n] = desc;
        ++n;
    };
    add(encode ? "UsingHardwareAcceleratedVideoEncoder" : "UsingHardwareAcceleratedVideoDecoder",roBool);
    if (encode) {
        add("ProfileLevel",profDict);
        add("AverageBitRate",rwNum);
        add("ConstantBitRate",rwNum);
        add("ExpectedFrameRate",rwNum);
        add("MaxKeyFrameInterval",rwNum);
        add("MaxKeyFrameIntervalDuration",rwNum);
        add("AllowFrameReordering",rwBool);
        add("AllowTemporalCompression",rwBool);
        add("AllowOpenGOP",rwBool);
        add("RealTime",rwBool);
        add("EnableLowLatencyRateControl",rwBool);
        add("FieldCount",roNum);
        add("OutputBitDepth",roNum);
        add("MaxEncoderPixelRate",roNum);
        add("NumberOfCores",roNum);
        add("DPBRequirements",rwOnly);
    }
    return p.dict(names,values,n);
}

// Geometry used by the system's four-strip remote display transport.
constexpr bool wideStrip(uint32_t width,uint32_t height) {
    return height>=128 && height<=720 && width>=2048 && width<=4096 && width>=height*4u;
}

struct Frame {
    DpbState refs{};
    bool attach=false,nonRef=false,hasRefs=false,force=false,mark=false;

    // VCP supplies the HEVC short term set either by index or as
    // cumulative negative POC deltas. This filters the report only.
    int32_t replaces=-1;
    uint32_t order=0,back[DpbState::MaxEntries]{};
    int count=-1;
    bool ordered=false;
    bool keeps(const DpbEntry &e) const {
        if (count<0 || !ordered || e.referenceType!=1) return true;
        for (int j=0;j<count;++j) if (order-back[j]==e.order) return true;
        return false;
    }
    bool set(const BplistView &bp,uint64_t ref) {
        int64_t index=-1,negative=-1;
        unsigned used=0;
        uint32_t distance=0;
        bool ok=true,explicitSet=false;
        const bool valid=bp.forEachDict(ref,[&](const char *k,uint64_t v) {
            if (!strcmp(k,"ShortTermRefPicSetIdx")) {
                if (!bp.readInt64(v,index)) ok=false;
            } else if (!strcmp(k,"RPSData")) {
                if (explicitSet) {ok=false;return;}
                explicitSet=true;
                if (!bp.forEachDict(v,[&](const char *name,uint64_t item) {
                    if (!strcmp(name,"NumNegativePics")) {
                        if (!bp.readInt64(item,negative)) ok=false;
                    } else if (!strcmp(name,"DeltaPOCS0Minus1")) {
                        if (!bp.forEachArray(item,[&](unsigned,uint64_t idx){
                            int64_t d=0;
                            if (used>=DpbState::MaxEntries || !bp.readInt64(idx,d) ||
                                d<0 || d>65535) {ok=false;return;}
                            distance+=uint32_t(d)+1;
                            back[used++]=distance;
                        })) ok=false;
                    }
                })) ok=false;
            }
        });
        if (!valid || !ok) return false;
        if (explicitSet && negative>=0) {
            if (negative>used) return false;
            count=int(negative);
        } else if (index>=0 && index<DpbState::MaxEntries) {
            count=int(index)+1;
            for (int j=0;j<count;++j) back[j]=uint32_t(j)+1;
        }
        return true;
    }
    unsigned nRefs=0;
    int32_t ref[4]{};
    void clear() {
        attach=nonRef=hasRefs=force=mark=false;
        nRefs=0;
        replaces=-1;
        ordered=false; order=0; count=-1;
    }
    bool parse(const uint8_t *bytes,uint32_t n) {
        BplistView bp{};
        if (!bp.init(bytes,n)) return false;
        bool good=true;
        bool ok=bp.forEachDict(bp.top,[&](const char *k,uint64_t v) {
            if (!strcmp(k,"EncoderForceKeyframe") || !strcmp(k,"ForceKeyFrame")) {
                bool val=false;
                if (!bp.readBool(v,val)) good=false;
                force|=val;
            } else if (!strcmp(k,"UserFrameType")) {
                int64_t type=0;
                if (bp.readInt64(v,type)) force|=type==0 || type==3;
            } else if (!strcmp(k,"AttachDPB")) {
                if (!bp.readBool(v,attach)) good=false;
            } else if (!strcmp(k,"RequestNonReferenceFrame")) {
                if (!bp.readBool(v,nonRef)) good=false;
            } else if (!strcmp(k,"MarkCurrentFrameAsLTR")) {
                if (!bp.readBool(v,mark)) good=false;
            } else if (!strcmp(k,"FrameNumForLTRToReplace")) {
                int64_t number=0;
                if (!bp.readInt64(v,number)) good=false;
                else if (number>0 && number<=INT32_MAX) replaces=int32_t(number);
            } else if (!strcmp(k,"POCLsb")) {
                int64_t number=0;
                if (bp.readInt64(v,number) && number>=0 && number<=UINT32_MAX) {
                    ordered=true;
                    order=uint32_t(number);
                }
            } else if (!strcmp(k,"RPSInfo")) {
                if (!set(bp,v)) good=false;
            } else if (!strcmp(k,"ReferenceL0")) {
                if (!bp.forEachArray(v,[&](uint32_t j,uint64_t index) {
                    if (j>=4 || !bp.forEachDict(index,[&](const char *name,uint64_t item) {
                        if (strcmp(name,"ReferenceFrameNumDriver")) return;
                        int64_t n=0;
                        if (!bp.readInt64(item,n) || nRefs>=4 || n>INT32_MAX) {good=false;return;}
                        if (n>0) ref[nRefs++]=int32_t(n);
                    })) good=false;
                })) good=false;
            } else if (!strcmp(k,"SetDPB")) {
                if (hasRefs || !(hasRefs=parseDpbDict(bp,v,refs))) good=false;
            }
        });
        return ok && good;
    }
};
// Guest requests are serialized by the user client. The worker is the
// sole owner of current and the ordinal. It only reads a published slot.
struct Timeline {
    DpbState current{};
    Frame pending[64]{};
    // Gen1 with manual LTR buffers failed LOAD_RESOURCES on this
    // firmware. Only the latest completed reference can be predicted
    // from. Refresh instead of relying on an unavailable older picture.
    DpbEntry previous{};
    bool refresh(const Frame &f) const {
        if (!f.nRefs || f.force) return false;
        for (unsigned n=0;n<f.nRefs;++n)
            if (f.ref[n]==previous.frameNumber) return false;
        return true;
    }
    // Like OnePlus, report the bounded history the rate controller uses
    // for acknowledgements. No surfaces are retained. The Gen1 predictor
    // above still accepts only the immediately preceding reference.
    void completed(const Frame &f,bool key,int64_t pts,int32_t scale) {
        auto &s=current;
        if (key || s.nextFrameNumber<=0 || s.nextFrameNumber==INT32_MAX) {
            previous={};
            s.count=0;
            s.frameNumberFromIdr=s.howManyShortTermFromIdr=s.longTermFromIdr=0;
        } else if (s.frameNumberFromIdr<INT32_MAX) ++s.frameNumberFromIdr;
        if (s.nextFrameNumber<=0 || s.nextFrameNumber==INT32_MAX) s.nextFrameNumber=1;
        const bool mark=f.mark && !f.nonRef;
        const DpbEntry picture{s.nextFrameNumber++,s.frameNumberFromIdr,mark?2:f.nonRef?0:1,pts,scale,f.order};
        DpbEntry history[DpbState::MaxEntries];
        const unsigned n=s.count;
        for (unsigned j=0;j<n;++j) history[j]=s.entries[j];
        s.entries[0]=picture;
        s.count=1;
        // Give marked pictures priority, newest first within each kind.
        for (int kind=2;kind>=1;--kind) {
            for (unsigned j=0;j<n && s.count<s.maxEntries && s.count<DpbState::MaxEntries;++j) {
                const auto &e=history[j];
                if (e.referenceType!=kind || (mark && kind==2 && e.frameNumber==f.replaces)) continue;
                if (!f.keeps(e)) continue;
                if (f.hasRefs) {
                    bool keep=false;
                    for (unsigned k=0;k<f.refs.count;++k)
                        if (f.refs.entries[k].frameNumber==e.frameNumber) keep=true;
                    if (!keep) continue;
                }
                s.entries[s.count++]=e;
            }
        }
        previous=f.nonRef?DpbEntry{}:picture;
        if (mark) s.longTermFromIdr=s.frameNumberFromIdr;
        else if (!f.nonRef && !key && s.howManyShortTermFromIdr<INT32_MAX) ++s.howManyShortTermFromIdr;
    }
};
} // namespace gkrt
