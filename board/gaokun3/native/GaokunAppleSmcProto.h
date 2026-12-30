// SPDX-License-Identifier: MIT
// Clean-room strictly read-only measured hardware telemetry AppleSMC wire protocol,
// extended TSENS/EC sensor encoder, and O(1) sysctl snapshot formatter for SC8280XP
// (gaokun3) macOS 27.3. Protocol layout and type-0/type-1 client handling follow
// sqlsec/Snapdragon-Hackintosh X1EAppleSmcProto.h (MIT).
// Every exposed key reports real hardware measurements only; unsupported control keys
// and unmeasured/estimated rail power keys return kSmcKeyNotFound on info/read and
// kIOReturnNotWritable on write.
// Strictly integer-only (-mgeneral-regs-only safe for XNU kernel builds).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(KERNEL)
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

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

// Metadata & real platform state keys (strictly read-only).
static constexpr uint32_t kKeyCountKey = fourcc('#', 'K', 'E', 'Y');
static constexpr uint32_t kKeyFNum     = fourcc('F', 'N', 'u', 'm');
static constexpr uint32_t kKeymTPL     = fourcc('m', 'T', 'P', 'L'); // S2-a thermal pressure 0..4
static constexpr uint32_t kKeyMSLD     = fourcc('M', 'S', 'L', 'D'); // EC clamshell lid closed 0/1
static constexpr uint32_t kKeyACN      = fourcc('A', 'C', '-', 'N'); // EC AC adapter online 0/1

// SC8280XP TSENS0/1 CPU/SoC keys (4x A78C E-cores + 4x X1C P-cores + AOSS + package).
// Per-core sensors use cross-platform TC0c..TC7c (Platform.all, average-enabled in Stats.app)
// rather than fragmented Apple M-generation-specific Te*/Tp* keys.
static constexpr uint32_t kKeyTC0P     = fourcc('T', 'C', '0', 'P'); // CPUSS package (tsens0/1[9])
static constexpr uint32_t kKeyTC0D     = fourcc('T', 'C', '0', 'D'); // CPU die peak
static constexpr uint32_t kKeyTC0c     = fourcc('T', 'C', '0', 'c'); // cpu0 (A78C)
static constexpr uint32_t kKeyTC1c     = fourcc('T', 'C', '1', 'c'); // cpu1 (A78C)
static constexpr uint32_t kKeyTC2c     = fourcc('T', 'C', '2', 'c'); // cpu2 (A78C)
static constexpr uint32_t kKeyTC3c     = fourcc('T', 'C', '3', 'c'); // cpu3 (A78C)
static constexpr uint32_t kKeyTC4c     = fourcc('T', 'C', '4', 'c'); // cpu4 (X1C)
static constexpr uint32_t kKeyTC5c     = fourcc('T', 'C', '5', 'c'); // cpu5 (X1C)
static constexpr uint32_t kKeyTC6c     = fourcc('T', 'C', '6', 'c'); // cpu6 (X1C)
static constexpr uint32_t kKeyTC7c     = fourcc('T', 'C', '7', 'c'); // cpu7 (X1C)
static constexpr uint32_t kKeyTs0P     = fourcc('T', 's', '0', 'P'); // SoC AOSS (tsens0[0])
static constexpr uint32_t kKeyTs1P     = fourcc('T', 's', '1', 'P'); // Skin sensor (strictly ext[7] only)

// SC8280XP TSENS1..3 GPU / NSP / DRAM / PCIe / Wi-Fi & EC 20-ch NTC board temp keys.
static constexpr uint32_t kKeyTG0D     = fourcc('T', 'G', '0', 'D'); // GPU diode peak (Platform.all)
static constexpr uint32_t kKeyTN0P     = fourcc('T', 'N', '0', 'P'); // Hexagon NSP
static constexpr uint32_t kKeyTm02     = fourcc('T', 'm', '0', '2'); // LPDDR DRAM
static constexpr uint32_t kKeyTH0x     = fourcc('T', 'H', '0', 'x'); // Internal NVMe SMART Composite (NAND)
static constexpr uint32_t kKeyTW0P     = fourcc('T', 'W', '0', 'P'); // PCIe1 / Wi-Fi
static constexpr uint32_t kKeyTm0P     = fourcc('T', 'm', '0', 'P'); // EC NTC board median
static constexpr uint32_t kKeyTm0S     = fourcc('T', 'm', '0', 'S'); // EC NTC board peak

