// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunBtQca.h: SC8280XP WCN6855 Bluetooth QUPv3 GENI UART2 + QCA EDL +
// HCI H4 / IBS (In-Band Sleep) + HIDP keyboard/mouse demux core.
//
// Grounded in same-board gaokun3-linux:
//   - sc8280xp.dtsi: uart2: serial@988000 (size 0x4000, GIC SPI 603 -> INTID 635)
//   - sc8280xp-huawei-gaokun3.dts: wcn6855-pmu bt-enable-gpios = <&tlmm 133>,
//     wlan-enable-gpios = <&tlmm 134>, swctrl-gpios = <&tlmm 132>
//   - drivers/bluetooth/btqca.h + hci_qca.c:
//     EDL_PATCH_CMD_OPCODE=0xFC00, EDL_PATCH_VER_REQ_CMD=0x19,
//     EDL_PATCH_TLV_REQ_CMD=0x1E, MAX_SIZE_PER_TLV_SEGMENT=243,
//     HCI_IBS_SLEEP_IND=0xFE, HCI_IBS_WAKE_IND=0xFD, HCI_IBS_WAKE_ACK=0xFC.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::bt {

// ---------------------------------------------------------------------------
// Verified SC8280XP Gaokun3 Bluetooth Hardware Constants
// ---------------------------------------------------------------------------
constexpr uint32_t kBtUart2Base      = 0x00988000U;
constexpr uint32_t kBtUart2Size      = 0x00004000U;
constexpr uint32_t kBtUart2GicIntId  = 603U + 32U; // 635
constexpr uint32_t kBtEnableGpio     = 133U;       // TLMM GPIO 133 (active high)
constexpr uint32_t kWlanEnableGpio   = 134U;       // TLMM GPIO 134 (do not toggle from BT!)
constexpr uint32_t kSwCtrlGpio       = 132U;       // TLMM GPIO 132

constexpr uint32_t kInitBaudRate     = 115200U;
constexpr uint32_t kOperBaudRate     = 3000000U;
constexpr uint8_t  kQcaBaud115200    = 0U;
constexpr uint8_t  kQcaBaud3000000   = 14U;
constexpr uint8_t  kQcaBaud3200000   = 17U;

// HCI H4 Packet Indicators
constexpr uint8_t kH4Command         = 0x01U;
constexpr uint8_t kH4AclData         = 0x02U;
constexpr uint8_t kH4ScoData         = 0x03U;
constexpr uint8_t kH4Event           = 0x04U;

// Qualcomm HCI In-Band Sleep (IBS) single-byte control tokens
constexpr uint8_t kIbsWakeAck        = 0xFCU;
constexpr uint8_t kIbsWakeInd        = 0xFDU;
constexpr uint8_t kIbsSleepInd       = 0xFEU;

// Standard & QCA Vendor HCI Opcodes
constexpr uint16_t kHciOpReset          = 0x0C03U;
constexpr uint16_t kHciOpReadBdAddr     = 0x1009U;
constexpr uint16_t kEdlPatchCmdOpcode   = 0xFC00U;
constexpr uint16_t kEdlSetBaudOpcode    = 0xFC48U;

// QCA EDL Subcommands & Events
constexpr uint8_t kEdlPatchVerReqCmd    = 0x19U;
constexpr uint8_t kEdlPatchTlvReqCmd    = 0x1EU;
constexpr uint8_t kEdlGetBuildInfoCmd   = 0x20U;
constexpr uint8_t kEdlVendorEventCode   = 0xFFU;
constexpr uint8_t kEdlCmdCompleteEvt    = 0x0EU;
constexpr uint8_t kEdlPatchVerResEvt    = 0x19U;
constexpr uint8_t kEdlTlvDnldResEvt     = 0x04U;
constexpr uint8_t kEdlSetBaudRspEvt     = 0x92U;

constexpr size_t  kMaxTlvSegmentBytes   = 243U;

// Bluetooth HIDP (HID Profile over L2CAP) constants for keyboard/mouse coexistence
constexpr uint16_t kHidpPsmControl      = 0x0011U;
constexpr uint16_t kHidpPsmInterrupt    = 0x0013U;
constexpr uint8_t  kHidpDataInput       = 0xA1U; // DATA | INPUT

