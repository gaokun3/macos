// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunUsbHid.h: USB HID Boot Keyboard & Mouse class driver built directly
// on top of GaokunXhci.h for SC8280XP external USB-C ports (c0 / c1).
//
// Covers:
//   - USB Configuration / Interface / Endpoint descriptor parser (bounded, zero alloc)
//   - HID class requests: SET_CONFIGURATION, SET_PROTOCOL(Boot=0), SET_IDLE
//   - Boot Keyboard 8-byte report decoder (modifier diff, up to 6 simultaneous keys,
//     phantom/rollover 0x01 frame rejection)
//   - Boot Mouse 3/4-byte report decoder (buttons, signed delta X/Y, optional wheel)
//   - End-to-end UsbHidDevice<MmioBus> over GaokunXhci::HostController
#pragma once
#include "GaokunXhci.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::xhci {

// ---------------------------------------------------------------------------
// USB Descriptor Types & HID Class Constants
// ---------------------------------------------------------------------------
constexpr uint8_t kUsbDescDevice        = 1U;
constexpr uint8_t kUsbDescConfiguration = 2U;
constexpr uint8_t kUsbDescInterface     = 4U;
constexpr uint8_t kUsbDescEndpoint      = 5U;

constexpr uint8_t kUsbClassHid          = 0x03U;
constexpr uint8_t kUsbSubClassBoot      = 0x01U;
constexpr uint8_t kUsbProtoKeyboard     = 0x01U;
constexpr uint8_t kUsbProtoMouse        = 0x02U;

constexpr uint8_t kUsbReqGetDescriptor  = 0x06U;
constexpr uint8_t kUsbReqSetConfig      = 0x09U;
constexpr uint8_t kHidReqSetIdle        = 0x0aU;
constexpr uint8_t kHidReqSetProtocol    = 0x0bU;

struct __attribute__((packed)) UsbConfigDescriptor {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t wTotalLength;
    uint8_t  bNumInterfaces;
    uint8_t  bConfigurationValue;
    uint8_t  iConfiguration;
    uint8_t  bmAttributes;
    uint8_t  bMaxPower;
};
static_assert(sizeof(UsbConfigDescriptor) == 9);

struct __attribute__((packed)) UsbInterfaceDescriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bInterfaceNumber;
    uint8_t bAlternateSetting;
    uint8_t bNumEndpoints;
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t iInterface;
};
static_assert(sizeof(UsbInterfaceDescriptor) == 9);

struct __attribute__((packed)) UsbEndpointDescriptor {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bEndpointAddress;
    uint8_t  bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
};
static_assert(sizeof(UsbEndpointDescriptor) == 7);

enum class HidKind : uint8_t {
    None = 0,
    BootKeyboard = 1,
    BootMouse = 2,
};

struct ParsedHidInterface {
    HidKind  kind = HidKind::None;
    uint8_t  configValue = 0;
    uint8_t  interfaceNumber = 0;
    uint8_t  epAddress = 0;      // e.g. 0x81 (EP1 IN)
    uint8_t  epDci = 0;          // xHCI DCI = 2 * epNum + dirIn
    uint16_t maxPacketSize = 0;
    uint8_t  interval = 0;
};

