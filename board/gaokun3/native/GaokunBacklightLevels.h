// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gaokun_bl {
// gaokun3-linux fc0dc32e1, panel-himax-hx83121a.c. Linear 12-bit DCS
// brightness. Linux uses a *separate* regulator operation for blanking.
// This driver does not own the supply, so the slider never requests off.
// DBV 1 was effectively black on the tablet (#29055). Keep the slider
// and sysctl minimum at 2% of the command range, not 2% measured light.
constexpr uint32_t ceiling = 4095;
constexpr uint32_t floor = (ceiling * 2 + 50) / 100;
constexpr uint32_t clamp(int32_t n) {
    return n <= int32_t(floor) ? floor : uint32_t(n) > ceiling ? ceiling : uint32_t(n);
}
constexpr uint32_t percentToLevel(uint32_t p) {
    return p >= 100 ? ceiling : floor + (p * (ceiling - floor) + 50) / 100;
}
constexpr int levelToPercent(uint32_t level) {
    return level < floor || level > ceiling ? -1 :
        int(((level - floor) * 100 + (ceiling - floor) / 2) / (ceiling - floor));
}
// Use the published endpoints, not the exponential curve of sheng's KTZ8866.
constexpr uint32_t nitsToLevel(int32_t fixed, uint32_t low, uint32_t high) {
    const uint32_t lo = low << 16, hi = high << 16;
    if (fixed <= 0 || uint32_t(fixed) <= lo) return floor;
    if (uint32_t(fixed) >= hi) return ceiling;
    return floor + uint32_t((uint64_t(uint32_t(fixed) - lo) * (ceiling - floor)
                            + (hi - lo) / 2) / (hi - lo));
}
constexpr uint32_t milliNits(uint32_t level, uint32_t low, uint32_t high) {
    if (level <= floor) return low * 1000;
    if (level >= ceiling) return high * 1000;
    return low * 1000 + uint32_t((uint64_t(level - floor) * (high - low) * 1000
                                + (ceiling - floor) / 2) / (ceiling - floor));
}
// R35 FIFO word: DCS 0x51, high byte, low byte, pad. CPU is little endian.
constexpr uint32_t payload(uint32_t level) {
    return 0xff000051U | (level & 0xf00U) | ((level & 0xffU) << 16);
}
// msm/registers/display/dsi.xml: CTRL.ENABLE | VID_MODE_EN; STATUS0
// bits 0..2 belong to command engines, bit 3 is the live video pipeline.
constexpr bool available(uint32_t ctrl, uint32_t status, uint32_t tpg, uint32_t ack) {
    return ctrl != UINT32_MAX && (ctrl & 3u) == 3u && !(status & 0x80000007u) && !tpg && !ack;
}
} // namespace gaokun_bl
