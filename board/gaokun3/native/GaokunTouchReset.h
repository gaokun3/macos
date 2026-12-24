// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gaokun {
// Follow the Linux i2c-hid-core power/reset sequence. A reset completes with
// a zero-length input, not just an asserted GPIO. Drain a whole input on
// each assertion, including any prefetched report ahead of the completion.
struct ResetResult {
    int power = 0, reset = 0, read = 0, wake = 0;
    bool ack = false;
};
template<class Bus, class Sleep>
ResetResult resetHid(Bus &bus, uint8_t addr, uint16_t command, unsigned maxIn, Sleep sleepMs) {
    ResetResult status;
    uint8_t pkt[256];
    if (maxIn < 3 || maxIn > sizeof(pkt)) { status.read = -1; return status; }
    uint8_t cmd[] = {uint8_t(command), uint8_t(command >> 8), 0, 8};
    status.power = bus.xferWrite(addr, cmd, sizeof(cmd), false);
    if (status.power) return status;
    sleepMs(5);
    cmd[3] = 1;
    status.reset = bus.xferWrite(addr, cmd, sizeof(cmd), false);
    if (status.reset) return status;
    for (unsigned i = 0; i < 200; ++i) {
        if (bus.intLow()) {
            status.read = bus.xferRead(addr, pkt, maxIn);
            if (status.read) break;
            if (pkt[0] == 0 && pkt[1] == 0) { status.ack = true; break; }
        }
        sleepMs(1);
    }
    cmd[3] = 8;
    status.wake = bus.xferWrite(addr, cmd, sizeof(cmd), false);
    return status;
}
}
