// SPDX-License-Identifier: LGPL-2.1-or-later
#pragma once
#include "../native/GaokunFpAbi.h"

namespace gkfp {
// One synchronous press for the standalone diagnostic. Never hand a frame
// to the decoder until the matching lift has been observed. The caller
// wipes raw and closes the connection on any failure, including failed Cancel.
template<class Device>
bool capturePress(Device &io, Frame &raw) {
    auto abortPress = [&]() {
        io.call(Cancel);
        return false;
    };
    if (io.cancelled() || !io.call(ArmDown)) return false;
    for (uint64_t expected = 1; expected <= 2; ++expected) {
        io.prompt(expected == 2);
        const uint64_t start = io.nowMs();
        for (;;) {
            if (io.cancelled() || io.nowMs() - start >= 30000) return abortPress();
            uint64_t event = 0;
            if (!io.call(Poll, nullptr, &event)) return false;
            if (event == expected) break;
            if (event || io.cancelled()) return abortPress();
            io.idle();
        }
        if (expected == 1) {
            if (io.cancelled()) return abortPress();
            if (!io.call(Capture, &raw)) return false;
            if (io.cancelled()) return abortPress();
            if (!io.call(ArmUp)) return false;
        }
    }
    return !io.cancelled();
}
} // namespace gkfp
