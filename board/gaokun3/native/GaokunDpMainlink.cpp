// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpMainlink.cpp: QMP DP mainlink + DP controller link/clock adapter.

#include "GaokunDpMainlink.h"

#ifndef GK_DP_STEP
#define GK_DP_STEP(n,s) ((void)0)
#endif
namespace GaokunDp {
namespace {

constexpr uint32_t kDispccBase = 0x0af00000u;
constexpr uint32_t kQmpPcsPowerDownOff = 0x1440u; // base+0x1400+0x40

// qmp_v5_dp_serdes_tbl (fork 1379-1403), offsets relative to DP_SERDES.
constexpr DpRegVal kSerdesTbl[] = {
    {0x184, 0x05}, {0x094, 0x3b}, {0x04c, 0x02}, {0x048, 0x0c},
    {0x050, 0x06}, {0x154, 0x30}, {0x058, 0x0f}, {0x084, 0x36},
    {0x088, 0x36}, {0x07c, 0x16}, {0x080, 0x16}, {0x074, 0x06},
    {0x078, 0x06}, {0x17c, 0x02}, {0x0ec, 0x3f}, {0x0f0, 0x00},
    {0x10c, 0x02}, {0x0cc, 0x00}, {0x00c, 0x0a}, {0x168, 0x0a},
    {0x108, 0x00}, {0x044, 0x17}, {0x174, 0x1f},
};
constexpr uint32_t kSerdesTblCount = (uint32_t)(sizeof(kSerdesTbl) / sizeof(kSerdesTbl[0]));

// qmp_v4_dp_serdes_tbl_{rbr,hbr,hbr2,hbr3} (fork 1322-1360).
constexpr DpRegVal kRateRbr[] = {
    {0x158, 0x05}, {0x0bc, 0x69}, {0x0d0, 0x80}, {0x0d4, 0x07},
    {0x0ac, 0x6f}, {0x0b0, 0x08}, {0x0a4, 0x04},
};
constexpr DpRegVal kRateHbr[] = {
    {0x158, 0x03}, {0x0bc, 0x69}, {0x0d0, 0x80}, {0x0d4, 0x07},
    {0x0ac, 0x0f}, {0x0b0, 0x0e}, {0x0a4, 0x08},
};
constexpr DpRegVal kRateHbr2[] = {
    {0x158, 0x01}, {0x0bc, 0x8c}, {0x0d0, 0x00}, {0x0d4, 0x0a},
    {0x0ac, 0x1f}, {0x0b0, 0x1c}, {0x0a4, 0x08},
};
constexpr DpRegVal kRateHbr3[] = {
    {0x158, 0x00}, {0x0bc, 0x69}, {0x0d0, 0x80}, {0x0d4, 0x07},
    {0x0ac, 0x2f}, {0x0b0, 0x2a}, {0x0a4, 0x08},
};
constexpr uint32_t kRateTblCount = 7u;

// qmp_v5_5nm_dp_tx_tbl (fork 1419-1432), relative to TXA/TXB.
constexpr DpRegVal kTxTbl[] = {
    {0x80, 0x51}, {0x48, 0x1a}, {0xb0, 0x40}, {0x20, 0x00},
    {0xe4, 0xff}, {0x08, 0x0f}, {0x1c, 0x03}, {0xac, 0x0f},
    {0x54, 0x00}, {0x30, 0x11}, {0x34, 0x11}, {0xd8, 0x01},
};
constexpr uint32_t kTxTblCount = (uint32_t)(sizeof(kTxTbl) / sizeof(kTxTbl[0]));

// qmp_v4_dp_aux_init (fork 3748-3774), relative to QMP base.
constexpr DpRegVal kAuxInitTbl[] = {
    {0x2218, 0x67}, {0x2044, 0x17}, {0x2220, 0x00}, {0x2224, 0x13},
    {0x2228, 0xa4}, {0x222c, 0x00}, {0x2230, 0x0a}, {0x2234, 0x26},
    {0x2238, 0x0a}, {0x223c, 0x03}, {0x2240, 0xb7}, {0x2244, 0x03},
    {0x2254, 0x1f},
};
constexpr uint32_t kAuxInitTblCount = (uint32_t)(sizeof(kAuxInitTbl) / sizeof(kAuxInitTbl[0]));

// qmp_dp_v5_voltage_swing / pre_emphasis tables (fork 2437-2462).
constexpr uint8_t kSwingHbr3[4][4] = {
    {0x22, 0x32, 0x36, 0x3a}, {0x29, 0x39, 0x3f, 0xff},
    {0x30, 0x3f, 0xff, 0xff}, {0x3f, 0xff, 0xff, 0xff},
};
constexpr uint8_t kPreHbr3[4][4] = {
    {0x20, 0x2c, 0x35, 0x3b}, {0x22, 0x2e, 0x36, 0xff},
    {0x22, 0x31, 0xff, 0xff}, {0x24, 0xff, 0xff, 0xff},
};
constexpr uint8_t kSwingHbrRbr[4][4] = {
    {0x28, 0x2f, 0x36, 0x3f}, {0x31, 0x3e, 0x3f, 0xff},
    {0x36, 0x3f, 0xff, 0xff}, {0x3f, 0xff, 0xff, 0xff},
};
constexpr uint8_t kPreHbrRbr[4][4] = {
    {0x20, 0x2d, 0x34, 0x3a}, {0x20, 0x2e, 0x35, 0xff},
    {0x20, 0x2e, 0xff, 0xff}, {0x24, 0xff, 0xff, 0xff},
};

bool validRate(uint32_t r) {
    return r == kDpRateRbrKbps || r == kDpRateHbrKbps ||
           r == kDpRateHbr2Kbps || r == kDpRateHbr3Kbps;
}

bool validLanes(uint8_t l) { return l == 1u || l == 2u || l == 4u; }

const DpRegVal *rateTable(uint32_t r) {
    switch (r) {
        case kDpRateRbrKbps: return kRateRbr;
        case kDpRateHbrKbps: return kRateHbr;
        case kDpRateHbr2Kbps: return kRateHbr2;
        case kDpRateHbr3Kbps: return kRateHbr3;
        default: return nullptr;
    }
}

} // namespace

bool DpQmp::rwRead(uint32_t off, uint32_t &v) {
    v = bus_.read32(bus_.ctx, port_.qmpBase + off);
    lastRead_ = v;
    return v != kMmioReadInvalid;
}

bool DpQmp::rwWrite(uint32_t off, uint32_t v) {
    bus_.write32(bus_.ctx, port_.qmpBase + off, v);
    return true;
}

bool DpQmp::rmwOr(uint32_t off, uint32_t mask) {
    uint32_t v = 0;
    if (!rwRead(off, v)) return false;
    return rwWrite(off, (v & 0xffu) | mask);
}

bool DpQmp::rmwAnd(uint32_t off, uint32_t mask) {
    uint32_t v = 0;
    if (!rwRead(off, v)) return false;
    return rwWrite(off, (v & 0xffu) & mask);
}

bool DpQmp::writeTable(uint32_t base, const DpRegVal *tbl, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        if (tbl[i].off > 0x3fffu) return false;
        rwWrite(base + tbl[i].off, tbl[i].val);
    }
    return true;
}

