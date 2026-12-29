// SPDX-License-Identifier: MIT
// Clean-room read-only telemetry AppleSMC wire protocol & sensor encoder for SC8280XP
// (gaokun3) macOS 27.3. Protocol layout and type-0/type-1 client handling follow
// sqlsec/Snapdragon-Hackintosh X1EAppleSmcProto.h (MIT). All exposed keys are read-only
// hardware telemetry; unsupported control keys return kSmcKeyNotFound on read/info and
// kIOReturnNotWritable on write until backed by verified hardware commands + readback.
// Strictly integer-only (-mgeneral-regs-only safe for XNU kernel builds).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun_smc {

static constexpr uint32_t kClientTypeLibSmc       = 0u;
static constexpr uint32_t kClientTypePowerd       = 1u;

static constexpr uint8_t  kCmdReadKey             = 5u;
static constexpr uint8_t  kCmdWriteKey            = 6u;
static constexpr uint8_t  kCmdGetKeyFromIndex     = 8u;
static constexpr uint8_t  kCmdGetKeyInfo          = 9u;

static constexpr uint8_t  kSmcSuccess             = 0x00u;
static constexpr uint8_t  kSmcKeyNotFound         = 0x84u;
static constexpr uint8_t  kSmcNotWritable         = 0x85u;
static constexpr uint8_t  kSmcKeyIndexOutOfBounds = 0xb8u;

static constexpr size_t   kStructSize80           = 80u;
static constexpr size_t   kStructSize168          = 168u;

static constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) |
           (uint32_t(uint8_t(c)) << 8)  |  uint32_t(uint8_t(d));
}

// Data types (Apple Silicon AppleSMC wire convention).
static constexpr uint32_t kTypeFlt  = fourcc('f', 'l', 't', ' '); // 4B IEEE-754 LE float
static constexpr uint32_t kTypeUi8  = fourcc('u', 'i', '8', ' '); // 1B unsigned
static constexpr uint32_t kTypeUi16 = fourcc('u', 'i', '1', '6'); // 2B unsigned LE (B0AV)
static constexpr uint32_t kTypeSi16 = fourcc('s', 'i', '1', '6'); // 2B signed LE (B0AC)
static constexpr uint32_t kTypeUi32 = fourcc('u', 'i', '3', '2'); // 4B unsigned BE (#KEY)

static constexpr uint8_t  kAttrRead = 0x80u;

// SMC Keys (telemetry-only, all read-only).
static constexpr uint32_t kKeyCountKey = fourcc('#', 'K', 'E', 'Y');
static constexpr uint32_t kKeyFNum     = fourcc('F', 'N', 'u', 'm');

// SC8280XP TSENS0 CPU/SoC keys (4x A78C E-cores + 4x X1C P-cores + AOSS SoC).
static constexpr uint32_t kKeyTe05     = fourcc('T', 'e', '0', '5'); // cpu0 (tsens0[1])
static constexpr uint32_t kKeyTe07     = fourcc('T', 'e', '0', '7'); // cpu1 (tsens0[2])
static constexpr uint32_t kKeyTe08     = fourcc('T', 'e', '0', '8'); // cpu2 (tsens0[3])
static constexpr uint32_t kKeyTe09     = fourcc('T', 'e', '0', '9'); // cpu3 (tsens0[4])
static constexpr uint32_t kKeyTp00     = fourcc('T', 'p', '0', '0'); // cpu4 (tsens0[5])
static constexpr uint32_t kKeyTp01     = fourcc('T', 'p', '0', '1'); // cpu5 (tsens0[6])
static constexpr uint32_t kKeyTp04     = fourcc('T', 'p', '0', '4'); // cpu6 (tsens0[7])
static constexpr uint32_t kKeyTp05     = fourcc('T', 'p', '0', '5'); // cpu7 (tsens0[8])
static constexpr uint32_t kKeyTs0P     = fourcc('T', 's', '0', 'P'); // SoC AOSS (tsens0[0])

// SC8280XP TSENS2/3 GPUSS keys.
static constexpr uint32_t kKeyTg05     = fourcc('T', 'g', '0', '5'); // GPU peak
static constexpr uint32_t kKeyTg0D     = fourcc('T', 'g', '0', 'D'); // GPU average

