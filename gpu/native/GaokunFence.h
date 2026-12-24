// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// One resident CP ring, one serial submitter. Zero closes the read window.
// Each publish gets a different ticket, including two failed submissions
// with the same last-issued fence. Never recycle a ticket on wrap.
struct GaokunFenceWindow {
    uint64_t token;
    uint32_t generation; // submit lock only

    void begin(uint32_t issued) {
        if (!issued || generation == UINT32_MAX) return;
        const uint64_t value = (uint64_t(++generation) << 32) | issued;
        __atomic_store_n(&token, value, __ATOMIC_RELEASE);
    }
    void end() {
        // Close before any change to the ring, including a new WPTR.
        __atomic_exchange_n(&token, uint64_t(0), __ATOMIC_ACQ_REL);
    }
    uint64_t load() const { return __atomic_load_n(&token, __ATOMIC_ACQUIRE); }

    enum Result { Outside, Changed, Pending, Complete };
    template<class Read>
    Result observe(uint32_t target, uint32_t &retired, Read read) const {
        const uint64_t before = load();
        // No first capture, advancing target, modular comparison or guessing.
        if (!target || uint32_t(before) != target) return Outside;
        uint32_t observed = 0;
        if (!read(&observed) || !observed || observed > target) return Changed;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (load() != before) return Changed;
        retired = observed;
        return observed == target ? Complete : Pending;
    }
};
static_assert(__atomic_always_lock_free(sizeof(uint64_t), nullptr), "A690 fence ticket");
