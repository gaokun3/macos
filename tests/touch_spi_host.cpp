// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for GaokunGeniSpi FIFO fast path, SpiReportPace /
// waitForReport edge-latch synchronization, and gk_hx_frame_hash dedupe.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "GaokunGeniSpi.h"
#include "Himax/GaokunSpiRetry.h"
#include "Himax/HimaxFrame.h"
#include "hx-algo.h"

extern "C" {
void hx_algo_init_defaults(struct hx_algo *a) { memset(a, 0, sizeof(*a)); }
void hx_preprocess_frame(struct hx_algo *, const u16 *) {}
void hx_detect_macro_zones(struct hx_algo *) {}
void hx_reject_palms(struct hx_algo *) {}
void hx_hand_update(struct hx_algo *) {}
void hx_detect_peaks(struct hx_algo *) {}
void hx_hand_filter(struct hx_algo *) {}
void hx_expand_and_resolve(struct hx_algo *, struct input_mt_pos *, int *n) { *n = 0; }
void hx_track_contacts(struct hx_algo *, struct input_mt_pos *, int) {}
int hx_count_stable_tracks(struct hx_algo *) { return 0; }
void hx_track_report_pos(const struct hx_algo *, const struct hx_track *, s32 *x, s32 *y) { *x = 0; *y = 0; }
}

namespace {

struct MockSeBus {
    std::vector<uint8_t> txLog;
    std::vector<uint8_t> rxSrc;
    size_t rxCursor = 0;
    size_t rxFifoBytes = 0;
    uint32_t txLen = 0, rxLen = 0;
    uint32_t mIrq = 0;
    uint32_t statusReads = 0;
    uint32_t txFifoStatusReads = 0;
    uint32_t mIrqStatusReads = 0;
    size_t injectErrAfterBytes = SIZE_MAX;
    bool injectErr = false;
    bool active = false;

    uint32_t read(uint32_t off) {
        if (off == GaokunGeniSpi::kGeniStatus) {
            ++statusReads;
            return active ? GaokunGeniSpi::kStatusMActive : 0U;
        }
        if (off == GaokunGeniSpi::kGeniMIrqStatus) {
            ++mIrqStatusReads;
            return mIrq;
        }
        if (off == GaokunGeniSpi::kGeniTxFifoStatus) {
            ++txFifoStatusReads;
            return 0U; // always room in mock TX FIFO
        }
        if (off == GaokunGeniSpi::kGeniRxFifoStatus) {
            const size_t avail = rxFifoBytes;
            const size_t wc = (avail + 3U) / 4U;
            uint32_t v = static_cast<uint32_t>(wc);
            if (avail > 0 && rxCursor + avail == rxLen && (avail & 3U)) {
                v |= GaokunGeniSpi::kRxFifoLast | (static_cast<uint32_t>(avail & 3U) << 28);
            }
            return v;
        }
        if (off == GaokunGeniSpi::kGeniRxFifo0) {
            uint32_t word = 0;
            const size_t take = rxFifoBytes < 4U ? rxFifoBytes : 4U;
            for (size_t i = 0; i < take; ++i) {
                word |= uint32_t(rxSrc[rxCursor++]) << (i * 8U);
            }
            rxFifoBytes -= take;
            if (rxCursor == rxLen && txLog.size() == txLen) {
                mIrq |= GaokunGeniSpi::kMIrqCmdDone;
                active = false;
            }
            return word;
        }
        return 0U;
    }

    void write(uint32_t off, uint32_t val) {
        if (off == GaokunGeniSpi::kSpiTxTransLen) txLen = val;
        else if (off == GaokunGeniSpi::kSpiRxTransLen) rxLen = val;
        else if (off == GaokunGeniSpi::kGeniMIrqClear) mIrq &= ~val;
        else if (off == GaokunGeniSpi::kGeniMCmd0) {
            active = true;
            mIrq = injectErr ? (1U << 24) : 0U;
        } else if (off == GaokunGeniSpi::kGeniMCmdCtrl) {
            active = false;
            mIrq |= GaokunGeniSpi::kMIrqCancelDone;
        } else if (off == GaokunGeniSpi::kGeniTxFifo0) {
            const size_t rem = txLen - txLog.size();
            const size_t take = rem < 4U ? rem : 4U;
            for (size_t i = 0; i < take; ++i) {
                txLog.push_back(static_cast<uint8_t>((val >> (i * 8U)) & 0xffU));
            }
            if (rxLen > 0) rxFifoBytes += take;
            if (txLog.size() >= injectErrAfterBytes) {
                mIrq |= (1U << 24);
            }
            if (txLog.size() == txLen && rxLen == 0) {
                mIrq |= GaokunGeniSpi::kMIrqCmdDone;
                active = false;
            }
        }
    }

