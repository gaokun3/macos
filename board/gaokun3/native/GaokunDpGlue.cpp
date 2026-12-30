// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpGlue.cpp: concrete DpSessionOps over the pure bring-up modules.

#include "GaokunDpGlue.h"

namespace GaokunDp {

DpGlue::DpGlue(const MmioBus &bus, const DpPortMap &port,
               const DpOwnerOps &owners, const DpGlueConfig &cfg)
    : port_(port), owners_(owners), cfg_(cfg),
      sbu_(bus, port), aux_(bus, cfg_.aux),
      linkHw_(bus, port, cfg_.reverse, cfg_.qmp),
      stream_(bus, port, linkHw_.ctrl()), dpu_(bus) {}

bool DpGlue::readEdidAndCaps(DpEdidReadResult &edid, DpDpcdInfo &caps) {
    // Caller must have enabled the GCC/DISPCC AUX clocks and GCC reset/GDSC
    // (M1 preflight); the AUX controller itself is reset/initialised here.
    if (aux_.init() != DpAuxStatus::Ok) return false;
    if (aux_.readDpcd(caps) != DpAuxStatus::Ok) return false;
    if (aux_.readEdid(true, edid) != DpAuxStatus::Ok) return false;
    caps_ = caps;
    capsSet_ = caps.valid;
    return caps.valid && edidReadOk(edid);
}

DpSessionOps DpGlue::sessionOps() {
    DpSessionOps o{};
    o.ctx = this;
    o.acquire = &DpGlue::cbAcquire;
    o.release = &DpGlue::cbRelease;
    o.sbuConfigure = &DpGlue::cbSbuConfigure;
    o.sbuRestore = &DpGlue::cbSbuRestore;
    o.linkPrepare = &DpGlue::cbLinkPrepare;
    o.linkTrain = &DpGlue::cbLinkTrain;
    o.linkReset = &DpGlue::cbLinkReset;
    o.streamProgram = &DpGlue::cbStreamProgram;
    o.streamStop = &DpGlue::cbStreamStop;
    o.dpuPrepareSolid = &DpGlue::cbDpuPrepareSolid;
    o.dpuKickoff = &DpGlue::cbDpuKickoff;
    o.dpuStop = &DpGlue::cbDpuStop;
    return o;
}

bool DpGlue::cbAcquire(void *c) {
    auto *g = static_cast<DpGlue *>(c);
    g->leaseResult_ = g->lease_.acquire(g->owners_, g->port_.usbOwnerIndex);
    return g->leaseResult_.held;
}
void DpGlue::cbRelease(void *c) {
    static_cast<DpGlue *>(c)->lease_.release();
}
bool DpGlue::cbSbuConfigure(void *c, bool reverse) {
    auto *g = static_cast<DpGlue *>(c);
    return g->sbu_.configure(reverse ? 1u : 0u) == DpSbuError::Ok;
}
void DpGlue::cbSbuRestore(void *c) {
    static_cast<DpGlue *>(c)->sbu_.restore();
}
bool DpGlue::cbLinkPrepare(void *c) {
    auto *g = static_cast<DpGlue *>(c);
    if (g->port_.port != 0u) return false; // video glue is C0/INTF0 only
    // DpLinkHardware::prepare resets AHB+QMP then inits DP COM/AUX; AUX must
    // be re-initialised after the AHB reset before any DPCD access.
    if (!g->linkHw_.prepare()) return false;
    return g->aux_.init() == DpAuxStatus::Ok;
}
bool DpGlue::cbLinkTrain(void *c, uint32_t &rate, uint8_t &lanes) {
    auto *g = static_cast<DpGlue *>(c);
    if (!g->capsSet_) return false;
    DpLinkTrainer trainer(g->aux_, g->linkHw_.phyOps(), g->cfg_.link);
    const DpLinkError e = trainer.run(g->caps_, g->linkResult_);
    g->linkTrained_ = (e == DpLinkError::Ok);
    if (!g->linkTrained_) return false;
    g->trainedRate_ = g->linkResult_.trainedRateKbps;
    g->trainedLanes_ = g->linkResult_.trainedLanes;
    rate = g->trainedRate_;
    lanes = g->trainedLanes_;
    return true;
}
void DpGlue::cbLinkReset(void *c) {
    DpGlue *g = static_cast<DpGlue *>(c);
    g->linkHw_.resetLink();
    g->linkTrained_ = false;
}
bool DpGlue::cbStreamProgram(void *c, const DpDisplayMode &mode,
                             uint32_t rate, uint8_t lanes) {
    auto *g = static_cast<DpGlue *>(c);
    // Linux clears the sink training pattern at on_stream time; link training
    // ran with clearPatternOnSuccess=false so the pattern stayed until now.
    DpLinkTrainer trainer(g->aux_, g->linkHw_.phyOps(), g->cfg_.link);
    if (trainer.clearTrainingPattern() != DpLinkError::Ok) return false;
    return g->stream_.program(mode, rate, lanes, &g->streamResult_) ==
           DpStreamError::Ok;
}
void DpGlue::cbStreamStop(void *c) {
    auto *g = static_cast<DpGlue *>(c);
    g->stream_.stop();
}
bool DpGlue::cbDpuPrepareSolid(void *c, const DpDisplayMode &mode,
                               uint32_t argb) {
    auto *g = static_cast<DpGlue *>(c);
    return g->dpu_.prepareSolid(mode, argb, &g->dpuResult_) == DpDpuError::Ok;
}
bool DpGlue::cbDpuKickoff(void *c) {
    auto *g = static_cast<DpGlue *>(c);
    return g->dpu_.kickoff(&g->dpuResult_) == DpDpuError::Ok;
}
void DpGlue::cbDpuStop(void *c) {
    auto *g = static_cast<DpGlue *>(c);
    (void)g->dpu_.stop(&g->dpuResult_);
}

bool DpGlue::bringUpLinear(const DpDisplayMode &mode, uint32_t frontIova,
                           uint32_t frontStride) {
    if (desktopUp_ || !capsSet_) return false;
    bool acquired = false, sbuOn = false, linkPrepared = false;
    bool ok = cbAcquire(this);
    acquired = ok;
    if (ok) {
        ok = cbSbuConfigure(this, cfg_.reverse);
        sbuOn = ok;
    }
    if (ok) {
        ok = cbLinkPrepare(this);
        linkPrepared = ok;
    }
    uint32_t rate = 0;
    uint8_t lanes = 0;
    if (ok) ok = cbLinkTrain(this, rate, lanes);
    if (ok && !dpModeFitsLink(mode, rate, lanes)) ok = false;
    if (ok) {
        ok = dpu_.prepareLinear(mode, frontIova, frontStride, &dpuResult_) ==
             DpDpuError::Ok;
    }
    if (ok) ok = cbStreamProgram(this, mode, rate, lanes);
    if (ok) ok = dpu_.kickoff(&dpuResult_) == DpDpuError::Ok;
    if (!ok) {
        // Same reverse order as DpSession::rollback, including a prepared
        // (not yet kicked) pipe and a PIXEL0 branch left on by stream.program.
        (void)dpu_.stop(&dpuResult_);
        if (stream_.pixelClockOn() || dpu_.active()) stream_.stop();
        if (linkPrepared) cbLinkReset(this);
        if (sbuOn) cbSbuRestore(this);
        if (acquired) cbRelease(this);
        return false;
    }
    desktopUp_ = true;
    return true;
}

void DpGlue::disconnectLinear() {
    if (!desktopUp_) return;
    // DpScanout::detach() normally already stopped the DPU; calling stop again
    // is idempotent and makes this usable for a direct abort as well.
    (void)dpu_.stop(&dpuResult_);
    stream_.stop();
    cbLinkReset(this);
    cbSbuRestore(this);
    cbRelease(this);
    desktopUp_ = false;
}

void DpGlue::pushIdleLinear() {
    if (desktopUp_) stream_.pushIdle();
}

} // namespace GaokunDp