bool DpQmp::pollSet(uint32_t addr, uint32_t mask, uint32_t stepIndex) {
    lastStep_ = stepIndex;
    uint32_t waited = 0, v = 0;
    for (;;) {
        if (rwRead(addr, v) && (v & mask) == mask) return true;
        if (waited >= cfg_.pollTimeoutUs) return false;
        const uint32_t d = (cfg_.pollTimeoutUs - waited < cfg_.pollStepUs)
            ? (cfg_.pollTimeoutUs - waited) : cfg_.pollStepUs;
        bus_.delayUs(bus_.ctx, d ? d : 1u);
        waited += d;
    }
}

bool DpQmp::pollClear(uint32_t addr, uint32_t mask, uint32_t stepIndex) {
    lastStep_ = stepIndex;
    uint32_t waited = 0, v = 0;
    for (;;) {
        if (rwRead(addr, v) && (v & mask) == 0u) return true;
        if (waited >= cfg_.pollTimeoutUs) return false;
        const uint32_t d = (cfg_.pollTimeoutUs - waited < cfg_.pollStepUs)
            ? (cfg_.pollTimeoutUs - waited) : cfg_.pollStepUs;
        bus_.delayUs(bus_.ctx, d ? d : 1u);
        waited += d;
    }
}

bool DpQmp::initComDpOnly(bool reverse) {
    lastStep_ = 100;
    if (!rmwOr(0x0008u, 0x1u)) return false;              // POWER_DOWN_CTRL
    lastStep_ = 101;
    if (!rmwOr(0x001cu, 0x3fu)) return false;             // RESET_OVRD_CTRL
    lastStep_ = 102;
    if (!rwWrite(0x0010u, reverse ? 0x03u : 0x02u)) return false; // TYPEC
    lastStep_ = 103;
    if (!rwWrite(0x0000u, 0x02u)) return false;           // PHY_MODE = DP_ONLY
    lastStep_ = 104;
    if (!rmwAnd(0x001cu, ~0x03u)) return false;           // release DP reset
    lastStep_ = 105;
    if (!rmwAnd(0x000cu, ~0x03u)) return false;           // SWI_CTRL
    lastStep_ = 106;
    if (!rmwAnd(0x0004u, ~0x01u)) return false;           // SW_RESET
    if (cfg_.writePcsPowerDown) {
        lastStep_ = 107;
        if (!rmwOr(kQmpPcsPowerDownOff, 0x1u)) return false;
    }
    lastStep_ = 108;
    for (uint32_t i = 0; i < kAuxInitTblCount; ++i)
        rwWrite(kAuxInitTbl[i].off, kAuxInitTbl[i].val);
    comReady_ = true;
    lastStep_ = 0;
    return true;
}