    void delayUs(unsigned) {}
};

void testGeniFifoFastPath() {
    GaokunGeniSpi::Info info{};
    info.txFifoDepth = 16U;
    info.rxFifoDepth = 16U;
    info.fifoWidthBits = 32U;

    // Test 5135-byte HX83121A full-duplex transfer (3-byte tail, non-multiple of 4).
    constexpr size_t kLen = 5135U;
    std::vector<uint8_t> tx(kLen, 0U), rx(kLen, 0xeeU), expected(kLen, 0U);
    tx[0] = 0xf3U; tx[1] = 0x30U; tx[2] = 0x00U;
    for (size_t i = 0; i < kLen; ++i) expected[i] = static_cast<uint8_t>((i * 37U + 13U) & 0xffU);

    MockSeBus bus;
    bus.rxSrc = expected;
    GaokunGeniSpi::TransferStats st{};
    const char *err = GaokunGeniSpi::transferFifo(bus, info, tx.data(), rx.data(), kLen, false, 10000U, st);
    assert(err == nullptr);
    assert(st.txBytes == kLen && st.rxBytes == kLen);
    assert(bus.txLog == tx);
    assert(rx == expected);
    // kGeniStatus should only be read twice: initial idle check + CMD_DONE.
    assert(bus.statusReads == 2U);
    // Full-duplex bounded mode (txFifoDepth >= rxFifoDepth) must skip kGeniTxFifoStatus
    // and defer kGeniMIrqStatus to every 16th iteration / completion / stall.
    assert(bus.txFifoStatusReads == 0U);
    assert(bus.mIrqStatusReads > 0U && bus.mIrqStatusReads <= (st.polls / 16U) + 4U);

    // Asymmetric FIFO (txFifoDepth < rxFifoDepth) must fall back to reading kGeniTxFifoStatus.
    {
        GaokunGeniSpi::Info asym = info;
        asym.txFifoDepth = 8U;
        asym.rxFifoDepth = 16U;
        MockSeBus ab;
        ab.rxSrc = expected;
        std::vector<uint8_t> arx(kLen, 0U);
        GaokunGeniSpi::TransferStats ast{};
        assert(GaokunGeniSpi::transferFifo(ab, asym, tx.data(), arx.data(), kLen, false, 10000U, ast) == nullptr);
        assert(ab.txFifoStatusReads > 0U);
        assert(ab.txLog == tx && arx == expected);
    }

    // TX-only transfer reads kGeniTxFifoStatus and completes cleanly.
    {
        MockSeBus tb;
        std::vector<uint8_t> ttx(64U, 0x5aU);
        GaokunGeniSpi::TransferStats tst{};
        assert(GaokunGeniSpi::transferFifo(tb, info, ttx.data(), nullptr, ttx.size(), false, 100U, tst) == nullptr);
        assert(tb.txFifoStatusReads > 0U && tb.txLog == ttx);
    }

    // Mid-transfer fault injection is still caught promptly under deferred IRQ polling.
    {
        MockSeBus mb;
        mb.rxSrc = expected;
        mb.injectErrAfterBytes = 128U;
        GaokunGeniSpi::TransferStats mst{};
        assert(strcmp(GaokunGeniSpi::transferFifo(mb, info, tx.data(), rx.data(), kLen, false, 10000U, mst), "geni-err") == 0);
        assert(mst.cancelled && mst.txBytes < kLen);
    }

    // Test odd short lengths 1..7 bytes.
    for (size_t len = 1U; len <= 7U; ++len) {
        std::vector<uint8_t> stx(len), srx(len, 0), sexp(len);
        for (size_t i = 0; i < len; ++i) { stx[i] = uint8_t(0x10 + i); sexp[i] = uint8_t(0xa0 + i); }
        MockSeBus sb;
        sb.rxSrc = sexp;
        GaokunGeniSpi::TransferStats sst{};
        assert(GaokunGeniSpi::transferFifo(sb, info, stx.data(), srx.data(), len, false, 100U, sst) == nullptr);
        assert(sb.txLog == stx && srx == sexp);
    }

    // Test error path triggers cancellation.
    MockSeBus ebus;
    ebus.rxSrc = expected;
    ebus.injectErr = true;
    GaokunGeniSpi::TransferStats est{};
    assert(strcmp(GaokunGeniSpi::transferFifo(ebus, info, tx.data(), rx.data(), 16U, false, 100U, est), "geni-err") == 0);
    assert(est.cancelled);
}

void testPaceAndWait() {
    gaokun::SpiReportPace pace{};
    assert(pace.isIdle(false, 0));
    assert(pace.waitMs(true, 0) == 18U);
    assert(!pace.isIdle(false, 0)); // warm == 25
    assert(pace.waitMs(true, 1) == 10U);
    assert(pace.waitMs(true, 2) == 12U);
    assert(pace.waitMs(true, 3) == 20U);
    assert(pace.waitMs(true, 4) == 40U);

    // Already-latched edge returns immediately with 0 sleeps.
    unsigned slept = 0;
    assert(gaokun::waitForReport(18U, [] { return true; }, [&](unsigned ms) { slept += ms; }, true));
    assert(slept == 0U);

    // Fine 1 ms stepping catches edge at 4 ms cleanly.
    slept = 0;
    unsigned ticks = 0;
    assert(gaokun::waitForReport(18U, [&] { return ticks >= 4U; }, [&](unsigned ms) {
        assert(ms == 1U);
        slept += ms;
        ++ticks;
    }, true));
    assert(slept == 4U);

    // Guard timeout returns false after full limit.
    slept = 0;
    assert(!gaokun::waitForReport(18U, [] { return false; }, [&](unsigned ms) { slept += ms; }, true));
    assert(slept == 18U);
}

void testFrameHash() {
    uint16_t frame[5132 / 2] = {};
    uint64_t h1 = 0, h2 = 0;
    assert(gk_hx_frame_hash(frame, sizeof(frame), &h1) == -1); // missing 0xa55a

    frame[0] = 0xa55a;
    assert(gk_hx_frame_hash(frame, sizeof(frame), &h1) == -2); // all-zero sum rejected

    frame[2] = 0x1234;
    frame[100] = 0x5678;
    uint32_t sum = 0;
    for (unsigned i = 2; i < 2 + 2400 + 128; ++i) sum += frame[i];
    frame[1] = static_cast<uint16_t>(0U - sum);
    assert(gk_hx_frame_hash(frame, sizeof(frame), &h1) == 0);
    assert(gk_hx_frame_hash(frame, sizeof(frame), &h2) == 0);
    assert(h1 == h2); // bit-for-bit duplicate frame matches

    // Single-LSB pixel change produces a different hash.
    frame[2] ^= 1U;
    frame[1] = static_cast<uint16_t>(frame[1] - 1U);
    assert(gk_hx_frame_hash(frame, sizeof(frame), &h2) == 0);
    assert(h1 != h2);

    // Corrupt checksum rejected.
    frame[1] ^= 1U;
    assert(gk_hx_frame_hash(frame, sizeof(frame), &h2) == -2);
}

// --- SC8280XP QUP0 SE6 12.0 MHz Dual-Mode Clock (DFS + RCG2 + Fail-Closed) ---

struct MockGccBus {
    bool mapped = false;
    bool gpll0Locked = false;
    bool gpll0NeverLocks = false;
    bool dfsActiveNeverUpdates = false;
    bool ignoreCfgWrites = false;
    bool stickCmdUpdateUntilRestore = false;
    bool stickCmdUpdateForever = false;
    bool stickCfgAtTargetOnRestore = false;
    uint32_t *gpll0VoteRef = nullptr;
    uint32_t *appsVoteRef = nullptr;
    uint32_t *seSerMClkRef = nullptr;
    uint32_t *seClkSelRef = nullptr;
    bool sawSerMClkZeroBeforeRcgWrite = false;

