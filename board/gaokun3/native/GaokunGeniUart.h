// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunGeniUart.h: SC8280XP QUP0 SE2 Qualcomm GENI UART FIFO/PIO transport
// implementing the UartTransport interface consumed by GaokunBtQca.h.
//
// Grounded in:
//   - .local/refs/QcaBluetooth-latest/src/qbt_geni_regs.h
//   - .local/refs/gaokun3-linux/drivers/tty/serial/qcom_geni_serial.c
//   - board/gaokun3/native/GaokunGeniSpi.h (QUP0 SE FIFO safety contract)
//
// Hard Safety Invariants:
//   - Strictly FIFO/PIO mode ONLY: zero SE DMA, zero GPI DMA, zero apps_smmu access.
//   - Never writes to GPIO 133 (BT_EN) or GPIO 134 (WLAN_EN).
//   - Verifies GENI protocol == UART (2), FIFO enabled, and idle SE before mutation.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::bt {

// Verified QUPv3 GENI UART register offsets (qbt_geni_regs.h & qcom_geni_serial.c).
namespace geni_uart {
constexpr uint32_t kForceDefault   = 0x020u;
constexpr uint32_t kOutputCtrl     = 0x024u;
constexpr uint32_t kCgcCtrl        = 0x028u;
constexpr uint32_t kStatus         = 0x040u;
constexpr uint32_t kSerMClkCfg     = 0x048u;
constexpr uint32_t kSerSClkCfg     = 0x04cu;
constexpr uint32_t kIfDisableRo    = 0x064u;
constexpr uint32_t kFwRevRo        = 0x068u;
constexpr uint32_t kClkSel         = 0x07cu;
constexpr uint32_t kLoopback       = 0x22cu;
constexpr uint32_t kByteGran       = 0x254u;
constexpr uint32_t kDmaModeEn      = 0x258u;
constexpr uint32_t kTxTransCfg     = 0x25cu;
constexpr uint32_t kTxPack0        = 0x260u;
constexpr uint32_t kTxPack1        = 0x264u;
constexpr uint32_t kTxWordLen      = 0x268u;
constexpr uint32_t kTxStopBitLen   = 0x26cu;
constexpr uint32_t kTxTransLen     = 0x270u;
constexpr uint32_t kRxTransCfg     = 0x280u;
constexpr uint32_t kRxPack0        = 0x284u;
constexpr uint32_t kRxPack1        = 0x288u;
constexpr uint32_t kRxWordLen      = 0x28cu;
constexpr uint32_t kRxStaleCnt     = 0x294u;
constexpr uint32_t kTxParityCfg    = 0x2a4u;
constexpr uint32_t kRxParityCfg    = 0x2a8u;
constexpr uint32_t kManualRfr      = 0x2acu;
constexpr uint32_t kMCmd0          = 0x600u;
constexpr uint32_t kMCmdCtrl       = 0x604u;
constexpr uint32_t kMIrqStatus     = 0x610u;
constexpr uint32_t kMIrqEn         = 0x614u;
constexpr uint32_t kMIrqClear      = 0x618u;
constexpr uint32_t kSCmd0          = 0x630u;
constexpr uint32_t kSCmdCtrl       = 0x634u;
constexpr uint32_t kSIrqStatus     = 0x640u;
constexpr uint32_t kSIrqEn         = 0x644u;
constexpr uint32_t kSIrqClear      = 0x648u;
constexpr uint32_t kTxFifo0        = 0x700u;
constexpr uint32_t kRxFifo0        = 0x780u;
constexpr uint32_t kTxFifoStatus   = 0x800u;
constexpr uint32_t kRxFifoStatus   = 0x804u;
constexpr uint32_t kTxWatermark    = 0x80cu;
constexpr uint32_t kRxWatermark    = 0x810u;
constexpr uint32_t kRxRfrWatermark = 0x814u;
constexpr uint32_t kSeGsiEventEn   = 0xe18u;
constexpr uint32_t kSeIrqEn        = 0xe1cu;
constexpr uint32_t kSeHwParam0     = 0xe24u;
constexpr uint32_t kSeHwParam1     = 0xe28u;
constexpr uint32_t kSeDmaDebug0    = 0xe40u;

constexpr uint32_t kProtoUart      = 2u;
constexpr uint32_t kFifoIfDisable  = 1u << 0;
constexpr uint32_t kStatusMActive  = 1u << 0;
constexpr uint32_t kStatusSActive  = 1u << 12;
constexpr uint32_t kDmaBusy        = (1u << 0) | (1u << 1);

constexpr uint32_t kCmdStartTx     = 1u << 27; // UART_START_TX
constexpr uint32_t kCmdStartRx     = 1u << 27; // UART_START_READ
constexpr uint32_t kCmdCancel      = 1u << 2;
constexpr uint32_t kCmdAbort       = 1u << 1;

constexpr uint32_t kMIrqCmdDone    = 1u << 0;
constexpr uint32_t kMIrqCancelDone = 1u << 4;
constexpr uint32_t kMIrqAbortDone  = 1u << 5;
constexpr uint32_t kMIrqErrors     = (1u << 1) | (1u << 2) | (1u << 3);

constexpr uint32_t kSIrqCancelDone = 1u << 4;
constexpr uint32_t kSIrqAbortDone  = 1u << 5;
constexpr uint32_t kSIrqRxBreak    = (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12);

constexpr uint32_t kRxFifoLast     = 1u << 31;
constexpr uint32_t kRxFifoWcMask   = 0x1ffffffu;
constexpr uint32_t kTxFifoWcMask   = 0x0fffffffu;

// Manual RFR control (qcom_geni_serial.c / qbt_geni_regs.h).
constexpr uint32_t kRfrDisable     = 0x80000002u; // Deassert RFR (pause peer TX)
constexpr uint32_t kRfrAuto        = 0x00000000u; // Hardware auto-RFR flow control

// 4-byte little-endian FIFO packing (8 bits per byte, 4 bytes per 32-bit word).
// Each 10-bit vector encodes start[9:5], direction[4], length-1[3:1], stop[0].
// The low byte goes first and only the fourth vector ends the word.
constexpr uint32_t packByte(unsigned byte) {
    return ((byte * 8u) << 5) | (7u << 1) | (byte == 3u ? 1u : 0u);
}
constexpr uint32_t kPack4x8Cfg0    = packByte(0) | (packByte(1) << 10);
constexpr uint32_t kPack4x8Cfg1    = packByte(2) | (packByte(3) << 10);
constexpr uint32_t kClkEnableBit   = 1u << 0;
constexpr uint32_t kClkDivShift    = 4u;
constexpr uint32_t kClkDivMask     = 0xfffu;
constexpr uint32_t kUartOversample = 16u;
} // namespace geni_uart

