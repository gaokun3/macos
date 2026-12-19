// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for GaokunGeniSpi.h (QUP0 SE6 FIFO/PIO mode, zero GPI/SE DMA).
#include "../board/gaokun3/native/GaokunGeniSpi.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

namespace {

using namespace GaokunGeniSpi;

struct MockSe {
    std::map<uint32_t, uint32_t> regs;
    std::deque<uint8_t> rxFeed;
    std::vector<uint8_t> txCaptured;
    std::deque<uint32_t> rxFifoWords;
    uint32_t activeCmd = 0U;
    size_t expectedTx = 0U;
    size_t expectedRx = 0U;
    size_t txRemaining = 0U;
    size_t rxRemaining = 0U;
    bool active = false;
    bool injectError = false;
    bool stallCmd = false;
    bool allowWrites = true;
    unsigned writeCount = 0U;
    unsigned mappings = 0U;

    bool map(uint32_t addr, uint32_t len) {
        ++mappings;
        if(addr==0x100000U)return len==0x1c000U;
        return (addr == kQup0WrapperBase || addr == kQup0Se6Base) && len == kMapSize;
    }
    uint32_t read(uint32_t off) const {
        if (off == kGeniStatus) return active ? kStatusMActive : 0U;
        if (off == kGeniTxFifoStatus) return 0U; // Space always available in mock
        if (off == kGeniRxFifoStatus) {
            const uint32_t wc = static_cast<uint32_t>(rxFifoWords.size());
            if (wc == 0U) return 0U;
            if (rxRemaining == 0U && wc > 0U) {
                const unsigned rem = static_cast<unsigned>(expectedRx % 4U);
                const unsigned lastValid = (rem == 0U) ? 4U : rem;
                return kRxFifoLast | (lastValid << 28) | wc;
            }
            return wc;
        }
        if (off == kGeniRxFifo0) {
            assert(!rxFifoWords.empty());
            const uint32_t w = rxFifoWords.front();
            const_cast<MockSe *>(this)->rxFifoWords.pop_front();
            return w;
        }
        auto it = regs.find(off);
        return it == regs.end() ? 0U : it->second;
    }
    void pushRxChunk() {
        while (rxRemaining > 0U && rxFifoWords.size() < 8U) {
            uint32_t w = 0U;
            const size_t n = rxRemaining < 4U ? rxRemaining : 4U;
            for (size_t b = 0; b < n; ++b) {
                const uint8_t byte = rxFeed.empty() ? 0xa5U : rxFeed.front();
                if (!rxFeed.empty()) rxFeed.pop_front();
                w |= uint32_t(byte) << (b * 8U);
            }
            rxFifoWords.push_back(w);
            rxRemaining -= n;
        }
    }
    void maybeComplete() {
        if (!active || stallCmd) return;
        if (injectError) {
            regs[kGeniMIrqStatus] |= (1U << 24); // RX_FIFO_RD_ERR
            active = false;
            return;
        }
        if (txRemaining == 0U && rxRemaining == 0U) {
            regs[kGeniMIrqStatus] |= kMIrqCmdDone;
            active = false;
        }
    }
    void write(uint32_t off, uint32_t val) {
        assert(allowWrites && "Unexpected write during read-only probe!");
        // Hard anti-DMA invariant: NEVER touch SE_DMA_* (0xc00..0xdfc) or GSI (0xe18)!
        assert(!(off >= 0xc00U && off < 0xe00U) && "Forbidden SE_DMA register write!");
        assert(off != 0xe18U && "Forbidden SE_GSI_EVENT_EN register write!");
        ++writeCount;

        if (off == kGeniMIrqClear) {
            regs[kGeniMIrqStatus] &= ~val;
            return;
        }
        if (off == kGeniMCmdCtrl) {
            if (val & kCmdCancel) {
                active = false;
                regs[kGeniMIrqStatus] |= kMIrqCancelDone;
            }
            return;
        }
        if (off == kGeniMCmd0) {
            activeCmd = val;
            const uint32_t op = val >> kCmdOpcodeShift;
            expectedTx = (op == kCmdTxOnly || op == kCmdTxRx) ? regs[kSpiTxTransLen] : 0U;
            expectedRx = (op == kCmdRxOnly || op == kCmdTxRx) ? regs[kSpiRxTransLen] : 0U;
            txRemaining = expectedTx;
            rxRemaining = expectedRx;
            active = true;
            if (op == kCmdRxOnly) pushRxChunk();
            maybeComplete();
            return;
        }
        if (off == kGeniTxFifo0) {
            const size_t n = txRemaining < 4U ? txRemaining : 4U;
            for (size_t b = 0; b < n; ++b) {
                txCaptured.push_back(static_cast<uint8_t>((val >> (b * 8U)) & 0xffU));
            }
            txRemaining -= n;
            if (rxRemaining > 0U) pushRxChunk();
            maybeComplete();
            return;
        }
        regs[off] = val;
    }
    void delayUs(unsigned) {
        if (active && rxRemaining > 0U) pushRxChunk();
        maybeComplete();
    }
};

MockSe makeWrapper(uint32_t hwVer = 0x03000000U) {
    MockSe w;
    w.allowWrites = false;
    w.regs[kQupHwVerReg] = hwVer;
    return w;
}

MockSe makeSe(bool fifoDisabled = false) {
    MockSe se;
    se.regs[kGeniFwRevisionRo] = (kProtoSpi << 8) | 0x20U;
    se.regs[kGeniIfDisableRo]  = fifoDisabled ? kFifoIfDisable : 0U;
    se.regs[kSeHwParam0]       = (32U << 24) | (16U << 16); // width=32b, depth=16 words
    se.regs[kGeniDmaModeEn]    = 0U;
    return se;
}

void testSurvey() {
    auto gcc=makeWrapper(), wrapper=makeWrapper(0x300a0000U), se=makeSe();
    Info info{};
    uint32_t halted=0;
    se.allowWrites=false;
    gcc.regs[0x17864U]=0x80000000U;
    assert(!strcmp(survey(gcc,wrapper,se,info,halted),"clocks"));
    assert(halted==1U && !wrapper.mappings && !se.mappings);
    gcc.regs[0x17864U]=0;
    se.regs[kSeHwParam0]=(32U<<24)|(128U<<16);
    assert(!strcmp(survey(gcc,wrapper,se,info,halted),"ready"));
    assert(!halted && info.txFifoDepth==128 && info.oversampling==1);
    se.regs[kGeniDmaModeEn]=1;
    assert(!strcmp(survey(gcc,wrapper,se,info,halted),"dma"));
    se.regs[kGeniIfDisableRo]=1;
    assert(!strcmp(survey(gcc,wrapper,se,info,halted),"fifo-disabled"));
    se.regs[kGeniDmaModeEn]=UINT32_MAX;
    assert(!strcmp(survey(gcc,wrapper,se,info,halted),"unclocked"));
    assert(!gcc.writeCount && !se.writeCount && !wrapper.writeCount);
    assert(packVector(7,7,false)==0xfe && packVector(31,7,true)==0x3ff);
}

void testReadOnlyProbeAndFormat() {
    auto wrapper = makeWrapper(0x03000000U);
    auto se = makeSe(/*fifoDisabled=*/false);
    se.allowWrites = false;
    Info info = {};
    const char *res = probeReadOnly(wrapper, se, info);
    assert(strcmp(res, "ready") == 0);
    assert(se.writeCount == 0U);
    assert(info.protocol == kProtoSpi);
    assert(info.txFifoDepth == 16U);
    assert(info.fifoWidthBits == 32U);
    assert(info.oversampling == 1U);
    assert(!info.fifoDisabled);

    char line[256] = {};
    const size_t n = formatLine(res, info, line, sizeof(line));
    assert(n > 30U && strstr(line, "SPI6 end=ready") != nullptr);
}

void testFifoDisabledPolicy() {
    auto wrapper = makeWrapper();
    auto se = makeSe(/*fifoDisabled=*/true);
    Info info = {};
    // Rejected by default when allowFifoDisabled=false
    assert(strcmp(initFifo(wrapper, se, info, /*allowFifoDisabled=*/false), "fifo-disabled") == 0);
    assert(se.writeCount == 0U);
    // Allowed when allowFifoDisabled=true (Linux fallback without GPI DMA)
    assert(initFifo(wrapper, se, info, /*allowFifoDisabled=*/true) == nullptr);
    assert(se.regs[kGeniDmaModeEn] == 0U);
    assert(se.regs[kSeIrqEn] == 0U);
}

void testHimax5132ByteFrameAndClock() {
    auto wrapper = makeWrapper(0x03000000U);
    auto se = makeSe(false);
    Info info = {};
    assert(initFifo(wrapper, se, info, false) == nullptr);
    assert(setupMode(se, kModeCpol | kModeCpha, 0U) == nullptr);

    // 19.2 MHz sclk -> 12 MHz target -> div = ceil(19.2 / 12) = 2
    uint32_t div = 0U;
    assert(setClock(se, info, 12000000U, 19200000U, 0U, div) == nullptr);
    assert(div == 2U);
    assert(se.regs[kGeniSerMClkCfg] == ((2U << 4) | 1U));

    // Full-duplex 5,132-byte HX83121A raw scan frame (keepCs=true)
    constexpr size_t kFrameBytes = 5132U;
    std::vector<uint8_t> tx(kFrameBytes), rx(kFrameBytes, 0U);
    for (size_t i = 0; i < kFrameBytes; ++i) {
        tx[i] = static_cast<uint8_t>((i * 37U + 5U) & 0xffU);
        se.rxFeed.push_back(static_cast<uint8_t>((i * 13U + 0x41U) & 0xffU));
    }

    TransferStats st = {};
    const char *err = transferFifo(se, info, tx.data(), rx.data(), kFrameBytes,
                                   /*keepCs=*/true, 20000U, st);
    assert(err == nullptr);
    assert(!st.cancelled);
    assert(st.txBytes == kFrameBytes && st.rxBytes == kFrameBytes);
    assert(se.txCaptured == tx);
    for (size_t i = 0; i < kFrameBytes; ++i) {
        assert(rx[i] == static_cast<uint8_t>((i * 13U + 0x41U) & 0xffU));
    }
    assert((se.activeCmd & kCmdParamFragment) != 0U);

    // Non-4-byte-aligned RX-only transfer (e.g. 5 bytes -> tests GENI_RX_LAST partial word)
    uint8_t shortRx[5] = {};
    const uint8_t expect[5] = {0x11, 0x22, 0x33, 0x44, 0x55};
    for (uint8_t b : expect) se.rxFeed.push_back(b);
    err = transferFifo(se, info, nullptr, shortRx, 5U, false, 1000U, st);
    assert(err == nullptr);
    assert(st.rxBytes == 5U);
    assert(memcmp(shortRx, expect, 5U) == 0);
}

void testErrorAndTimeoutRecovery() {
    auto wrapper = makeWrapper();
    auto se = makeSe(false);
    Info info = {};
    assert(initFifo(wrapper, se, info, false) == nullptr);

    // 1. Hardware FIFO error -> cancels cleanly and returns geni-err.
    {
        se.injectError = true;
        uint8_t tx[4] = {1, 2, 3, 4};
        TransferStats st = {};
        assert(strcmp(transferFifo(se, info, tx, nullptr, 4U, false, 100U, st), "geni-err") == 0);
        assert(st.cancelled && !se.active);
        se.injectError = false;
    }
    // 2. Stalled transfer -> times out and cancels cleanly.
    {
        se.stallCmd = true;
        uint8_t tx[4] = {1, 2, 3, 4};
        TransferStats st = {};
        assert(strcmp(transferFifo(se, info, tx, nullptr, 4U, false, 32U, st), "timeout") == 0);
        assert(st.cancelled && !se.active);
        se.stallCmd = false;
    }
    // 3. Wrong protocol (e.g. I2C = 3) rejected.
    {
        auto badSe = makeSe(false);
        badSe.regs[kGeniFwRevisionRo] = (3U << 8) | 0x10U;
        Info badInfo = {};
        assert(strcmp(probeReadOnly(wrapper, badSe, badInfo), "not-spi") == 0);
    }
}

} // namespace

int main() {
    testSurvey();
    testReadOnlyProbeAndFormat();
    testFifoDisabledPolicy();
    testHimax5132ByteFrameAndClock();
    testErrorAndTimeoutRecovery();
    puts("PASS GaokunGeniSpi Track C: read-only probe, 5132B FIFO frame, partial RX, zero DMA");
    return 0;
}