// ---------------------------------------------------------------------------
// QCA IBS (In-Band Sleep) State Machine
// ---------------------------------------------------------------------------
enum class IbsState : uint8_t {
    Asleep = 0,
    Waking,
    Awake,
};

struct IbsController {
    IbsState txState = IbsState::Awake;
    IbsState rxState = IbsState::Awake;
    uint32_t wakeIndsSent = 0;
    uint32_t wakeAcksRecv = 0;
    uint32_t sleepIndsRecv = 0;

    // Handle a single incoming IBS byte; returns optional reply byte (0 = none).
    uint8_t onRxByte(uint8_t b) {
        if (b == kIbsSleepInd) {
            rxState = IbsState::Asleep;
            ++sleepIndsRecv;
            return 0U;
        }
        if (b == kIbsWakeInd) {
            rxState = IbsState::Awake;
            return kIbsWakeAck;
        }
        if (b == kIbsWakeAck) {
            if (txState == IbsState::Waking) {
                txState = IbsState::Awake;
                ++wakeAcksRecv;
            }
            return 0U;
        }
        return 0U;
    }

    // Request TX wake-up if currently asleep; returns kIbsWakeInd if caller must emit it.
    uint8_t prepareTx() {
        if (txState == IbsState::Asleep) {
            txState = IbsState::Waking;
            ++wakeIndsSent;
            return kIbsWakeInd;
        }
        return 0U;
    }

    uint8_t enterTxSleep() {
        if (txState == IbsState::Awake) {
            txState = IbsState::Asleep;
            return kIbsSleepInd;
        }
        return 0U;
    }
};

// ---------------------------------------------------------------------------
// QCA WCN6855 Version Info & Boot / Firmware State Machine
// ---------------------------------------------------------------------------
struct QcaSocVersion {
    uint32_t productId = 0;
    uint16_t patchVer = 0;
    uint16_t romVer = 0;
    uint32_t socId = 0;
};

// Three H4 Command Complete events in request order, with no padding.
struct LocalEvents {uint8_t data[15+15+14]{};};
struct LocalInfo {
    uint16_t opcode=0, revision=0, manufacturer=0, aclBytes=0, aclPackets=0;
    uint8_t hci=0, lmp=0, status=0xff, completed=0;
    bool le=false, classic=false;
};

enum class BtStatus : int {
    Ok = 0,
    InvalidArg = -1,
    UartError = -2,
    BadResponse = -3,
    BaudSwitchFailed = -4,
    FirmwareRejected = -5,
    ResetFailed = -6,
};

// UartTransport concept:
//   bool changeRate(const uint8_t *,size_t,void (*)(unsigned));
//   bool writeBytes(const uint8_t *data, size_t len);
//   bool readBytes(uint8_t *out, size_t len);
template <typename UartTransport>
class Wcn6855BtDriver {
public:
    explicit Wcn6855BtDriver(UartTransport &uart) : uart_(uart) {}

    BtStatus probeSocVersion(QcaSocVersion &out) {
        out = {};
        const uint8_t cmd[5] = {
            kH4Command,
            uint8_t(kEdlPatchCmdOpcode & 0xffU),
            uint8_t(kEdlPatchCmdOpcode >> 8),
            1U,
            kEdlPatchVerReqCmd,
        };
        if (!sendH4(cmd, sizeof(cmd))) return BtStatus::UartError;

        uint8_t hdr[3]{};
        if (!readH4EventHeader(hdr)) return BtStatus::UartError;
        // gaokun3-linux fc0dc32e1 btqca.c:qca_read_soc_version and
        // QcaBluetooth 2e10ce0cb32 qbt_core.c:qbt_command. WCN6855 returns
        // Command Complete, with a three-byte EDL prefix after ncmd/opcode.
        uint8_t body[3 + 3 + 12]{};
        if (hdr[1] != kEdlCmdCompleteEvt || hdr[2] != sizeof(body)) {
            return BtStatus::BadResponse;
        }
        if (!uart_.readBytes(body, sizeof(body))) return BtStatus::UartError;
        if (body[1] != cmd[1] || body[2] != cmd[2] ||
            body[3] != 0U || body[4] != kEdlPatchVerResEvt) return BtStatus::BadResponse;
        QcaSocVersion version{};
        memcpy(&version.productId, body + 6U, 4U);
        memcpy(&version.patchVer,  body + 10U, 2U);
        memcpy(&version.romVer,    body + 12U, 2U);
        memcpy(&version.socId,     body + 14U, 4U);
        if (!version.romVer || !version.socId) return BtStatus::BadResponse;
        out = version;
        return BtStatus::Ok;
    }

