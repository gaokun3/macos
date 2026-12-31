// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpMainlink.h: SC8280XP QMP0/QMP1 DP mainlink PHY programming, DP0/DP1
// controller link bring-up and DISPCC link clocks for the native DP path.
//
// Exact source: gaokun3 fork fc0dc32e (same values in mainline v6.12 unless
// noted):
//   drivers/phy/qualcomm/phy-qcom-qmp-combo.c: qmp_combo_com_init,
//     qmp_combo_dp_init, qmp_combo_dp_power_on, qmp_combo_dp_power_off,
//     qmp_v4_configure_dp_mode/phy, qmp_combo_configure_dp_swing,
//     qmp_v5_dp_serdes_tbl, qmp_v4_dp_serdes_tbl_*, qmp_v5_5nm_dp_tx_tbl.
//   drivers/gpu/drm/msm/dp/dp_ctrl.c (fork): mainlink_enable, state_ctrl,
//     set_pattern_state_bit, link clk enable/disable.
//   drivers/clk/qcom/dispcc-sc8280xp.c: DPTX0/1 LINK and LINK_INTF branches,
//     link RCG (cmd/cfg), byte divider.
// See research/qmp0-dp-aux.md, clocks-power-sbu.md and link-training.md.
//
// Safety/scope: DP-only mode (mux==2 / EC C0-DP). It reinitializes QMP only
// after the caller owns the external port (ExternalPortOwner::Dp). It never
// touches a live USB3 QMP, and never writes DISPCC AHB/XO/MDSS/USB30 GDSC or
// shared core resets. All hardware values are unverified on E Go until the
// gated bring-up boot; tests only prove the sequence/tables, not silicon.
#pragma once
#include <stdint.h>
#include "GaokunDpAux.h"
#include "GaokunDpLink.h"
#include "GaokunDpPort.h"

namespace GaokunDp {

struct DpRegVal {
    uint16_t off;
    uint8_t val;
};

// QMP v5/v4 DP offsets relative to QMP base (COM=0, TXA=0x400, TXB=0xa00,
// DP_SERDES=0x2000, DP_PHY=0x2200).
constexpr uint32_t kQmpTxaOff = 0x0400u;
constexpr uint32_t kQmpTxbOff = 0x0a00u;
constexpr uint32_t kQmpDpSerdesOff = 0x2000u;
constexpr uint32_t kQmpDpPhyOff = 0x2200u;

// QMP DP_PHY offsets (qmp_dp_phy = base + 0x2200).
constexpr uint32_t kQmpDpPhyCfg = 0x0010u;
constexpr uint32_t kQmpDpPhyCfg1 = 0x0014u;
constexpr uint32_t kQmpDpPhyPdCtl = 0x0018u;
constexpr uint32_t kQmpDpPhyMode = 0x001cu;
constexpr uint32_t kQmpDpPhyAuxCfg1 = 0x0024u;
constexpr uint32_t kQmpDpPhyAuxCfg2 = 0x0028u;
constexpr uint32_t kQmpDpPhyVcoDiv = 0x0070u;
constexpr uint32_t kQmpDpPhyTx0Tx1LaneCtl = 0x0078u;
constexpr uint32_t kQmpDpPhyTx2Tx3LaneCtl = 0x009cu;
constexpr uint32_t kQmpDpPhyStatus = 0x00dcu;

// QMP DP_SERDES offsets.
constexpr uint32_t kQmpSerdesResetSmCntrl = 0x009cu;
constexpr uint32_t kQmpSerdesCmnStatus = 0x0140u;
constexpr uint32_t kQmpSerdesCReadyStatus = 0x0178u;

// QMP TX offsets.
constexpr uint32_t kQmpTxEmpPost1Lvl = 0x000cu;
constexpr uint32_t kQmpTxDrvLvl = 0x0014u;
constexpr uint32_t kQmpTxTransceiverBiasEn = 0x0048u;
constexpr uint32_t kQmpTxHighzDrvrEn = 0x004cu;
constexpr uint32_t kQmpTxPolInv = 0x0050u;

// DP controller link block offsets (LINK base = port.dpLinkBase).
constexpr uint32_t kDpLinkMainlinkCtrl = 0x000u;
constexpr uint32_t kDpLinkStateCtrl = 0x004u;
constexpr uint32_t kDpLinkConfigurationCtrl = 0x008u;
constexpr uint32_t kDpLinkMvid = 0x010u;
constexpr uint32_t kDpLinkNvid = 0x018u;
constexpr uint32_t kDpLinkMsaHorVer = 0x01cu;
constexpr uint32_t kDpLinkStartHorVer = 0x020u;
constexpr uint32_t kDpLinkWidthPolarity = 0x024u;
constexpr uint32_t kDpLinkActiveHorVer = 0x028u;
constexpr uint32_t kDpLinkMisc1Misc0 = 0x02cu;
constexpr uint32_t kDpLinkValidBoundary = 0x030u;
constexpr uint32_t kDpLinkValidBoundary2 = 0x034u;
constexpr uint32_t kDpLinkL2pLaneMap = 0x038u;
constexpr uint32_t kDpLinkMainlinkReady = 0x040u;
constexpr uint32_t kDpLinkMainlinkLevels = 0x044u;
constexpr uint32_t kDpLinkTu = 0x04cu;
constexpr uint32_t kDpLinkMainlinkReset = 1u << 1;
constexpr uint32_t kDpLinkMainlinkEnable = 1u << 0;
constexpr uint32_t kDpLinkFbBoundarySel = 1u << 25; // 0x02000000

// AHB block offsets (AHB base = port.dpAhbBase).
constexpr uint32_t kDpAhbSwReset = 0x010u;
constexpr uint32_t kDpAhbPhyCtrl = 0x014u;
constexpr uint32_t kDpAhbIntrStatus = 0x020u;
constexpr uint32_t kDpAhbIntrStatus2 = 0x024u;
constexpr uint32_t kDpAhbPhyCtrlSwResetPll = 0x5u;
constexpr uint32_t kDpAhbIntrReadyForVideo = 1u << 0;

struct DpQmpConfig {
    uint32_t pollStepUs = 500u;
    uint32_t pollTimeoutUs = 10000u;
    uint32_t phyCfg18SettleUs = 2000u;
    // Initial COM/AUX/DP PHY writes at each configure attempt.
    bool writePcsPowerDown = true;
};

// QMP0/QMP1 DP-only COM + AUX init + mainlink PHY power-on sequence.
class DpQmp {
public:
    DpQmp(const MmioBus &bus, const DpPortMap &port,
          const DpQmpConfig &config = DpQmpConfig{})
        : bus_(bus), port_(port), cfg_(config) {}

