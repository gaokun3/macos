// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for GaokunDisplayReport.h (IOReport DCP/swap contract
// and monotonic uint32_t -> uint64_t swap counter).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "GaokunDisplayReport.h"

namespace {
using namespace gaokun::display_report;

struct TestChannel {
    uint64_t channel_id;
    uint64_t channel_type;
};

struct TestChannelList {
    uint32_t    nchannels;
    TestChannel channels[4];
};

void testConstants() {
    assert(strcmp(kGroupName, "DCP") == 0);
    assert(strcmp(kSubGroupName, "swap") == 0);
    assert(strcmp(kChannelName, "subframes(0)") == 0);
    assert(kChannelId == 0x494f4d4642553030ULL);
    assert(kChannelId == 5282525852084809776ULL);
    assert(kChannelTypePacked == 0x0000000100020001ULL);
    assert(kChannelTypePacked == 4295098369ULL);
    assert(kUnitEvents == 0x6400000000000000ULL);
    assert(kUnitEvents == 7205759403792793600ULL);

    assert(isSupportedConfigureAction(kActionDisable));
    assert(isSupportedConfigureAction(kActionEnable));
    assert(isSupportedConfigureAction(kActionGetDimensions));
    assert(!isSupportedConfigureAction(0x10u)); // kIOReportNotifyHubOnChange
    assert(!isSupportedConfigureAction(0x20u)); // kIOReportTraceOnChange
    assert(!isSupportedConfigureAction(0x99u));

    assert(isSupportedUpdateAction(kActionCopyChannelData));
    assert(!isSupportedUpdateAction(0u));
    assert(!isSupportedUpdateAction(2u)); // kIOReportTraceChannelData
}

void testContainsChannel() {
    assert(!containsChannel<TestChannelList>(nullptr, kChannelId));

    TestChannelList empty{};
    empty.nchannels = 0u;
    assert(!containsChannel(&empty, kChannelId));

    TestChannelList other{};
    other.nchannels = 2u;
    other.channels[0].channel_id = 0x1111111111111111ULL;
    other.channels[1].channel_id = 0x494f4d4642553031ULL; // subframes(1)
    assert(!containsChannel(&other, kChannelId));

    TestChannelList matched{};
    matched.nchannels = 3u;
    matched.channels[0].channel_id = 0x2222222222222222ULL;
    matched.channels[1].channel_id = kChannelId;
    matched.channels[2].channel_id = 0x3333333333333333ULL;
    assert(containsChannel(&matched, kChannelId));
}

void testSwapCounterBasicAndIdle() {
    SwapCounter c{};
    assert(!c.seeded && c.currentTotal() == 0ULL);

    // Seed from zero at boot; static idle yields 0 delta (0 FPS).
    assert(c.seed(0u) == 0LL);
    assert(c.advanceDelta(0u) == 0u);
    assert(c.advanceDelta(0u) == 0u);
    assert(c.currentTotal() == 0ULL);

    // Active 60 Hz & 120 Hz bursts.
    assert(c.advanceDelta(60u) == 60u);
    assert(c.currentTotal() == 60ULL);
    assert(c.advanceDelta(180u) == 120u);
    assert(c.currentTotal() == 180ULL);

    // Return to static idle -> exact 0 delta.
    assert(c.advanceDelta(180u) == 0u);
    assert(c.currentTotal() == 180ULL);
}

void testSwapCounterNonZeroSeedAndWraparound() {
    SwapCounter c{};
    // Booted after 42 swaps already retired before service start.
    assert(c.seed(42u) == 42LL);
    assert(c.currentTotal() == 42ULL);
    assert(c.advanceDelta(42u) == 0u);
    assert(c.advanceDelta(102u) == 60u);
    assert(c.currentTotal() == 102ULL);

    // Jump near 32-bit max and wrap past 2^32 multiple times.
    SwapCounter w{};
    assert(w.seed(0xFFFFFFF0u) == 0xFFFFFFF0LL);
    assert(w.advanceDelta(0xFFFFFFFFu) == 15u);
    assert(w.currentTotal() == 0xFFFFFFFFULL);

    // Exact wrap from 0xFFFFFFFF -> 0x00000000 -> +1.
    assert(w.advanceDelta(0x00000000u) == 1u);
    assert(w.currentTotal() == 0x100000000ULL);

    // Wrap across boundary in one step (0x00000000 -> 0xFFFFFFF0 -> 0x00000010).
    assert(w.advanceDelta(0xFFFFFFF0u) == 0xFFFFFFF0u);
    assert(w.currentTotal() == 0x1FFFFFFF0ULL);
    assert(w.advanceDelta(0x00000010u) == 32u);
    assert(w.currentTotal() == 0x200000010ULL);

    // Idle after multi-wrap stays 0 delta and never steps backward.
    assert(w.advanceDelta(0x00000010u) == 0u);
    assert(w.currentTotal() == 0x200000010ULL);
}

void testSwapCounterUnseededAndInt64Clamp() {
    SwapCounter u{};
    assert(u.advanceDelta(77u) == 77u);
    assert(u.seeded && u.currentTotal() == 77ULL);
    assert(u.advanceDelta(80u) == 3u);
    assert(u.currentTotal() == 80ULL);

    // Defensive saturation at INT64_MAX (zero signed overflow UB).
    SwapCounter sat{};
    sat.seed(100u);
    sat.total = static_cast<uint64_t>(INT64_MAX) - 10ULL;
    assert(sat.advanceDelta(150u) == 10u);
    assert(sat.currentTotal() == static_cast<uint64_t>(INT64_MAX));
    assert(sat.advanceDelta(200u) == 0u);
    assert(sat.currentTotal() == static_cast<uint64_t>(INT64_MAX));
}

} // namespace

int main() {
    testConstants();
    testContainsChannel();
    testSwapCounterBasicAndIdle();
    testSwapCounterNonZeroSeedAndWraparound();
    testSwapCounterUnseededAndInt64Clamp();
    puts("PASS gaokun_display_report_host");
    return 0;
}
