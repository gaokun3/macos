// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for GaokunEcSmartCharge.h (strict 0xE3/0xE4-only RMW,
// zero 0xE5/0xE6 touches, pre-read & delay validation, verified rollback, and bounds).
#include "GaokunEcSmartCharge.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gaokun_ec;

static void testBootArgAndBounds() {
    bool en = true;
    uint8_t tgt = 99U;

    parseSmartChargeBootArg(0U, en, tgt);
    assert(!en && tgt == 0U);

    parseSmartChargeBootArg(1U, en, tgt);
    assert(en && tgt == 0U);

    parseSmartChargeBootArg(80U, en, tgt);
    assert(en && tgt == 80U);

    parseSmartChargeBootArg(50U, en, tgt);
    assert(en && tgt == 50U);

    parseSmartChargeBootArg(100U, en, tgt);
    assert(en && tgt == 100U);

    // Out-of-bounds boot args (e.g., typo 20 or 150) fail closed!
    for (uint32_t bad : {2U, 10U, 49U, 101U, 255U, 9999U}) {
        parseSmartChargeBootArg(bad, en, tgt);
        assert(!en && tgt == 0U);
    }

    SmartChargeConfig cfg{};
    for (uint8_t bad : {uint8_t(0), uint8_t(1), uint8_t(49), uint8_t(101), uint8_t(255)}) {
        assert(!planChargeLimit(bad, cfg));
    }
    for (uint8_t lim = 50U; lim <= 100U; ++lim) {
        assert(planChargeLimit(lim, cfg));
        assert(isValidSmartChargeWriteRange(cfg.startPct, cfg.endPct));
        assert(cfg.startPct < cfg.endPct);
        assert(cfg.mode == kSmartChargeModeNoDelay && cfg.delayHours == kSmartChargeDefaultDelay);
        if (lim == 100U) {
            assert(!cfg.limitActive && cfg.startPct == 95U && cfg.endPct == 100U);
        } else {
            assert(cfg.limitActive && cfg.endPct == lim && cfg.startPct == uint8_t(lim - 5U));
        }
    }

    assert(!isValidSmartChargeWriteRange(80U, 80U));
    assert(!isValidSmartChargeWriteRange(85U, 80U));
    assert(!isValidSmartChargeWriteRange(40U, 50U));
    assert(isValidSmartChargeWriteRange(75U, 80U));
    assert(isValidSmartChargeHwRange(10U, 80U));
    assert(!isValidSmartChargeHwRange(0U, 80U));
    assert(!isValidSmartChargeHwRange(80U, 80U));

    // matchesDesiredReadback must check delayHours verbatim (0x48 -> 0x49 rejected).
    SmartChargeConfig a{}, b{};
    assert(planChargeLimit(80U, a, 0x48U));
    assert(planChargeLimit(80U, b, 0x48U));
    assert(matchesDesiredReadback(a, b));
    b.delayHours = 0x49U;
    assert(!matchesDesiredReadback(a, b));
}