bool DpQmp::configureMainlink(uint32_t rateKbps, uint8_t lanes, bool reverse,
                              bool ssc) {
    (void)ssc; // SSC comes from DPCD; the TX tables cover both 0.5% modes.
    if (!validRate(rateKbps) || !validLanes(lanes)) return false;
    const DpRegVal *rt = rateTable(rateKbps);
    if (rt == nullptr) return false;

    GK_DP_STEP(601, "serdes");
    lastStep_ = 200;
    if (!writeTable(kQmpDpSerdesOff, kSerdesTbl, kSerdesTblCount)) return false;
    GK_DP_STEP(602, "pll-rate");
    lastStep_ = 201;
    if (!writeTable(kQmpDpSerdesOff, rt, kRateTblCount)) return false;
    GK_DP_STEP(603, "tx-a");
    lastStep_ = 202;
    if (!writeTable(kQmpTxaOff, kTxTbl, kTxTblCount)) return false;
    GK_DP_STEP(604, "tx-b");
    if (!writeTable(kQmpTxbOff, kTxTbl, kTxTblCount)) return false;
    GK_DP_STEP(605, "tx-default");
    lastStep_ = 203;
    for (uint32_t tx = 0; tx < 2u; ++tx) {
        const uint32_t b = tx ? kQmpTxbOff : kQmpTxaOff;
        rwWrite(b + kQmpTxDrvLvl, 0x27u);
        rwWrite(b + kQmpTxEmpPost1Lvl, 0x20u);
    }

    // qmp_v4_configure_dp_tx applies the initial swing before PLL startup.
    if (!setSwing(rateKbps,0,0)) return false;

    // qmp_combo_configure_dp_mode (corrected PD_CTL values).
    GK_DP_STEP(606, "phy-power");
    lastStep_ = 204;
    uint32_t pd = 0x65u;
    if (lanes == 4u || reverse) pd |= 0x08u;
    if (lanes == 4u || !reverse) pd |= 0x10u;
    if (!rwWrite(kQmpDpPhyOff + kQmpDpPhyPdCtl, pd)) return false;
    GK_DP_STEP(607, "orientation");
    lastStep_ = 205;
    if (!rwWrite(kQmpDpPhyOff + kQmpDpPhyMode, reverse ? 0x4cu : 0x5cu))
        return false;
    GK_DP_STEP(608, "lane-control");
    lastStep_ = 206;
    if (!rwWrite(kQmpDpPhyOff + kQmpDpPhyAuxCfg1, 0x13u)) return false;
    if (!rwWrite(kQmpDpPhyOff + kQmpDpPhyAuxCfg2, 0xa4u)) return false;
    if (!rwWrite(kQmpDpPhyOff + kQmpDpPhyTx0Tx1LaneCtl, 0x05u)) return false;
    if (!rwWrite(kQmpDpPhyOff + kQmpDpPhyTx2Tx3LaneCtl, 0x05u)) return false;

    uint32_t vco = 0;
    if (rateKbps == kDpRateRbrKbps || rateKbps == kDpRateHbrKbps) vco = 1u;
    else if (rateKbps == kDpRateHbr2Kbps) vco = 2u;
    else vco = 0u;
    GK_DP_STEP(609, "vco");
    lastStep_ = 207;
    if (!rwWrite(kQmpDpPhyOff + kQmpDpPhyVcoDiv, vco)) return false;

    const uint32_t phyCfg = kQmpDpPhyOff + kQmpDpPhyCfg;
    GK_DP_STEP(610, "phy-start");
    lastStep_ = 208;
    rwWrite(phyCfg, 0x01u);
    rwWrite(phyCfg, 0x05u);
    rwWrite(phyCfg, 0x01u);
    rwWrite(phyCfg, 0x09u);
    rwWrite(kQmpDpSerdesOff + kQmpSerdesResetSmCntrl, 0x20u);

    GK_DP_STEP(611, "pll-lock");
    lastStep_ = 209;
    if (!pollSet(kQmpDpSerdesOff + kQmpSerdesCReadyStatus, 1u, 210)) return false;
    if (!pollSet(kQmpDpSerdesOff + kQmpSerdesCmnStatus, 1u, 211)) return false;
    if (!pollSet(kQmpDpSerdesOff + kQmpSerdesCmnStatus, 2u, 212)) return false;
    GK_DP_STEP(612, "phy-ready");
    rwWrite(phyCfg, 0x19u);
    if (!pollSet(kQmpDpPhyOff + kQmpDpPhyStatus, 1u, 213)) return false;
    if (!pollSet(kQmpDpPhyOff + kQmpDpPhyStatus, 2u, 214)) return false;

    // Per-lane bias / driver enable (fork qmp_v4_configure_dp_phy).
    uint32_t bias0 = 0x3f, bias1 = 0x3f, drvr0 = 0x10, drvr1 = 0x10;
    if (lanes == 1u) {
        if (reverse) { bias0 = 0x3e; bias1 = 0x15; drvr0 = 0x13; drvr1 = 0x10; }
        else { bias0 = 0x15; bias1 = 0x3e; drvr0 = 0x10; drvr1 = 0x13; }
    } else if (lanes == 2u) {
        if (reverse) { bias0 = 0x3f; bias1 = 0x15; }
        else { bias0 = 0x15; bias1 = 0x3f; }
    }
    GK_DP_STEP(613, "bias");
    lastStep_ = 215;
    rwWrite(kQmpTxaOff + kQmpTxHighzDrvrEn, drvr0);
    rwWrite(kQmpTxaOff + kQmpTxTransceiverBiasEn, bias0);
    rwWrite(kQmpTxbOff + kQmpTxHighzDrvrEn, drvr1);
    rwWrite(kQmpTxbOff + kQmpTxTransceiverBiasEn, bias1);

    GK_DP_STEP(614, "settle");
    lastStep_ = 216;
    rwWrite(phyCfg, 0x18u);
    bus_.delayUs(bus_.ctx, cfg_.phyCfg18SettleUs);
    rwWrite(phyCfg, 0x19u);
    if (!pollSet(kQmpDpPhyOff + kQmpDpPhyStatus, 2u, 217)) return false;
    GK_DP_STEP(615, "polarity");
    rwWrite(kQmpTxaOff + kQmpTxPolInv, 0x0au);
    rwWrite(kQmpTxbOff + kQmpTxPolInv, 0x0au);
    rwWrite(kQmpTxaOff + kQmpTxDrvLvl, 0x27u);
    rwWrite(kQmpTxbOff + kQmpTxDrvLvl, 0x27u);
    rwWrite(kQmpTxaOff + kQmpTxEmpPost1Lvl, 0x20u);
    rwWrite(kQmpTxbOff + kQmpTxEmpPost1Lvl, 0x20u);

    rate_ = rateKbps;
    lanes_ = lanes;
    lastStep_ = 0;
    return true;
}