    // Default SC8280XP Lucid 5LPE GPLL0 = 600 MHz (L=31, alpha=0x4000), OUT_EVEN = /2 (300 MHz).
    uint32_t gpll0L = 31U;
    uint32_t gpll0Alpha = 0x4000U;
    uint32_t gpll0UserCtl = (1U << 8);
    uint32_t rcgCmd = 0U;
    uint32_t rcgCfg = 0U;
    uint32_t rcgM = 0U;
    uint32_t rcgN = 0U;
    uint32_t rcgCfgOrigSnapshot = 0U;
    uint32_t rcgDfsr = 0U;
    uint32_t dfsCfg[GaokunGeniSpi::kGccDfsLevels] = {};
    uint32_t dfsM[GaokunGeniSpi::kGccDfsLevels] = {};
    uint32_t dfsN[GaokunGeniSpi::kGccDfsLevels] = {};
    uint32_t writes = 0U;
    uint32_t rcgCmdUpdates = 0U;

    bool map(uint32_t base, uint32_t len) {
        assert(base == GaokunGeniSpi::kGccBase);
        assert(len == GaokunGeniSpi::kGccBranchLen);
        mapped = true;
        return true;
    }

    uint32_t read(uint32_t off) const {
        assert(mapped);
        assert((off & 3U) == 0U && off + 4U <= GaokunGeniSpi::kGccBranchLen);
        if (off == GaokunGeniSpi::kGccGpll0ModeOff) {
            const bool voted = gpll0VoteRef && ((*gpll0VoteRef & GaokunGeniSpi::kGccGpll0VoteBit) != 0U);
            if (!gpll0NeverLocks && (gpll0Locked || voted))
                return GaokunGeniSpi::kGccGpll0ActiveBit;
            return 0U;
        }
        if (off == GaokunGeniSpi::kGccGpll0LValOff) return gpll0L;
        if (off == GaokunGeniSpi::kGccGpll0AlphaOff) return gpll0Alpha;
        if (off == GaokunGeniSpi::kGccGpll0UserCtlOff) return gpll0UserCtl;
        for (unsigned i = 0U; i < 5U; ++i) {
            if (off == GaokunGeniSpi::kGccBranchOffs[i]) {
                const bool voted = appsVoteRef && ((*appsVoteRef & GaokunGeniSpi::kGccVoteBits[i]) != 0U);
                // Match real SC8280XP: M_AHB/S_AHB keep HW_CTL set and stay CLK_OFF while idle.
                if (i == 1U || i == 2U) return GaokunGeniSpi::kCbcrClkOff | GaokunGeniSpi::kCbcrHwCtl;
                return voted ? 0U : GaokunGeniSpi::kCbcrClkOff;
            }
        }
        if (off == GaokunGeniSpi::kGccSe6RcgCmdOff) return rcgCmd;
        if (off == GaokunGeniSpi::kGccSe6RcgCfgOff) return rcgCfg;
        if (off == GaokunGeniSpi::kGccSe6RcgMOff) return rcgM;
        if (off == GaokunGeniSpi::kGccSe6RcgNOff) return rcgN;
        if (off == GaokunGeniSpi::kGccSe6RcgDfsrOff) {
            uint32_t v = rcgDfsr;
            if (v != UINT32_MAX && (v & GaokunGeniSpi::kGccDfsEnableBit) != 0U &&
                !dfsActiveNeverUpdates && seClkSelRef && seSerMClkRef &&
                (*seSerMClkRef & 1U) != 0U) {
                v = (v & ~(GaokunGeniSpi::kGccDfsActiveMask << GaokunGeniSpi::kGccDfsActiveShift)) |
                    ((*seClkSelRef & GaokunGeniSpi::kGccDfsActiveMask) << GaokunGeniSpi::kGccDfsActiveShift);
            }
            return v;
        }
        if (off >= GaokunGeniSpi::kGccSe6DfsPerfCfgBase &&
            off < GaokunGeniSpi::kGccSe6DfsPerfCfgBase + GaokunGeniSpi::kGccDfsLevels * 4U) {
            return dfsCfg[(off - GaokunGeniSpi::kGccSe6DfsPerfCfgBase) / 4U];
        }
        if (off >= GaokunGeniSpi::kGccSe6DfsPerfMBase &&
            off < GaokunGeniSpi::kGccSe6DfsPerfMBase + GaokunGeniSpi::kGccDfsLevels * 4U) {
            return dfsM[(off - GaokunGeniSpi::kGccSe6DfsPerfMBase) / 4U];
        }
        if (off >= GaokunGeniSpi::kGccSe6DfsPerfNBase &&
            off < GaokunGeniSpi::kGccSe6DfsPerfNBase + GaokunGeniSpi::kGccDfsLevels * 4U) {
            return dfsN[(off - GaokunGeniSpi::kGccSe6DfsPerfNBase) / 4U];
        }
        return 0U;
    }

    void write(uint32_t off, uint32_t val) {
        assert(mapped);
        // Hardware safety invariant: ONLY SE6 CMD/CFG RCG offsets may ever be written.
        assert(off == GaokunGeniSpi::kGccSe6RcgCmdOff || off == GaokunGeniSpi::kGccSe6RcgCfgOff);
        if (writes == 0U && seSerMClkRef && *seSerMClkRef == 0U) {
            sawSerMClkZeroBeforeRcgWrite = true;
        }
        ++writes;
        if (off == GaokunGeniSpi::kGccSe6RcgCfgOff) {
            if (!ignoreCfgWrites) {
                if (stickCfgAtTargetOnRestore && val == rcgCfgOrigSnapshot && rcgCmdUpdates > 0U) {
                    return; // simulate restore write ignored -> CFG_RCGR remains stuck at target
                }
                rcgCfg = val;
                if (stickCmdUpdateUntilRestore && !stickCmdUpdateForever && val == rcgCfgOrigSnapshot) {
                    rcgCmd &= ~GaokunGeniSpi::kGccRcgCmdUpdate;
                }
            }
        } else if (off == GaokunGeniSpi::kGccSe6RcgCmdOff) {
            if (val & GaokunGeniSpi::kGccRcgCmdUpdate) {
                ++rcgCmdUpdates;
                if (stickCmdUpdateForever ||
                    (stickCmdUpdateUntilRestore && rcgCfg != rcgCfgOrigSnapshot)) {
                    rcgCmd |= GaokunGeniSpi::kGccRcgCmdUpdate;
                } else {
                    rcgCmd = val & ~GaokunGeniSpi::kGccRcgCmdUpdate;
                }
            } else {
                rcgCmd = val;
            }
        }
    }

    void delayUs(unsigned) {}
};

struct MockVoteBus {
    bool mapped = false;
    uint32_t appsVote = 0U;
    uint32_t gpll0Vote = 0U;
    uint32_t appsWrites = 0U;
    uint32_t gpll0Writes = 0U;

