// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunDpuProbe.h"

// Separate from readScan: a stopped engine must never retire a display buffer.
namespace GaokunDpuIdle {
using namespace GaokunDpuProbe;
struct Sample {
    uint32_t en, active, left, right, flush, intf, dsc, pipes;
};

template<class Bus>
inline bool capture(const Bus &bus, Sample &out) {
    out = {};
    auto masks = [&](uint32_t &en, uint32_t &active) {
        const auto a = bus.read(kIntf1Base + kIntfTimingEnOff);
        const auto b = bus.read(kIntf2Base + kIntfTimingEnOff);
        const auto c = bus.read(kIntf1Base + kIntfStatusOff);
        const auto d = bus.read(kIntf2Base + kIntfStatusOff);
        if (a == UINT32_MAX || b == UINT32_MAX || c == UINT32_MAX || d == UINT32_MAX) return false;
        en = (a & 1u) | ((b & 1u) << 1);
        active = (c & 1u) | ((d & 1u) << 1);
        return true;
    };
    Sample s{};
    if (!masks(s.en,s.active)) return false;
    s.left = bus.read(kIntf1Base + kIntfFrameCntOff);
    s.right = bus.read(kIntf2Base + kIntfFrameCntOff);
    s.flush = bus.read(kCtlBase + kCtlFlushRegOff);
    s.intf = bus.read(kCtlBase + kCtlIntfActiveOff);
    s.dsc = bus.read(kCtlBase + kCtlDscActiveOff);
    s.pipes = bus.read(kCtlBase + kCtlFetchPipeOff);
    if (s.left == UINT32_MAX || s.right == UINT32_MAX || s.flush == UINT32_MAX ||
        s.intf == UINT32_MAX || s.dsc == UINT32_MAX || s.pipes == UINT32_MAX) return false;
    uint32_t en, active;
    if (s.pipes != bus.read(kCtlBase + kCtlFetchPipeOff) ||
        s.dsc != bus.read(kCtlBase + kCtlDscActiveOff) ||
        s.intf != bus.read(kCtlBase + kCtlIntfActiveOff) ||
        s.flush != bus.read(kCtlBase + kCtlFlushRegOff) ||
        s.right != bus.read(kIntf2Base + kIntfFrameCntOff) ||
        s.left != bus.read(kIntf1Base + kIntfFrameCntOff) ||
        !masks(en,active) || en != s.en || active != s.active) return false;
    // Reject a powered-off register bank returning zeros. An inactive sample
    // still requires the known dual-DSI, dual-DSC and split-VIG routes.
    if (s.intf != 6 || s.dsc != 3 || s.pipes != 0x30000) return false;
    out = s;
    return true;
}

// No delay, polling, MMIO writes, completion callbacks or timing changes.
// Status is only a point-in-time observation, not permission to stop scanout.
struct Report {
    Sample sample{};
    unsigned owner=0;
    bool valid=false;
};
template<class Panel, class Inspect, class Bus>
inline Report inspect(Panel panel, Inspect inspectOwner, const Bus &bus) {
    Report r{};
    if (!panel(true)) return r;
    r.owner = inspectOwner([&]() { r.valid = capture(bus,r.sample); });
    panel(false);
    return r;
}
}