static void testApplyReadbackAndRollback() {
    struct MockEc {
        // Real Huawei EC fw=0x303 factory default: {0x01, 0x48 (72h), 0x5f (95%), 0x64 (100%)}.
        uint8_t data[4] = {0x01U, 0x48U, 0x5FU, 0x64U};
        std::vector<uint8_t> ops;
        bool corruptEndOnRead2   = false;
        bool corruptDelayOnRead2 = false;
        bool failRead1           = false;
        bool failRead2           = false;
        bool failRead3           = false;
        bool failWrite1          = false;
        bool failWrite2          = false;
        unsigned reads           = 0U;
        unsigned writes          = 0U;

        void resetCounters() {
            ops.clear();
            reads = 0U;
            writes = 0U;
            corruptEndOnRead2 = corruptDelayOnRead2 = false;
            failRead1 = failRead2 = failRead3 = false;
            failWrite1 = failWrite2 = false;
        }
    } ec;

    auto readData = [&](uint8_t out[4]) -> int {
        ec.ops.push_back(kEcSmartChargeDataRead);
        ++ec.reads;
        if (ec.failRead1 && ec.reads == 1U) return -5;
        if (ec.failRead2 && ec.reads == 2U) return -5;
        if (ec.failRead3 && ec.reads == 3U) return -5;
        memcpy(out, ec.data, 4U);
        if (ec.corruptEndOnRead2 && ec.reads == 2U) out[3] = 99U;
        if (ec.corruptDelayOnRead2 && ec.reads == 2U) out[1] = 0x49U;
        return 0;
    };
    auto writeData = [&](const uint8_t in[4]) -> int {
        ec.ops.push_back(kEcSmartChargeDataWrite);
        ++ec.writes;
        if (ec.failWrite1 && ec.writes == 1U) return -5;
        if (ec.failWrite2 && ec.writes == 2U) return -5;
        memcpy(ec.data, in, 4U);
        return 0;
    };

    // 1. Read-only boot probe of factory state -> valid, limitActive == false.
    SmartChargeConfig probed{};
    SmartChargeReadback rb{};
    assert(probeCurrentSmartCharge(readData, probed, &rb) == SmartChargeResult::Ok);
    assert(!probed.limitActive && probed.mode == 1U && probed.delayHours == 0x48U);
    assert(probed.startPct == 95U && probed.endPct == 100U && rb.valid);

    // 2. Enable 80% limit: strictly 0xE4 -> 0xE3 (preserving delay=0x48) -> 0xE4 verify.
    ec.resetCounters();
    SmartChargeApplyOutcome out{};
    auto rc = applyChargeLimitSafe(80U, readData, writeData, out);
    assert(rc == SmartChargeResult::Ok && out.wroteEc && !out.rollbackAttempted && out.lastReadback.valid);
    assert(out.verified.limitActive && out.verified.startPct == 75U &&
           out.verified.endPct == 80U && out.verified.delayHours == 0x48U);
    assert(ec.data[0] == 0x01U && ec.data[1] == 0x48U && ec.data[2] == 75U && ec.data[3] == 80U);
    assert(ec.ops.size() == 3U && ec.ops[0] == 0xE4U && ec.ops[1] == 0xE3U && ec.ops[2] == 0xE4U);

    // 3. Disable back to 100%: strictly 0xE4 -> 0xE3 {0x01, 0x48, 95, 100} -> 0xE4 verify.
    ec.resetCounters();
    rc = applyChargeLimitSafe(100U, readData, writeData, out);
    assert(rc == SmartChargeResult::Ok && out.wroteEc && !out.verified.limitActive);
    assert(out.verified.startPct == 95U && out.verified.endPct == 100U && out.verified.delayHours == 0x48U);
    assert(ec.data[0] == 0x01U && ec.data[1] == 0x48U && ec.data[2] == 95U && ec.data[3] == 100U);
    assert(ec.ops.size() == 3U && ec.ops[0] == 0xE4U && ec.ops[1] == 0xE3U && ec.ops[2] == 0xE4U);

    // 4. Corrupt pre-read (ff a5 00 00) on narrowing 80% -> VerifyMismatch with ZERO 0xE3 writes!
    ec.data[0] = 0xFFU; ec.data[1] = 0xA5U; ec.data[2] = 0x00U; ec.data[3] = 0x00U;
    ec.resetCounters();
    rc = applyChargeLimitSafe(80U, readData, writeData, out);
    assert(rc == SmartChargeResult::VerifyMismatch && !out.wroteEc && ec.writes == 0U);
    assert(out.lastReadback.valid && out.lastReadback.data[0] == 0xFFU && out.lastReadback.data[1] == 0xA5U);

    // 5. Corrupt pre-read (ff a5 00 00) on 100% recovery -> uses safe default delay 0x48 (NOT 0xA5!).
    ec.resetCounters();
    rc = applyChargeLimitSafe(100U, readData, writeData, out);
    assert(rc == SmartChargeResult::Ok && !out.verified.limitActive && out.verified.delayHours == 0x48U);
    assert(ec.data[0] == 0x01U && ec.data[1] == 0x48U && ec.data[2] == 95U && ec.data[3] == 100U);

    // 6. Zero firmware delay byte on valid pre-read defaults safely to 0x48.
    ec.data[1] = 0U;
    ec.resetCounters();
    rc = applyChargeLimitSafe(80U, readData, writeData, out);
    assert(rc == SmartChargeResult::Ok && ec.data[1] == kSmartChargeDefaultDelay);

    // 7. Recovery to 100% still proceeds even if initial pre-read fails (fail-open recovery).
    ec.resetCounters();
    ec.failRead1 = true;
    rc = applyChargeLimitSafe(100U, readData, writeData, out);
    assert(rc == SmartChargeResult::Ok && !out.verified.limitActive && ec.data[2] == 95U && ec.data[3] == 100U);

    // 8. Narrowing to 80% when initial pre-read fails MUST abort without writing!
    ec.resetCounters();
    ec.failRead1 = true;
    rc = applyChargeLimitSafe(80U, readData, writeData, out);
    assert(rc == SmartChargeResult::BusError && !out.wroteEc && ec.writes == 0U);

    // 9. Delay mutation on verify readback (0x48 -> 0x49) -> VerifyMismatch + verified rollback!
    ec.resetCounters();
    ec.corruptDelayOnRead2 = true;
    rc = applyChargeLimitSafe(80U, readData, writeData, out);
    assert(rc == SmartChargeResult::VerifyMismatch);
    assert(out.wroteEc && out.rollbackAttempted && out.rollbackVerified);
    assert(!out.verified.limitActive && out.verified.delayHours == 0x48U &&
           out.verified.startPct == 95U && out.verified.endPct == 100U);
    assert(ec.writes == 2U && ec.reads == 3U &&
           ec.data[0] == 0x01U && ec.data[1] == 0x48U && ec.data[2] == 95U && ec.data[3] == 100U);

    // 10. Corrupt endPct on verify readback -> VerifyMismatch + verified rollback!
    ec.resetCounters();
    ec.corruptEndOnRead2 = true;
    rc = applyChargeLimitSafe(70U, readData, writeData, out);
    assert(rc == SmartChargeResult::VerifyMismatch);
    assert(out.wroteEc && out.rollbackAttempted && out.rollbackVerified);
    assert(ec.writes == 2U && ec.reads == 3U && ec.data[2] == 95U && ec.data[3] == 100U);

    // 11. Repro A unit case: 80% wrote -> verify read failed -> rollback write ALSO failed:
    //     rollbackAttempted == true, rollbackVerified == false (caller must retry 100%!).
    ec.resetCounters();
    ec.failRead2 = true;
    ec.failWrite2 = true;
    rc = applyChargeLimitSafe(80U, readData, writeData, out);
    assert(rc == SmartChargeResult::BusError);
    assert(out.wroteEc && out.rollbackAttempted && !out.rollbackVerified);
    assert(ec.data[2] == 75U && ec.data[3] == 80U); // EC still holds 75..80!

    // 12. Rollback write succeeds, but rollback verify read (read 3) fails -> rollbackVerified == false!
    ec.data[0] = 0x01U; ec.data[1] = 0x48U; ec.data[2] = 95U; ec.data[3] = 100U;
    ec.resetCounters();
    ec.failRead2 = true;
    ec.failRead3 = true;
    rc = applyChargeLimitSafe(75U, readData, writeData, out);
    assert(rc == SmartChargeResult::BusError);
    assert(out.wroteEc && out.rollbackAttempted && !out.rollbackVerified);

    // 13. First write failure when setting 75%: issues verified rollback write and returns BusError.
    ec.data[0] = 0x01U; ec.data[1] = 0x48U; ec.data[2] = 95U; ec.data[3] = 100U;
    ec.resetCounters();
    ec.failWrite1 = true;
    rc = applyChargeLimitSafe(75U, readData, writeData, out);
    assert(rc == SmartChargeResult::BusError);
    assert(out.wroteEc && out.rollbackAttempted && out.rollbackVerified);
    assert(ec.writes == 2U && ec.data[2] == 95U && ec.data[3] == 100U);

    // 14. Invalid args rejected before touching bus.
    ec.resetCounters();
    assert(applyChargeLimitSafe(49U, readData, writeData, out) == SmartChargeResult::InvalidArg);
    assert(applyChargeLimitSafe(101U, readData, writeData, out) == SmartChargeResult::InvalidArg);
    assert(ec.ops.empty() && !out.wroteEc);
}

