// SPDX-License-Identifier: MIT
// Host ASan/UBSan unit test for GaokunAppleSmcProto.h (wire layout, pure-integer
// IEEE-754 encoder, sorted #KEY enumeration, strictly read-only cmd 8/9/5/6 contract,
// measured TSENS + EC NTC + battery electrical telemetry, and O(1) sysctl snapshot formatter).
#include "GaokunAppleSmcProto.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace gaokun_smc;

static float decodeLeFloat(const uint8_t b[4]) {
    uint32_t bits = uint32_t(b[0]) | (uint32_t(b[1]) << 8) |
                    (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24);
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static uint16_t decodeLe16(const uint8_t b[2]) {
    return uint16_t(uint16_t(b[0]) | (uint16_t(b[1]) << 8));
}

static uint32_t decodeBe32(const uint8_t b[4]) {
    return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) |
           (uint32_t(b[2]) << 8)  |  uint32_t(b[3]);
}

static void assertFloatRatio(int64_t num, uint32_t denom) {
    uint8_t le[4]{};
    putFloatRatioLe(le, num, denom);
    const float got = decodeLeFloat(le);
    const float expected = static_cast<float>(static_cast<double>(num) / static_cast<double>(denom));
    uint32_t gBits = 0, eBits = 0;
    memcpy(&gBits, &got, 4);
    memcpy(&eBits, &expected, 4);
    const uint32_t diff = gBits >= eBits ? (gBits - eBits) : (eBits - gBits);
    assert(diff <= 1u);
}

static void testFloatEncoder() {
    assert(encodeFloat32Bits(0, 10u) == 0u);
    assert(encodeFloat32Bits(100, 0u) == 0u);

    // Exhaustive check across -40.0 C .. +125.0 C in 0.1 C steps.
    for (int dC = -400; dC <= 1250; ++dC) {
        assertFloatRatio(dC, 10u);
    }
    // Measured battery V/I/W conversions (0..65 W / V / A in milli-units).
    for (int m = 0; m <= 65000; m += 137) {
        assertFloatRatio(m, 1000u);
    }
    assert(batteryPackAbsMw(8703u, -1250) == 10879u);
    assert(batteryPackAbsMw(8400u, 2500) == 21000u);
    assert(batteryPackAbsMw(8000u, -32768) == 262144u);
}