    BtStatus setOperatingBaud(void (*pauseMs)(unsigned), unsigned &event) {
        const uint8_t cmd[]={kH4Command,uint8_t(kEdlSetBaudOpcode&255),
                            uint8_t(kEdlSetBaudOpcode>>8),1,kQcaBaud3000000};
        event=0;
        if(!pauseMs || !uart_.changeRate(cmd,sizeof(cmd),pauseMs))return BtStatus::BaudSwitchFailed;
        // The response, if present, is a framed H4 event at the new rate.
        // A silent ROM is allowed only with a subsequent full identity check.
        for(unsigned i=0;i<100 && !uart_.pendingRx();++i)pauseMs(1);
        if(!uart_.pendingRx())return BtStatus::Ok;
        uint8_t hdr[3]{},body[16]{};
        if(!uart_.readBytes(hdr,sizeof(hdr)) || hdr[0]!=4)return BtStatus::BadResponse;
        event=unsigned(hdr[1])<<8 | hdr[2];
        if(!hdr[2] || hdr[2]>sizeof(body) || !uart_.readBytes(body,hdr[2]))return BtStatus::BadResponse;
        if(hdr[1]==kEdlCmdCompleteEvt && hdr[2]==4) {
            event=unsigned(body[0])<<24 | unsigned(body[1])<<16 | unsigned(body[2])<<8 | body[3];
            // FC48 is vendor-specific. Confirm the speed with a fresh ROM
            // query, not by interpreting the final byte as generic HCI status.
            if(body[0] && body[1]==cmd[1] && body[2]==cmd[2] && body[3]<=1)
                return BtStatus::Ok;
        }
        if(hdr[1]==kEdlVendorEventCode && body[0]==kEdlSetBaudRspEvt)return BtStatus::Ok;
        return BtStatus::BadResponse;
    }

    // Download a QCA TLV firmware or NVM image in <= 243-byte EDL segments.
    BtStatus downloadTlvImage(const uint8_t *image, size_t imageBytes, uint32_t &outSegments, void (*pauseMs)(unsigned)=nullptr, size_t baudOffset=0) {
        outSegments = 0U;
        if (!image || imageBytes <= 4U) return BtStatus::InvalidArg;
        const size_t declared = size_t(image[1]) | (size_t(image[2]) << 8)
                                | (size_t(image[3]) << 16);
        if (declared != imageBytes - 4U) return BtStatus::InvalidArg;
        // WCN6855 TLV patch and NVM. Only select a response policy we can
        // consume fully. The board-specific NVM must be prepared by the caller.
        const bool patch = image[0] == 1U;
        if ((patch && imageBytes < 28U) || (!patch && image[0] != 2U))
            return BtStatus::InvalidArg;
        const unsigned mode = patch ? image[14] : 0U;
        if (mode != 0U && mode != 3U) return BtStatus::InvalidArg;

        if(baudOffset && (patch || baudOffset>=imageBytes || image[baudOffset]!=kQcaBaud115200))
            return BtStatus::InvalidArg;
        size_t offset = 0U;
        uint8_t pkt[4U + 2U + kMaxTlvSegmentBytes]{};
        while (offset < imageBytes) {
            const size_t rem = imageBytes - offset;
            const size_t seg = rem > kMaxTlvSegmentBytes ? kMaxTlvSegmentBytes : rem;
            pkt[0] = kH4Command;
            pkt[1] = uint8_t(kEdlPatchCmdOpcode & 0xffU);
            pkt[2] = uint8_t(kEdlPatchCmdOpcode >> 8);
            pkt[3] = uint8_t(seg + 2U);
            pkt[4] = kEdlPatchTlvReqCmd;
            pkt[5] = uint8_t(seg);
            memcpy(pkt + 6U, image + offset, seg);
            if(baudOffset && baudOffset>=offset && baudOffset-offset<seg)
                pkt[6U+baudOffset-offset]=kQcaBaud3000000;

            if (!sendH4(pkt, 6U + seg)) return BtStatus::UartError;

            // WCN6855 uses Command Complete with the echoed opcode and
            // EDL subcommand. Mode 3 suppresses all but the final event.
            if (mode == 0U || rem == seg) {
                uint8_t hdr[3]{}, body[5]{};
                if (!readH4EventHeader(hdr)) return BtStatus::UartError;
                if (hdr[1] != kEdlCmdCompleteEvt || hdr[2] != sizeof(body))
                    return BtStatus::BadResponse;
                if (!uart_.readBytes(body, sizeof(body))) return BtStatus::UartError;
                if (body[1] != pkt[1] || body[2] != pkt[2] || body[4] != pkt[4])
                    return BtStatus::BadResponse;
                if (body[3] != 0U) return BtStatus::FirmwareRejected;
            }
            offset += seg;
            ++outSegments;
            if (pauseMs && !(outSegments%4u)) pauseMs(1);
        }
        return BtStatus::Ok;
    }