    bool map(uint32_t base, uint32_t len) {
        assert(base == GaokunGeniSpi::kGccVotePage);
        assert(len == GaokunGeniSpi::kGccVoteLen);
        mapped = true;
        return true;
    }

    uint32_t read(uint32_t off) const {
        assert(mapped);
        if (off == GaokunGeniSpi::kGccAppsVoteOff) return appsVote;
        if (off == GaokunGeniSpi::kGccGpll0VoteOff) return gpll0Vote;
        return UINT32_MAX;
    }

    void write(uint32_t off, uint32_t val) {
        assert(mapped);
        assert(off == GaokunGeniSpi::kGccAppsVoteOff || off == GaokunGeniSpi::kGccGpll0VoteOff);
        if (off == GaokunGeniSpi::kGccAppsVoteOff) {
            appsVote = val;
            ++appsWrites;
        } else if (off == GaokunGeniSpi::kGccGpll0VoteOff) {
            gpll0Vote = val;
            ++gpll0Writes;
        }
    }

    void delayUs(unsigned) {}
};

struct MockSessionBus {
    uint32_t expectedBase = 0U;
    bool mapped = false;
    bool isWrapper = false;
    bool ignoreClkSelWrite = false;
    uint32_t clkSel = 0U;
    uint32_t serMClkCfg = 0x21U; // pretend non-zero prior value to verify gating before RCG switch
    uint32_t dmaModeEn = 0U;
    uint32_t gsiEventEn = 0U;

    bool map(uint32_t base, uint32_t len) {
        assert(base == expectedBase);
        assert(len == GaokunGeniSpi::kMapSize);
        mapped = true;
        return true;
    }

    uint32_t read(uint32_t off) const {
        assert(mapped);
        if (isWrapper) {
            if (off == GaokunGeniSpi::kQupHwVerReg) return 0x300a0000U;
            return 0U;
        }
        if (off == GaokunGeniSpi::kGeniFwRevisionRo) return (GaokunGeniSpi::kProtoSpi << 8) | 0x20001U;
        if (off == GaokunGeniSpi::kGeniIfDisableRo) return 0U;
        if (off == GaokunGeniSpi::kSeHwParam0) return (32U << 24) | (16U << 16);
        if (off == GaokunGeniSpi::kSeHwParam1) return (32U << 24) | (16U << 16);
        if (off == GaokunGeniSpi::kGeniStatus) return 0U;
        if (off == GaokunGeniSpi::kGeniDmaModeEn) return dmaModeEn;
        if (off == GaokunGeniSpi::kSeGsiEventEn) return gsiEventEn;
        if (off == GaokunGeniSpi::kSeDmaDebug0) return 0U;
        if (off == GaokunGeniSpi::kGeniClkSel) return clkSel;
        if (off == GaokunGeniSpi::kGeniSerMClkCfg) return serMClkCfg;
        return 0U;
    }

    void write(uint32_t off, uint32_t val) {
        assert(mapped && !isWrapper);
        // Never write SE_DMA_* (0xc00..0xdfc) or enable DMA/GSI.
        assert(!(off >= 0xc00U && off < 0xe00U));
        assert(!(off == GaokunGeniSpi::kSeGsiEventEn && val != 0U));
        assert(!(off == GaokunGeniSpi::kGeniDmaModeEn && (val & 1U) != 0U));
        if (off == GaokunGeniSpi::kGeniClkSel) {
            if (!ignoreClkSelWrite) clkSel = val;
        } else if (off == GaokunGeniSpi::kGeniSerMClkCfg) {
            serMClkCfg = val;
        } else if (off == GaokunGeniSpi::kGeniDmaModeEn) {
            dmaModeEn = val;
        } else if (off == GaokunGeniSpi::kSeGsiEventEn) {
            gsiEventEn = val;
        }
    }