// Bounded descriptor walk: extracts up to `maxOut` Boot HID interfaces (keyboard/mouse).
inline uint32_t parseHidConfigDescriptors(const uint8_t *buf, size_t len,
                                          ParsedHidInterface *out, uint32_t maxOut) {
    if (!buf || len < sizeof(UsbConfigDescriptor) || !out || maxOut == 0U) return 0U;
    const auto *cfg = reinterpret_cast<const UsbConfigDescriptor *>(buf);
    if (cfg->bLength < sizeof(UsbConfigDescriptor) || cfg->bDescriptorType != kUsbDescConfiguration) {
        return 0U;
    }
    const size_t total = cfg->wTotalLength;
    if (total>len || total<cfg->bLength || !cfg->bConfigurationValue) return 0U;
    uint32_t found = 0U;
    bool inTargetIf = false;
    ParsedHidInterface cur{};

    size_t off = cfg->bLength;
    while (off + 2U <= total) {
        const uint8_t dLen = buf[off];
        const uint8_t dType = buf[off + 1U];
        if (dLen < 2U || off + dLen > total) return 0U;
        if (dType == kUsbDescInterface && dLen < sizeof(UsbInterfaceDescriptor)) return 0U;

        if (dType == kUsbDescInterface && dLen >= sizeof(UsbInterfaceDescriptor)) {
            const auto *ifc = reinterpret_cast<const UsbInterfaceDescriptor *>(buf + off);
            inTargetIf = false;
            if (!ifc->bAlternateSetting && ifc->bNumEndpoints &&
                ifc->bInterfaceClass == kUsbClassHid && ifc->bInterfaceSubClass == kUsbSubClassBoot &&
                (ifc->bInterfaceProtocol == kUsbProtoKeyboard || ifc->bInterfaceProtocol == kUsbProtoMouse)) {
                inTargetIf = true;
                cur = {};
                cur.kind = (ifc->bInterfaceProtocol == kUsbProtoKeyboard)
                               ? HidKind::BootKeyboard
                               : HidKind::BootMouse;
                cur.configValue = cfg->bConfigurationValue;
                cur.interfaceNumber = ifc->bInterfaceNumber;
            }
        } else if (inTargetIf && dType == kUsbDescEndpoint && dLen >= sizeof(UsbEndpointDescriptor)) {
            const auto *ep = reinterpret_cast<const UsbEndpointDescriptor *>(buf + off);
            const bool isIn = (ep->bEndpointAddress & 0x80U) != 0U;
            const bool isInterrupt = (ep->bmAttributes & 0x03U) == 0x03U;
            const uint8_t epNum = ep->bEndpointAddress & 0x0fU;
            if (isIn && isInterrupt && epNum && !(ep->bEndpointAddress & 0x70U) &&
                ep->bInterval && ep->wMaxPacketSize >= (cur.kind==HidKind::BootKeyboard ? 8U : 3U) &&
                ep->wMaxPacketSize <= 1024U) {
                cur.epAddress = ep->bEndpointAddress;
                cur.epDci = uint8_t(epNum * 2U + 1U); // IN endpoint DCI
                cur.maxPacketSize = ep->wMaxPacketSize;
                cur.interval = ep->bInterval;
                if (found < maxOut) out[found++] = cur;
                inTargetIf = false; // One interrupt IN EP per Boot HID interface
            }
        }
        off += dLen;
    }
    return off==total ? found : 0U;
}

// ---------------------------------------------------------------------------
// HID Boot Keyboard & Mouse Decoders
// ---------------------------------------------------------------------------
struct KeyboardState {
    uint8_t modifiers = 0;
    uint8_t keys[6]{};

    bool decode(const uint8_t *report, size_t len,
                uint8_t &outPressedCount, uint8_t (&outPressed)[6],
                uint8_t &outReleasedCount, uint8_t (&outReleased)[6]) {
        outPressedCount = 0U;
        outReleasedCount = 0U;
        if (!report || len < 8U) return false;
        // Reject HID ErrorRollOver (0x01) phantom frames cleanly without dropping state.
        for (unsigned i = 2U; i < 8U; ++i) {
            if (report[i] && report[i] <= 3U) return false; // rollover, POSTFail, ErrorUndefined
            for (unsigned j=2; j<i; ++j) if (report[i] && report[i]==report[j]) return false;
        }
        const uint8_t *nextKeys = report + 2U;
        for (unsigned i = 0U; i < 6U; ++i) {
            const uint8_t k = nextKeys[i];
            if (k == 0U) continue;
            bool wasDown = false;
            for (unsigned j = 0U; j < 6U; ++j) if (keys[j] == k) wasDown = true;
            if (!wasDown) outPressed[outPressedCount++] = k;
        }
        for (unsigned i = 0U; i < 6U; ++i) {
            const uint8_t k = keys[i];
            if (k == 0U) continue;
            bool stillDown = false;
            for (unsigned j = 0U; j < 6U; ++j) if (nextKeys[j] == k) stillDown = true;
            if (!stillDown) outReleased[outReleasedCount++] = k;
        }
        modifiers = report[0];
        memcpy(keys, nextKeys, 6U);
        return true;
    }
};

struct MouseReport {
    uint8_t buttons = 0;
    int8_t  dx = 0;
    int8_t  dy = 0;
    int8_t  wheel = 0;

    static bool decode(const uint8_t *report, size_t len, MouseReport &out) {
        if (!report || len < 3U) return false;
        out.buttons = report[0];
        out.dx = static_cast<int8_t>(report[1]);
        out.dy = static_cast<int8_t>(report[2]);
        out.wheel = (len >= 4U) ? static_cast<int8_t>(report[3]) : 0;
        return true;
    }
};

// ---------------------------------------------------------------------------
// High-Level USB-C HID Enumerator & Poller on top of GaokunXhci::HostController
// ---------------------------------------------------------------------------
template <typename MmioBus>
class UsbHidDriver {
public:
    explicit UsbHidDriver(HostController<MmioBus> &hc) : hc_(hc) {}