static void testProtocolAndMeasuredSensors() {
    assert(isValidClientType(0u));
    assert(isValidClientType(1u));
    assert(!isValidClientType(2u));
    assert(isValidStructSize(80u, 80u));
    assert(isValidStructSize(168u, 168u));
    assert(!isValidStructSize(80u, 168u));
    assert(isStaticKey(kKeyCountKey) && isStaticKey(kKeyFNum));
    assert(!isStaticKey(kKeyTC0c) && !isStaticKey(kKeyPPBR));
    static_assert(kKeyCount == 31u, "Expected 31 zero-duplication Platform.all-aligned keys");

    SensorSnapshot snap{};
    snap.cpuMask = 0x3FFu;
    snap.cpuDeciC[0] = 335; // Ts0P: 33.5 C
    snap.cpuDeciC[1] = 341; // TC0c: 34.1 C
    snap.cpuDeciC[2] = 345; // TC1c: 34.5 C
    snap.cpuDeciC[3] = 349; // TC2c: 34.9 C
    snap.cpuDeciC[4] = 352; // TC3c: 35.2 C
    snap.cpuDeciC[5] = 378; // TC4c: 37.8 C
    snap.cpuDeciC[6] = 381; // TC5c: 38.1 C
    snap.cpuDeciC[7] = 384; // TC6c: 38.4 C
    snap.cpuDeciC[8] = 389; // TC7c: 38.9 C
    snap.cpuDeciC[9] = 360;
    snap.extMask = 0xFFu;
    snap.extDeciC[kExtCpuSs]    = 405; // TC0P: 40.5 C (also highest -> TC0D: 40.5 C)
    snap.extDeciC[kExtNsp]      = 365; // TN0P: 36.5 C
    snap.extDeciC[kExtDram]     = 355; // Tm02: 35.5 C
    snap.extDeciC[kExtPcieNvme] = 420; // TSENS3 PCIe0 (hw.gaokun.telemetry nvme=, NOT TH0x!)
    snap.extDeciC[kExtPcieWifi] = 390; // TW0P: 39.0 C
    snap.extDeciC[kExtSkin]     = 312; // Ts1P: 31.2 C
    snap.nvmeSmartValid         = true;
    snap.nvmeCompositeDeciC     = 430; // TH0x: 43.0 C (real NVMe SMART Composite)
    snap.nvmeTempValidMask      = 1u;
    snap.gpuValid = true;
    snap.gpuPeakDeciC = 412; // TG0D: 41.2 C
    snap.gpuAvgDeciC  = 396;
    snap.ntcValidMask = 0xFFFFFu;
    snap.ntcMedianDeciC = 298; // Tm0P: 29.8 C
    snap.ntcMaxDeciC    = 342; // Tm0S: 34.2 C
    snap.thermalPressureValid = true;
    snap.thermalPressureLevel = 2u;
    snap.lidClosed = true;
    snap.batValid = true;
    snap.batTempValid = true;
    snap.batAcOnline = true;
    snap.batCharging = false;
    snap.batTempDeciC = 253; // TB1T: 25.3 C
    snap.batVoltageMv = 8703u;
    snap.batCurrentMa = -1250;
    snap.batPercent   = 77u;
    snap.pdValid = true;
    snap.pdVoltageMv = 20000u;
    snap.pdWatts     = 65u;

    // 1. Read #KEY -> UI32 BE kKeyCount.
    SmcParam80 in{}, out{};
    in.key = kKeyCountKey;
    in.data8 = kCmdReadKey;
    auto plan = evaluateStructCall(&in, sizeof(in), &out, sizeof(out), snap);
    assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcSuccess);
    assert(out.dataSize == 4u && out.dataType == kTypeUi32);
    assert(decodeBe32(out.bytes) == kKeyCount);

    // 2. Enumerate every index via cmd 8: strictly ascending FourCC, strictly read-only,
    //    and index == kKeyCount terminates with 0xb8.
    uint32_t prevKey = 0u;
    for (uint32_t i = 0; i < kKeyCount; ++i) {
        memset(&in, 0, sizeof(in));
        in.data8 = kCmdGetKeyFromIndex;
        in.data32 = i;
        plan = evaluateStructCall(&in, sizeof(in), &out, sizeof(out), snap);
        assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcSuccess);
        assert(out.key == kKeyTable[i].key);
        if (i > 0u) assert(out.key > prevKey);
        prevKey = out.key;
        assert(kKeyTable[i].dataAttributes == kAttrRead);
    }
    memset(&in, 0, sizeof(in));
    in.data8 = kCmdGetKeyFromIndex;
    in.data32 = kKeyCount;
    plan = evaluateStructCall(&in, sizeof(in), &out, sizeof(out), snap);
    assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyIndexOutOfBounds && out.key == 0u);

    auto readKey = [&](uint32_t k, const SensorSnapshot &s) {
        memset(&in, 0, sizeof(in));
        in.key = k;
        in.data8 = kCmdReadKey;
        return evaluateStructCall(&in, sizeof(in), &out, sizeof(out), s);
    };
    auto infoKey = [&](uint32_t k, const SensorSnapshot &s) {
        memset(&in, 0, sizeof(in));
        in.key = k;
        in.data8 = kCmdGetKeyInfo;
        return evaluateStructCall(&in, sizeof(in), &out, sizeof(out), s);
    };
    auto writeKey = [&](uint32_t k, uint32_t sz, uint8_t b0, const SensorSnapshot &s) {
        memset(&in, 0, sizeof(in));
        in.key = k;
        in.data8 = kCmdWriteKey;
        in.dataSize = sz;
        in.bytes[0] = b0;
        return evaluateStructCall(&in, sizeof(in), &out, sizeof(out), s);
    };

    // 3. Real platform state + CPU + extended TSENS + GPU + EC NTC + Battery measured reads.
    plan = readKey(kKeyFNum, snap);
    assert(out.result == kSmcSuccess && out.dataType == kTypeUi8 && out.bytes[0] == 0u);
    plan = readKey(kKeymTPL, snap);
    assert(out.result == kSmcSuccess && out.bytes[0] == 2u);
    plan = readKey(kKeyMSLD, snap);
    assert(out.result == kSmcSuccess && out.bytes[0] == 1u);
    plan = readKey(kKeyACN, snap);
    assert(out.result == kSmcSuccess && out.bytes[0] == 1u);

    plan = readKey(kKeyTC0P, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 40.5f) < 0.01f);
    plan = readKey(kKeyTC0D, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 40.5f) < 0.01f);
    const uint32_t coreKeys[8] = {
        kKeyTC0c, kKeyTC1c, kKeyTC2c, kKeyTC3c, kKeyTC4c, kKeyTC5c, kKeyTC6c, kKeyTC7c
    };
    const float coreExpected[8] = {34.1f, 34.5f, 34.9f, 35.2f, 37.8f, 38.1f, 38.4f, 38.9f};
    for (unsigned i = 0u; i < 8u; ++i) {
        plan = readKey(coreKeys[i], snap);
        assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - coreExpected[i]) < 0.01f);
    }
    plan = readKey(kKeyTs0P, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 33.5f) < 0.01f);
    plan = readKey(kKeyTs1P, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 31.2f) < 0.01f);

    // Ts1P must NEVER silently alias to EC NTC or SoC temp when kExtSkin is absent!
    SensorSnapshot noSkin = snap;
    noSkin.extMask &= ~(1u << kExtSkin);
    plan = readKey(kKeyTs1P, noSkin);
    assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyNotFound);

    plan = readKey(kKeyTG0D, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 41.2f) < 0.01f);
    plan = readKey(kKeyTN0P, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 36.5f) < 0.01f);
    plan = readKey(kKeyTm02, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 35.5f) < 0.01f);
    plan = readKey(kKeyTH0x, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 43.0f) < 0.01f);
    // TH0x must NEVER silently fall back to SoC TSENS3 PCIe0 when NVMe SMART is absent/stale!
    SensorSnapshot noSmart = snap;
    noSmart.nvmeSmartValid = false;
    plan = readKey(kKeyTH0x, noSmart);
    assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyNotFound);
    SensorSnapshot badMask = snap;
    badMask.nvmeTempValidMask = 0x02u; // bit0 (Composite) missing
    plan = readKey(kKeyTH0x, badMask);
    assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyNotFound);
    plan = readKey(kKeyTW0P, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 39.0f) < 0.01f);
    plan = readKey(kKeyTm0P, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 29.8f) < 0.01f);
    plan = readKey(kKeyTm0S, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 34.2f) < 0.01f);
    plan = readKey(kKeyTB1T, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 25.3f) < 0.01f);
    plan = readKey(kKeyB0AV, snap);
    assert(out.result == kSmcSuccess && out.dataType == kTypeUi16 && decodeLe16(out.bytes) == 8703u);
    plan = readKey(kKeyB0AC, snap);
    assert(out.result == kSmcSuccess && out.dataType == kTypeSi16 && static_cast<int16_t>(decodeLe16(out.bytes)) == -1250);

    // 4. Real measured electrical conversions: VB0R, IBAC, PPBR, PSTR (discharge-only).
    plan = readKey(kKeyVB0R, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 8.703f) < 0.005f);
    plan = readKey(kKeyIBAC, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - (-1.25f)) < 0.005f);
    plan = readKey(kKeyPPBR, snap);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 10.879f) < 0.005f);
    // snap has batAcOnline == true: PSTR MUST return 0x84 even if batCurrentMa < 0!
    plan = readKey(kKeyPSTR, snap);
    assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyNotFound);

    // 4b. Exhaustive PSTR (strictly discharge-only) & signed IBAC verification.
    SensorSnapshot disch = snap;
    disch.batAcOnline = false;
    disch.batCharging = false;
    disch.batVoltageMv = 8703u;
    disch.batCurrentMa = -1250;
    plan = readKey(kKeyPSTR, disch);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 10.879f) < 0.005f);
    plan = readKey(kKeyIBAC, disch);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - (-1.25f)) < 0.005f);

    // AC charging (positive current): PSTR = 0x84, IBAC = +0.985 A, PPBR = 8.221 W.
    SensorSnapshot acChg = disch;
    acChg.batAcOnline = true;
    acChg.batCharging = true;
    acChg.batVoltageMv = 8346u;
    acChg.batCurrentMa = 985;
    plan = readKey(kKeyPSTR, acChg);
    assert(out.result == kSmcKeyNotFound);
    plan = readKey(kKeyIBAC, acChg);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 0.985f) < 0.005f);
    plan = readKey(kKeyPPBR, acChg);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 8.221f) < 0.005f);

    // AC 100% full idle (ma == 0): PSTR = 0x84, IBAC = 0.000 A, PPBR = 0.000 W.
    SensorSnapshot acFull = disch;
    acFull.batAcOnline = true;
    acFull.batCharging = false;
    acFull.batVoltageMv = 8725u;
    acFull.batCurrentMa = 0;
    plan = readKey(kKeyPSTR, acFull);
    assert(out.result == kSmcKeyNotFound);
    plan = readKey(kKeyIBAC, acFull);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 0.0f) < 0.0001f);
    plan = readKey(kKeyPPBR, acFull);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 0.0f) < 0.0001f);

    // Battery unplugged edge cases: ma == 0, ma > 0, chg == true, or mv == 0 -> PSTR = 0x84.
    SensorSnapshot edge = disch;
    edge.batCurrentMa = 0;
    plan = readKey(kKeyPSTR, edge);
    assert(out.result == kSmcKeyNotFound);
    edge.batCurrentMa = 500;
    plan = readKey(kKeyPSTR, edge);
    assert(out.result == kSmcKeyNotFound);
    edge.batCurrentMa = -500;
    edge.batCharging = true;
    plan = readKey(kKeyPSTR, edge);
    assert(out.result == kSmcKeyNotFound);
    edge.batCharging = false;
    edge.batVoltageMv = 0u;
    plan = readKey(kKeyPSTR, edge);
    assert(out.result == kSmcKeyNotFound);
    // INT16_MIN current safe under UBSan (-32.768 A).
    edge.batVoltageMv = 8000u;
    edge.batCurrentMa = INT16_MIN;
    plan = readKey(kKeyIBAC, edge);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - (-32.768f)) < 0.01f);
    plan = readKey(kKeyPSTR, edge);
    assert(out.result == kSmcSuccess && fabsf(decodeLeFloat(out.bytes) - 262.144f) < 0.05f);

    // 5. Unmeasured/modeled power keys, pruned duplicate/fragmented keys, CMOS Vb0R,
    //    spoofed board IDs, and unbacked control keys must be unavailable (0x84) on info/read
    //    and rejected with NotWritable on write.
    const uint32_t unsupported[] = {
        fourcc('R','P','l','t'),
        fourcc('V','b','0','R'), fourcc('V','D','0','R'), fourcc('I','B','0','R'),
        fourcc('T','B','0','T'), fourcc('T','B','2','T'),
        fourcc('T','g','0','5'), fourcc('T','g','0','D'),
        fourcc('T','e','0','5'), fourcc('T','e','0','7'), fourcc('T','e','0','8'), fourcc('T','e','0','9'),
        fourcc('T','p','0','0'), fourcc('T','p','0','1'), fourcc('T','p','0','4'), fourcc('T','p','0','5'),
        fourcc('P','D','0','R'), fourcc('P','D','T','R'),
        fourcc('P','C','P','R'), fourcc('P','G','0','R'), fourcc('P','M','T','R'),
        fourcc('P','B','w','o'),
        fourcc('C','H','L','S'), fourcc('B','S','E','C'),
        fourcc('B','S','C','L'), fourcc('B','S','E','I'),
    };
    for (uint32_t k : unsupported) {
        plan = infoKey(k, snap);
        assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyNotFound);
        plan = readKey(k, snap);
        assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyNotFound);
        plan = writeKey(k, 1u, 80u, snap);
        assert(plan.ioStatus == SmcIoStatus::NotWritable && out.result == kSmcKeyNotFound);
        plan = readKey(k, snap);
        assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyNotFound);
    }

    // 6. All known telemetry keys reject writes cleanly with NotWritable (0x85).
    for (uint32_t k : {kKeyFNum, kKeyTC4c, kKeyTG0D, kKeyIBAC, kKeyPPBR, kKeyPSTR, kKeyMSLD}) {
        plan = writeKey(k, 1u, 1u, snap);
        assert(plan.ioStatus == SmcIoStatus::NotWritable && out.result == kSmcNotWritable);
    }

    // 7. Absent telemetry returns kSmcKeyNotFound (0x84) instead of synthetic values.
    SensorSnapshot empty{};
    const uint32_t dynamicKeys[] = {
        kKeymTPL, kKeyACN, kKeyTC0P, kKeyTC0D,
        kKeyTC0c, kKeyTC1c, kKeyTC2c, kKeyTC3c,
        kKeyTC4c, kKeyTC5c, kKeyTC6c, kKeyTC7c,
        kKeyTs0P, kKeyTs1P, kKeyTG0D,
        kKeyTN0P, kKeyTm02, kKeyTH0x, kKeyTW0P,
        kKeyTm0P, kKeyTm0S, kKeyTB1T,
        kKeyB0AV, kKeyB0AC, kKeyVB0R, kKeyIBAC, kKeyPPBR, kKeyPSTR,
    };
    for (uint32_t k : dynamicKeys) {
        plan = readKey(k, empty);
        assert(plan.ioStatus == SmcIoStatus::Success && out.result == kSmcKeyNotFound);
    }

    // Partial battery telemetry: valid battery with missing temp or zero voltage hides only invalid fields.
    SensorSnapshot partialBat{};
    partialBat.batValid = true;
    partialBat.batTempValid = false;
    partialBat.batVoltageMv = 0u;
    partialBat.batCurrentMa = 0;
    plan = readKey(kKeyTB1T, partialBat);
    assert(out.result == kSmcKeyNotFound);
    plan = readKey(kKeyB0AV, partialBat);
    assert(out.result == kSmcKeyNotFound);
    plan = readKey(kKeyVB0R, partialBat);
    assert(out.result == kSmcKeyNotFound);
    plan = readKey(kKeyPPBR, partialBat);
    assert(out.result == kSmcKeyNotFound);
    plan = readKey(kKeyB0AC, partialBat);
    assert(out.result == kSmcSuccess && static_cast<int16_t>(decodeLe16(out.bytes)) == 0);

    // 8. 168-byte struct calls accepted cleanly.
    uint8_t in168[168]{}, out168[168]{};
    SmcParam80 req{};
    req.key = kKeyPPBR;
    req.data8 = kCmdReadKey;
    memcpy(in168, &req, sizeof(req));
    plan = evaluateStructCall(in168, sizeof(in168), out168, sizeof(out168), snap);
    assert(plan.ioStatus == SmcIoStatus::Success && plan.smcResult == kSmcSuccess);
}