    // qmp_combo_com_init (DP_ONLY) + qmp_v4_dp_aux_init. Safe only when this
    // port is owned by DP (no live USB3/DP mainlink).
    bool initComDpOnly(bool reverse);
    // qmp_combo_dp_power_on: SERDES/PLL rate/TX/TX-bias + PHY_CFG handshake.
    bool configureMainlink(uint32_t rateKbps, uint8_t lanes, bool reverse,
                           bool ssc);
    // qmp_combo_configure_dp_swing (rate table + v/p max; MUX_EN -> 0x20).
    bool setSwing(uint32_t rateKbps, uint8_t voltageLevel,
                  uint8_t preEmphasisLevel);
    // Turn off DP mainlink supplies/PHY reset (best effort, for retry/exit).
    bool powerDown();

    uint32_t lastStep() const { return lastStep_; }
    uint32_t lastReadDetail() const { return lastRead_; }
    uint32_t currentRateKbps() const { return rate_; }
    uint8_t currentLanes() const { return lanes_; }

private:
    bool rwRead(uint32_t off, uint32_t &v);
    bool rwWrite(uint32_t off, uint32_t v);
    bool rmwOr(uint32_t off, uint32_t mask);
    bool rmwAnd(uint32_t off, uint32_t mask);
    bool pollSet(uint32_t addr, uint32_t mask, uint32_t stepIndex);
    bool pollClear(uint32_t addr, uint32_t mask, uint32_t stepIndex);
    bool writeTable(uint32_t base, const DpRegVal *tbl, uint32_t count);

    MmioBus bus_{};
    const DpPortMap &port_;
    DpQmpConfig cfg_{};
    uint32_t lastStep_ = 0, lastRead_ = 0;
    uint32_t rate_ = 0;
    uint8_t lanes_ = 0;
    bool comReady_ = false;
};

struct DpCtrlConfig {
    uint32_t resetUs = 1000u;
    uint32_t patternPollStepUs = 1000u;
    uint32_t patternPollTimeoutUs = 10000u;
    uint32_t videoPollStepUs = 1000u;
    uint32_t videoPollTimeoutUs = 500000u;
};

// DP0/DP1 controller AHB reset + LINK mainlink/pattern/stream state.
class DpCtrl {
public:
    DpCtrl(const MmioBus &bus, const DpPortMap &port,
           const DpCtrlConfig &config = DpCtrlConfig{})
        : bus_(bus), port_(port), cfg_(config) {}