static void testSchedulerAndStatusFormat() {
    SmartChargeProbeScheduler sched{};
    assert(sched.shouldProbe(0U, false));
    assert(!sched.shouldProbe(0U, true));
    sched.scheduleAfter(10U, 20U);
    assert(!sched.shouldProbe(29U, false));
    assert(sched.shouldProbe(30U, false));
    sched.recordResult(30U, false);
    assert(!sched.shouldProbe(49U, false));
    assert(sched.shouldProbe(50U, false));
    sched.recordResult(50U, false);
    assert(!sched.shouldProbe(89U, false));
    assert(sched.shouldProbe(90U, false));
    sched.recordResult(90U, false);
    sched.recordResult(170U, false);
    assert(!sched.shouldProbe(10000U, false)); // capped at 4 attempts
    sched.reset();
    assert(sched.shouldProbe(0U, false));

    SmartChargeState st{};
    st.featureEnabled = true;
    st.hwVerified = true;
    st.limitActive = true;
    st.startPct = 75U;
    st.endPct = 80U;
    st.applyCount = 1U;
    st.lastReadback.valid = true;
    st.lastReadback.data[0] = 0x01U;
    st.lastReadback.data[1] = 0x48U;
    st.lastReadback.data[2] = 0x4BU;
    st.lastReadback.data[3] = 0x50U;
    char buf[160]{};
    const size_t n = formatSmartChargeStatus(st, buf, sizeof(buf));
    assert(n > 0U && n < sizeof(buf));
    assert(strstr(buf, "en=1 ver=1 lim=1 range=75..80 rc=0 apply=1 fail=0 rb=(1:01,48,4b,50)") != nullptr);
}

int main() {
    testBootArgAndBounds();
    testApplyReadbackAndRollback();
    testSchedulerAndStatusFormat();
    puts("PASS gaokun_ec_smart_charge_host");
    return 0;
}