bool DpQmp::setSwing(uint32_t rateKbps, uint8_t v, uint8_t p) {
    if (!validRate(rateKbps) || v > 3u || p > 3u) return false;
    const bool lowRate = (rateKbps <= kDpRateHbrKbps);
    const uint8_t vs = lowRate ? kSwingHbrRbr[v][p] : kSwingHbr3[v][p];
    const uint8_t pe = lowRate ? kPreHbrRbr[v][p] : kPreHbr3[v][p];
    if (vs == 0xffu || pe == 0xffu) return false;
    const uint32_t vOut = (uint32_t)vs | 0x20u;
    const uint32_t pOut = (uint32_t)pe | 0x20u;
    rwWrite(kQmpTxaOff + kQmpTxDrvLvl, vOut);
    rwWrite(kQmpTxaOff + kQmpTxEmpPost1Lvl, pOut);
    rwWrite(kQmpTxbOff + kQmpTxDrvLvl, vOut);
    rwWrite(kQmpTxbOff + kQmpTxEmpPost1Lvl, pOut);
    return true;
}

bool DpQmp::powerDown() {
    // Android qmp_combo_dp_power_off: PSR_PWRDN alone. 0x67 is AUX init.
    rwWrite(kQmpDpPhyOff + kQmpDpPhyPdCtl, 0x02u);
    comReady_ = false;
    return true;
}