// Huawei EC measured battery electrical telemetry keys (zero single-sensor duplicates;
// VB0R stays distinct from Vb0R CMOS and VD0R is omitted as fw=0x303 exposes no PD VBUS).
static constexpr uint32_t kKeyTB1T     = fourcc('T', 'B', '1', 'T'); // Battery thermistor (EC 0x9C)
static constexpr uint32_t kKeyB0AV     = fourcc('B', '0', 'A', 'V'); // Battery mV (ui16 LE)
static constexpr uint32_t kKeyB0AC     = fourcc('B', '0', 'A', 'C'); // Battery mA (si16 LE)
static constexpr uint32_t kKeyVB0R     = fourcc('V', 'B', '0', 'R'); // Battery V (flt)
static constexpr uint32_t kKeyIBAC     = fourcc('I', 'B', 'A', 'C'); // Battery signed A (flt)
static constexpr uint32_t kKeyPPBR     = fourcc('P', 'P', 'B', 'R'); // Battery pack |V*I| W (flt)
static constexpr uint32_t kKeyPSTR     = fourcc('P', 'S', 'T', 'R'); // System total W (flt, discharge-only)

// Extended TSENS channel indices matching S2-a gaokun_tsens_ext_temperatures(int outDeciC[8]).
static constexpr unsigned kExtCpuSs    = 0u;
static constexpr unsigned kExtNsp      = 1u;
static constexpr unsigned kExtDram     = 2u;
static constexpr unsigned kExtPcieNvme = 3u;
static constexpr unsigned kExtPcieWifi = 4u;
static constexpr unsigned kExtAudio    = 5u;
static constexpr unsigned kExtVideo    = 6u;
static constexpr unsigned kExtSkin     = 7u;

struct KeyDesc {
    uint32_t key;
    uint32_t dataSize;
    uint32_t dataType;
    uint8_t  dataAttributes;
};

// Strictly ascending FourCC order (matches Apple SMC hardware table) and strictly read-only.
static constexpr KeyDesc kKeyTable[] = {
    { kKeyCountKey, 4u, kTypeUi32, kAttrRead }, // '#KEY'
    { kKeyACN,      1u, kTypeUi8,  kAttrRead }, // 'AC-N'
    { kKeyB0AC,     2u, kTypeSi16, kAttrRead }, // 'B0AC'
    { kKeyB0AV,     2u, kTypeUi16, kAttrRead }, // 'B0AV'
    { kKeyFNum,     1u, kTypeUi8,  kAttrRead }, // 'FNum'
    { kKeyIBAC,     4u, kTypeFlt,  kAttrRead }, // 'IBAC'
    { kKeyMSLD,     1u, kTypeUi8,  kAttrRead }, // 'MSLD'
    { kKeyPPBR,     4u, kTypeFlt,  kAttrRead }, // 'PPBR'
    { kKeyPSTR,     4u, kTypeFlt,  kAttrRead }, // 'PSTR'
    { kKeyTB1T,     4u, kTypeFlt,  kAttrRead }, // 'TB1T'
    { kKeyTC0D,     4u, kTypeFlt,  kAttrRead }, // 'TC0D'
    { kKeyTC0P,     4u, kTypeFlt,  kAttrRead }, // 'TC0P'
    { kKeyTC0c,     4u, kTypeFlt,  kAttrRead }, // 'TC0c'
    { kKeyTC1c,     4u, kTypeFlt,  kAttrRead }, // 'TC1c'
    { kKeyTC2c,     4u, kTypeFlt,  kAttrRead }, // 'TC2c'
    { kKeyTC3c,     4u, kTypeFlt,  kAttrRead }, // 'TC3c'
    { kKeyTC4c,     4u, kTypeFlt,  kAttrRead }, // 'TC4c'
    { kKeyTC5c,     4u, kTypeFlt,  kAttrRead }, // 'TC5c'
    { kKeyTC6c,     4u, kTypeFlt,  kAttrRead }, // 'TC6c'
    { kKeyTC7c,     4u, kTypeFlt,  kAttrRead }, // 'TC7c'
    { kKeyTG0D,     4u, kTypeFlt,  kAttrRead }, // 'TG0D'
    { kKeyTH0x,     4u, kTypeFlt,  kAttrRead }, // 'TH0x'
    { kKeyTN0P,     4u, kTypeFlt,  kAttrRead }, // 'TN0P'
    { kKeyTW0P,     4u, kTypeFlt,  kAttrRead }, // 'TW0P'
    { kKeyTm02,     4u, kTypeFlt,  kAttrRead }, // 'Tm02'
    { kKeyTm0P,     4u, kTypeFlt,  kAttrRead }, // 'Tm0P'
    { kKeyTm0S,     4u, kTypeFlt,  kAttrRead }, // 'Tm0S'
    { kKeyTs0P,     4u, kTypeFlt,  kAttrRead }, // 'Ts0P'
    { kKeyTs1P,     4u, kTypeFlt,  kAttrRead }, // 'Ts1P'
    { kKeyVB0R,     4u, kTypeFlt,  kAttrRead }, // 'VB0R'
    { kKeymTPL,     1u, kTypeUi8,  kAttrRead }, // 'mTPL'
};

