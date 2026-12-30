// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpOwnership.h: C0/C1 external-port ownership lease shared with the
// existing USB3 host path (GaokunCoverPhy / GaokunUsbStore).
//
// Why this exists: QMP0/QMP1 and SBU GPIO164/47 are shared between USB3 and
// DP alt-mode. GaokunCoverPhy and GaokunUsbStore already arbitrate a port via
// the atomic ExternalPortTable (GaokunUsbStoreCore.h). We add one owner value
// (ExternalPortOwner::Dp == 4) and acquire the SAME table before touching the
// combo PHY. Existing Cover/Store CAS users see a non-Free owner and refuse
// to start USB3, so no second owner can reset/reorient the PHY underneath DP.
//
// The operations are callback-based for host tests. Kernel builds get an
// inline adapter over the existing gaokun_ext_usb_* C entry points below;
// no IOKit header is included by this pure layer.
#pragma once
#include <stdint.h>
#include "GaokunDpPort.h"

namespace GaokunDp {

constexpr uint32_t kDpOwnerValue = 4u; // ExternalPortOwner::Dp / kGaokunExtUsbDp

struct DpOwnerOps {
    void *ctx = nullptr;
    bool (*tryClaim)(void *ctx, uint8_t port) = nullptr;
    bool (*release)(void *ctx, uint8_t port) = nullptr;
    uint32_t (*owner)(void *ctx, uint8_t port) = nullptr;
};

enum class DpLeaseStatus : int32_t {
    Held = 0,
    PortBusy = 1,      // Store/Cover/Quarantined/other already owns the port
    InvalidPort = 2,
    OpsMissing = 3,
    OwnerReadFailed = 4,
};

inline const char *dpLeaseStatusName(DpLeaseStatus s) {
    switch (s) {
        case DpLeaseStatus::Held: return "held";
        case DpLeaseStatus::PortBusy: return "port_busy";
        case DpLeaseStatus::InvalidPort: return "invalid_port";
        case DpLeaseStatus::OpsMissing: return "ops_missing";
        case DpLeaseStatus::OwnerReadFailed: return "owner_read_failed";
    }
    return "unknown";
}

struct DpLeaseResult {
    DpLeaseStatus status = DpLeaseStatus::OpsMissing;
    uint8_t port = 0;
    uint32_t previousOwner = 0xffffffffu;
    bool held = false;
};

// RAII-ish lease; destructors are safe in kernel too (no allocation).
class DpPortLease {
public:
    DpPortLease() = default;
    DpPortLease(const DpPortLease &) = delete;
    DpPortLease &operator=(const DpPortLease &) = delete;
    ~DpPortLease() { release(); }

    // Tries to claim the port as DP. Never steals, never spins.
    DpLeaseResult acquire(const DpOwnerOps &ops, uint8_t port) {
        release();
        DpLeaseResult r;
        r.port = port;
        if (port > 1u) { r.status = DpLeaseStatus::InvalidPort; return r; }
        if (ops.tryClaim == nullptr || ops.owner == nullptr) {
            r.status = DpLeaseStatus::OpsMissing;
            return r;
        }
        const uint32_t before = ops.owner(ops.ctx, port);
        if (before == 0xffffffffu) {
            r.status = DpLeaseStatus::OwnerReadFailed;
            return r;
        }
        r.previousOwner = before;
        if (ops.tryClaim(ops.ctx, port)) {
            ops_ = ops; port_ = port; held_ = true;
            r.held = true; r.status = DpLeaseStatus::Held;
            return r;
        }
        // On failure re-read the current owner for diagnostics; if it is now
        // Free, report OwnerReadFailed rather than pretending success.
        const uint32_t after = ops.owner(ops.ctx, port);
        r.previousOwner = after;
        r.status = (after == 0xffffffffu) ? DpLeaseStatus::OwnerReadFailed
                                          : DpLeaseStatus::PortBusy;
        return r;
    }

    // Releases only if we still own it. Returns true when the table changed
    // back to Free (or the lease was not held).
    bool release() {
        if (!held_) return true;
        const bool ok = (ops_.release != nullptr) && ops_.release(ops_.ctx, port_);
        held_ = false;
        return ok;
    }

    bool held() const { return held_; }
    uint8_t port() const { return port_; }
    uint32_t ownerNow(const DpOwnerOps &ops) const {
        if (ops.owner == nullptr) return 0xffffffffu;
        return ops.owner(ops.ctx, port_);
    }

private:
    DpOwnerOps ops_{};
    uint8_t port_ = 0;
    bool held_ = false;
};

// --------------------------------------------------------------------------
// Kernel adapter (existing extern "C" ownership functions in GaokunNvme.cpp,
// declared for callers in GaokunUsb.h). Kept here so this file remains usable
// without IOKit headers; host tests never compile this block.
// --------------------------------------------------------------------------
#if defined(KERNEL) || defined(GK3_MAIN)
extern "C" bool gaokun_ext_usb_try_claim(uint32_t idx, uint32_t owner);
extern "C" bool gaokun_ext_usb_release(uint32_t idx, uint32_t expectedOwner);
extern "C" uint32_t gaokun_ext_usb_owner(uint32_t idx);

inline bool dpKernelTryClaim(void *, uint8_t port) {
    return gaokun_ext_usb_try_claim(port, kDpOwnerValue);
}
inline bool dpKernelRelease(void *, uint8_t port) {
    return gaokun_ext_usb_release(port, kDpOwnerValue);
}
inline uint32_t dpKernelOwner(void *, uint8_t port) {
    return gaokun_ext_usb_owner(port);
}
inline DpOwnerOps dpKernelOwnerOps() {
    DpOwnerOps ops{};
    ops.ctx = nullptr;
    ops.tryClaim = &dpKernelTryClaim;
    ops.release = &dpKernelRelease;
    ops.owner = &dpKernelOwner;
    return ops;
}
#endif

} // namespace GaokunDp