// ---------------------------------------------------------------------------
// DpCtrl
// ---------------------------------------------------------------------------
bool DpCtrl::rwRead(uint32_t off, uint32_t &v) {
    v = bus_.read32(bus_.ctx, port_.dpLinkBase + off);
    lastRead_ = v;
    return v != kMmioReadInvalid;
}

bool DpCtrl::rwWrite(uint32_t off, uint32_t v) {
    bus_.write32(bus_.ctx, port_.dpLinkBase + off, v);
    return true;
}

bool DpCtrl::pollSet(uint32_t addr, uint32_t mask, uint32_t stepUs,
                     uint32_t timeoutUs) {
    uint32_t waited = 0, v = 0;
    for (;;) {
        v = bus_.read32(bus_.ctx, addr);
        lastRead_ = v;
        if (v != kMmioReadInvalid && (v & mask) == mask) return true;
        if (waited >= timeoutUs) return false;
        const uint32_t d = (timeoutUs - waited < stepUs) ? (timeoutUs - waited) : stepUs;
        bus_.delayUs(bus_.ctx, d ? d : 1u);
        waited += d;
    }
}

// Match msm_dp_ctrl_off_link: reset the DP controller (not PHY/PLL)
// after mainlink disable while the link clocks are still running.
bool DpCtrl::resetController() {
    const uint32_t addr=port_.dpAhbBase+kDpAhbSwReset;
    const uint32_t saved=bus_.read32(bus_.ctx,addr);
    if (saved==kMmioReadInvalid || (saved&1u)) return false;
    bus_.write32(bus_.ctx,addr,saved|1u);
    bus_.delayUs(bus_.ctx,1000u);
    bus_.write32(bus_.ctx,addr,saved);
    const uint32_t check=bus_.read32(bus_.ctx,addr);
    return check!=kMmioReadInvalid && !(check&1u);
}

