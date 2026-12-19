// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../gpu/native/GaokunGmuAcd.h"

#include <assert.h>
#include <stdio.h>

using namespace gaokun::acd;

static void testOppTableInvariants() {
    assert(kSc8280xpOppCount == 8U);
    uint32_t prevFreq = 0U;
    uint32_t prevBw = 0U;
    for (size_t i = 0; i < kSc8280xpOppCount; ++i) {
        const OppEntry &e = kSc8280xpOpps[i];
        assert(e.level == i + 1U);
        assert(e.freqKHz > prevFreq);
        assert(e.peakBwKBps >= prevBw);
        assert(e.acdLevel == kAcdLowSvsOrSvs ||
               e.acdLevel == kAcdSvsL1ToNom ||
               e.acdLevel == kAcdNomL1Up);
        assert(findOppByLevel(e.level) == &e);
        assert(findOppByFreqKHz(e.freqKHz) == &e);
        prevFreq = e.freqKHz;
        prevBw = e.peakBwKBps;
    }
    assert(findOppByLevel(0U) == nullptr);
    assert(findOppByLevel(9U) == nullptr);
    assert(findOppByFreqKHz(300000U) == nullptr);
}

static void testSafetyGatesAndPayload() {
    HfiFeatureCtrlMsg feat{};
    HfiAcdTableMsg tbl{};

    // Gate 1: default off boot-arg blocks payload generation.
    assert(buildHfiAcdPayload({false, true, 8U}, 1U, 2U, &feat, &tbl) == BuildDisabledByFlag);

    // Gate 2: AOSS QMP not ready blocks payload generation even if boot-arg is set.
    assert(buildHfiAcdPayload({true, false, 8U}, 1U, 2U, &feat, &tbl) == BuildBlockedNoAossQmp);

    // Gate 3: invalid level bounds and null pointers rejected.
    assert(buildHfiAcdPayload({true, true, 0U}, 1U, 2U, &feat, &tbl) == BuildInvalidLevelRange);
    assert(buildHfiAcdPayload({true, true, 9U}, 1U, 2U, &feat, &tbl) == BuildInvalidLevelRange);
    assert(buildHfiAcdPayload({true, true, 6U}, 1U, 2U, nullptr, &tbl) == BuildNullOutput);
    assert(buildHfiAcdPayload({true, true, 6U}, 1U, 2U, &feat, nullptr) == BuildNullOutput);

    // Trial cap (levels 1..6 matching GaokunDcvs.h trial max level 6).
    assert(buildHfiAcdPayload({true, true, 6U}, 0x11U, 0x12U, &feat, &tbl) == BuildOk);
    assert(feat.header == makeHfiHeader(kHfiH2fFeatureCtrl, 16U, 0x11U));
    assert(feat.feature == kHfiFeatureAcd);
    assert(feat.enable == 1U);
    assert(feat.data == 0U);

    assert(tbl.header == makeHfiHeader(kHfiH2fMsgAcd, 148U, 0x12U));
    assert(tbl.version == 1U);
    assert(tbl.stride == 1U);
    assert(tbl.num_levels == 6U);
    // Bit 0 (off) must remain 0; bits 1..6 set -> 0b0111_1110 = 0x7E.
    assert((tbl.enable_by_level & 1U) == 0U);
    assert(tbl.enable_by_level == 0x7EU);
    assert(tbl.data[0] == kAcdLowSvsOrSvs);  // 270 MHz
    assert(tbl.data[1] == kAcdLowSvsOrSvs);  // 410 MHz
    assert(tbl.data[2] == kAcdSvsL1ToNom);   // 500 MHz
    assert(tbl.data[3] == kAcdSvsL1ToNom);   // 547 MHz
    assert(tbl.data[4] == kAcdSvsL1ToNom);   // 606 MHz
    assert(tbl.data[5] == kAcdNomL1Up);      // 640 MHz
    assert(tbl.data[6] == 0U);
    assert(tbl.data[7] == 0U);

    // Full 8-level table -> bits 1..8 = 0x1FE.
    assert(buildHfiAcdPayload({true, true, 8U}, 3U, 4U, &feat, &tbl) == BuildOk);
    assert(tbl.enable_by_level == 0x1FEU);
    assert(tbl.num_levels == 8U);
    assert(tbl.data[7] == kAcdNomL1Up);      // 690 MHz
}

static void testReadOnlyTelemetryAndBandwidthAudit() {
    // Hardware observations from MateBook E Go (commit 2cf28ed3c):
    // 410 MHz (L2) -> 0x882f5ffd, 547 MHz (L4) -> 0x882e5ffd, 690 MHz (L8) -> 0x882c5ffd.
    assert(verifyObservedAcd(2U, 0x882f5ffdU) == ObserveMatch);
    assert(verifyObservedAcd(4U, 0x882e5ffdU) == ObserveMatch);
    assert(verifyObservedAcd(8U, 0x882c5ffdU) == ObserveMatch);
    assert(verifyObservedAcd(4U, 0U) == ObserveInactiveZero);
    assert(verifyObservedAcd(8U, 0x882f5ffdU) == ObserveMismatch);
    assert(verifyObservedAcd(0U, 0x882f5ffdU) == ObserveInvalidLevel);

    // Bandwidth audit: catch pre-17fe66e5f 1/4th DDR width bug vs full vote.
    assert(auditPeakBandwidthVote(1U, 451000U) == BwLegacyQuarterBug);
    assert(auditPeakBandwidthVote(1U, 1804000U) == BwOk);
    assert(auditPeakBandwidthVote(4U, 1555000U) == BwLegacyQuarterBug);
    assert(auditPeakBandwidthVote(4U, 6220000U) == BwOk);
    assert(auditPeakBandwidthVote(8U, 2736000U) == BwLegacyQuarterBug);
    assert(auditPeakBandwidthVote(8U, 10944000U) == BwOk);
    assert(auditPeakBandwidthVote(8U, 5000000U) == BwUnderProvisioned);
    assert(auditPeakBandwidthVote(0U, 1804000U) == BwInvalidLevel);
}

int main() {
    testOppTableInvariants();
    testSafetyGatesAndPayload();
    testReadOnlyTelemetryAndBandwidthAudit();
    printf("PASS GaokunGmuAcd Track A1.3: 8 OPPs, HFI ACD ABI/gates, 0x03d99004 telemetry & 4x BW audit\n");
    return 0;
}
