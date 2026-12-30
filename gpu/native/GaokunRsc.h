// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunA690.h"

namespace gaokun {
// Gaokun3 boot 2539: RSC_DRV_ID=0x20400, DRV_PRNT_CHLD_CONFIG=0x800c8104.
// Like Linux rpmh_rsc_probe(), select offsets by major version. The Linux
// name reg_offset_ver_2_7 is not a minimum hardware version. Only admit
// this observed v2.4 tuple in addition to the previously supported parts.
constexpr bool supportsAppsRsc(uint32_t id,uint32_t cfg) {
    const unsigned major=(id>>16)&255,minor=(id>>8)&255;
    const bool supported=(major==2 && minor==7) || major==3 ||
        (id==0x20400 && cfg==0x800c8104);
    return supported && cfg!=UINT32_MAX && ((cfg>>12)&63)>=8 && (cfg>>27)>=3;
}
static_assert(supportsAppsRsc(0x20400,0x800c8104));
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
#if GK3_MAIN
namespace rsc {
struct UncoreDemand;
}
bool dcvsBudget(const Rsc &, const Device &, unsigned);
int initRscVoter(const Rsc &, const Device &, uint32_t initialStepMask, uint32_t panelHz);
int voteCoverRails(const Rsc &, const Image &);
int voteVideoRails(const Rsc &, const Image &);
int acquireVideoRails(const Rsc &, const Device &);
int releaseVideoRails(const Rsc &, const Device &);
int acquireScmPasRails(const Rsc &, const Device &);
int releaseScmPasRails(const Rsc &, const Device &);
int updateUncoreDemand(const Rsc &, const Device &, const rsc::UncoreDemand &);
int notifyPanelHz(const Rsc &, const Device &, uint32_t panelHz);
int setUncoreStepMask(const Rsc &, const Device &, uint32_t mask,
                      const rsc::UncoreDemand *demand = nullptr);
uint32_t getUncoreStepMask();
int formatRscStatus(char *out, size_t cap);
#endif
int voteRsc(Rsc &, Vote, const Power &, Grant &);
} // namespace gaokun