    bool resetHost();
    // Linux config_ctrl_link + config_ctrl_streams: link fields (LSCLK
    // 1/4, ASSR, lanes, enhanced, progressive, static/sync) then stream RGB
    // 8bpc fields. DpStream RMWs the stream fields again at on_stream.
    bool configureSource(uint8_t lanes, bool enhanced, bool assr,
                         uint8_t bpcCode = 1u);
    bool enableMainlink();
    bool disableMainlink();
    bool resetWhileClocked();
    uint32_t lastPatternTimeout() const { return patternTimeout_; }
    // stateBit: 0=off; 1=TPS1; 2=TPS2; 3=TPS3; 4=TPS4. Writes STATE_CTRL
    // and polls MAINLINK_READY for the corresponding bit.
    bool setPattern(uint8_t stateBit);
    // Fork on_stream: STATE_CTRL=0x80 SEND_VIDEO, wait AHB INTR_STATUS2 bit0.
    bool sendVideo();
    bool clearPatternAndWait();

    uint32_t lastStep() const { return lastStep_; }
    uint32_t lastRead() const { return lastRead_; }

private:
    bool rwRead(uint32_t off, uint32_t &v);
    bool rwWrite(uint32_t off, uint32_t v);
    bool pollSet(uint32_t addr, uint32_t mask, uint32_t stepUs,
                 uint32_t timeoutUs);

    MmioBus bus_{};
    const DpPortMap &port_;
    DpCtrlConfig cfg_{};
    uint32_t patternTimeout_ = 0;
    uint32_t lastStep_ = 0, lastRead_ = 0;
};

// DISPCC DPTX0/DPTX1 LINK + LINK_INTF branches and link RCG. Only the two
// link branches are enabled here; AHB/AUX/PIXEL clocks are handled elsewhere.
class DpLinkClocks {
public:
    DpLinkClocks(const MmioBus &bus, const DpPortMap &port)
        : bus_(bus), port_(port) {}

    // Programs link RCG CFG=0x101 (src=DPx link, div=1), sets update bit,
    // then enables link + link_intf branches. Returns false if a readback
    // stays invalid or the RCG update/branch does not settle.
    bool enable(uint32_t rateKbps);
    void disable();
    bool enabled() const { return enabled_; }
    uint32_t lastStep() const { return lastStep_; }

private:
    bool enableBranch(uint32_t off);
    bool updateRcg(uint32_t cmdOff, uint32_t cfgOff, uint32_t cfg);

    MmioBus bus_{};
    const DpPortMap &port_;
    uint32_t acquired_[2] = {};
    uint32_t acquiredCount_ = 0;
    bool enabled_ = false;
    uint32_t lastStep_ = 0;
};

// Full DP link hardware adapter for DpLinkTrainer.
class DpLinkHardware {
public:
    DpLinkHardware(const MmioBus &bus, const DpPortMap &port, bool reverse,
                   const DpQmpConfig &qcfg = DpQmpConfig{})
        : reverse_(reverse), qmp_(bus, port, qcfg),
          ctrl_(bus, port), clocks_(bus, port) {}

    // One-time host reset + COM/AUX init. AUX is ready after this; run EDID
    // probe/training next.
    bool prepare();
    void markPrepared() { prepared_ = true; }
    bool resetOk() const { return resetOk_; }
    DpLinkPhyOps phyOps();

    bool configure(uint32_t rateKbps, uint8_t lanes, bool enhanced, bool ssc);
    bool setSwing(uint8_t voltage, uint8_t pre);
    bool setPattern(uint8_t stateBit);
    void resetLink();

    DpQmp &qmp() { return qmp_; }
    DpCtrl &ctrl() { return ctrl_; }
    DpLinkClocks &clocks() { return clocks_; }
    uint32_t lastStep() const { return lastStep_; }

private:
    bool resetOk_ = true;
    static bool cbConfigure(void *ctx, uint32_t rate, uint8_t lanes,
                            bool enhanced, bool ssc);
    static bool cbSwing(void *ctx, uint8_t v, uint8_t p);
    static bool cbPattern(void *ctx, uint8_t stateBit);
    static void cbReset(void *ctx);

    bool reverse_ = false;
    DpQmp qmp_;
    DpCtrl ctrl_;
    DpLinkClocks clocks_;
    bool prepared_ = false;
    bool configured_ = false;
    uint32_t currentRate_ = 0;
    uint8_t currentLanes_ = 0;
    uint32_t lastStep_ = 0;
};

} // namespace GaokunDp