    // Only informational commands. Do not enable scan, advertising or connections.
    BtStatus inspectLocal(LocalInfo &out,LocalEvents *events=nullptr) {
        if(events)*events={};
        out={};
        for(unsigned i=0;i<3;++i) {
            auto rc=inspectNext(out,events);
            if(rc!=BtStatus::Ok)return rc;
        }
        return BtStatus::Ok;
    }

    BtStatus inspectNext(LocalInfo &out,LocalEvents *events) {
        uint8_t buf[8]{};
        if(out.completed==0) {
            auto rc=readInfo<0x1001,8>(out,buf,events?events->data:nullptr);
            if(rc!=BtStatus::Ok)return rc;
            out.hci=buf[0];
            out.revision=word(buf+1);
            out.lmp=buf[3];
            out.manufacturer=word(buf+4);
            return BtStatus::Ok;
        }
        if(out.completed==1) {
            auto rc=readInfo<0x1003,8>(out,buf,events?events->data+15:nullptr);
            if(rc!=BtStatus::Ok)return rc;
            out.classic=!(buf[4]&0x20u);
            out.le=(buf[4]&0x40u)!=0;
            return BtStatus::Ok;
        }
        if(out.completed!=2)return BtStatus::BadResponse;
        auto rc=readInfo<0x1005,7>(out,buf,events?events->data+30:nullptr);
        if(rc!=BtStatus::Ok)return rc;
        out.aclBytes=word(buf);
        out.aclPackets=word(buf+3);
        if(out.classic && (!out.aclBytes || !out.aclPackets))return BtStatus::BadResponse;
        return BtStatus::Ok;
    }

    BtStatus hciReset() {
        const uint8_t cmd[4] = {
            kH4Command,
            uint8_t(kHciOpReset & 0xffU),
            uint8_t(kHciOpReset >> 8),
            0U,
        };
        if (!sendH4(cmd, sizeof(cmd))) return BtStatus::UartError;

        uint8_t hdr[3]{};
        if (!readH4EventHeader(hdr)) return BtStatus::UartError;
        if (hdr[1] != kEdlCmdCompleteEvt || hdr[2] < 4U || hdr[2] > 32U) {
            return BtStatus::ResetFailed;
        }
        uint8_t body[32]{};
        if (!uart_.readBytes(body, hdr[2])) return BtStatus::UartError;
        const uint16_t op = uint16_t(body[1]) | (uint16_t(body[2]) << 8);
        if (op != kHciOpReset || body[3] != 0U) return BtStatus::ResetFailed;
        return BtStatus::Ok;
    }

