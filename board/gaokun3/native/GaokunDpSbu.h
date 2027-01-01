// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpSbu.h: generic C0/C1 SuperSpeed SBU direction mux (TLMM GPIO164/47).
//
// C0 = GPIO164, C1 = GPIO47 (board DTS usb0-sbu-mux/usb1-sbu-mux, pins
// "gpio164"/"gpio47"; drivers/usb/typec/mux/gpio-sbu-mux.c).
// Polarity: normal orientation -> select=0 -> output low; reverse -> select=1
// -> output high (DTS select-gpios active-high; gpio-sbu-mux.c normal=0).
//
// TLMM register layout (mainline pinctrl-msm.c/h, pinctrl-sc8280xp.c):
//   ctl = TLMM + gpio*0x1000 + 0x000 (pull[1:0], func[4:2], drive[8:6], OE[9])
//   io  = TLMM + gpio*0x1000 + 0x004 (IN bit0, OUT bit1)
// Config = (old & ~0x3df) | 0x3c0: func=gpio(0), pull=disable(0),
// drive=16mA(7), OE=1. Value is preloaded in OUT before OE is raised.
#pragma once
#include "GaokunDpAux.h"
#include "GaokunDpPort.h"

namespace GaokunDp {

enum class DpSbuError : int32_t {
    Ok = 0,
    NotConfigured = 1,
    ReadInvalid = 2,
    ReadbackMismatch = 3,
    RestoreMismatch = 4,
};

inline const char *dpSbuErrorName(DpSbuError e) {
    switch (e) {
        case DpSbuError::Ok: return "ok";
        case DpSbuError::NotConfigured: return "not_configured";
        case DpSbuError::ReadInvalid: return "read_invalid";
        case DpSbuError::ReadbackMismatch: return "readback_mismatch";
        case DpSbuError::RestoreMismatch: return "restore_mismatch";
    }
    return "unknown";
}

class DpSbuMux {
public:
    DpSbuMux(const MmioBus &bus, const DpPortMap &port)
        : bus_(bus), port_(port) {}

    // cc: 0 = normal (low), 1 = reverse (high). Saves both TLMM registers.
    DpSbuError configure(uint8_t cc) {
        if (configured_) return DpSbuError::Ok;
        if (port_.sbuGpio > 200u) return DpSbuError::ReadInvalid;
        ctlAddr_ = tlmmGpioCtlAddr(port_.sbuGpio);
        ioAddr_ = tlmmGpioIoAddr(port_.sbuGpio);
        ctlBefore_ = bus_.read32(bus_.ctx, ctlAddr_);
        ioBefore_ = bus_.read32(bus_.ctx, ioAddr_);
        if (ctlBefore_ == kMmioReadInvalid || ioBefore_ == kMmioReadInvalid)
            return DpSbuError::ReadInvalid;
        level_ = (cc == 1u) ? kSbuGpioSelectReverse : kSbuGpioSelectNormal;
        const uint32_t io = (ioBefore_ & ~(1u << kTlmmGpioOutBit)) |
                            ((uint32_t)level_ << kTlmmGpioOutBit);
        const uint32_t ctl = (ctlBefore_ & ~kSbuGpioCtlValueMask) |
                             kSbuGpioCtlDesired;
        // Preload OUT before enabling the driver; then configure pad.
        bus_.write32(bus_.ctx, ioAddr_, io);
        bus_.write32(bus_.ctx, ctlAddr_, ctl);
        bus_.delayUs(bus_.ctx, kSbuSettleUs);
        ctlAfter_ = bus_.read32(bus_.ctx, ctlAddr_);
        ioAfter_ = bus_.read32(bus_.ctx, ioAddr_);
        touched_ = true;
        if (ctlAfter_ == kMmioReadInvalid || ioAfter_ == kMmioReadInvalid)
            return DpSbuError::ReadInvalid;
        if ((ctlAfter_ & kSbuGpioCtlValueMask) != kSbuGpioCtlDesired ||
            (ioAfter_ & (1u << kTlmmGpioOutBit)) !=
                ((uint32_t)level_ << kTlmmGpioOutBit))
            return DpSbuError::ReadbackMismatch;
        configured_ = true;
        return DpSbuError::Ok;
    }

    // Restores exact original io/ctl (value first, then control). Verification
    // only compares TLMM_OUT (IN bit mirrors the external pad and may change).
    DpSbuError restore() {
        if (!touched_) return DpSbuError::Ok;
        bus_.write32(bus_.ctx, ioAddr_, ioBefore_);
        bus_.write32(bus_.ctx, ctlAddr_, ctlBefore_);
        bus_.delayUs(bus_.ctx, kSbuSettleUs);
        const uint32_t io = bus_.read32(bus_.ctx, ioAddr_);
        const uint32_t ctl = bus_.read32(bus_.ctx, ctlAddr_);
        configured_ = false;
        touched_ = false;
        if (ctl == kMmioReadInvalid || io == kMmioReadInvalid)
            return DpSbuError::ReadInvalid;
        if (ctl != ctlBefore_ ||
            (io & (1u << kTlmmGpioOutBit)) !=
                (ioBefore_ & (1u << kTlmmGpioOutBit)))
            return DpSbuError::RestoreMismatch;
        return DpSbuError::Ok;
    }

    bool configured() const { return configured_; }
    uint8_t level() const { return level_; }
    uint32_t ctlAddress() const { return ctlAddr_; }
    uint32_t ioAddress() const { return ioAddr_; }
    uint32_t ctlBefore() const { return ctlBefore_; }
    uint32_t ioBefore() const { return ioBefore_; }
    uint32_t ctlAfter() const { return ctlAfter_; }
    uint32_t ioAfter() const { return ioAfter_; }

private:
    MmioBus bus_{};
    const DpPortMap &port_;
    uint32_t ctlAddr_ = 0, ioAddr_ = 0;
    uint32_t ctlBefore_ = 0, ioBefore_ = 0;
    uint32_t ctlAfter_ = 0, ioAfter_ = 0;
    uint8_t level_ = 0;
    bool configured_ = false;
    bool touched_ = false;
};

} // namespace GaokunDp