struct GeniUartInfo {
    uint32_t fwRev = 0;
    uint32_t protocol = 0;
    uint32_t ifDisable = 0;
    uint32_t dmaModeEn = 0;
    uint32_t txFifoDepth = 0;
    uint32_t rxFifoDepth = 0;
    uint32_t fifoWidthBits = 0;
};

// Polled FIFO/PIO GENI UART2 transport compatible with Wcn6855BtDriver<UartTransport>.
// Bus requires:
//   uint32_t read(uint32_t off) const;
//   void write(uint32_t off, uint32_t val);
//   void delayUs(unsigned us);
//   bool setRootClock(uint32_t targetBaud, uint32_t &outRootHz);
template <typename Bus>
class GeniUart2Transport {
public:
    explicit GeniUart2Transport(Bus &bus, unsigned pollLimit = 20000u)
        : bus_(bus), pollLimit_(pollLimit) {}

    // Inspect and initialize GENI UART2 strictly in FIFO/PIO mode (no DMA).
    // Returns nullptr on success or a static diagnostic reason string.
    const char *initFifo(uint32_t initialBaud = 115200u, bool loopback = false, bool deferRx = false) {
        using namespace geni_uart;
        if (rxStarted_) return "rx-owned";
        info_ = {};
        ready_ = false;
        rxBufLen_ = 0u;
        rxBufPos_ = 0u;

        info_.fwRev = bus_.read(kFwRevRo);
        info_.ifDisable = bus_.read(kIfDisableRo);
        info_.dmaModeEn = bus_.read(kDmaModeEn);
        const uint32_t status = bus_.read(kStatus);
        const uint32_t gsi = bus_.read(kSeGsiEventEn);
        const uint32_t dmaDbg = bus_.read(kSeDmaDebug0);
        if (info_.fwRev == 0xffffffffu || info_.ifDisable == 0xffffffffu ||
            info_.dmaModeEn == 0xffffffffu || status == 0xffffffffu || gsi == 0xffffffffu || dmaDbg == 0xffffffffu) {
            return "unclocked";
        }
        info_.protocol = (info_.fwRev >> 8) & 0xffu;
        if (info_.protocol != kProtoUart) return "not-uart";
        if ((info_.dmaModeEn & 1u) || gsi) return "other-transport";
        if (info_.ifDisable & kFifoIfDisable) return "fifo-disabled";
        if (dmaDbg & kDmaBusy) return "dma-active";
        if (status & (kStatusMActive | kStatusSActive)) return "se-busy";

        const uint32_t p0 = bus_.read(kSeHwParam0);
        const uint32_t p1 = bus_.read(kSeHwParam1);
        if (p0 == 0xffffffffu || p1 == 0xffffffffu) return "unclocked";
        info_.txFifoDepth = (p0 >> 16) & 0x3fu;
        info_.fifoWidthBits = (p0 >> 24) & 0x3fu;
        info_.rxFifoDepth = (p1 >> 16) & 0x3fu;
        if (info_.txFifoDepth < 4u || info_.rxFifoDepth < 4u || info_.fifoWidthBits != 32u) {
            return "bad-fifo";
        }

        if ((bus_.read(kTxFifoStatus) & kTxFifoWcMask) ||
            (bus_.read(kRxFifoStatus) & kRxFifoWcMask)) return "fifo-not-empty";
        // Do not take over DMA or GSI from a previous owner.
        bus_.write(kSeIrqEn, 0u);
        if (bus_.read(kSeGsiEventEn) || (bus_.read(kDmaModeEn) & 1u) ||
            (bus_.read(kSeDmaDebug0) & kDmaBusy) ||
            (bus_.read(kStatus) & (kStatusMActive | kStatusSActive))) {
            return "fifo-not-idle";
        }

        bus_.write(kForceDefault, 1u);
        bus_.write(kCgcCtrl, bus_.read(kCgcCtrl) | 0x7fu);
        bus_.write(kOutputCtrl, 0x7fu);
        bus_.write(kMIrqEn, 0u);
        bus_.write(kSIrqEn, 0u);
        bus_.write(kMIrqClear, 0xffffffffu);
        bus_.write(kSIrqClear, 0xffffffffu);

        // Configure 8N1 UART with hardware CTS/RTS flow control and 4B FIFO packing.
        bus_.write(kLoopback, loopback ? 3u : 0u);
        bus_.write(kByteGran, 0u);
        bus_.write(kTxTransCfg, loopback ? 2u : 0u); // Only ignore CTS in loopback.
        bus_.write(kTxWordLen, 8u);
        bus_.write(kTxStopBitLen, 0u);        // 1 stop bit
        bus_.write(kTxParityCfg, 0u);
        bus_.write(kTxPack0, kPack4x8Cfg0);
        bus_.write(kTxPack1, kPack4x8Cfg1);

        bus_.write(kRxTransCfg, 0u);
        bus_.write(kRxWordLen, 8u);
        bus_.write(kRxParityCfg, 0u);
        bus_.write(kRxPack0, kPack4x8Cfg0);
        bus_.write(kRxPack1, kPack4x8Cfg1);
        bus_.write(kRxStaleCnt, 16u * 10u);   // 10 bit-times stale flush
        bus_.write(kTxWatermark, 1u);
        bus_.write(kRxWatermark, 1u);
        bus_.write(kRxRfrWatermark, info_.rxFifoDepth > 2u ? info_.rxFifoDepth - 2u : 1u);

        if (!configureClock(initialBaud)) return "baud-failed";

        if (deferRx) return nullptr;
        return startRx();
    }

