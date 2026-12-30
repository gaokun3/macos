// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace GaokunLink {
// DesignWare PORT_LINK_DEBUG0 and PORT_LINK_DEBUG1 on the two root ports.
// Preserve the LTSSM state even when link up is clear. No endpoint access.
constexpr unsigned Debug0=0x728, Debug1=0x72c;
constexpr unsigned Invalid=0x80, Up=0x40;

template<class Port> inline unsigned sample(Port &port) {
    const uint32_t a=port.read(Debug0), b=port.read(Debug1);
    if (a==UINT32_MAX || b==UINT32_MAX || (b&(1u<<29))) return Invalid;
    return (a&0x3fu) | ((b&16u) ? Up : 0u);
}
template<class Port> inline unsigned stable(Port &port) {
    const unsigned first=sample(port);
    return first!=Invalid && first==sample(port) ? first : Invalid;
}
inline bool online(unsigned v) {
    return v>=(Up|0x11u) && v<=(Up|0x14u);
}
}