static constexpr uint32_t kKeyCount =
    static_cast<uint32_t>(sizeof(kKeyTable) / sizeof(kKeyTable[0]));

constexpr bool keyTableIsValid() {
    for (uint32_t i = 0u; i < kKeyCount; ++i) {
        if (kKeyTable[i].dataAttributes != kAttrRead) return false;
        if (i > 0u && kKeyTable[i - 1u].key >= kKeyTable[i].key) return false;
    }
    return true;
}
static_assert(keyTableIsValid(), "kKeyTable must be strictly ascending by FourCC and read-only");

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
    // TSENS0/1 sensors 0..9 in 0.1 C (0 = AOSS, 1..4 = cpu0..3, 5..8 = cpu4..7, 9 = cluster).
    int32_t  cpuDeciC[10]{};
    uint32_t cpuMask = 0u;

    // Extended TSENS channels (0=cpuss, 1=nsp, 2=dram, 3=pcie0/nvme, 4=pcie1/wifi, 5=audio, 6=video, 7=skin).
    int32_t  extDeciC[8]{};
    uint32_t extMask = 0u;

    // TSENS2/3 GPUSS peak and average in 0.1 C.
    int32_t  gpuPeakDeciC = 0;
    int32_t  gpuAvgDeciC  = 0;
    bool     gpuValid     = false;

    // EC 20-channel NTC board temperatures in 0.1 C.
    uint32_t ntcValidMask   = 0u;
    int16_t  ntcMaxDeciC    = -32768;
    int16_t  ntcMedianDeciC = -32768;

    // Real thermal pressure level ('mTPL' 0..4) and clamshell lid state.
    bool     thermalPressureValid = false;
    uint8_t  thermalPressureLevel = 0u;
    bool     lidClosed            = false;

    // EC measured battery telemetry.
    bool     batValid     = false;
    bool     batTempValid = false;
    bool     batAcOnline  = false;
    bool     batCharging  = false;
    int32_t  batTempDeciC = 0;
    uint16_t batVoltageMv = 0u;
    int16_t  batCurrentMa = 0;
    uint8_t  batPercent   = 0u;

    // UCSI negotiated USB-PD adapter telemetry (optional weak hook from S3-b).
    bool     pdValid      = false;
    uint32_t pdVoltageMv  = 0u;
    uint32_t pdWatts      = 0u;

    // Internal NVMe SMART telemetry (O(1) seqlock snapshot from GaokunNvme.cpp).
    bool     nvmeSmartValid      = false;
    int32_t  nvmeCompositeDeciC  = -32768;
    int32_t  nvmeSensor1DeciC    = -32768;
    int32_t  nvmeSensor2DeciC    = -32768;
    uint8_t  nvmeTempValidMask   = 0u;
    uint8_t  nvmePercentUsed     = 0u;
    uint8_t  nvmeAvailSpare      = 0u;
    uint8_t  nvmeCriticalWarning = 0u;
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

constexpr bool isStaticKey(uint32_t key) {
    return key == kKeyCountKey || key == kKeyFNum;
}

// Measured battery pack electrical power |V * I| in milliwatts (pure 64-bit integer math).
constexpr uint32_t batteryPackAbsMw(uint16_t voltageMv, int16_t currentMa) {
    const uint64_t absMa = currentMa < 0
                               ? static_cast<uint64_t>(-static_cast<int32_t>(currentMa))
                               : static_cast<uint64_t>(currentMa);
    return static_cast<uint32_t>((static_cast<uint64_t>(voltageMv) * absMa + 500ULL) / 1000ULL);
}