bool DpCtrl::resetHost() {
    lastStep_ = 300;
    uint32_t ahb = port_.dpAhbBase;
    bus_.write32(bus_.ctx, ahb + kDpAhbPhyCtrl, kDpAhbPhyCtrlSwResetPll);
    bus_.delayUs(bus_.ctx, cfg_.resetUs);
    bus_.write32(bus_.ctx, ahb + kDpAhbPhyCtrl, 0u);
    lastStep_ = 301;
    bus_.write32(bus_.ctx, ahb + kDpAhbSwReset, 1u);
    bus_.delayUs(bus_.ctx, cfg_.resetUs);
    bus_.write32(bus_.ctx, ahb + kDpAhbSwReset, 0u);
    // AHB is available here. LINK is not clocked until configure(), so
    // even an optional reachability read must wait for that point.
    lastStep_ = 0;
    return true;
}

bool DpCtrl::enableMainlink() {
    uint32_t v = 0;
    if (!rwRead(kDpLinkMainlinkCtrl, v)) return false;
    lastStep_ = 310;
    rwWrite(kDpLinkMainlinkCtrl, v & ~(kDpLinkMainlinkReset | kDpLinkMainlinkEnable));
    rwWrite(kDpLinkMainlinkCtrl, (v & ~kDpLinkMainlinkEnable) | kDpLinkMainlinkReset);
    rwWrite(kDpLinkMainlinkCtrl, (v & ~(kDpLinkMainlinkReset | kDpLinkMainlinkEnable)));
    rwWrite(kDpLinkMainlinkCtrl,
            (v & ~kDpLinkMainlinkReset) | kDpLinkMainlinkEnable |
                kDpLinkFbBoundarySel);
    lastStep_ = 0;
    return true;
}

bool DpCtrl::configureSource(uint8_t lanes, bool enhanced, bool assr,
                             uint8_t bpcCode) {
    if (!validLanes(lanes)) return false;
    // DP_CONFIGURATION_CTRL_* (fork dp_reg.h:143-159):
    //   SYNC_ASYNC_CLK=1, STATIC_DYNAMIC_CN=2, P_INTERLACED(progressive)=4,
    //   NUM_OF_LANES=(lanes-1)<<4, ENHANCED_FRAMING=0x40, BPC=tbd<<8,
    //   ASSR=0x400, LSCLK_DIV=2<<13.
    uint32_t linkCfg = 0x4000u | 0x0004u | 0x0002u | 0x0001u;
    linkCfg |= ((uint32_t)(lanes - 1u) & 0x0fu) << 4;
    if (enhanced) linkCfg |= 0x0040u;
    if (assr) linkCfg |= 0x0400u;
    rwWrite(kDpLinkConfigurationCtrl, linkCfg);
    // config_ctrl_streams: RGB444, 8bpc (tbd=1 -> bit8), SEND_VSC off.
    uint32_t streamCfg = linkCfg & ~0x1880u;
    streamCfg |= ((uint32_t)bpcCode & 0x03u) << 8;
    rwWrite(kDpLinkConfigurationCtrl, streamCfg);
    return true;
}

bool DpCtrl::disableMainlink() {
    uint32_t v = 0;
    if (!rwRead(kDpLinkMainlinkCtrl, v)) return false;
    rwWrite(kDpLinkMainlinkCtrl, v & ~kDpLinkMainlinkEnable);
    return true;
}

bool DpCtrl::setPattern(uint8_t stateBit) {
    if (stateBit > 4u) return false;
    const uint32_t state = stateBit ? (1u << (stateBit - 1u)) : 0u;
    lastStep_ = 320;
    if (!rwWrite(kDpLinkStateCtrl, state)) return false;
    if (stateBit == 0u) { lastStep_ = 0; return true; }
    const uint32_t readyMask = 1u << (stateBit + 2u);
    if (!pollSet(port_.dpLinkBase + kDpLinkMainlinkReady, readyMask,
                 cfg_.patternPollStepUs, cfg_.patternPollTimeoutUs)) {
        lastStep_ = 321;
        return false;
    }
    lastStep_ = 0;
    return true;
}

bool DpCtrl::clearPatternAndWait() {
    return setPattern(0u);
}

bool DpCtrl::sendVideo() {
    lastStep_ = 330;
    rwWrite(kDpLinkStateCtrl, 0x80u);
    if (!pollSet(port_.dpAhbBase + kDpAhbIntrStatus2, kDpAhbIntrReadyForVideo,
                 cfg_.videoPollStepUs, cfg_.videoPollTimeoutUs)) {
        lastStep_ = 331;
        return false;
    }
    // Acknowledge READY_FOR_VIDEO (status<<1 in the AHB pack).
    bus_.write32(bus_.ctx, port_.dpAhbBase + kDpAhbIntrStatus2, 1u << 1);
    lastStep_ = 0;
    return true;
}