    // Parse an incoming HCI ACL packet carrying an L2CAP HIDP Input report
    // (for Bluetooth keyboard/mouse coexistence).
    static bool extractHidpInputReport(const uint8_t *aclPkt, size_t aclLen,
                                       uint16_t expectedInterruptCid,
                                       const uint8_t *&outReport, size_t &outReportLen) {
        outReport = nullptr;
        outReportLen = 0U;
        // H4(1) + ACL hdr(4) + L2CAP hdr(4) + HIDP hdr(1) = 10 bytes minimum
        if (!aclPkt || aclLen < 10U || aclPkt[0] != kH4AclData) return false;
        const uint16_t aclPayloadLen = uint16_t(aclPkt[3]) | (uint16_t(aclPkt[4]) << 8);
        if (aclLen < 5U + aclPayloadLen || aclPayloadLen < 5U) return false;

        const uint16_t l2Len = uint16_t(aclPkt[5]) | (uint16_t(aclPkt[6]) << 8);
        const uint16_t l2Cid = uint16_t(aclPkt[7]) | (uint16_t(aclPkt[8]) << 8);
        if (l2Cid != expectedInterruptCid || l2Len < 2U || 4U + l2Len > aclPayloadLen) {
            return false;
        }
        if (aclPkt[9] != kHidpDataInput) return false;

        outReport = aclPkt + 10U;
        outReportLen = l2Len - 1U;
        return true;
    }

    IbsController &ibs() { return ibs_; }

private:
    static uint16_t word(const uint8_t *p) {
        return uint16_t(p[0]) | (uint16_t(p[1])<<8);
    }
    template<uint16_t Op, unsigned N>
    BtStatus readInfo(LocalInfo &out, uint8_t (&buf)[8],uint8_t *event) {
        static_assert(N<=sizeof(buf));
        out.opcode=Op;
        out.status=0xff;
        const uint8_t cmd[]={kH4Command,uint8_t(Op),uint8_t(Op>>8),0};
        uint8_t hdr[3]{}, body[4+N]{};
        if(!sendH4(cmd,sizeof(cmd)) || !readH4EventHeader(hdr))return BtStatus::UartError;
        if(hdr[1]!=kEdlCmdCompleteEvt || (hdr[2]!=sizeof(body) && hdr[2]!=4u))
            return BtStatus::BadResponse;
        if(!uart_.readBytes(body,hdr[2]))return BtStatus::UartError;
        if(word(body+1)!=Op)return BtStatus::BadResponse;
        out.status=body[3];
        if(out.status || !body[0] || hdr[2]!=sizeof(body))return BtStatus::BadResponse;
        for(unsigned i=0;i<N;++i)buf[i]=body[4+i];
        if(event) {
            memcpy(event,hdr,sizeof(hdr));
            memcpy(event+sizeof(hdr),body,sizeof(body));
        }
        ++out.completed;
        return BtStatus::Ok;
    }

    bool sendH4(const uint8_t *data, size_t len) {
        const uint8_t wake = ibs_.prepareTx();
        if (wake != 0U) {
            if (!uart_.writeBytes(&wake, 1U)) return false;
            uint8_t ack = 0U;
            if (!uart_.readBytes(&ack, 1U)) return false;
            (void)ibs_.onRxByte(ack);
            if (ibs_.txState != IbsState::Awake) return false;
        }
        return uart_.writeBytes(data, len);
    }

    bool readH4EventHeader(uint8_t (&hdr)[3]) {
        // Consume any interleaved IBS control bytes before the 0x04 H4 indicator.
        for (unsigned guard = 0; guard < 16U; ++guard) {
            uint8_t b = 0U;
            if (!uart_.readBytes(&b, 1U)) return false;
            if (b == kIbsSleepInd || b == kIbsWakeInd || b == kIbsWakeAck) {
                const uint8_t reply = ibs_.onRxByte(b);
                if (reply != 0U && !uart_.writeBytes(&reply, 1U)) return false;
                continue;
            }
            if (b != kH4Event) return false;
            hdr[0] = b;
            return uart_.readBytes(hdr + 1U, 2U);
        }
        return false;
    }

    UartTransport &uart_;
    IbsController ibs_{};
};

} // namespace gaokun::bt
