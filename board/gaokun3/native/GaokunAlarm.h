// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace GaokunAlarm {
// pmk8350-rtc on PMK8280, SID 0, PID 0x62, rising edge 1.
// Linux pmic_arb hwirq 0x62218b encodes APID 395 on this board.
constexpr unsigned Ppid=0x62, Apid=395, Bit=2;
struct Route {
    unsigned matches=0, local=0, flagged=0, apid=512;
    void observe(unsigned i, uint32_t entry, uint32_t owner) {
        if (((entry >> 8) & 0xfffu)!=Ppid) return;
        ++matches;
        if (!(owner & 7u)) ++local;
        if (entry & (1u<<24)) ++flagged;
        apid=i;
    }
    bool valid() const {
        return matches==1 && flagged==1 && local==1 && apid==Apid;
    }
};
struct State {
    uint32_t gate=0, pending=0, target=0;
    uint8_t ctrl=0, status=0, rt=0, type=0, high=0, low=0, enable=0, latch=0;
    bool idle() const {
        return !gate && !pending && !ctrl && !status && !enable && !latch && !rt && !target;
    }
};
template<class Bus> bool snapshot(Bus &b, State &s) {
    return b.channel(s.gate,s.pending) && b.byte(0x46,s.ctrl) && b.byte(0x48,s.status) &&
        b.byte(0x10,s.rt) && b.byte(0x11,s.type) && b.byte(0x12,s.high) && b.byte(0x13,s.low) &&
        b.byte(0x15,s.enable) && b.byte(0x18,s.latch) && b.target(s.target);
}
}