// ---------------------------------------------------------------------------
// DpLinkClocks
// ---------------------------------------------------------------------------
bool DpLinkClocks::updateRcg(uint32_t cmdOff, uint32_t cfgOff, uint32_t cfg) {
    const uint32_t base = kDispccBase;
    const uint32_t cfgAddr = base + cfgOff;
    const uint32_t cmdAddr = base + cmdOff;
    bus_.write32(bus_.ctx, cfgAddr, cfg);
    lastStep_ = 400;
    uint32_t v = bus_.read32(bus_.ctx, cmdAddr);
    if (v == kMmioReadInvalid) return false;
    bus_.write32(bus_.ctx, cmdAddr, v | 1u);
    // RCG update bit self-clears once the new parent/divider takes effect.
    for (uint32_t waited = 0;;) {
        v = bus_.read32(bus_.ctx, cmdAddr);
        if (v != kMmioReadInvalid && (v & 1u) == 0u) return true;
        if (waited >= 10000u) return false;
        bus_.delayUs(bus_.ctx, 100u);
        waited += 100u;
    }
}

bool DpLinkClocks::enableBranch(uint32_t off) {
    const uint32_t addr = kDispccBase + off;
    uint32_t v = bus_.read32(bus_.ctx, addr);
    if (v == kMmioReadInvalid) return false;
    if ((v & 1u) == 0u) {
        if (acquiredCount_ >= 2u) return false;
        bus_.write32(bus_.ctx, addr, v | 1u);
        acquired_[acquiredCount_++] = off;
    }
    // Wait for branch enable (bit0=1) and CLK_OFF (bit31=0). On DISPCC the
    // branch's halt_reg is the same CBCR; do not touch shared AHB/XO branches.
    for (uint32_t waited = 0;;) {
        const uint32_t r = bus_.read32(bus_.ctx, addr);
        if (r != kMmioReadInvalid && (r & 1u) != 0u && (r & (1u << 31)) == 0u)
            return true;
        if (waited >= 10000u) return false;
        bus_.delayUs(bus_.ctx, 100u);
        waited += 100u;
    }
}

bool DpLinkClocks::enable(uint32_t rateKbps) {
    if (!validRate(rateKbps)) return false;
    const uint32_t cmd = port_.dispccLinkCmdRcg;
    GK_DP_STEP(616, "link-rcg");
    // SC8280XP disp_cc_parent_map_0: DP0 link=1, DP1 link=2.
    const uint32_t linkSource=port_.port==1u ? 2u : 1u;
    if (!updateRcg(cmd, cmd + 4u, (linkSource << 8) | 1u)) {
        lastStep_ = 401;
        return false;
    }
    GK_DP_STEP(617, "link-clock");
    if (!enableBranch(port_.dispccLinkCbcr)) {
        lastStep_ = 402;
        return false;
    }
    GK_DP_STEP(618, "interface-clock");
    if (!enableBranch(port_.dispccLinkIntfCbcr)) {
        lastStep_ = 403;
        disable();
        return false;
    }
    enabled_ = true;
    lastStep_ = 0;
    return true;
}

void DpLinkClocks::disable() {
    for (uint32_t i = acquiredCount_; i > 0u; --i) {
        const uint32_t off = acquired_[i - 1u];
        const uint32_t addr = kDispccBase + off;
        const uint32_t v = bus_.read32(bus_.ctx, addr);
        if (v != kMmioReadInvalid && (v & 1u) != 0u)
            bus_.write32(bus_.ctx, addr, v & ~1u);
    }
    acquiredCount_ = 0;
    enabled_ = false;
}

