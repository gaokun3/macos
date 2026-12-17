// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Counts only. No contact positions, raw HID reports or key data in boot logs.
struct GaokunTouchStats {
    uint32_t polls, low, packets, ioErrors, badLength, otherId, contacts;
    uint32_t direct, taps, drags, cancel, two, heldMs;
    uint32_t ready, matched, reports, down, up, hidErrors, lastError;
#if GK3_NATIVE_TOUCH
    uint32_t bound,peak,palms,bus,checksum,rawOk,rawUs,fwReset;
#endif
    static void bump(uint32_t &n) { __atomic_fetch_add(&n, 1U, __ATOMIC_RELAXED); }
    static uint32_t get(const uint32_t &n) { return __atomic_load_n(&n, __ATOMIC_RELAXED); }
    static void set(uint32_t &n, uint32_t value) { __atomic_store_n(&n, value, __ATOMIC_RELAXED); }
};
extern GaokunTouchStats gTouch;