    void delayUs(unsigned) {}
};

void populateSc8280xpDfsTable(MockGccBus &gcc) {
    // Real ftbl_gcc_qupv3_wrap0_s6_clk_src entries:
    //   l=0: 19.2 MHz (BI_TCXO, src=0, hid=1, mode=0)
    //   l=1: 48 MHz   (GPLL0_EVEN 300 MHz, src=6, hid=1, mode=2, m=4, n=25)
    //   l=2: 75 MHz   (GPLL0_EVEN 300 MHz, src=6, hid=7, mode=0)
    //   l=3: 96 MHz   (GPLL0_EVEN 300 MHz, src=6, hid=1, mode=2, m=8, n=25)
    //   l=4: 120 MHz  (GPLL0_MAIN 600 MHz, src=1, hid=9, mode=0)
    gcc.dfsCfg[0] = (0U << 8) | 1U;
    gcc.dfsCfg[1] = (2U << 12) | (6U << 8) | 1U;
    gcc.dfsM[1]   = 4U;
    gcc.dfsN[1]   = (~(25U - 4U)) & 0xffffU;
    gcc.dfsCfg[2] = (6U << 8) | 7U;
    gcc.dfsCfg[3] = (2U << 12) | (6U << 8) | 1U;
    gcc.dfsM[3]   = 8U;
    gcc.dfsN[3]   = (~(25U - 8U)) & 0xffffU;
    gcc.dfsCfg[4] = (1U << 8) | 9U;
}

void testDfsDecodeAndSelection() {
    using namespace GaokunGeniSpi;
    static_assert(kGccSe6RcgCmdOff == 0x17868U);
    static_assert(kGccSe6RcgCfgOff == 0x1786cU);
    static_assert(kGccSe6RcgMOff == 0x17870U);
    static_assert(kGccSe6RcgNOff == 0x17874U);
    static_assert(kGccSe6RcgDfsrOff == 0x1787cU);
    static_assert(kGccSe6DfsPerfCfgBase == 0x17884U);
    static_assert(kGccSe6DfsPerfMBase == 0x178c4U);
    static_assert(kGccSe6DfsPerfNBase == 0x17904U);
    static_assert(kGccSe6DfsPerfNBase + (kGccDfsLevels - 1U) * 4U + 4U <= kGccBranchLen);
    static_assert(kGccSe6CfgMask == 0x0010371FU);
    static_assert(kGccSe6Cfg120MHz == 0x00000109U);
    static_assert(kGccGpll0LValOff == 0x00004U);
    static_assert(kGccGpll0UserCtlOff == 0x0000cU);
    static_assert(kGccGpll0AlphaOff == 0x00040U);

    // Lucid 5LPE GPLL0 rate derivation from L_VAL / ALPHA_VAL / USER_CTL.
    {
        uint64_t mainHz = 0ULL, evenHz = 0ULL;
        assert(calcGpll0Rates(31U, 0x4000U, (1U << 8), mainHz, evenHz));
        assert(mainHz == 600000000ULL && evenHz == 300000000ULL);
        // Post-div variants: 0->/1, 3->/4, 7->/8, 15->/16.
        assert(calcGpll0Rates(31U, 0x4000U, 0U, mainHz, evenHz) && evenHz == 600000000ULL);
        assert(calcGpll0Rates(31U, 0x4000U, (3U << 8), mainHz, evenHz) && evenHz == 150000000ULL);
        assert(calcGpll0Rates(31U, 0x4000U, (7U << 8), mainHz, evenHz) && evenHz == 75000000ULL);
        assert(calcGpll0Rates(31U, 0x4000U, (15U << 8), mainHz, evenHz) && evenHz == 37500000ULL);
        // Alternate GPLL0 (e.g. 512 MHz -> L=26, alpha=0xaaab -> 512.000 MHz / 256.000 MHz).
        assert(calcGpll0Rates(26U, 0xaaabU, (1U << 8), mainHz, evenHz));
        assert(mainHz >= 511999000ULL && mainHz <= 512001000ULL);
        assert(evenHz == mainHz / 2ULL);
        // Invalid / unreadable registers rejected.
        assert(!calcGpll0Rates(0U, 0U, 0U, mainHz, evenHz));
        assert(!calcGpll0Rates(1U, 0U, 0U, mainHz, evenHz)); // 19.2 MHz < 100 MHz floor
        assert(!calcGpll0Rates(UINT32_MAX, 0U, 0U, mainHz, evenHz));
        assert(!calcGpll0Rates(31U, UINT32_MAX, 0U, mainHz, evenHz));
        assert(!calcGpll0Rates(31U, 0U, UINT32_MAX, mainHz, evenHz));
    }

    // Exact Linux ftbl_gcc_qupv3_wrap0_s6_clk_src rate decoding.
    assert(decodeDfsLevelHz(0U, 0U, 0U) == 19200000ULL);
    assert(decodeDfsLevelHz((0U << 8) | 1U, 0U, 0U) == 19200000ULL);
    assert(decodeDfsLevelHz((2U << 12) | (6U << 8) | 1U, 4U, (~21U) & 0xffffU) == 48000000ULL);
    assert(decodeDfsLevelHz((6U << 8) | 7U, 0U, 0U) == 75000000ULL);
    assert(decodeDfsLevelHz((2U << 12) | (6U << 8) | 1U, 8U, (~17U) & 0xffffU) == 96000000ULL);
    assert(decodeDfsLevelHz((1U << 8) | 9U, 0U, 0U) == 120000000ULL);

    // Invalid/unreadable DFS slots return 0.
    assert(decodeDfsLevelHz(UINT32_MAX, 0U, 0U) == 0ULL);
    assert(decodeDfsLevelHz((2U << 12) | (6U << 8) | 1U, UINT32_MAX, 0U) == 0ULL);
    assert(decodeDfsLevelHz((2U << 12) | (6U << 8) | 1U, 4U, UINT32_MAX) == 0ULL);
    assert(decodeDfsLevelHz((2U << 12) | (6U << 8) | 1U, 0U, (~10U) & 0xffffU) == 0ULL);
    assert(decodeDfsLevelHz((3U << 8) | 1U, 0U, 0U) == 0ULL);

    // Tie-breaking: 48M/4 beats 96M/8 and 120M/10 for exact 12 MHz (smallest divider / lowest power).
    const uint64_t fullTable[5] = {19200000ULL, 48000000ULL, 75000000ULL, 96000000ULL, 120000000ULL};
    ClockPlan plan{};
    assert(chooseDfsClock(fullTable, 5U, 1U, kSpiTargetHz12M, plan));
    assert(plan.clkSel == 1U && plan.div == 4U && plan.sclkHz == 48000000U && plan.actualHz == 12000000U);

    // Oversampling = 2 halves divider to 2 for exact 12 MHz.
    assert(chooseDfsClock(fullTable, 5U, 2U, kSpiTargetHz12M, plan));
    assert(plan.clkSel == 1U && plan.div == 2U && plan.actualHz == 12000000U);

    // Never overclock: 75 MHz / 7 = 10.714 MHz <= 12 MHz (not /6 = 12.5 MHz).
    const uint64_t nonExact[2] = {19200000ULL, 75000000ULL};
    assert(chooseDfsClock(nonExact, 2U, 1U, kSpiTargetHz12M, plan));
    assert(plan.clkSel == 1U && plan.div == 7U && plan.actualHz == 10714285U && plan.actualHz <= kSpiTargetHz12M);

    // Empty / invalid table returns false.
    const uint64_t zeros[2] = {0ULL, 0ULL};
    assert(!chooseDfsClock(zeros, 2U, 1U, kSpiTargetHz12M, plan));
    assert(!chooseDfsClock(nullptr, 2U, 1U, kSpiTargetHz12M, plan));
}

void testAcquireSessionDualModeAndFailClosed() {
    using namespace GaokunGeniSpi;
    const uint32_t sharedQup0Votes = kGccVoteBits[1] | kGccVoteBits[2] | kGccVoteBits[3] | kGccVoteBits[4];

    // 1. Path A (DFS=1) happy path: 0 GCC RCG writes, GPLL0 voted, SE_GENI_CLK_SEL=1 (48 MHz / 4 = 12 MHz).
    {
        MockVoteBus vote{};
        vote.appsVote = sharedQup0Votes; // simulate QUP0 AHB/core already active (e.g. I2C4)
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.seClkSelRef  = &se.clkSel;
        gcc.rcgDfsr      = kGccDfsEnableBit;
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        const char *err = acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz);
        assert(err == nullptr);
        assert(sess.active);
        assert(gcc.writes == 0U);
        assert(vote.gpll0Writes == 1U && (vote.gpll0Vote & kGccGpll0VoteBit) != 0U);
        assert(sess.clockMode == kClkModeDfs);
        assert(sess.clkSel == 1U && sess.clkDiv == 4U && sess.dfsActiveLevel == 1U);
        assert(sess.gpll0MainHz == 600000000U && sess.gpll0EvenHz == 300000000U);
        assert(sess.sclkHz == 48000000U && sess.actualSpeedHz == 12000000U);
        assert(se.clkSel == 1U && se.serMClkCfg == ((4U << 4) | 1U));

        releaseFifoSession(gcc, vote, se, sess);
        assert(!sess.active && sess.clockMode == kClkModeTcxo);
        assert(se.serMClkCfg == 0U && se.clkSel == 0U);
        assert(gcc.writes == 0U);
        assert(vote.appsVote == sharedQup0Votes); // SE6 BIT(16) cleared, shared QUP0 preserved
        assert((vote.gpll0Vote & kGccGpll0VoteBit) != 0U); // shared GPLL0 NEVER cleared
    }