// Huawei EC battery telemetry keys.
static constexpr uint32_t kKeyTB0T     = fourcc('T', 'B', '0', 'T');
static constexpr uint32_t kKeyTB1T     = fourcc('T', 'B', '1', 'T');
static constexpr uint32_t kKeyTB2T     = fourcc('T', 'B', '2', 'T');
static constexpr uint32_t kKeyB0AV     = fourcc('B', '0', 'A', 'V');
static constexpr uint32_t kKeyB0AC     = fourcc('B', '0', 'A', 'C');

struct KeyDesc {
    uint32_t key;
    uint32_t dataSize;
    uint32_t dataType;
    uint8_t  dataAttributes;
};

static constexpr KeyDesc kKeyTable[] = {
    { kKeyCountKey, 4u, kTypeUi32, kAttrRead },
    { kKeyFNum,     1u, kTypeUi8,  kAttrRead },
    { kKeyTe05,     4u, kTypeFlt,  kAttrRead },
    { kKeyTe07,     4u, kTypeFlt,  kAttrRead },
    { kKeyTe08,     4u, kTypeFlt,  kAttrRead },
    { kKeyTe09,     4u, kTypeFlt,  kAttrRead },
    { kKeyTp00,     4u, kTypeFlt,  kAttrRead },
    { kKeyTp01,     4u, kTypeFlt,  kAttrRead },
    { kKeyTp04,     4u, kTypeFlt,  kAttrRead },
    { kKeyTp05,     4u, kTypeFlt,  kAttrRead },
    { kKeyTs0P,     4u, kTypeFlt,  kAttrRead },
    { kKeyTg05,     4u, kTypeFlt,  kAttrRead },
    { kKeyTg0D,     4u, kTypeFlt,  kAttrRead },
    { kKeyTB0T,     4u, kTypeFlt,  kAttrRead },
    { kKeyTB1T,     4u, kTypeFlt,  kAttrRead },
    { kKeyTB2T,     4u, kTypeFlt,  kAttrRead },
    { kKeyB0AV,     2u, kTypeUi16, kAttrRead },
    { kKeyB0AC,     2u, kTypeSi16, kAttrRead },
};

static constexpr uint32_t kKeyCount =
    static_cast<uint32_t>(sizeof(kKeyTable) / sizeof(kKeyTable[0]));

struct __attribute__((packed)) SmcParam80 {
    uint32_t key;
    uint8_t  pad0[24];
    uint32_t dataSize;
    uint32_t dataType;
    uint8_t  dataAttributes;
    uint8_t  pad1[3];
    uint8_t  result;
    uint8_t  status;
    uint8_t  data8;
    uint8_t  pad2;
    uint32_t data32;
    uint8_t  bytes[32];
};

static_assert(sizeof(SmcParam80) == 80u, "SmcParam80 must be 80 bytes");
static_assert(offsetof(SmcParam80, key) == 0x00u, "SmcParam80 key offset");
static_assert(offsetof(SmcParam80, dataSize) == 0x1cu, "SmcParam80 dataSize offset");
static_assert(offsetof(SmcParam80, dataType) == 0x20u, "SmcParam80 dataType offset");
static_assert(offsetof(SmcParam80, dataAttributes) == 0x24u, "SmcParam80 dataAttributes offset");
static_assert(offsetof(SmcParam80, result) == 0x28u, "SmcParam80 result offset");
static_assert(offsetof(SmcParam80, data8) == 0x2au, "SmcParam80 data8 offset");
static_assert(offsetof(SmcParam80, data32) == 0x2cu, "SmcParam80 data32 offset");
static_assert(offsetof(SmcParam80, bytes) == 0x30u, "SmcParam80 bytes offset");

struct SensorSnapshot {
    // TSENS0 sensors 0..9 in 0.1 C (0 = AOSS, 1..4 = cpu0..3, 5..8 = cpu4..7, 9 = cluster).
    int32_t  cpuDeciC[10]{};
    uint32_t cpuMask = 0u;

    // TSENS2/3 GPUSS peak and average in 0.1 C.
    int32_t  gpuPeakDeciC = 0;
    int32_t  gpuAvgDeciC = 0;
    bool     gpuValid = false;

    // EC battery telemetry.
    bool     batValid = false;
    bool     batTempValid = false;
    int32_t  batTempDeciC = 0;
    uint16_t batVoltageMv = 0u;
    int16_t  batCurrentMa = 0;
};

enum class SmcIoStatus : uint8_t {
    Success = 0,
    BadArgument,
    NotWritable,
    Unsupported,
};

struct SmcCallPlan {
    SmcIoStatus ioStatus  = SmcIoStatus::Success;
    uint32_t    key       = 0u;
    uint8_t     cmd       = 0u;
    uint8_t     smcResult = kSmcSuccess;
    bool        knownKey  = false;
    bool        isKeyEnum = false;
    SmcParam80  out{};
};