// ---------------------------------------------------------------------------
// DpLinkHardware
// ---------------------------------------------------------------------------
bool DpLinkHardware::prepare() {
    if (prepared_) return true;
    if (!ctrl_.resetHost()) {
        lastStep_ = 500;
        return false;
    }
    if (!qmp_.initComDpOnly(reverse_)) {
        lastStep_ = 501 + qmp_.lastStep();
        return false;
    }
    prepared_ = true;
    lastStep_ = 0;
    return true;
}

bool DpLinkHardware::configure(uint32_t rateKbps, uint8_t lanes, bool enhanced,
                               bool ssc) {
    if (configured_) resetLink();
    if (!prepared_ && !prepare()) return false;
    if (!qmp_.configureMainlink(rateKbps, lanes, reverse_, ssc)) {
        lastStep_ = 510 + qmp_.lastStep();
        qmp_.powerDown();
        return false;
    }
    if (!clocks_.enable(rateKbps)) {
        lastStep_ = 520 + clocks_.lastStep();
        clocks_.disable();
        qmp_.powerDown();
        return false;
    }
    // Linux config_ctrl_link + config_ctrl_streams run at the start of every
    // training attempt (fork dp_ctrl.c:1713-1714), before mainlink enable.
    // ASSR is currently not plumbed through DpLinkPhyOps; leave bit10 clear
    // here (DPCD 0x10a ASSR still follows the sink capability).
    GK_DP_STEP(619, "source");
    if (!ctrl_.configureSource(lanes, enhanced, false)) {
        lastStep_ = 525;
        clocks_.disable();
        qmp_.powerDown();
        return false;
    }
    GK_DP_STEP(620, "mainlink");
    if (!ctrl_.enableMainlink()) {
        lastStep_ = 530;
        clocks_.disable();
        qmp_.powerDown();
        return false;
    }
    GK_DP_STEP(621, "configured");
    currentRate_ = rateKbps;
    currentLanes_ = lanes;
    configured_ = true;
    lastStep_ = 0;
    return true;
}

bool DpLinkHardware::setSwing(uint8_t voltage, uint8_t pre) {
    if (!configured_) return false;
    return qmp_.setSwing(currentRate_, voltage, pre);
}

bool DpLinkHardware::setPattern(uint8_t stateBit) {
    return ctrl_.setPattern(stateBit);
}

void DpLinkHardware::resetLink() {
    (void)releaseLink(false);
}

bool DpLinkHardware::finishVideo() {
    return releaseLink(true);
}

bool DpLinkHardware::releaseLink(bool video) {
    if (!configured_) {
        // A failed training attempt may already have released the clocks
        // and powered the PHY down. The next mode needs fresh COM/AUX init.
        if (video) prepared_=false;
        return true;
    }
    ctrl_.setPattern(0u);
    const bool disabled=ctrl_.disableMainlink();
    const bool ok=disabled && (!video || ctrl_.resetController());
    clocks_.disable();
    if (prepared_) qmp_.powerDown();
    configured_ = false;
    currentRate_ = 0;
    currentLanes_ = 0;
    if (video) prepared_=false;
    return ok;
}

bool DpLinkHardware::cbConfigure(void *ctx, uint32_t rate, uint8_t lanes,
                                 bool enhanced, bool ssc) {
    return static_cast<DpLinkHardware *>(ctx)->configure(rate, lanes, enhanced, ssc);
}
bool DpLinkHardware::cbSwing(void *ctx, uint8_t v, uint8_t p) {
    return static_cast<DpLinkHardware *>(ctx)->setSwing(v, p);
}
bool DpLinkHardware::cbPattern(void *ctx, uint8_t stateBit) {
    return static_cast<DpLinkHardware *>(ctx)->setPattern(stateBit);
}
void DpLinkHardware::cbReset(void *ctx) {
    static_cast<DpLinkHardware *>(ctx)->resetLink();
}

DpLinkPhyOps DpLinkHardware::phyOps() {
    DpLinkPhyOps ops{};
    ops.ctx = this;
    ops.configureLink = &DpLinkHardware::cbConfigure;
    ops.setPattern = &DpLinkHardware::cbPattern;
    ops.setSwing = &DpLinkHardware::cbSwing;
    ops.resetLink = &DpLinkHardware::cbReset;
    return ops;
}

} // namespace GaokunDp