    // 2. Path A (DFS=1) SE_GENI_CLK_SEL readback mismatch -> fail-closed 9.6 MHz.
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        se.ignoreClkSelWrite = true;
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.seClkSelRef  = &se.clkSel;
        gcc.rcgDfsr      = kGccDfsEnableBit;
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(gcc.writes == 0U);
        assert(sess.clockMode == kClkModeTcxo);
        assert(sess.clkSel == 0U && sess.clkDiv == 2U && sess.actualSpeedHz == kSpiFallbackHz9M6);
        releaseFifoSession(gcc, vote, se, sess);
    }

    // 2b. Path A (DFS=1) SE_CMD_DFSR[4:1] never latches chosenSel -> fail-closed 9.6 MHz.
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.seClkSelRef  = &se.clkSel;
        gcc.rcgDfsr      = kGccDfsEnableBit;
        gcc.dfsActiveNeverUpdates = true;
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(gcc.writes == 0U);
        assert(sess.clockMode == kClkModeTcxo);
        assert(sess.dfsActiveLevel == 0U);
        assert(se.clkSel == 0U && sess.clkSel == 0U && sess.clkDiv == 2U && sess.actualSpeedHz == kSpiFallbackHz9M6);
        releaseFifoSession(gcc, vote, se, sess);
    }

    // 2c. Path A (DFS=1) hardware GPLL0 rate != 600 MHz (e.g. 512 MHz) -> honest rate & divider (no fake 12 MHz).
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.seClkSelRef  = &se.clkSel;
        gcc.gpll0L       = 26U;
        gcc.gpll0Alpha   = 0xaaabU; // 512 MHz main, 256 MHz even
        gcc.rcgDfsr      = kGccDfsEnableBit;
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(sess.clockMode == kClkModeDfs);
        // 120M-table slot becomes 512M/5 = 102.4 MHz; /9 = 11.377 MHz (<= 12 MHz, never overclocks, honest Hz!).
        assert(sess.actualSpeedHz <= kSpiTargetHz12M && sess.actualSpeedHz > 11000000U);
        assert(sess.actualSpeedHz == sess.sclkHz / sess.clkDiv);
        releaseFifoSession(gcc, vote, se, sess);
    }

    // 2d. Unreadable/zero GPLL0 L_VAL -> fail-closed 9.6 MHz.
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.seClkSelRef  = &se.clkSel;
        gcc.gpll0L       = 0U;
        gcc.rcgDfsr      = kGccDfsEnableBit;
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(sess.clockMode == kClkModeTcxo && sess.clkDiv == 2U && sess.actualSpeedHz == kSpiFallbackHz9M6);
        releaseFifoSession(gcc, vote, se, sess);
    }

    // 3. Path B (DFS=0) happy path: gates SER_M_CLK_CFG, writes CFG_RCGR=0x109 + CMD_UPDATE -> 120 MHz / 10 = 12 MHz,
    //    and releaseFifoSession restores original CFG_RCGR cleanly.
    {
        MockVoteBus vote{};
        vote.appsVote = sharedQup0Votes;
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.rcgDfsr      = 0U;
        gcc.rcgCfg       = 0x00100000U; // BI_TCXO + HW_CLK_CTRL bit 20
        gcc.rcgCfgOrigSnapshot = gcc.rcgCfg;

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(gcc.sawSerMClkZeroBeforeRcgWrite);
        assert(gcc.rcgCfg == kGccSe6Cfg120MHz);
        assert(gcc.rcgCmdUpdates == 1U);
        assert(sess.clockMode == kClkModeRcg120 && sess.rcgModified);
        assert(sess.clkSel == 0U && sess.clkDiv == 10U);
        assert(sess.sclkHz == 120000000U && sess.actualSpeedHz == 12000000U);
        assert(se.serMClkCfg == ((10U << 4) | 1U));

        releaseFifoSession(gcc, vote, se, sess);
        assert(se.serMClkCfg == 0U);
        assert(gcc.rcgCfg == 0x00100000U);
        assert(gcc.rcgCmdUpdates == 2U);
        assert(!sess.rcgModified);
        assert(vote.appsVote == sharedQup0Votes);
        assert((vote.gpll0Vote & kGccGpll0VoteBit) != 0U);
    }

    // 4. Path B (DFS=0) already at 120 MHz -> 0 GCC RCG writes on acquire & release.
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.rcgDfsr      = 0U;
        gcc.rcgCfg       = kGccSe6Cfg120MHz;

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(gcc.writes == 0U && !sess.rcgModified);
        assert(sess.clockMode == kClkModeRcg120 && sess.actualSpeedHz == 12000000U);
        releaseFifoSession(gcc, vote, se, sess);
        assert(gcc.writes == 0U);
    }

    // 5. Path B (DFS=0) CMD_UPDATE timeout -> restores original CFG_RCGR (unsticking CMD_UPDATE) & fails closed 9.6 MHz.
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.rcgDfsr      = 0U;
        gcc.rcgCfg       = 0x00000001U;
        gcc.rcgCfgOrigSnapshot = gcc.rcgCfg;
        gcc.stickCmdUpdateUntilRestore = true;

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(sess.clockMode == kClkModeTcxo && !sess.rcgModified);
        assert(sess.clkDiv == 2U && sess.actualSpeedHz == kSpiFallbackHz9M6);
        assert(gcc.rcgCfg == 0x00000001U);
        assert((gcc.rcgCmd & kGccRcgCmdUpdate) == 0U);
        releaseFifoSession(gcc, vote, se, sess);
    }

    // 6. Path B (DFS=0) XPU read-only/ignored RCG write -> readback mismatch -> fail-closed 9.6 MHz.
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.rcgDfsr      = 0U;
        gcc.rcgCfg       = 0U;
        gcc.ignoreCfgWrites = true;

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(sess.clockMode == kClkModeTcxo && !sess.rcgModified);
        assert(sess.clkDiv == 2U && sess.actualSpeedHz == kSpiFallbackHz9M6);
        releaseFifoSession(gcc, vote, se, sess);
    }

    // 7. GPLL0 lock timeout on both DFS=1 and DFS=0 -> fail-closed 9.6 MHz with 0 GCC RCG writes.
    for (uint32_t dfsr : {0U, kGccDfsEnableBit}) {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef    = &vote.gpll0Vote;
        gcc.appsVoteRef     = &vote.appsVote;
        gcc.gpll0NeverLocks = true;
        gcc.rcgDfsr         = dfsr;
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(gcc.writes == 0U && !sess.rcgModified);
        assert(sess.clockMode == kClkModeTcxo && sess.clkSel == 0U && sess.clkDiv == 2U);
        assert(sess.actualSpeedHz == kSpiFallbackHz9M6);
        releaseFifoSession(gcc, vote, se, sess);
    }

    // 8. gk-touch-12m=0 rollback (target 9.6 MHz): 0 GPLL0 writes, 0 GCC RCG writes, exact legacy path.
    for (uint32_t dfsr : {0U, kGccDfsEnableBit}) {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.rcgDfsr      = dfsr;
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiFallbackHz9M6, kSpiTcxoHz) == nullptr);
        assert(vote.gpll0Writes == 0U && vote.gpll0Vote == 0U);
        assert(gcc.writes == 0U && !sess.rcgModified);
        assert(sess.clockMode == kClkModeTcxo && sess.clkSel == 0U && sess.clkDiv == 2U);
        assert(sess.actualSpeedHz == kSpiFallbackHz9M6);
        releaseFifoSession(gcc, vote, se, sess);
        assert(vote.gpll0Writes == 0U && gcc.writes == 0U);
    }

    // 8b. Case 4 + Case 8 combined: DFS=0, firmware left CFG_RCGR=0x109 (120 MHz) with GPLL0 locked,
    //     gk-touch-12m=0 (target 9.6 MHz) -> 0 GCC writes, 0 GPLL0 writes, real parent 120 MHz / 13 = 9.23 MHz!
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.gpll0Locked  = true;
        gcc.rcgDfsr      = 0U;
        gcc.rcgCfg       = kGccSe6Cfg120MHz; // 0x109 = GPLL0_MAIN / 5 = 120 MHz

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiFallbackHz9M6, kSpiTcxoHz) == nullptr);
        assert(vote.gpll0Writes == 0U && gcc.writes == 0U && !sess.rcgModified);
        assert(sess.clockMode == kClkModeTcxo && sess.clkSel == 0U);
        assert(sess.sclkHz == 120000000U && sess.clkDiv == 13U);
        assert(sess.actualSpeedHz == 9230769U && sess.actualSpeedHz <= kSpiFallbackHz9M6);
        assert(se.serMClkCfg == ((13U << 4) | 1U));
        releaseFifoSession(gcc, vote, se, sess);
        assert(se.serMClkCfg == 0U && vote.gpll0Writes == 0U && gcc.writes == 0U);
    }

    // 8c. DFS=0 MND parent (48 MHz) & DFS=1 non-TCXO level 0 (48 MHz) with gk-touch-12m=0 -> real div=5 (9.6 MHz), 0 writes.
    for (uint32_t dfsr : {0U, kGccDfsEnableBit}) {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.seClkSelRef  = &se.clkSel;
        gcc.gpll0Locked  = true;
        gcc.rcgDfsr      = dfsr;
        gcc.rcgCfg       = (2U << 12) | (6U << 8) | 1U; // GPLL0_EVEN 300M * 4/25 = 48 MHz
        gcc.rcgM         = 4U;
        gcc.rcgN         = (~(25U - 4U)) & 0xffffU;
        populateSc8280xpDfsTable(gcc);
        gcc.dfsCfg[0]    = gcc.rcgCfg;
        gcc.dfsM[0]      = gcc.rcgM;
        gcc.dfsN[0]      = gcc.rcgN;

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiFallbackHz9M6, kSpiTcxoHz) == nullptr);
        assert(vote.gpll0Writes == 0U && gcc.writes == 0U);
        assert(sess.sclkHz == 48000000U && sess.clkDiv == 5U && sess.actualSpeedHz == 9600000U);
        releaseFifoSession(gcc, vote, se, sess);
        assert(se.serMClkCfg == 0U && vote.gpll0Writes == 0U && gcc.writes == 0U);
    }

    // 9. Unconfirmed parent clock (unlocked GPLL0, unknown srcSel, unreadable CFG_RCGR/DFSR) ->
    //    fail closed ("clk-src-unknown"), gate SER_M_CLK_CFG=0, 0 GCC/GPLL0 writes, sess.active==false!
    {
        struct BadParentCase {
            uint32_t dfsr, cfg, dfs0;
            bool gpll0Locked;
        } cases[] = {
            {0U,               kGccSe6Cfg120MHz, 0U,               false}, // DFS=0, 120 MHz, GPLL0 unlocked
            {0U,               (3U << 8) | 1U,   0U,               true},  // DFS=0, unknown srcSel=3
            {0U,               UINT32_MAX,       0U,               true},  // DFS=0, unreadable CFG_RCGR
            {UINT32_MAX,       0U,               0U,               true},  // unreadable SE_CMD_DFSR
            {kGccDfsEnableBit, 0U,               kGccSe6Cfg120MHz, false}, // DFS=1, lvl0=GPLL0 unlocked
        };
        for (const auto &tc : cases) {
            MockVoteBus vote{};
            MockSessionBus wrapper{kQup0WrapperBase, false, true};
            MockSessionBus se{kQup0Se6Base, false, false};
            MockGccBus gcc{};
            gcc.gpll0VoteRef = &vote.gpll0Vote;
            gcc.appsVoteRef  = &vote.appsVote;
            gcc.seSerMClkRef = &se.serMClkCfg;
            gcc.seClkSelRef  = &se.clkSel;
            gcc.gpll0Locked  = tc.gpll0Locked;
            gcc.rcgDfsr      = tc.dfsr;
            gcc.rcgCfg       = tc.cfg;
            populateSc8280xpDfsTable(gcc);
            gcc.dfsCfg[0]    = tc.dfs0;

            Session sess{};
            const char *err = acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiFallbackHz9M6, kSpiTcxoHz);
            assert(err != nullptr && strcmp(err, "clk-src-unknown") == 0);
            assert(!sess.active);
            assert(se.serMClkCfg == 0U);
            assert(gcc.writes == 0U && vote.gpll0Writes == 0U);
        }
    }

    // 10. DFS=1 unlatched fallback stuck at level 4 (120 MHz) -> fail closed ("dfs-unlatched"),
    //     gate SER_M_CLK_CFG=0, sess.active==false! Positive control: level 4 -> 0 succeeds cleanly.
    for (uint32_t targetHz : {kSpiTargetHz12M, kSpiFallbackHz9M6}) {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef          = &vote.gpll0Vote;
        gcc.appsVoteRef           = &vote.appsVote;
        gcc.seSerMClkRef          = &se.serMClkCfg;
        gcc.seClkSelRef           = &se.clkSel;
        gcc.rcgDfsr               = kGccDfsEnableBit | (4U << kGccDfsActiveShift); // stuck at 120 MHz!
        gcc.dfsActiveNeverUpdates = true;
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        const char *err = acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, targetHz, kSpiTcxoHz);
        assert(err != nullptr && strcmp(err, "dfs-unlatched") == 0);
        assert(!sess.active && se.serMClkCfg == 0U && gcc.writes == 0U);
    }
    // 10b. DFS=1 SE_GENI_CLK_SEL stuck at 4 (readback != 0) -> fail closed ("dfs-unlatched").
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        se.clkSel = 4U;
        se.ignoreClkSelWrite = true;
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.seClkSelRef  = &se.clkSel;
        gcc.rcgDfsr      = kGccDfsEnableBit | (4U << kGccDfsActiveShift);
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        const char *err = acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz);
        assert(err != nullptr && strcmp(err, "dfs-unlatched") == 0);
        assert(!sess.active && se.serMClkCfg == 0U && gcc.writes == 0U);
    }
    // 10c. DFS=1 positive control: starts at level 4 (120 MHz), hardware actually switches to level 0
    //      on gk-touch-12m=0 -> succeeds cleanly at 9.6 MHz with dfsActiveLevel == 0!
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef = &vote.gpll0Vote;
        gcc.appsVoteRef  = &vote.appsVote;
        gcc.seSerMClkRef = &se.serMClkCfg;
        gcc.seClkSelRef  = &se.clkSel;
        gcc.rcgDfsr      = kGccDfsEnableBit | (4U << kGccDfsActiveShift);
        populateSc8280xpDfsTable(gcc);

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiFallbackHz9M6, kSpiTcxoHz) == nullptr);
        assert(sess.active && sess.clockMode == kClkModeTcxo && sess.dfsActiveLevel == 0U);
        assert(sess.sclkHz == kSpiTcxoHz && sess.clkDiv == 2U && sess.actualSpeedHz == kSpiFallbackHz9M6);
        assert(gcc.writes == 0U && vote.gpll0Writes == 0U);
        releaseFifoSession(gcc, vote, se, sess);
    }

    // 11. DFS=0 RCG restore failures -> fail closed ("rcg-restore-failed"), SER_M_CLK_CFG=0, !sess.active!
    // 11a: CMD_UPDATE stays permanently stuck after restore attempt.
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef        = &vote.gpll0Vote;
        gcc.appsVoteRef         = &vote.appsVote;
        gcc.seSerMClkRef        = &se.serMClkCfg;
        gcc.rcgDfsr             = 0U;
        gcc.rcgCfg              = 0x00000001U;
        gcc.rcgCfgOrigSnapshot  = gcc.rcgCfg;
        gcc.stickCmdUpdateForever = true;

        Session sess{};
        const char *err = acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz);
        assert(err != nullptr && strcmp(err, "rcg-restore-failed") == 0);
        assert(!sess.active && se.serMClkCfg == 0U);
    }
    // 11b: CFG_RCGR stays stuck at 0x109 after restore attempt.
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef              = &vote.gpll0Vote;
        gcc.appsVoteRef               = &vote.appsVote;
        gcc.seSerMClkRef              = &se.serMClkCfg;
        gcc.rcgDfsr                   = 0U;
        gcc.rcgCfg                    = 0x00000001U;
        gcc.rcgCfgOrigSnapshot        = gcc.rcgCfg;
        gcc.stickCmdUpdateUntilRestore = true;
        gcc.stickCfgAtTargetOnRestore = true;

        Session sess{};
        const char *err = acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz);
        assert(err != nullptr && strcmp(err, "rcg-restore-failed") == 0);
        assert(!sess.active && se.serMClkCfg == 0U);
    }
    // 11c: Restored original parent was 48 MHz (non-TCXO) -> fallback divides from 48 MHz (div=5 = 9.6 MHz),
    //      NEVER hardcoded 19.2 MHz (which would compute div=2 = 24 MHz overclock!).
    {
        MockVoteBus vote{};
        MockSessionBus wrapper{kQup0WrapperBase, false, true};
        MockSessionBus se{kQup0Se6Base, false, false};
        MockGccBus gcc{};
        gcc.gpll0VoteRef    = &vote.gpll0Vote;
        gcc.appsVoteRef     = &vote.appsVote;
        gcc.seSerMClkRef    = &se.serMClkCfg;
        gcc.rcgDfsr         = 0U;
        gcc.rcgCfg          = (2U << 12) | (6U << 8) | 1U; // 48 MHz GPLL0_EVEN MND
        gcc.rcgM            = 4U;
        gcc.rcgN            = (~(25U - 4U)) & 0xffffU;
        gcc.ignoreCfgWrites = true; // switch to 120 MHz rejected, stays cleanly at 48 MHz

        Session sess{};
        assert(acquireFifoSession(gcc, vote, wrapper, se, sess, 0U, 0U, kSpiTargetHz12M, kSpiTcxoHz) == nullptr);
        assert(sess.active && sess.clockMode == kClkModeTcxo && !sess.rcgModified);
        assert(sess.sclkHz == 48000000U && sess.clkDiv == 5U && sess.actualSpeedHz == 9600000U);
        releaseFifoSession(gcc, vote, se, sess);
    }
}

} // namespace

int main() {
    testGeniFifoFastPath();
    testPaceAndWait();
    testFrameHash();
    testDfsDecodeAndSelection();
    testAcquireSessionDualModeAndFailClosed();
    puts("PASS touch_spi_host (GENI FIFO fast path, edge-latch pace, frame hash dedupe, SE6 12MHz DFS/RCG)");
    return 0;
}
