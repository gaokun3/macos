// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace gaokun {

enum SpiRetryOutcome {
    kSpiOk = 0,
    kSpiIoError = 1,
    kSpiFwReset = 2,
    kSpiBadFrame = 3,
};

// Bounded retry loop for polled Himax SPI frame reads.
// readOnce() returns: >=0 contact count, -10 transport I/O error, -3 fw reset,
// -1/-2 torn or corrupt frame header/checksum.
template <typename ReadOnce, typename SleepMs>
inline int sampleSpiWithRetry(unsigned maxAttempts, unsigned sleepMs,
                              ReadOnce readOnce, SleepMs sleepFn,
                              SpiRetryOutcome &outcome) {
    if (!maxAttempts) {
        outcome = kSpiBadFrame;
        return -1;
    }
    int rc = -1;
    for (unsigned attempt = 0; attempt < maxAttempts; ++attempt) {
        rc = readOnce();
        if (rc >= 0) {
            outcome = kSpiOk;
            return rc;
        }
        if (rc == -10) {
            outcome = kSpiIoError;
            return -1;
        }
        if (rc == -3) {
            outcome = kSpiFwReset;
            return rc;
        }
        if (sleepMs && attempt + 1 < maxAttempts) sleepFn(sleepMs);
    }
    outcome = kSpiBadFrame;
    return rc;
}

} // namespace gaokun