    const char *startRx() {
        using namespace geni_uart;
        if (rxStarted_ || !baud_ || (bus_.read(kStatus)&kStatusSActive))return "rx-busy";
        // The disconnected pad reads low during power-up. Do not sample it
        // until the controller has had time to assert its TX idle level.
        bus_.write(kManualRfr, kRfrAuto);
        bus_.write(kSCmd0, kCmdStartRx);
        rxStarted_ = true;
        for (unsigned i = 0; i < pollLimit_; ++i) {
            const uint32_t statusNow = bus_.read(kStatus);
            if (statusNow == 0xffffffffu) return "rx-unreadable";
            if (statusNow & kStatusSActive) {
                ready_ = true;
                return nullptr;
            }
            bus_.delayUs(1);
        }
        return "rx-start-timeout";
    }

    // Always call before releasing the SE2 clock, including init failures.
    // Do not cancel an engine we never started. False means keep its clock on.
    bool stopFifo() {
        using namespace geni_uart;
        ready_ = false;
        if (!rxStarted_) return true;
        const uint32_t status = bus_.read(kStatus);
        if (status == 0xffffffffu || (status & kStatusMActive)) return false;
        bus_.write(kManualRfr, kRfrDisable);
        for (unsigned phase = 0; phase < 2; ++phase) {
            const uint32_t state = bus_.read(kStatus);
            if (state == 0xffffffffu || (state & kStatusMActive)) return false;
            if (!(state & kStatusSActive)) break;
            bus_.write(kSCmdCtrl, phase ? kCmdAbort : kCmdCancel);
            for (unsigned i = 0; i < 500; ++i) {
                const uint32_t active = bus_.read(kStatus);
                if (active == 0xffffffffu) return false;
                if (!(active & kStatusSActive)) break;
                bus_.delayUs(1);
            }
        }
        if (bus_.read(kStatus) & (kStatusMActive | kStatusSActive)) return false;
        bus_.write(kSIrqClear,kSIrqCancelDone | kSIrqAbortDone);
        rxStarted_ = false;
        return true;
    }

