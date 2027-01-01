// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpGlue.h: concrete DpSessionOps implementation over the real pure
// modules (ownership lease, C0 SBU mux, QMP/DP link hardware + trainer, DPU
// prepare/kickoff, DP controller stream). The caller still owns the M1 clock/
// GDSC/gating setup and HPD/EC polling; this glue starts at AUX/EDID and ends
// at SBU restore + owner release.
//
// C0 only: GaokunDpDpu's INTF0/CTL2/VIG2/LM2 map is C0. C1 port map is
// available for link/SBU work but gets no video path here.
#pragma once
#include "GaokunDpAux.h"
#include "GaokunDpDpu.h"
#include "GaokunDpLink.h"
#include "GaokunDpMainlink.h"
#include "GaokunDpOwnership.h"
#include "GaokunDpSbu.h"
#include "GaokunDpSession.h"
#include "GaokunDpStream.h"

namespace GaokunDp {

struct DpGlueConfig {
    bool reverse = false;
    DpAuxConfig aux{};
    DpLinkConfig link{}; // caller should leave clearPatternOnSuccess=false
    DpQmpConfig qmp{};
    DpGlueConfig() { link.clearPatternOnSuccess = false; }
};

class DpGlue {
public:
    DpGlue(const MmioBus &bus, const DpPortMap &port,
           const DpOwnerOps &owners,
           const DpGlueConfig &cfg = DpGlueConfig{});

    // M1-equivalent AUX bring-up: requires GCC/DISPCC AUX clocks already on.
    // Initialises the AUX controller, reads DPCD caps and EDID (128/256).
    bool readEdidAndCaps(DpEdidReadResult &edid, DpDpcdInfo &caps);

    // Fill DpSessionOps for DpSession; all callbacks carry `this` as ctx.
    DpSessionOps sessionOps();

    // Linear-scanout bring-up for DpDesktop/DpScanout. Performs the same
    // ownership -> SBU -> link -> DPU.prepareLinear -> stream -> kickoff chain
    // as DpSession::connect(solid), but leaves the pipe active for flips.
    // frontIova/frontStride describe the already-mapped front slot; the
    // caller must pass the matching DpScanSlot to DpDesktop::connect().
    bool bringUpLinear(const DpDisplayMode &mode, uint32_t frontIova,
                       uint32_t frontStride);
    // After DpDesktop::stopFetch() confirmed DpDpuPipe::stop(), release the
    // DP stream/link, SBU and owner in reverse order.
    void disconnectLinear();
    // Optional bridge-atomic_disable step: DP PUSH_IDLE while INTF0 is still
    // running and PIXEL0 is on. Call before DpDesktop::stopFetch().
    void pushIdleLinear();
    bool desktopActive() const { return desktopUp_; }
    DpDpuPipe &dpu() { return dpu_; }
    const DpDpuPipe &dpu() const { return dpu_; }

    // Diagnostics/accessors for hardware bring-up logs and tests.
    const DpLinkResult &linkResult() const { return linkResult_; }
    const DpStreamResult &streamResult() const { return streamResult_; }
    const DpDpuResult &dpuResult() const { return dpuResult_; }
    const DpLeaseResult &leaseResult() const { return leaseResult_; }
    const DpDpcdInfo &caps() const { return caps_; }
    bool linkTrained() const { return linkTrained_; }
    uint32_t trainedRateKbps() const { return trainedRate_; }
    uint8_t trainedLanes() const { return trainedLanes_; }
    bool videoActive() const { return dpu_.active(); }

private:
    static bool cbAcquire(void *c);
    static void cbRelease(void *c);
    static bool cbSbuConfigure(void *c, bool reverse);
    static void cbSbuRestore(void *c);
    static bool cbLinkPrepare(void *c);
    static bool cbLinkTrain(void *c, uint32_t &rate, uint8_t &lanes);
    static void cbLinkReset(void *c);
    static bool cbStreamProgram(void *c, const DpDisplayMode &mode,
                                uint32_t rate, uint8_t lanes);
    static void cbStreamStop(void *c);
    static bool cbDpuPrepareSolid(void *c, const DpDisplayMode &mode,
                                  uint32_t argb);
    static bool cbDpuKickoff(void *c);
    static void cbDpuStop(void *c);

    const DpPortMap &port_;
    DpOwnerOps owners_{};
    DpGlueConfig cfg_{};
    DpPortLease lease_{};
    DpSbuMux sbu_;
    DpAux aux_;
    DpLinkHardware linkHw_;
    DpStream stream_;
    DpDpuPipe dpu_;
    DpDpcdInfo caps_{};
    bool capsSet_ = false;
    bool linkTrained_ = false;
    bool desktopUp_ = false;
    uint32_t trainedRate_ = 0;
    uint8_t trainedLanes_ = 0;
    DpLinkResult linkResult_{};
    DpStreamResult streamResult_{};
    DpDpuResult dpuResult_{};
    DpLeaseResult leaseResult_{};
};

} // namespace GaokunDp
