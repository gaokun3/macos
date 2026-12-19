// SPDX-License-Identifier: GPL-2.0-only
// Host ASan/UBSan tests for GaokunSpiRetry.h (C1 torn-frame retry policy).
#include "../board/gaokun3/native/Himax/GaokunSpiRetry.h"
#include <cassert>
#include <cstdio>
#include <vector>

using namespace gaokun;

int main() {
    // 1. First-frame handshake recovers after 3 torn frames (-1, -2, -1 -> 0).
    {
        const std::vector<int> seq = {-1, -2, -1, 0};
        size_t idx = 0;
        unsigned sleeps = 0, sleepTotal = 0;
        SpiRetryOutcome out = kSpiBadFrame;
        int rc = sampleSpiWithRetry(
            8, 10,
            [&] { return seq[idx++]; },
            [&](unsigned ms) { ++sleeps; sleepTotal += ms; },
            out);
        assert(rc == 0 && out == kSpiOk && idx == 4 && sleeps == 3 && sleepTotal == 30);
    }

    // 2. Persistent bad header exhausts all 8 attempts and sleeps 7 times.
    {
        unsigned calls = 0, sleeps = 0;
        SpiRetryOutcome out = kSpiOk;
        int rc = sampleSpiWithRetry(
            8, 10,
            [&] { ++calls; return -1; },
            [&](unsigned) { ++sleeps; },
            out);
        assert(rc == -1 && out == kSpiBadFrame && calls == 8 && sleeps == 7);
    }

    // 3. Firmware reset (-3) stops immediately without retrying or sleeping.
    {
        unsigned calls = 0, sleeps = 0;
        SpiRetryOutcome out = kSpiOk;
        int rc = sampleSpiWithRetry(
            8, 10,
            [&] { ++calls; return -3; },
            [&](unsigned) { ++sleeps; },
            out);
        assert(rc == -3 && out == kSpiFwReset && calls == 1 && sleeps == 0);
    }

    // 4. Transport I/O error (-10) stops immediately and returns -1.
    {
        unsigned calls = 0, sleeps = 0;
        SpiRetryOutcome out = kSpiOk;
        int rc = sampleSpiWithRetry(
            8, 10,
            [&] { ++calls; return -10; },
            [&](unsigned) { ++sleeps; },
            out);
        assert(rc == -1 && out == kSpiIoError && calls == 1 && sleeps == 0);
    }

    // 5. Runtime sample (3 attempts, 0ms sleep) absorbs 2 torn frames and returns contacts.
    {
        const std::vector<int> seq = {-1, -2, 2};
        size_t idx = 0;
        unsigned sleeps = 0;
        SpiRetryOutcome out = kSpiBadFrame;
        int rc = sampleSpiWithRetry(
            3, 0,
            [&] { return seq[idx++]; },
            [&](unsigned) { ++sleeps; },
            out);
        assert(rc == 2 && out == kSpiOk && idx == 3 && sleeps == 0);
    }

    puts("PASS host SPI C1 retry: torn-frame recovery, fw-reset & io-error short-circuit");
    return 0;
}