// Strictly measured system total power is identical to battery discharge |V * I|
// ONLY when external AC power is disconnected and the battery is actively discharging.
// On external AC power, charging, or zero current, system draw is unmeasured (return 0x84).
constexpr bool hasMeasuredSystemDischargePower(const SensorSnapshot &s) {
    return s.batValid && !s.batAcOnline && !s.batCharging &&
           s.batVoltageMv > 0u && s.batCurrentMa < 0;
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
    uint32_t lo = 0u;
    uint32_t hi = kKeyCount;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if (kKeyTable[mid].key < key) lo = mid + 1u;
        else if (kKeyTable[mid].key > key) hi = mid;
        else return &kKeyTable[mid];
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

inline bool readExtTempDeciC(const SensorSnapshot &s, unsigned idx, int32_t &outDeciC) {
    if (idx < 8u && (s.extMask & (1u << idx))) {
        outDeciC = s.extDeciC[idx];
        return true;
    }
    return false;
}

inline bool readCpuDiePeakDeciC(const SensorSnapshot &s, int32_t &outDeciC) {
    bool found = false;
    int32_t peak = -32768;
    if (s.extMask & (1u << kExtCpuSs)) {
        peak = s.extDeciC[kExtCpuSs];
        found = true;
    }
    for (unsigned i = 1u; i < 10u; ++i) {
        if ((s.cpuMask & (1u << i)) == 0u) continue;
        if (!found || s.cpuDeciC[i] > peak) {
            peak = s.cpuDeciC[i];
            found = true;
        }
    }
    if (!found) return false;
    outDeciC = peak;
    return true;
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

    // Handle GET_KEY_FROM_INDEX (cmd 8): enumerate read-only table, then terminate with 0xb8.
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

    const KeyDesc *desc = findKey(in.key);

    // Strictly read-only: reject all write attempts cleanly without shadow state.
    if (in.data8 == kCmdWriteKey) {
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
        plan.ioStatus  = SmcIoStatus::Unsupported;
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
        case kKeymTPL:
            avail = snap.thermalPressureValid;
            if (avail) plan.out.bytes[0] = snap.thermalPressureLevel > 4u ? 4u : snap.thermalPressureLevel;
            break;
        case kKeyMSLD:
            plan.out.bytes[0] = snap.lidClosed ? 1u : 0u;
            break;
        case kKeyACN:
            avail = snap.batValid;
            if (avail) plan.out.bytes[0] = snap.batAcOnline ? 1u : 0u;
            break;
        case kKeyTC0P:
            avail = readExtTempDeciC(snap, kExtCpuSs, dC) || readCpuTempDeciC(snap, 9u, dC);
            if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u);
            break;
        case kKeyTC0D:
            avail = readCpuDiePeakDeciC(snap, dC);
            if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u);
            break;
        case kKeyTC0c: avail = readCpuTempDeciC(snap, 1u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTC1c: avail = readCpuTempDeciC(snap, 2u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTC2c: avail = readCpuTempDeciC(snap, 3u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTC3c: avail = readCpuTempDeciC(snap, 4u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTC4c: avail = readCpuTempDeciC(snap, 5u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTC5c: avail = readCpuTempDeciC(snap, 6u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTC6c: avail = readCpuTempDeciC(snap, 7u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTC7c: avail = readCpuTempDeciC(snap, 8u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTs0P: avail = readCpuTempDeciC(snap, 0u, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTs1P:
            // Strictly real skin sensor only; never alias to EC NTC or SoC temp.
            avail = readExtTempDeciC(snap, kExtSkin, dC);
            if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u);
            break;
        case kKeyTG0D:
            avail = snap.gpuValid;
            if (avail) putFloatRatioLe(plan.out.bytes, snap.gpuPeakDeciC, 10u);
            break;
        case kKeyTN0P: avail = readExtTempDeciC(snap, kExtNsp, dC);      if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTm02: avail = readExtTempDeciC(snap, kExtDram, dC);     if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTH0x:
            // Strictly real internal NVMe SMART Composite temperature; never silently
            // fall back to SC8280XP SoC TSENS3 PCIe0 when absent, stale, or USB-booted.
            avail = snap.nvmeSmartValid && ((snap.nvmeTempValidMask & 1u) != 0u);
            if (avail) putFloatRatioLe(plan.out.bytes, snap.nvmeCompositeDeciC, 10u);
            break;
        case kKeyTW0P: avail = readExtTempDeciC(snap, kExtPcieWifi, dC); if (avail) putFloatRatioLe(plan.out.bytes, dC, 10u); break;
        case kKeyTm0P:
            avail = (snap.ntcValidMask != 0u) && (snap.ntcMedianDeciC != -32768);
            if (avail) putFloatRatioLe(plan.out.bytes, snap.ntcMedianDeciC, 10u);
            break;
        case kKeyTm0S:
            avail = (snap.ntcValidMask != 0u) && (snap.ntcMaxDeciC != -32768);
            if (avail) putFloatRatioLe(plan.out.bytes, snap.ntcMaxDeciC, 10u);
            break;
        case kKeyTB1T:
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
        case kKeyVB0R:
            avail = snap.batValid && snap.batVoltageMv > 0u;
            if (avail) putFloatRatioLe(plan.out.bytes, snap.batVoltageMv, 1000u);
            break;
        case kKeyIBAC:
            avail = snap.batValid;
            if (avail) {
                putFloatRatioLe(plan.out.bytes, static_cast<int32_t>(snap.batCurrentMa), 1000u);
            }
            break;
        case kKeyPPBR:
            avail = snap.batValid && snap.batVoltageMv > 0u;
            if (avail) {
                putFloatRatioLe(plan.out.bytes,
                                batteryPackAbsMw(snap.batVoltageMv, snap.batCurrentMa), 1000u);
            }
            break;
        case kKeyPSTR:
            avail = hasMeasuredSystemDischargePower(snap);
            if (avail) {
                putFloatRatioLe(plan.out.bytes,
                                batteryPackAbsMw(snap.batVoltageMv, snap.batCurrentMa), 1000u);
            }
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

// Deterministic O(1) measured-only snapshot formatter for sysctl hw.gaokun.telemetry.
// Returns bytes written including NUL terminator (matching gaokun_snapshot_out contract), or 0 on overflow.
inline int formatTelemetrySnapshot(char *text, size_t capacity,
                                   const SensorSnapshot &s, uint32_t refusedClients,
                                   uint32_t keyCount = kKeyCount) {
    if (!text || capacity == 0u) return 0;
    int32_t cpuPeak = -32768;
    const int cpuDc  = readCpuDiePeakDeciC(s, cpuPeak) ? int(cpuPeak) : -32768;
    const int gpuDc  = s.gpuValid ? int(s.gpuPeakDeciC) : -32768;
    int32_t v = 0;
    const int ddrDc  = readExtTempDeciC(s, kExtDram, v) ? int(v) : -32768;
    const int nvmeDc = readExtTempDeciC(s, kExtPcieNvme, v) ? int(v) : -32768;
    const int ssdDc  = (s.nvmeSmartValid && ((s.nvmeTempValidMask & 1u) != 0u))
                           ? int(s.nvmeCompositeDeciC) : -32768;
    const int wifiDc = readExtTempDeciC(s, kExtPcieWifi, v) ? int(v) : -32768;
    const int skinDc = readExtTempDeciC(s, kExtSkin, v) ? int(v) : -32768;
    const int ntcMed = s.ntcValidMask ? int(s.ntcMedianDeciC) : -32768;
    const int ntcMax = s.ntcValidMask ? int(s.ntcMaxDeciC) : -32768;
    const int batDc  = (s.batValid && s.batTempValid) ? int(s.batTempDeciC) : -32768;
    const unsigned mtplOk = s.thermalPressureValid ? 1u : 0u;
    const int mtpl = s.thermalPressureValid ? int(s.thermalPressureLevel) : -1;
    const unsigned pbatMw = (s.batValid && s.batVoltageMv > 0u)
                                ? unsigned(batteryPackAbsMw(s.batVoltageMv, s.batCurrentMa))
                                : 0u;
    const int n = snprintf(
        text, capacity,
        "v=1 mtpl_ok=%u mtpl=%d cpu=%d gpu=%d ddr=%d nvme=%d ssd=%d wifi=%d skin=%d ntc=%d/%d bat=%d "
        "mv=%u ma=%d pct=%u ac=%u chg=%u lid=%u pbat=%u pd=%u/%u smc=%u/%u",
        mtplOk, mtpl, cpuDc, gpuDc, ddrDc, nvmeDc, ssdDc, wifiDc, skinDc, ntcMed, ntcMax, batDc,
        s.batValid ? unsigned(s.batVoltageMv) : 0u,
        s.batValid ? int(s.batCurrentMa) : 0,
        s.batValid ? unsigned(s.batPercent) : 0u,
        s.batValid && s.batAcOnline ? 1u : 0u,
        s.batValid && s.batCharging ? 1u : 0u,
        s.lidClosed ? 1u : 0u,
        pbatMw,
        s.pdValid ? unsigned(s.pdWatts) : 0u,
        s.pdValid ? unsigned(s.pdVoltageMv) : 0u,
        unsigned(keyCount), unsigned(refusedClients));
    return (n > 0 && static_cast<size_t>(n) < capacity) ? (n + 1) : 0;
}

} // namespace gaokun_smc
