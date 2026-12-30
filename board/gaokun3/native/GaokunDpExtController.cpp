// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpExtController.cpp: HPD manager -> DpGlue -> DpSession binding.

#include "GaokunDpExtController.h"

namespace GaokunDp {

DpExtController::DpExtController(DpGlue &glue, DpSession &session,
                                 const DpHotplugEcOps &ec,
                                 const DpHotplugConfig &cfg,
                                 uint32_t solidColor)
    : glue_(glue), session_(session), ec_(ec), color_(solidColor) {
    DpHotplugOps ops{};
    ops.ctx = this;
    ops.readEc = &DpExtController::cbReadEc;
    ops.readEdid = &DpExtController::cbReadEdid;
    ops.start = &DpExtController::cbStart;
    ops.stop = &DpExtController::cbStop;
    hotplug_.configure(ops, cfg);
}

bool DpExtController::cbReadEc(void *c, GkDpEcState &out) {
    auto *x = static_cast<DpExtController *>(c);
    if (x->ec_.readEc == nullptr) return false;
    return x->ec_.readEc(x->ec_.ctx, out);
}

bool DpExtController::cbReadEdid(void *c, DpEdidReadResult &out) {
    auto *x = static_cast<DpExtController *>(c);
    x->capsValid_ = x->glue_.readEdidAndCaps(out, x->caps_);
    return x->capsValid_;
}

bool DpExtController::cbStart(void *c, const DpEdidReadResult &edid) {
    auto *x = static_cast<DpExtController *>(c);
    if (!x->session_.onEdid(edid)) return false;
    return x->session_.connect(x->color_);
}

void DpExtController::cbStop(void *c) {
    static_cast<DpExtController *>(c)->session_.disconnect();
}

} // namespace GaokunDp
