// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunGeniSpi.h: QUP0 SE6 Qualcomm GENI SPI FIFO/PIO probe & polled transfer
// engine for Huawei MateBook E Go (SC8280XP) HX83121A touch evaluation.
//
// Safety contract (ROADMAP §7 & AGENT_BOARD §2):
//   - Strictly FIFO/PIO mode ONLY: zero GPI DMA, zero SE DMA, zero apps_smmu access.
//   - Never writes SE_DMA_* (0xc30..0xd58) or SE_GSI_EVENT_EN (0xe18) enable bits.
//   - Read-only survey (`probeReadOnly`) performs zero MMIO writes.
#pragma once
#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL) || defined(GK3_MAIN)
#include <sys/systm.h>
#else
#include <stdio.h>
#endif
#include <string.h>

namespace GaokunGeniSpi {

// SC8280XP QUP0 wrapper & SE6 physical MMIO windows (verified against
// GaokunBluetooth.cpp kQup0Base=0x009C0000 / kUart2Base=0x00988000 and
// GaokunI2cTouch.cpp kI2c4Base=0x00990000 -> stride 0x4000 -> SE6=0x00998000).
constexpr uint32_t kQup0WrapperBase = 0x009C0000U;
constexpr uint32_t kQup0Se6Base     = 0x00998000U;
constexpr uint32_t kMapSize         = 0x00004000U;

// TLMM GPIOs for QUP0 SE6 / HX83121A SPI (verified in Himax/GaokunSpi.cpp).
constexpr uint32_t kGpioMiso = 154U;
constexpr uint32_t kGpioMosi = 155U;
constexpr uint32_t kGpioClk  = 156U;
constexpr uint32_t kGpioCs   = 157U;
constexpr uint32_t kGpioMode = 174U; // LOW = SPI, HIGH = I2C4 HID
constexpr uint32_t kGpioIrq  = 175U;
constexpr uint32_t kGpioRst  = 99U;

// QUP wrapper & GENI SE register offsets.
constexpr uint32_t kQupHwVerReg         = 0x004U;
constexpr uint32_t kGeniForceDefault    = 0x020U;
constexpr uint32_t kGeniOutputCtrl      = 0x024U;
constexpr uint32_t kGeniCgcCtrl         = 0x028U;
constexpr uint32_t kGeniStatus          = 0x040U;
constexpr uint32_t kGeniSerMClkCfg      = 0x048U;
constexpr uint32_t kGeniIfDisableRo     = 0x064U;
constexpr uint32_t kGeniFwRevisionRo    = 0x068U;
constexpr uint32_t kGeniClkSel          = 0x07cU;
constexpr uint32_t kSpiCpha             = 0x224U;
constexpr uint32_t kSpiLoopback         = 0x22cU;
constexpr uint32_t kSpiCpol             = 0x230U;
constexpr uint32_t kSpiDemuxOutputInv   = 0x24cU;
constexpr uint32_t kSpiDemuxSel         = 0x250U;
constexpr uint32_t kGeniByteGran        = 0x254U;
constexpr uint32_t kGeniDmaModeEn       = 0x258U;
constexpr uint32_t kSpiTransCfg         = 0x25cU;
constexpr uint32_t kGeniTxPackingCfg0   = 0x260U;
constexpr uint32_t kGeniTxPackingCfg1   = 0x264U;
constexpr uint32_t kSpiWordLen          = 0x268U;
constexpr uint32_t kSpiTxTransLen       = 0x26cU;
constexpr uint32_t kSpiRxTransLen       = 0x270U;
constexpr uint32_t kGeniRxPackingCfg0   = 0x284U;
constexpr uint32_t kGeniRxPackingCfg1   = 0x288U;
constexpr uint32_t kGeniMCmd0           = 0x600U;
constexpr uint32_t kGeniMCmdCtrl        = 0x604U;
constexpr uint32_t kGeniMIrqStatus      = 0x610U;
constexpr uint32_t kGeniMIrqEn          = 0x614U;
constexpr uint32_t kGeniMIrqClear       = 0x618U;
constexpr uint32_t kGeniSIrqEn          = 0x644U;
constexpr uint32_t kGeniSIrqClear       = 0x648U;
constexpr uint32_t kGeniTxFifo0         = 0x700U;
constexpr uint32_t kGeniRxFifo0         = 0x780U;
constexpr uint32_t kGeniTxFifoStatus    = 0x800U;
constexpr uint32_t kGeniRxFifoStatus    = 0x804U;
constexpr uint32_t kGeniTxWatermark     = 0x80cU;
constexpr uint32_t kGeniRxWatermark     = 0x810U;
constexpr uint32_t kGeniRxRfrWatermark  = 0x814U;
constexpr uint32_t kSeIrqEn             = 0xe1cU;
constexpr uint32_t kSeHwParam0          = 0xe24U;

// GENI field constants.
constexpr uint32_t kProtoSpi            = 1U;
constexpr uint32_t kFifoIfDisable       = 1U << 0;
constexpr uint32_t kStatusMActive       = 1U << 0;
constexpr uint32_t kCmdOpcodeShift      = 27U;
constexpr uint32_t kCmdTxOnly           = 1U;
constexpr uint32_t kCmdRxOnly           = 2U;
constexpr uint32_t kCmdTxRx             = 3U;
constexpr uint32_t kCmdParamFragment    = 1U << 2;
constexpr uint32_t kCmdCancel           = 1U << 2;
constexpr uint32_t kCmdAbort            = 1U << 1;
constexpr uint32_t kMIrqCmdDone         = 1U << 0;
constexpr uint32_t kMIrqCancelDone      = 1U << 4;
constexpr uint32_t kMIrqAbortDone       = 1U << 5;
constexpr uint32_t kMIrqErrors          =
    (1U << 1) | (1U << 2) | (1U << 3) |
    (1U << 24) | (1U << 25) | (1U << 28) | (1U << 29);
constexpr uint32_t kRxFifoLast          = 1U << 31;
constexpr uint32_t kRxFifoLastValidMask = 7U;
constexpr uint32_t kRxFifoWcMask        = 0x1ffffffU;
constexpr uint32_t kMaxTransLen         = 0xffffffU;

// Mode flags (matches QcomGeniSpi).
constexpr unsigned kModeCpha   = 0x01U;
constexpr unsigned kModeCpol   = 0x02U;
constexpr unsigned kModeCsHigh = 0x04U;
constexpr unsigned kModeLoop   = 0x20U;

struct Info {
    uint32_t qupHwVer;
    uint32_t fwRev;
    uint32_t protocol;
    uint32_t ifDisable;
    uint32_t hwParam0;
    uint32_t geniStatus;
    uint32_t dmaModeEn;
    unsigned txFifoDepth;
    unsigned fifoWidthBits;
    unsigned oversampling;
    bool fifoDisabled;
};

struct TransferStats {
    size_t txBytes;
    size_t rxBytes;
    uint32_t lastIrq;
    uint32_t lastStatus;
    unsigned polls;
    bool cancelled;
};

// Pure read-only survey of QUP0 wrapper + SE6. Zero MMIO writes.
template <typename Bus>
const char *probeReadOnly(Bus &wrapper, Bus &se, Info &info) {
    info = {};
    if (!wrapper.map(kQup0WrapperBase, kMapSize)) return "wrapper-map";
    if (!se.map(kQup0Se6Base, kMapSize)) return "se-map";

    info.qupHwVer   = wrapper.read(kQupHwVerReg);
    if (!info.qupHwVer || info.qupHwVer == UINT32_MAX) return "unclocked";
    info.fwRev      = se.read(kGeniFwRevisionRo);
    info.ifDisable  = se.read(kGeniIfDisableRo);
    info.hwParam0   = se.read(kSeHwParam0);
    info.geniStatus = se.read(kGeniStatus);
    info.dmaModeEn  = se.read(kGeniDmaModeEn);

    if (info.fwRev == UINT32_MAX || info.ifDisable == UINT32_MAX ||
        info.hwParam0 == UINT32_MAX || info.geniStatus == UINT32_MAX ||
        info.dmaModeEn == UINT32_MAX) {
        return "unclocked";
    }
    info.protocol      = (info.fwRev >> 8) & 0xffU;
    const unsigned major = info.qupHwVer >> 28, minor = (info.qupHwVer >> 16) & 0xfffU;
    const bool wide = major > 3 || (major == 3 && minor >= 10);
    info.txFifoDepth   = (info.hwParam0 >> 16) & (wide ? 0xffU : 0x3fU);
    info.fifoWidthBits = (info.hwParam0 >> 24) & 0x3fU;
    info.fifoDisabled  = (info.ifDisable & kFifoIfDisable) != 0U;
    info.oversampling  = (major == 1 && minor == 0) ? 2U : 1U;

    if (info.protocol != kProtoSpi) return "not-spi";
    if (info.txFifoDepth < 4U || info.fifoWidthBits != 32U)
        return "bad-fifo";
    return "ready";
}

// gcc-sc8280xp.c: wrap0 S6, M/S AHB, core and core 2x voted branches.
// A stopped branch is a complete result. Do not read the gated aperture.
template <typename Bus>
const char *survey(Bus &gcc, Bus &wrapper, Bus &se, Info &info, uint32_t &halted) {
    info = {};
    halted = 0;
    if (!gcc.map(0x100000U,0x1c000U)) return "gcc-map";
    const unsigned branches[]={0x17864,0x17004,0x17008,0x1700c,0x17014};
    for(unsigned i=0;i<5;++i)
        if(gcc.read(branches[i]) & (1U<<31)) halted |= 1U<<i;
    if(halted)return "clocks";
    const auto *status=probeReadOnly(wrapper,se,info);
    if(strcmp(status,"ready"))return status;
    if(info.fifoDisabled)return "fifo-disabled";
    if(info.geniStatus & kStatusMActive)return "se-busy";
    if(info.dmaModeEn & 1U)return "dma";
    return status;
}

// Compute 4-byte big-endian FIFO packing config for 8-bit SPI words.
inline uint32_t packVector(unsigned startBit, unsigned lenMinus1, bool stop) {
    // GENI_PACK_DIR_SHIFT=4, MSB first, as in QcomGeniSpi config_packing.
    return ((startBit & 0x1fU) << 5) | (1U << 4) | ((lenMinus1 & 0x7U) << 1) | (stop ? 1U : 0U);
}

// Initialize SE6 strictly in FIFO/PIO mode (DMA mode explicitly disabled).
template <typename Bus>
const char *initFifo(Bus &wrapper, Bus &se, Info &info, bool allowFifoDisabled) {
    if (const char *err = probeReadOnly(wrapper, se, info)) {
        if (strcmp(err, "ready") != 0) return err;
    }
    if (info.fifoDisabled && !allowFifoDisabled) return "fifo-disabled";
    if (info.geniStatus & kStatusMActive) return "se-busy";

    // Reset to safe FIFO defaults; explicitly disable DMA mode & all IRQ outputs (polled).
    se.write(kGeniForceDefault, 1U);
    se.write(kGeniCgcCtrl, 0x7fU);
    se.write(kGeniOutputCtrl, 0x7fU);
    se.write(kGeniDmaModeEn, 0U);
    se.write(kSeIrqEn, 0U);
    se.write(kGeniMIrqEn, 0U);
    se.write(kGeniSIrqEn, 0U);
    se.write(kGeniMIrqClear, UINT32_MAX);
    se.write(kGeniSIrqClear, UINT32_MAX);

    // 8-bit SPI words, 4 bytes per 32-bit FIFO word (MSB-first byte order).
    const uint32_t cfg0 = packVector(7U, 7U, false) | (packVector(15U, 7U, false) << 10);
    const uint32_t cfg1 = packVector(23U, 7U, false) | (packVector(31U, 7U, true) << 10);
    se.write(kGeniTxPackingCfg0, cfg0);
    se.write(kGeniTxPackingCfg1, cfg1);
    se.write(kGeniRxPackingCfg0, cfg0);
    se.write(kGeniRxPackingCfg1, cfg1);
    se.write(kSpiWordLen, 8U - 4U); // GENI_WORD_LEN_MIN = 4
    se.write(kGeniByteGran, 0U);
    se.write(kGeniTxWatermark, 1U);
    se.write(kGeniRxWatermark, 1U);
    se.write(kGeniRxRfrWatermark, info.txFifoDepth > 2U ? (info.txFifoDepth - 2U) : 1U);
    return nullptr;
}

template <typename Bus>
const char *setupMode(Bus &se, unsigned mode, unsigned chipSelect) {
    if (chipSelect > 3U) return "bad-cs";
    se.write(kSpiCpha, (mode & kModeCpha) ? 1U : 0U);
    se.write(kSpiCpol, (mode & kModeCpol) ? 4U : 0U);
    se.write(kSpiLoopback, (mode & kModeLoop) ? 1U : 0U);
    se.write(kSpiDemuxSel, chipSelect);
    se.write(kSpiDemuxOutputInv, (mode & kModeCsHigh) ? (1U << chipSelect) : 0U);
    se.write(kSpiTransCfg, 0U);
    return nullptr;
}

template <typename Bus>
const char *setClock(Bus &se, const Info &info, uint32_t speedHz, uint32_t sclkHz,
                     uint32_t clkSel, uint32_t &actualDivOut) {
    if (!speedHz || !sclkHz || !info.oversampling) return "bad-clk";
    const uint64_t denom = uint64_t(speedHz) * uint64_t(info.oversampling);
    uint64_t div = (uint64_t(sclkHz) + denom - 1ULL) / denom;
    if (div == 0ULL) div = 1ULL;
    if (div > 0xfffULL) return "clk-div-oob";
    actualDivOut = static_cast<uint32_t>(div);
    se.write(kGeniClkSel, clkSel);
    se.write(kGeniSerMClkCfg, (actualDivOut << 4) | 1U);
    return nullptr;
}

template <typename Bus>
void cancelCommand(Bus &se, unsigned pollLimit) {
    se.write(kGeniMCmdCtrl, kCmdCancel);
    for (unsigned i = 0; i < pollLimit; ++i) {
        if (se.read(kGeniMIrqStatus) & kMIrqCancelDone) {
            se.write(kGeniMIrqClear, kMIrqCancelDone);
            return;
        }
        se.delayUs(1U);
    }
    se.write(kGeniMCmdCtrl, kCmdAbort);
    for (unsigned i = 0; i < pollLimit; ++i) {
        if (se.read(kGeniMIrqStatus) & kMIrqAbortDone) {
            se.write(kGeniMIrqClear, kMIrqAbortDone);
            return;
        }
        se.delayUs(1U);
    }
}

// Polled FIFO/PIO SPI transfer (supports TX-only, RX-only, and full-duplex).
// Suitable for 5,132-byte HX83121A raw frames with zero DMA / SMMU usage.
template <typename Bus>
const char *transferFifo(Bus &se, const Info &info,
                         const uint8_t *tx, uint8_t *rx, size_t len,
                         bool keepCs, unsigned pollLimit, TransferStats &st) {
    st = {};
    if ((!tx && !rx) || len == 0U || len > kMaxTransLen || info.txFifoDepth == 0U)
        return "bad-param";
    if (se.read(kGeniStatus) & kStatusMActive) return "se-busy";

    const uint32_t opcode = (tx && rx) ? kCmdTxRx : (tx ? kCmdTxOnly : kCmdRxOnly);
    const uint32_t param  = keepCs ? kCmdParamFragment : 0U;

    se.write(kGeniMIrqClear, UINT32_MAX);
    if (tx) se.write(kSpiTxTransLen, static_cast<uint32_t>(len));
    if (rx) se.write(kSpiRxTransLen, static_cast<uint32_t>(len));
    se.write(kGeniMCmd0, (opcode << kCmdOpcodeShift) | param);

    size_t txDone = 0U;
    size_t rxDone = 0U;
    const unsigned maxFifoWords = info.txFifoDepth;

    for (unsigned iter = 0; iter < pollLimit; ++iter) {
        st.polls = iter + 1U;

        // 1. Feed TX FIFO while space is available.
        if (tx && txDone < len) {
            const uint32_t txUsed = se.read(kGeniTxFifoStatus) & kRxFifoWcMask;
            if (txUsed < maxFifoWords) {
                const unsigned avail = maxFifoWords - txUsed;
                for (unsigned w = 0; w < avail && txDone < len; ++w) {
                    uint32_t word = 0U;
                    for (unsigned b = 0; b < 4U && txDone < len; ++b) {
                        word |= uint32_t(tx[txDone++]) << (b * 8U);
                    }
                    se.write(kGeniTxFifo0, word);
                }
            }
        }

        // 2. Drain RX FIFO while words are available.
        if (rx && rxDone < len) {
            const uint32_t rxStat = se.read(kGeniRxFifoStatus);
            const unsigned wc = rxStat & kRxFifoWcMask;
            const bool hasLast = (rxStat & kRxFifoLast) != 0U;
            const unsigned lastValid = (rxStat >> 28) & kRxFifoLastValidMask;
            for (unsigned w = 0; w < wc && rxDone < len; ++w) {
                const uint32_t word = se.read(kGeniRxFifo0);
                unsigned bytes = 4U;
                if (hasLast && w + 1U == wc && lastValid > 0U && lastValid <= 4U) {
                    bytes = lastValid;
                }
                for (unsigned b = 0; b < bytes && rxDone < len; ++b) {
                    rx[rxDone++] = static_cast<uint8_t>((word >> (b * 8U)) & 0xffU);
                }
            }
        }

        // 3. Check IRQ / completion / errors.
        const uint32_t irq = se.read(kGeniMIrqStatus);
        st.lastIrq = irq;
        st.lastStatus = se.read(kGeniStatus);
        if (irq & kMIrqErrors) {
            se.write(kGeniMIrqClear, irq);
            st.txBytes = txDone;
            st.rxBytes = rxDone;
            st.cancelled = true;
            cancelCommand(se, 64U);
            return "geni-err";
        }
        if (irq & kMIrqCmdDone) {
            se.write(kGeniMIrqClear, irq);
            // Final RX drain after CMD_DONE.
            if (rx && rxDone < len) {
                const uint32_t rxStat = se.read(kGeniRxFifoStatus);
                const unsigned wc = rxStat & kRxFifoWcMask;
                const bool hasLast = (rxStat & kRxFifoLast) != 0U;
                const unsigned lastValid = (rxStat >> 28) & kRxFifoLastValidMask;
                for (unsigned w = 0; w < wc && rxDone < len; ++w) {
                    const uint32_t word = se.read(kGeniRxFifo0);
                    unsigned bytes = 4U;
                    if (hasLast && w + 1U == wc && lastValid > 0U && lastValid <= 4U)
                        bytes = lastValid;
                    for (unsigned b = 0; b < bytes && rxDone < len; ++b)
                        rx[rxDone++] = static_cast<uint8_t>((word >> (b * 8U)) & 0xffU);
                }
            }
            st.txBytes = txDone;
            st.rxBytes = rxDone;
            if ((tx && txDone != len) || (rx && rxDone != len)) return "short-xfer";
            return nullptr;
        }
        se.delayUs(1U);
    }

    st.txBytes = txDone;
    st.rxBytes = rxDone;
    st.cancelled = true;
    cancelCommand(se, 64U);
    return "timeout";
}

inline size_t formatLine(const char *result, const Info &info, char *buf, size_t n) {
    if (!buf || n == 0U) return 0U;
    const int w = snprintf(
        buf, n,
        "SPI6 end=%s qup=%x fw=%x proto=%u ifdis=%x dma=%x depth=%u width=%u ovs=%u st=%x",
        result ? result : "null",
        info.qupHwVer, info.fwRev, info.protocol, info.ifDisable, info.dmaModeEn,
        info.txFifoDepth, info.fifoWidthBits, info.oversampling, info.geniStatus);
    if (w < 0) {
        buf[0] = '\0';
        return 0U;
    }
    return static_cast<size_t>(w) >= n ? (n - 1U) : static_cast<size_t>(w);
}

} // namespace GaokunGeniSpi
