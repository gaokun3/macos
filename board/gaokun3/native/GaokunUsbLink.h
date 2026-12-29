// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP external DWC3 ports. Share the R35 port resume sequence between
// the Apple host and the pre-root polled host. Only PP, PIC and wake enables
// survive a PORTSC write; never echo PED, a pending reset or RW1C bits.
#pragma once
#include <stdint.h>

namespace gkusb {
constexpr uint32_t portKeep = 0x0e00c200U;
constexpr uint32_t hsResumeOpmode = 1U << 10; // Linux DWC3_GUCTL1_RESUME_OPMODE_HS_HOST

// Per-controller trial mask (bit 0 = C0, bit 1 = C1). Invalid masks
// leave both ports on the firmware USB2 path. Keep the old master switch.
constexpr bool useExternalSs(bool enable,unsigned mask,unsigned index) {
    return enable && mask<=3u && index<2u && (mask&(1u<<index));
}
// Never reset the companion while USB2 is connected or changing state.
constexpr bool idleCompanion(uint32_t ps) {
    return !(ps & (0x80000000u | 0x1bu));
}
constexpr bool ssControlActive(uint32_t ps) {
    return (ps&0x800003fbu)==0x203u &&
           (((ps>>10)&15u)==4u || ((ps>>10)&15u)==5u);
}
// Match prepareRootPort() in GaokunUsbStore.h. Only PORTPMSC of
// the SuperSpeed companion has U1/U2 timeout fields here.
constexpr uint32_t ssTimeoutsOff(uint32_t v) {
    return v==UINT32_MAX ? v : v&~0xffffu;
}
constexpr bool ssEnabled(uint32_t ps) {
    return (ps&0x8000021bu)==0x203u && (((ps>>10)&15u)==4u || ((ps>>10)&15u)==5u);
}

// xHCI USB3 resume goes straight to U0. Request it only for actual
// endpoint traffic, never from the idle poller or during a reset.
template<class Write>
inline bool resumeSuperSpeedIfU3(uint32_t ps, Write write) {
    const unsigned speed = (ps >> 10) & 15U;
    if ((speed != 4 && speed != 5) || (ps & 0x800003fbU) != 0x263U) return false;
    write((ps & portKeep) | (1U << 16));
    return true;
}

template<class Write, class Delay>
inline bool resumeUsb2IfU3(uint32_t ps, Write write, Delay waitMs) {
    const uint32_t speed = (ps >> 10) & 15U;
    if (!speed || speed > 3 || (ps & 0x1e3U) != 0x63U) return false;
    const uint32_t select = (ps & portKeep) | (1U << 16);
    write(select | (15U << 5)); // Resume
    waitMs(20U);
    write(select);              // U0
    waitMs(2U);
    return true;
}
} // namespace gkusb