    bool changeRate(const uint8_t *cmd, size_t len, void (*pauseMs)(unsigned)) {
        using namespace geni_uart;
        if (!ready_ || !pauseMs || baud_!=115200 || pendingRx() || rxErrors_ ||
            bus_.read(kManualRfr)!=kRfrAuto || bus_.read(kTxTransCfg)!=0 ||
            (bus_.read(kStatus)&(kStatusSActive|kStatusMActive))!=kStatusSActive ||
            info_.rxFifoDepth!=32 || bus_.read(kSerMClkCfg)!=0x41 ||
            bus_.read(kSerSClkCfg)!=0x41)return false;
        // Suppress the new-rate event until both sides of GENI are clocked.
        bus_.write(kManualRfr,kRfrDisable);
        const auto rfr=bus_.read(kManualRfr);
        bool ok=(rfr==kRfrDisable || rfr==0x80000000u) &&
                !pendingRx() && writeBytes(cmd,len);
        if(ok) {
            pauseMs(3);
            ok=!(bus_.read(kStatus)&kStatusMActive) && !(bus_.read(kTxFifoStatus)&kTxFifoWcMask) &&
                configureClock(3000000u) && bus_.read(kSerMClkCfg)==0x11 &&
                bus_.read(kSerSClkCfg)==0x11;
            if(ok) {
                // Leave 48 bytes of margin for peer flow control at 3 Mbaud.
                bus_.write(kRxRfrWatermark,20);
                ok=bus_.read(kRxRfrWatermark)==20;
            }
        }
        bus_.write(kManualRfr,kRfrAuto);
        return ok && bus_.read(kManualRfr)==kRfrAuto;
    }

    bool writeBytes(const uint8_t *data, size_t len) {
        using namespace geni_uart;
        if (!ready_ || !data || len == 0u || len > 0xffffffu) return false;
        if (bus_.read(kStatus) & kStatusMActive) return false;

        bus_.write(kMIrqClear, 0xffffffffu);
        bus_.write(kTxTransLen, static_cast<uint32_t>(len));
        bus_.write(kMCmd0, kCmdStartTx);

        size_t sent = 0u;
        for (unsigned iter = 0u; iter < pollLimit_; ++iter) {
            bool progressed = false;
            if (sent < len) {
                const uint32_t used = bus_.read(kTxFifoStatus) & kTxFifoWcMask;
                if (used < info_.txFifoDepth) {
                    const uint32_t avail = info_.txFifoDepth - used;
                    for (uint32_t w = 0u; w < avail && sent < len; ++w) {
                        uint32_t word = 0u;
                        const size_t chunk = (len - sent < 4u) ? (len - sent) : 4u;
                        for (size_t b = 0u; b < chunk; ++b) {
                            word |= uint32_t(data[sent++]) << (b * 8u);
                        }
                        bus_.write(kTxFifo0, word);
                        progressed = true;
                    }
                }
            }
            const uint32_t irq = bus_.read(kMIrqStatus);
            if (irq & kMIrqErrors) {
                bus_.write(kMIrqClear, irq);
                cancelMaster();
                return false;
            }
            if (irq & kMIrqCmdDone) {
                bus_.write(kMIrqClear, irq);
                return sent == len;
            }
            if (!progressed) bus_.delayUs(1u);
        }
        cancelMaster();
        return false;
    }

    bool pendingRx() {
        using namespace geni_uart;
        return ready_ && (rxBufPos_<rxBufLen_ || (bus_.read(kRxFifoStatus)&kRxFifoWcMask) ||
                          (bus_.read(kSIrqStatus)&kSIrqRxBreak));
    }