static void testTelemetrySnapshotFormat() {
    SensorSnapshot empty{};
    char buf[512]{};
    int n = formatTelemetrySnapshot(buf, sizeof(buf), empty, 0u);
    assert(n > 0 && static_cast<size_t>(n) <= sizeof(buf));
    assert(static_cast<size_t>(n) == strlen(buf) + 1u);
    assert(strstr(buf, "v=1 mtpl_ok=0 mtpl=-1 cpu=-32768 ") != nullptr);
    assert(strstr(buf, "nvme=-32768 ssd=-32768 ") != nullptr);
    assert(strstr(buf, "smc=31/0") != nullptr);
    // Confirm zero modeled rail power fields appear in hw.gaokun.telemetry.
    assert(strstr(buf, "psys=") == nullptr && strstr(buf, "pcpu=") == nullptr &&
           strstr(buf, "pdcin=") == nullptr && strstr(buf, "cal=") == nullptr);

    // Valid Nominal thermal pressure (0) must be unambiguous vs absent (-1).
    SensorSnapshot nomMtpl{};
    nomMtpl.thermalPressureValid = true;
    nomMtpl.thermalPressureLevel = 0u;
    n = formatTelemetrySnapshot(buf, sizeof(buf), nomMtpl, 0u);
    assert(n > 0 && strstr(buf, "v=1 mtpl_ok=1 mtpl=0 ") != nullptr);

    // Disabled SMC (gaokun-smc=0) reports smc=0/0 honestly.
    n = formatTelemetrySnapshot(buf, sizeof(buf), empty, 0u, 0u);
    assert(n > 0 && strstr(buf, "smc=0/0") != nullptr);

    // Capacity overflow returns 0 cleanly without buffer overrun.
    assert(formatTelemetrySnapshot(nullptr, sizeof(buf), empty, 0u) == 0);
    assert(formatTelemetrySnapshot(buf, 0u, empty, 0u) == 0);
    assert(formatTelemetrySnapshot(buf, 16u, empty, 0u) == 0);
    assert(formatTelemetrySnapshot(buf, static_cast<size_t>(n - 1), empty, 0u) == 0);

    // Worst-case full-width values must still fit comfortably inside 512 bytes.
    SensorSnapshot maxSnap{};
    maxSnap.cpuMask = 0x3FFu;
    maxSnap.extMask = 0xFFu;
    for (int i = 0; i < 10; ++i) maxSnap.cpuDeciC[i] = -2147483647;
    for (int i = 0; i < 8; ++i)  maxSnap.extDeciC[i] = -2147483647;
    maxSnap.gpuValid = true;
    maxSnap.gpuPeakDeciC = -2147483647;
    maxSnap.ntcValidMask = 0xFFFFFu;
    maxSnap.ntcMedianDeciC = -32768;
    maxSnap.ntcMaxDeciC = -32768;
    maxSnap.thermalPressureValid = true;
    maxSnap.thermalPressureLevel = 4u;
    maxSnap.lidClosed = true;
    maxSnap.batValid = true;
    maxSnap.batTempValid = true;
    maxSnap.batAcOnline = true;
    maxSnap.batCharging = true;
    maxSnap.batTempDeciC = -2147483647;
    maxSnap.batVoltageMv = 65535u;
    maxSnap.batCurrentMa = -32768;
    maxSnap.batPercent = 100u;
    maxSnap.pdValid = true;
    maxSnap.pdVoltageMv = 48000u;
    maxSnap.pdWatts = 240u;
    maxSnap.nvmeSmartValid = true;
    maxSnap.nvmeCompositeDeciC = -2147483647;
    maxSnap.nvmeTempValidMask = 1u;

    n = formatTelemetrySnapshot(buf, sizeof(buf), maxSnap, UINT32_MAX);
    assert(n > 0 && static_cast<size_t>(n) <= sizeof(buf));
    assert(strstr(buf, "ssd=-2147483647 ") != nullptr);
}

int main() {
    testFloatEncoder();
    testProtocolAndMeasuredSensors();
    testTelemetrySnapshotFormat();
    puts("PASS gaokun_apple_smc_host");
    return 0;
}
