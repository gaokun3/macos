// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpExtController.h: binds DpHotplugManager to the real C0 DpGlue +
// DpSession: EC 0xD3 sample -> debounce/retry -> AUX/EDID (DpGlue) ->
// session.onEdid+connect -> provider publish; stable removal -> session
// disconnect (PUSH_IDLE/DPU/link/SBU/owner, hotplug(0), service kept).
//
// Kernel glue only needs to call tick(nowMs) from a timer (e.g. 10 ms) and
// supply the EC state callback; this file is pure and host-tested against
// the same AUX/DPCD + QMP/DP + DPU mocks as the full module chain.
#pragma once
#include "GaokunDpGlue.h"
#include "GaokunDpHotplug.h"
#include "GaokunDpSession.h"

namespace GaokunDp {

struct DpHotplugEcOps {
    void *ctx = nullptr;
    bool (*readEc)(void *ctx, GkDpEcState &out) = nullptr;
};

class DpExtController {
public:
    DpExtController(DpGlue &glue, DpSession &session,
                    const DpHotplugEcOps &ec,
                    const DpHotplugConfig &cfg = DpHotplugConfig{},
                    uint32_t solidColor = 0xff00ff00u);

    DpHotplugAction tick(uint32_t nowMs) { return hotplug_.tick(nowMs); }
    DpHotplugManager &hotplug() { return hotplug_; }
    const DpHotplugManager &hotplug() const { return hotplug_; }
    const DpDpcdInfo &caps() const { return caps_; }
    bool capsValid() const { return capsValid_; }

private:
    static bool cbReadEc(void *c, GkDpEcState &out);
    static bool cbReadEdid(void *c, DpEdidReadResult &out);
    static bool cbStart(void *c, const DpEdidReadResult &edid);
    static void cbStop(void *c);

    DpGlue &glue_;
    DpSession &session_;
    DpHotplugEcOps ec_{};
    uint32_t color_ = 0xff00ff00u;
    DpHotplugManager hotplug_{};
    DpDpcdInfo caps_{};
    bool capsValid_ = false;
};

} // namespace GaokunDp
