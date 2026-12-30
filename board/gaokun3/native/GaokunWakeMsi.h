// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace GaokunWakeMsi {
// Match GaokunAthWorker's PCIe4 MSI bank 0. The status register is W1C.
// A pending bit is evidence of a posted message, not a packet count.
constexpr unsigned Enable=0x828, Mask=0x82c, Status=0x830;
constexpr unsigned Valid=0x40, Pending=1, Invalid=0x80;
constexpr bool allowed(unsigned off) {
    return off==0 || off==Enable || off==Mask || off==Status;
}
template<class Bus> __attribute__((noinline)) unsigned sample(const Bus &b) {
    // All ones is the normal enable value. Check identity and mask too.
    if (b.read(0)!=0x010e17cb || b.read(Enable)!=UINT32_MAX || b.read(Mask)!=0)
        return Invalid;
    const uint32_t bits=b.read(Status);
    if (bits==UINT32_MAX) return Invalid;
    return Valid | (bits ? Pending : 0u);
}

// One serialized desktop arm and two single-CPU samples. Only touch the
// pinned bank on resume if the pre-suspend sample was valid.
template<class Bus> unsigned advance(const Bus &b,unsigned old,bool after) {
    if ((old & ~Pending)!=Valid && !after) return old;
    if (after && (old & ~0x101u)!=0x4040u) return old;
    return old | (sample(b) << (after ? 16 : 8));
}
}
