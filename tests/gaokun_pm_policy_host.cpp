// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for GaokunPmPolicy.h (thermalmonitord 'zETM' 120-byte
// SMCSensorEx_Jumbo parser, ProMode override, and EPSS Gear 3 clamp preserving lower caps).
#include "GaokunPmPolicy.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace gaokun::pm;

static void putLe32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v & 0xFFu);
    p[1] = uint8_t((v >> 8) & 0xFFu);
    p[2] = uint8_t((v >> 16) & 0xFFu);
    p[3] = uint8_t((v >> 24) & 0xFFu);
}

static void buildZetm(uint8_t buf[kZetmPayloadBytes], uint8_t num, uint8_t ver, uint8_t seq,
                      uint32_t lpmBits, uint32_t proBits) {
    memset(buf, 0, kZetmPayloadBytes);
    buf[0] = num;
    buf[1] = ver;
    buf[2] = seq;
    buf[3] = 0u;
    putLe32(buf + kZetmHeaderBytes + kZetmIdxLowPower * 4u, lpmBits);
    putLe32(buf + kZetmHeaderBytes + kZetmIdxProMode * 4u, proBits);
}

int main() {
    // 1. Effective low-power truth table (powerSaveActive vs proModeActive override).
    assert(!effectiveLowPower(0u));
    assert(effectiveLowPower(kBitLowPower));
    assert(!effectiveLowPower(kBitProMode));
    assert(!effectiveLowPower(kBitLowPower | kBitProMode));

    // 2. Gear clamping across all 6 EPSS gears (0..5): preserves lower thermal/standby caps.
    for (unsigned g = 0u; g <= 5u; ++g) {
        assert(clampGearForLowPower(g, false) == g);
    }
    assert(clampGearForLowPower(0u, true) == 0u);
    assert(clampGearForLowPower(1u, true) == 1u);
    assert(clampGearForLowPower(2u, true) == 2u);
    assert(clampGearForLowPower(3u, true) == 3u);
    assert(clampGearForLowPower(4u, true) == 3u);
    assert(clampGearForLowPower(5u, true) == 3u);

    // 3. IEEE-754 bool decoder: accepts +0.0f, -0.0f, +1.0f; rejects NaN/Inf/other values.
    bool b = true;
    assert(decodeZetmBoolFloat32(kFloat32PosZero, b) && !b);
    b = true;
    assert(decodeZetmBoolFloat32(kFloat32NegZero, b) && !b);
    b = false;
    assert(decodeZetmBoolFloat32(kFloat32PosOne, b) && b);
    assert(!decodeZetmBoolFloat32(0x40000000u, b)); // 2.0f
    assert(!decodeZetmBoolFloat32(0xBF800000u, b)); // -1.0f
    assert(!decodeZetmBoolFloat32(0x7FC00000u, b)); // qNaN
    assert(!decodeZetmBoolFloat32(0x7F800000u, b)); // +Inf
    assert(!decodeZetmBoolFloat32(0x00000001u, b)); // denormal

    // 4. 'zETM' parser validation: valid & malformed packets.
    uint8_t pkt[kZetmPayloadBytes]{};
    ZetmSample s{};
    assert(!parseSmcZetmPayload(nullptr, kZetmPayloadBytes, s));
    buildZetm(pkt, 29u, 1u, 1u, kFloat32PosOne, kFloat32PosZero);
    assert(!parseSmcZetmPayload(pkt, 119u, s));
    assert(!parseSmcZetmPayload(pkt, 121u, s));
    assert(!parseSmcZetmPayload(pkt, 80u, s));

    // Wrong version or out-of-range numSensors rejected.
    buildZetm(pkt, 29u, 2u, 1u, kFloat32PosOne, kFloat32PosZero);
    assert(!parseSmcZetmPayload(pkt, sizeof(pkt), s));
    buildZetm(pkt, 27u, 1u, 1u, kFloat32PosOne, kFloat32PosZero);
    assert(!parseSmcZetmPayload(pkt, sizeof(pkt), s));
    buildZetm(pkt, 30u, 1u, 1u, kFloat32PosOne, kFloat32PosZero);
    assert(!parseSmcZetmPayload(pkt, sizeof(pkt), s));

    // Corrupt float in slot 18 or slot 27 rejected; arbitrary float in unrelated slots allowed.
    buildZetm(pkt, 29u, 1u, 1u, 0x7FC00000u, kFloat32PosZero);
    assert(!parseSmcZetmPayload(pkt, sizeof(pkt), s));
    buildZetm(pkt, 29u, 1u, 1u, kFloat32PosOne, 0x42280000u); // 42.0f in slot 27
    assert(!parseSmcZetmPayload(pkt, sizeof(pkt), s));

    // Valid packet with temperature float (42.5 C = 0x422A0000) in unrelated slot 0 and 28 sensors.
    buildZetm(pkt, 28u, 1u, 7u, kFloat32PosOne, kFloat32PosZero);
    putLe32(pkt + kZetmHeaderBytes + 0u * 4u, 0x422A0000u);
    assert(parseSmcZetmPayload(pkt, sizeof(pkt), s));
    assert(s.numSensors == 28u && s.version == 1u && s.seq == 7u && s.lowPower && !s.proMode);

    // 5. PolicyState transitions, idempotency, and ProMode override/restore.
    PolicyState st{};
    assert(!st.lowPower && st.mask == 0u && st.writes == 0u && st.transitions == 0u);

    // Enable LPM: false -> true.
    assert(st.applyZetm(s));
    assert(st.lowPower && st.mask == kBitLowPower && st.writes == 1u && st.transitions == 1u && st.lastSeq == 7u);

    // Duplicate LPM=1 (e.g. another zETM sensor changed): idempotent (increments writes, no transition).
    s.seq = 8u;
    assert(!st.applyZetm(s));
    assert(st.lowPower && st.writes == 2u && st.transitions == 1u && st.lastSeq == 8u);

    // ProMode=1 overrides LPM=1 -> lowPower becomes false.
    buildZetm(pkt, 29u, 1u, 9u, kFloat32PosOne, kFloat32PosOne);
    assert(parseSmcZetmPayload(pkt, sizeof(pkt), s));
    assert(st.applyZetm(s));
    assert(!st.lowPower && st.mask == (kBitLowPower | kBitProMode) && st.transitions == 2u);

    // Clearing ProMode while LPM=1 restores lowPower=true.
    buildZetm(pkt, 29u, 1u, 10u, kFloat32PosOne, kFloat32NegZero);
    assert(parseSmcZetmPayload(pkt, sizeof(pkt), s));
    assert(st.applyZetm(s));
    assert(st.lowPower && st.mask == kBitLowPower && st.transitions == 3u);

    // Clearing LPM disables Low Power Mode.
    buildZetm(pkt, 29u, 1u, 11u, kFloat32PosZero, kFloat32PosZero);
    assert(parseSmcZetmPayload(pkt, sizeof(pkt), s));
    assert(st.applyZetm(s));
    assert(!st.lowPower && st.mask == 0u && st.transitions == 4u && st.writes == 5u && st.lastSeq == 11u);

    puts("PASS gaokun_pm_policy_host");
    return 0;
}