    bool readBytes(uint8_t *out, size_t len) {
        using namespace geni_uart;
        if (!ready_ || !out || len == 0u) return false;
        size_t got = 0u;
        for (unsigned iter = 0u; iter < pollLimit_ && got < len; ++iter) {
            // Drain staged bytes from any previous 4-byte FIFO word first.
            while (rxBufPos_ < rxBufLen_ && got < len) {
                out[got++] = rxBuf_[rxBufPos_++];
            }
            // Reuse the staging buffer as soon as its last byte is consumed.
            // Returning before resetting these indices loses tails on split reads.
            if (rxBufPos_ == rxBufLen_) rxBufPos_ = rxBufLen_ = 0u;
            if (got == len) return true;

            const uint32_t sirq = bus_.read(kSIrqStatus);
            if (sirq & kSIrqRxBreak) {
                rxErrors_ |= sirq;
                bus_.write(kSIrqClear, sirq);
                return false;
            }
            const uint32_t rxStat = bus_.read(kRxFifoStatus);
            const uint32_t wc = rxStat & kRxFifoWcMask;
            const bool hasLast = (rxStat & kRxFifoLast) != 0u;
            const uint32_t lastValid = (rxStat >> 28) & 0x7u;
            if (wc > info_.rxFifoDepth || (hasLast && lastValid > 4u)) return false;
            if (wc == 0u) {
                bus_.delayUs(1u);
                continue;
            }
            for (uint32_t w = 0u; w < wc; ++w) {
                const uint32_t word = bus_.read(kRxFifo0);
                uint32_t nbytes = 4u;
                if (hasLast && (w + 1u == wc) && lastValid > 0u && lastValid <= 4u) {
                    nbytes = lastValid;
                }
                for (uint32_t b = 0u; b < nbytes; ++b) {
                    const uint8_t byte = static_cast<uint8_t>((word >> (b * 8u)) & 0xffu);
                    if (got < len) {
                        out[got++] = byte;
                    } else if (rxBufLen_ < sizeof(rxBuf_)) {
                        rxBuf_[rxBufLen_++] = byte;
                    }
                }
                if (got == len) break;
            }
        }
        return got == len;
    }

    const GeniUartInfo &info() const { return info_; }
    uint32_t baud() const { return baud_; }
    uint32_t clkDiv() const { return clkDiv_; }
    uint32_t rxErrors() const {return rxErrors_;}
    bool ready() const { return ready_; }

private:
    bool configureClock(uint32_t targetBaud) {
        using namespace geni_uart;
        uint32_t rootHz = 0u;
        if (!bus_.setRootClock(targetBaud, rootHz) || rootHz == 0u) return false;
        const uint64_t denom = uint64_t(targetBaud) * kUartOversample;
        if (denom == 0u || rootHz < denom) return false;
        uint32_t div = static_cast<uint32_t>((uint64_t(rootHz) + denom / 2u) / denom);
        if (div == 0u || div > kClkDivMask) return false;
        // Refuse a root clock that cannot generate the requested baud within 2%.
        const uint64_t expected = denom * div;
        const uint64_t error = rootHz > expected ? rootHz - expected : expected - rootHz;
        if (error * 50u > expected) return false;
        const uint32_t cfg = ((div & kClkDivMask) << kClkDivShift) | kClkEnableBit;
        bus_.write(kClkSel, 0u);
        bus_.write(kSerMClkCfg, cfg);
        bus_.write(kSerSClkCfg, cfg);
        baud_ = targetBaud;
        clkDiv_ = div;
        return true;
    }

    void cancelMaster() {
        using namespace geni_uart;
        bus_.write(kMCmdCtrl, kCmdCancel);
        for (unsigned i = 0u; i < 64u; ++i) {
            if (bus_.read(kMIrqStatus) & kMIrqCancelDone) break;
            bus_.delayUs(1u);
        }
        if (bus_.read(kStatus) & kStatusMActive) {
            bus_.write(kMCmdCtrl, kCmdAbort);
            for (unsigned i = 0u; i < 64u; ++i) {
                if (bus_.read(kMIrqStatus) & kMIrqAbortDone) break;
                bus_.delayUs(1u);
            }
        }
        bus_.write(kMIrqClear, 0xffffffffu);
    }

    Bus &bus_;
    unsigned pollLimit_;
    GeniUartInfo info_{};
    uint32_t baud_ = 0u;
    uint32_t clkDiv_ = 0u;
    bool ready_ = false;
    uint32_t rxErrors_=0;
    bool rxStarted_ = false;
    uint8_t rxBuf_[16]{};
    size_t rxBufPos_ = 0u;
    size_t rxBufLen_ = 0u;
};

} // namespace gaokun::bt
