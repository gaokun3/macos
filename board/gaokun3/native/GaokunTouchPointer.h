// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "PianoTouch/TouchGesture.h"

// Input coordinates are normalized to the existing Gaokun I2C bridge.
// Rotate once, at the sensor, before mapping into gesture pixels.
namespace gaokun {
inline int project(unsigned value, unsigned maximum, int extent, bool invert = false) {
    if (!maximum) return 0;
    if (value > maximum) value = maximum;
    return int(uint64_t(invert ? maximum - value : value) * unsigned(extent - 1) / maximum);
}
inline void orient(unsigned rot, unsigned x, unsigned y, unsigned mx, unsigned my, int &sx, int &sy) {
    sx = rot & 1 ? project(y, my, 30480, rot == 1) : project(x, mx, 30480, rot == 2);
    sy = rot & 1 ? project(x, mx, 20320, rot == 3) : project(y, my, 20320, rot == 2);
}

class TouchPointer {
    pianotouch::Gesture gesture{};
    pianotouch::PointerDelivery delivery{};
    int w = 2560, h = 1600;

public:
    void configure(bool landscape) {
        w = landscape ? 2560 : 1600;
        h = landscape ? 1600 : 2560;
        // A short I2C tap can have only one contact report and one lift.
        gesture.cfg.minFrames = 1;
        gesture.cfg.slopPx = 32;
        gesture.cfg.doubleTapPx = 28;
    }

    template<class Send>
    void frame(unsigned n, const int *ids, const int *xs, const int *ys,
               uint64_t ms, bool cancelled, const Send &send) {
        using namespace pianotouch;
        GestureContact contacts[kMaxTracks];
        GestureOut out{};
        if (n > kMaxTracks) cancelled = true;
        for (unsigned i = 0; i < n && !cancelled; ++i) {
            // The gesture engine reserves ID 0 for "no second contact".
            if (ids[i] < 0 || ids[i] >= 255) { cancelled = true; break; }
            const auto id = uint8_t(ids[i] + 1);
            for (unsigned j = 0; j < i; ++j) if (contacts[j].id == id) cancelled = true;
            contacts[i] = {id, false,
                           project(xs[i] < 0 ? 0u : unsigned(xs[i]), 30479, w),
                           project(ys[i] < 0 ? 0u : unsigned(ys[i]), 20319, h), 1};
        }
        if (cancelled) gestureCancel(gesture, out, ms);
        else gestureUpdate(gesture, contacts, n, ms, out);
        for (unsigned i = 0; i < out.n; ++i)
            delivery.submit(out.r[i], w, h, false, send);
    }
};
}
