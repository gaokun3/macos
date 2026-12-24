// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-gts8wifi 61fc580 Gts8UsbHost.cpp and UniXNU-pipa-macos27
// b78ad4a NativeBattery.cpp, using actual Gaokun EC charge and signed mA.
#pragma once
#include <stdint.h>

namespace gaokun_ec {
constexpr unsigned unknown = 0xffffU;
struct Estimate {
    unsigned remaining = unknown, empty = unknown, full = unknown, instantEmpty = unknown;
};

// huawei-gaokun-battery.c (fc0dc32e1), register 0x9c in 0.1 K.
constexpr bool validTemp(uint16_t k) { return k >= 2331 && k <= 3931; }
constexpr int deciC(uint16_t k) { return int(k) - 2731; }

class History {
    // The Gaokun EC has no average current in the existing read, unlike
    // MAX77705. Keep the last 12 same-direction samples (~one minute).
    static constexpr unsigned window = 12;
    uint16_t samples[window] = {};
    unsigned sum = 0, used = 0, cursor = 0;
    bool input = false;
    static unsigned minutes(unsigned mah, unsigned ma) {
        const auto value = mah * 60U / ma;
        return value > 5999 ? unknown : value;
    }

public:
    void reset() { used = cursor = sum = 0; }

    template<class Sample>
    Estimate update(const Sample &s) {
        Estimate e;
        if (!s.present || !s.fullMah || s.fullMah == 0xffff || s.capMah > s.fullMah ||
            !s.voltageMv || s.voltageMv == 0xffff || s.percent > 100 ||
            s.currentMa == INT16_MIN || s.currentMa == INT16_MAX) {
            reset();
            return e;
        }
        if (s.acOnline && s.full && !s.discharging) {
            reset();
            e.remaining = 0;
            return e;
        }
        const bool charging = s.acOnline && s.charging && !s.discharging &&
                              s.capMah < s.fullMah && s.currentMa >= 50;
        const bool draining = !s.acOnline && !s.charging && s.currentMa <= -50;
        if (!charging && !draining) {
            reset();
            return e;
        }
        if (input != charging) reset();
        input = charging;
        const unsigned ma = charging ? s.currentMa : -int(s.currentMa);
        if (used == window) sum -= samples[cursor];
        else ++used;
        samples[cursor] = uint16_t(ma);
        cursor = (cursor + 1) % window;
        sum += ma;
        const unsigned avg = sum / used;
        if (charging) {
            e.remaining = e.full = minutes(s.fullMah - s.capMah, avg);
        } else {
            e.remaining = e.empty = minutes(s.capMah, avg);
            e.instantEmpty = minutes(s.capMah, ma);
        }
        return e;
    }
};
} // namespace gaokun_ec