constexpr bool isValidClientType(uint32_t type) {
    return type == kClientTypeLibSmc || type == kClientTypePowerd;
}

constexpr bool isValidStructSize(size_t inSize, size_t outSize) {
    return inSize == outSize && (inSize == kStructSize80 || inSize == kStructSize168);
}

inline void formatFourCC(uint32_t cc, char out[5]) {
    for (int i = 0; i < 4; ++i) {
        const uint8_t ch = static_cast<uint8_t>((cc >> ((3 - i) * 8)) & 0xFFu);
        out[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : '?';
    }
    out[4] = '\0';
}

inline void putBe32(uint8_t out[4], uint32_t v) {
    out[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    out[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    out[2] = static_cast<uint8_t>((v >> 8)  & 0xFFu);
    out[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline void putLe16(uint8_t out[2], uint16_t v) {
    out[0] = static_cast<uint8_t>(v & 0xFFu);
    out[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void putLe32(uint8_t out[4], uint32_t v) {
    out[0] = static_cast<uint8_t>(v & 0xFFu);
    out[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    out[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    out[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

// Pure-integer IEEE-754 binary32 encoder for rational num / denom (denom > 0).
// Exact to round-to-nearest-even without using any floating-point registers.
inline uint32_t encodeFloat32Bits(int64_t num, uint32_t denom) {
    if (num == 0 || denom == 0u) return 0u;
    const uint32_t sign = (num < 0) ? 0x80000000u : 0u;
    uint64_t a = (num < 0) ? static_cast<uint64_t>(-(num + 1)) + 1ULL
                           : static_cast<uint64_t>(num);
    uint64_t b = denom;

    int32_t exp2 = 0;
    while (a >= (b << 1)) {
        if (b <= (UINT64_MAX >> 1)) b <<= 1;
        else a >>= 1;
        ++exp2;
    }
    while (a < b) {
        if (a <= (UINT64_MAX >> 1)) a <<= 1;
        else b >>= 1;
        --exp2;
    }

    uint32_t mant = 0u;
    for (int bit = 23; bit >= 0; --bit) {
        if (a >= b) {
            mant |= (1u << bit);
            a -= b;
        }
        if (bit > 0) {
            if (a <= (UINT64_MAX >> 1)) a <<= 1;
            else b >>= 1;
        }
    }
    const bool gtHalf = (a > (b >> 1)) || ((a == (b >> 1)) && ((b & 1ULL) == 0ULL) && ((mant & 1u) != 0u));
    if (gtHalf) {
        ++mant;
        if (mant == (1u << 24)) {
            mant >>= 1;
            ++exp2;
        }
    }

    const int32_t biased = exp2 + 127;
    if (biased <= 0) return sign;
    if (biased >= 255) return sign | 0x7F800000u;
    return sign | (static_cast<uint32_t>(biased) << 23) | (mant & 0x7FFFFFu);
}

inline void putFloatRatioLe(uint8_t out[4], int64_t num, uint32_t denom) {
    putLe32(out, encodeFloat32Bits(num, denom));
}

inline const KeyDesc *findKey(uint32_t key) {
    for (uint32_t i = 0; i < kKeyCount; ++i) {
        if (kKeyTable[i].key == key) return &kKeyTable[i];
    }
    return nullptr;
}

inline bool readCpuTempDeciC(const SensorSnapshot &s, unsigned idx, int32_t &outDeciC) {
    if (idx < 10u && (s.cpuMask & (1u << idx))) {
        outDeciC = s.cpuDeciC[idx];
        return true;
    }
    return false;
}

inline SmcCallPlan evaluateStructCall(const void *inBuf, size_t inSize,
                                      void *outBuf, size_t outSize,
                                      const SensorSnapshot &snap) {
    SmcCallPlan plan{};
    if (!inBuf || !outBuf || !isValidStructSize(inSize, outSize)) {
        plan.ioStatus = SmcIoStatus::BadArgument;
        return plan;
    }

    SmcParam80 in{};
    memcpy(&in, inBuf, sizeof(in));
    memset(outBuf, 0, outSize);

    plan.key = in.key;
    plan.cmd = in.data8;

    // Handle GET_KEY_FROM_INDEX (cmd 8) first: enumerate our table cleanly, then return 0xb8.
    if (in.data8 == kCmdGetKeyFromIndex) {
        plan.isKeyEnum = true;
        plan.out.data8 = in.data8;
        if (in.data32 < kKeyCount) {
            plan.out.key    = kKeyTable[in.data32].key;
            plan.out.result = kSmcSuccess;
            plan.knownKey   = true;
        } else {
            plan.out.key    = 0u;
            plan.out.result = kSmcKeyIndexOutOfBounds;
            plan.knownKey   = false;
        }
        plan.smcResult = plan.out.result;
        plan.ioStatus  = SmcIoStatus::Success;
        memcpy(outBuf, &plan.out, sizeof(plan.out));
        return plan;
    }

    plan.out.key   = in.key;
    plan.out.data8 = in.data8;

    // Read-only telemetry SMC: reject all write attempts unconditionally without
    // faking in-memory control state until a verified hardware backend exists.
    if (in.data8 == kCmdWriteKey) {
        const KeyDesc *desc = findKey(in.key);
        plan.knownKey = (desc != nullptr);
        if (desc) {
            plan.out.dataSize       = desc->dataSize;
            plan.out.dataType       = desc->dataType;
            plan.out.dataAttributes = desc->dataAttributes;
        }
        plan.out.result = desc ? kSmcNotWritable : kSmcKeyNotFound;
        plan.smcResult  = plan.out.result;
        plan.ioStatus   = SmcIoStatus::NotWritable;
        memcpy(outBuf, &plan.out, sizeof(plan.out));
        return plan;
    }

    const KeyDesc *desc = findKey(in.key);
    if (!desc) {
        plan.knownKey   = false;
        plan.out.result = kSmcKeyNotFound;
        plan.smcResult  = kSmcKeyNotFound;
        memcpy(outBuf, &plan.out, sizeof(plan.out));
        return plan;
    }

    plan.knownKey           = true;
    plan.out.result         = kSmcSuccess;
    plan.out.dataSize       = desc->dataSize;
    plan.out.dataType       = desc->dataType;
    plan.out.dataAttributes = desc->dataAttributes;

    if (in.data8 == kCmdGetKeyInfo) {
        plan.smcResult = kSmcSuccess;
        memcpy(outBuf, &plan.out, sizeof(plan.out));
        return plan;
    }

    if (in.data8 != kCmdReadKey) {
        plan.ioStatus = SmcIoStatus::Unsupported;
        plan.smcResult = plan.out.result;
        return plan;
    }

    bool avail = true;
    int32_t dC = 0;
    switch (in.key) {
        case kKeyCountKey:
            putBe32(plan.out.bytes, kKeyCount);
            break;
        case kKeyFNum:
            plan.out.bytes[0] = 0u;
            break;
        case kKeyTe05: avail = readCpuTempDeciC(snap, 1u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTe07: avail = readCpuTempDeciC(snap, 2u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTe08: avail = readCpuTempDeciC(snap, 3u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTe09: avail = readCpuTempDeciC(snap, 4u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTp00: avail = readCpuTempDeciC(snap, 5u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTp01: avail = readCpuTempDeciC(snap, 6u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTp04: avail = readCpuTempDeciC(snap, 7u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTp05: avail = readCpuTempDeciC(snap, 8u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTs0P: avail = readCpuTempDeciC(snap, 0u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTg05:
            avail = snap.gpuValid;
            if (avail) putFloatRatioLe(plan.out.bytes, snap.gpuPeakDeciC, 10u);
            break;
        case kKeyTg0D:
            avail = snap.gpuValid;
            if (avail) putFloatRatioLe(plan.out.bytes, snap.gpuAvgDeciC, 10u);
            break;
        case kKeyTB0T:
        case kKeyTB1T:
        case kKeyTB2T:
            avail = snap.batValid && snap.batTempValid;
            if (avail) putFloatRatioLe(plan.out.bytes, snap.batTempDeciC, 10u);
            break;
        case kKeyB0AV:
            avail = snap.batValid && snap.batVoltageMv > 0u;
            if (avail) putLe16(plan.out.bytes, snap.batVoltageMv);
            break;
        case kKeyB0AC:
            avail = snap.batValid;
            if (avail) putLe16(plan.out.bytes, static_cast<uint16_t>(snap.batCurrentMa));
            break;
        default:
            avail = false;
            break;
    }

    if (!avail) plan.out.result = kSmcKeyNotFound;
    plan.smcResult = plan.out.result;
    memcpy(outBuf, &plan.out, sizeof(plan.out));
    return plan;
}

} // namespace gaokun_smc
