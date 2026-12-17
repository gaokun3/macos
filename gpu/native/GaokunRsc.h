// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunA690.h"

namespace gaokun {
// App RSC DRV2. The board owner holds the active-vote and IRQ locks, leases a
// single TCS, and snapshots the OTHER clients' aggregate before either phase.
// BCM X and Y are independent. Peak-only GPU requests must preserve average.
struct RscLease {
    bool exclusive, known;
    unsigned tcs;
    uint32_t drvId;
    uint32_t gfx, cx, mx;
    uint32_t average[3], peak[3]; // MC0, SH0, ACV
};
struct Rsc {
    RscLease lease;
    ArmSmmu4KIo io;
    void *cookie;
    int (*healthy)(void *);
    int (*nowUs)(void *, uint64_t *);
    int (*waitUs)(void *, unsigned);
    enum Stage { Idle, Sending, RailsAck, Ready, Failed } stage;
    uint32_t drvId, irq, status[3], confirmed;
    int error;
};
int voteRsc(Rsc &, Vote, const Power &, Grant &);
} // namespace gaokun
