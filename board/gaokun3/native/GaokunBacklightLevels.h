// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gaokun_bl {
// gaokun3-linux fc0dc32e1, panel-himax-hx83121a.c. Linear 12-bit DCS
// brightness. Explicit 0 requests turn the backlight off via DBV=0 and
// MIPI DCS WRCTRLD (0x53=0x00) for display sleep / clamshell standby.
// DBV 1 was effectively black on the tablet (#29055). Keep positive
// visible requests and sysctl percent 0..100 at >= 2% of command range.
constexpr uint32_t ceiling = 4095;
constexpr uint32_t floor = (ceiling * 2 + 50) / 100;
constexpr uint32_t clamp(int32_t n) {
    return n <= 0 ? 0u : n <= int32_t(floor) ? floor : uint32_t(n) > ceiling ? ceiling : uint32_t(n);
}
constexpr uint32_t percentToLevel(uint32_t p) {
    return p >= 100 ? ceiling : floor + (p * (ceiling - floor) + 50) / 100;
}
constexpr int levelToPercent(uint32_t level) {
    return level < floor || level > ceiling ? -1 :
        int(((level - floor) * 100 + (ceiling - floor) / 2) / (ceiling - floor));
}
// Use the published endpoints, not the exponential curve of sheng's KTZ8866.
// Zero or negative nits requests display blank (0); any positive value clamps >= floor.
constexpr uint32_t nitsToLevel(int32_t fixed, uint32_t low, uint32_t high) {
    if (fixed <= 0) return 0u;
    const uint32_t lo = low << 16, hi = high << 16;
    if (uint32_t(fixed) <= lo) return floor;
    if (uint32_t(fixed) >= hi) return ceiling;
    return floor + uint32_t((uint64_t(uint32_t(fixed) - lo) * (ceiling - floor)
                            + (hi - lo) / 2) / (hi - lo));
}
constexpr uint32_t milliNits(uint32_t level, uint32_t low, uint32_t high) {
    if (level == 0u) return 0u;
    if (level <= floor) return low * 1000;
    if (level >= ceiling) return high * 1000;
    return low * 1000 + uint32_t((uint64_t(level - floor) * (high - low) * 1000
                                + (ceiling - floor) / 2) / (ceiling - floor));
}
// Linearly interpolate fades while skipping the forbidden 1..(floor-1) DBV zone,
// landing on 0 only at completion when fading to off.
constexpr uint32_t fadeStepLevel(uint32_t from, uint32_t to, uint64_t elapsed, uint64_t period) {
    if (period == 0u || elapsed >= period) return to;
    const int64_t delta = int64_t(to) - int64_t(from);
    const int64_t raw = int64_t(from) + (delta * int64_t(elapsed)) / int64_t(period);
    if (raw <= 0) return to == 0u ? floor : floor;
    const uint32_t v = uint32_t(raw);
    if (v < floor) return floor;
    return v > ceiling ? ceiling : v;
}
// R35 FIFO word: DCS 0x51, high byte, low byte, pad. CPU is little endian.
constexpr uint32_t payload(uint32_t level) {
    return 0xff000051U | (level & 0xf00U) | ((level & 0xffU) << 16);
}
// msm/registers/display/dsi.xml: CTRL.ENABLE | VID_MODE_EN; STATUS0
// bits 0..2 belong to command engines, bit 3 is the live video pipeline.
enum class Precheck : uint8_t {
    Ready = 0,
    TransientBusy = 1,
    HardFault = 2,
};
constexpr Precheck precheck(uint32_t ctrl, uint32_t status, uint32_t tpg, uint32_t ack) {
    if (ctrl == UINT32_MAX || (ctrl & 3u) != 3u || tpg || ack) return Precheck::HardFault;
    if (status & 0x80000007u) return Precheck::TransientBusy;
    return Precheck::Ready;
}
constexpr bool available(uint32_t ctrl, uint32_t status, uint32_t tpg, uint32_t ack) {
    return precheck(ctrl, status, tpg, ack) == Precheck::Ready;
}
} // namespace gaokun_bl