    // Enumerates a Boot HID device on `rootPort1Based`:
    //   ResetPort -> EnableSlot -> AddressDevice -> GET_DESCRIPTOR(Config) ->
    //   SET_CONFIGURATION -> SET_PROTOCOL(Boot) -> SET_IDLE(0) -> ConfigureEndpoint
    Status attachBootHid(uint8_t rootPort1Based, uint64_t devCtxDma,
                         ProducerRing *ep0Ring, ProducerRing *intrRing,
                         uint8_t *ctrlBufCpu, uint64_t ctrlBufDma, uint16_t ctrlBufLen,
                         ParsedHidInterface &outIf, uint8_t &outSlotId) {
        outIf = {};
        outSlotId = 0U;
        if (!ctrlBufCpu || !ctrlBufDma || ctrlBufLen < 64U) return Status::InvalidArg;

        PortSpeed spd = PortSpeed::Unknown;
        Status st = hc_.resetPort(rootPort1Based, spd);
        if (st != Status::Ok) return st;

        const auto slotRes = hc_.enableSlot();
        if (slotRes.status != Status::Ok) return slotRes.status;
        const uint8_t slot = slotRes.slotId;

        const auto addrRes = hc_.addressDevice(slot, rootPort1Based, spd, devCtxDma, ep0Ring);
        if (addrRes.status != Status::Ok) {
            (void)hc_.disableSlot(slot);
            return addrRes.status;
        }

        // Read Configuration Descriptor header first (9 bytes), then full length.
        const SetupPacket getCfgHdr{0x80U, kUsbReqGetDescriptor, uint16_t(kUsbDescConfiguration << 8), 0U, 9U};
        auto xfer = hc_.controlTransfer(slot, getCfgHdr, ctrlBufDma, 9U, true);
        if (xfer.status != Status::Ok || xfer.residualBytes) {
            (void)hc_.disableSlot(slot);
            return xfer.status == Status::Ok ? Status::BadHardware : xfer.status;
        }
        const auto *cfg = reinterpret_cast<const UsbConfigDescriptor *>(ctrlBufCpu);
        const uint16_t fetchLen = cfg->wTotalLength;
        if (cfg->bDescriptorType != kUsbDescConfiguration || cfg->bLength != 9U ||
            fetchLen < 9U || fetchLen > ctrlBufLen) {
            (void)hc_.disableSlot(slot);
            return Status::BadHardware;
        }
        const SetupPacket getCfgFull{0x80U, kUsbReqGetDescriptor, uint16_t(kUsbDescConfiguration << 8), 0U, fetchLen};
        xfer = hc_.controlTransfer(slot, getCfgFull, ctrlBufDma, fetchLen, true);
        if (xfer.status != Status::Ok || xfer.residualBytes || cfg->wTotalLength != fetchLen) {
            (void)hc_.disableSlot(slot);
            return xfer.status == Status::Ok ? Status::BadHardware : xfer.status;
        }

        ParsedHidInterface ifs[2]{};
        const uint32_t n = parseHidConfigDescriptors(ctrlBufCpu, fetchLen, ifs, 2U);
        if (n == 0U) {
            (void)hc_.disableSlot(slot);
            return Status::BadHardware;
        }
        outIf = ifs[0];

        // SET_CONFIGURATION
        const SetupPacket setCfg{0x00U, kUsbReqSetConfig, outIf.configValue, 0U, 0U};
        xfer = hc_.controlTransfer(slot, setCfg, 0ULL, 0U, false);
        if (xfer.status != Status::Ok) {
            (void)hc_.disableSlot(slot);
            return xfer.status;
        }

        // SET_PROTOCOL(Boot = 0) & SET_IDLE(0)
        const SetupPacket setBoot{0x21U, kHidReqSetProtocol, 0U, outIf.interfaceNumber, 0U};
        xfer = hc_.controlTransfer(slot, setBoot, 0ULL, 0U, false);
        if (xfer.status != Status::Ok) {
            (void)hc_.disableSlot(slot);
            return xfer.status;
        }
        const SetupPacket setIdle{0x21U, kHidReqSetIdle, 0U, outIf.interfaceNumber, 0U};
        (void)hc_.controlTransfer(slot, setIdle, 0ULL, 0U, false);

        // Configure Interrupt IN endpoint
        const auto epRes = hc_.configureEndpoint(slot, outIf.epDci, EndpointType::InterruptIn,
                                                 outIf.maxPacketSize, outIf.interval, intrRing);
        if (epRes.status != Status::Ok) {
            (void)hc_.disableSlot(slot);
            return epRes.status;
        }

        outSlotId = slot;
        return Status::Ok;
    }

    TransferResult pollReport(uint8_t slotId, const ParsedHidInterface &ifc,
                              uint64_t reportDma, uint16_t reportLen) {
        const unsigned required = ifc.kind==HidKind::BootKeyboard ? 8U : 3U;
        if (reportLen<required || reportLen>ifc.maxPacketSize)
            return {Status::InvalidArg,CompletionCode::Invalid,reportLen};
        auto result=hc_.pollInterruptIn(slotId, ifc.epDci, reportDma, reportLen);
        if (result.status==Status::Ok && result.residualBytes>reportLen-required)
            result.status=Status::TransferFailed;
        return result;
    }

private:
    HostController<MmioBus> &hc_;
};

} // namespace gaokun::xhci
