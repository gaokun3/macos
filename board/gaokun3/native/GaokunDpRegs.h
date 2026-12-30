// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpRegs.h: SC8280XP (gaokun3) DP0 / QMP0 / DISPCC / TLMM register map
// and initialisation data for Milestone 1 (DP0 AUX DPCD + EDID probe).
//
// Ground truth used for every number below (no guessed offsets / magic):
//   [DTS-FORK] gaokun3/linux @ fc0dc32e1664ed38a7dc94921d571edeb8f6db72
//              arch/arm64/boot/dts/qcom/sc8280xp.dtsi   (mdss0_dp0, dispcc0,
//                                                       usb_0_qmpphy, gcc)
//   [DTS-BOARD] sc8280xp-huawei-gaokun3.dts (artifacts/ego128/pen/)
//              mdss0_dp0/enable, USB QMP supplies, usb0-sbu-mux GPIO164
//   [DPREG]     torvalds/linux v6.12 drivers/gpu/drm/msm/dp/dp_reg.h
//   [DPAUX]     torvalds/linux v6.12 drivers/gpu/drm/msm/dp/dp_aux.c
//   [DPCAT]     torvalds/linux v6.12 drivers/gpu/drm/msm/dp/dp_catalog.c
//   [DTS-MAIN]  torvalds/linux v6.12 arch/arm64/boot/dts/qcom/sc8280xp.dtsi
//   [DISPCC]    torvalds/linux v6.12 drivers/clk/qcom/dispcc-sc8280xp.c
//   [GCC]       torvalds/linux v6.12 drivers/clk/qcom/gcc-sc8280xp.c
//   [PINCTRL]   torvalds/linux v6.12 drivers/pinctrl/qcom/pinctrl-sc8280xp.c
//   [MSMGPIO]   torvalds/linux v6.12 drivers/pinctrl/qcom/pinctrl-msm.{c,h}
//   [SBU]       torvalds/linux v6.12 drivers/usb/typec/mux/gpio-sbu-mux.c
//   [QMP]       gaokun3/linux @ fc0dc32e... drivers/phy/qualcomm/phy-qcom-qmp-combo.c
//               (also torvalds/linux v6.12; differences called out where relevant)
//
// Milestone 1 safety boundary:
//   * These definitions cover DP0 only. DP1/C1 constants are listed only where
//     they are needed to prove the SBU/GPIO mapping; the probe never touches C1.
//   * DP0's link / pixel / P0 / PHY windows are NOT programmed here. M1 only
//     reads DPCD/EDID through the AUX engine; no link training and no DPU.
#pragma once
#include <stdint.h>

namespace GaokunDp {

// --------------------------------------------------------------------------
// Window summary (physical addresses, 32-bit register addressing)
// --------------------------------------------------------------------------
// [DTS-FORK] sc8280xp.dtsi mdss0_dp0: reg = five windows; [DPCAT] dp_catalog.c
// DP_DEFAULT_{AHB,AUX,LINK,P0}_OFFSET/SIZE and dp_catalog_probe() map index 0..4.
//   index0 AHB   0x0ae90000 len 0x200
//   index1 AUX   0x0ae90200 len 0x200   (DTS second reg, DP queue "dp_aux")
//   index2 LINK  0x0ae90400 len 0x600   (not used in M1)
//   index3 P0    0x0ae91000 len 0x400   (not used in M1)
//   index4 PHY?  0x0ae91400 len 0x400   (not used in M1)
constexpr uint32_t kDp0AhbBase  = 0x0ae90000u;
constexpr uint32_t kDp0AhbLen   = 0x00000200u;
constexpr uint32_t kDp0AuxBase  = 0x0ae90200u;
constexpr uint32_t kDp0AuxLen   = 0x00000200u;
constexpr uint32_t kDp0LinkBase = 0x0ae90400u;
constexpr uint32_t kDp0LinkLen  = 0x00000600u;
constexpr uint32_t kDp0P0Base   = 0x0ae91000u;
constexpr uint32_t kDp0P0Len    = 0x00000400u;
constexpr uint32_t kDp0PhyBase  = 0x0ae91400u;
constexpr uint32_t kDp0PhyLen   = 0x00000400u;

// [DTS-MAIN]/[DTS-FORK] mdss0_dp0: interrupts = <12> in mdss0's interrupt
// controller; AHB/AUX/LINK/P0/PHY are clocked by DISPCC and powered by
// RPMHPD SC8280XP_MMCX. M1 only enables the DP0 AUX clock and checks AHB.
constexpr uint32_t kDp0IrqIndex = 12u;

// --------------------------------------------------------------------------
// MDSS DP0 AHB block (base + offsets). [DPREG] dp_reg.h lines 13-59
// --------------------------------------------------------------------------
constexpr uint32_t kDpAhbRegHwVersion  = 0x000u;
constexpr uint32_t kDpAhbRegSwReset    = 0x010u;
constexpr uint32_t kDpAhbRegPhyCtrl    = 0x014u;
constexpr uint32_t kDpAhbRegClkCtrl    = 0x018u;
constexpr uint32_t kDpAhbRegClkActive  = 0x01cu;
constexpr uint32_t kDpAhbRegIntrStatus = 0x020u;
constexpr uint32_t kDpAhbRegIntrStatus2= 0x024u;
constexpr uint32_t kDpAhbRegIntrStatus3= 0x028u;
constexpr uint32_t kDpAhbRegIntrStatus4= 0x02cu;
constexpr uint32_t kDpAhbRegIntrMask4  = 0x030u;

// DP_HW_VERSION values [DPREG] lines 14-15. Diagnostic only.
constexpr uint32_t kDpHwVersion10 = 0x10000000u;
constexpr uint32_t kDpHwVersion12 = 0x10020000u;

// REG_DP_INTR_STATUS bit definitions [DPREG] lines 27-37.
// NOTE: bit0 is DP_INTR_HPD; it belongs to the same AHB status register but
// is not part of the AUX transaction mask below.
constexpr uint32_t kDpIntrHpd            = 1u << 0;
constexpr uint32_t kDpIntrAuxXferDone    = 1u << 3;
constexpr uint32_t kDpIntrWrongAddr      = 1u << 6;
constexpr uint32_t kDpIntrTimeout        = 1u << 9;
constexpr uint32_t kDpIntrNackDefer      = 1u << 12;
constexpr uint32_t kDpIntrWrongDataCnt   = 1u << 15;
constexpr uint32_t kDpIntrI2cNack        = 1u << 18;
constexpr uint32_t kDpIntrI2cDefer       = 1u << 21;
constexpr uint32_t kDpIntrPllUnlocked    = 1u << 24;
constexpr uint32_t kDpIntrAuxError       = 1u << 27;

// [DPCAT] dp_catalog.c lines 23-38: INTR_STATUS packs STATUS, ACK and ENABLE
// fields at the same bit positions:
//   status bit N is ACKed by writing bit N+1 and enabled by writing bit N+2.
constexpr uint32_t kDpIntrAckShift  = 1u;
constexpr uint32_t kDpIntrMaskShift = 2u;

// AUX-related status bits only. Linux DP_INTERRUPT_STATUS1 (dp_catalog.c:28-33)
// also has DP_INTR_PLL_UNLOCKED, which is a link-PLL event and not part of an
// AUX transaction. PLL_UNLOCKED is intentionally excluded from the AUX poll
// mask (it is still a defined bit above for diagnostics).
constexpr uint32_t kDpIntrAuxErrorBits =
    kDpIntrAuxError | kDpIntrWrongAddr | kDpIntrTimeout | kDpIntrNackDefer |
    kDpIntrWrongDataCnt | kDpIntrI2cNack | kDpIntrI2cDefer;
constexpr uint32_t kDpIntrAuxAll = kDpIntrAuxXferDone | kDpIntrAuxErrorBits;
constexpr uint32_t kDpIntrAuxAckBits  = kDpIntrAuxAll << kDpIntrAckShift;
constexpr uint32_t kDpIntrAuxMaskBits = kDpIntrAuxAll << kDpIntrMaskShift;

// --------------------------------------------------------------------------
// MDSS DP0 AUX/HPD block (base + offsets). [DPREG] lines 61-116, 395-397
// This is the second DTS window (0x0ae90200). dp_aux.c calls these "aux_base".
// --------------------------------------------------------------------------
constexpr uint32_t kDpAuxRegHpdCtrl        = 0x000u;
constexpr uint32_t kDpAuxRegHpdIntStatus   = 0x004u;
constexpr uint32_t kDpAuxRegHpdIntAck      = 0x008u;
constexpr uint32_t kDpAuxRegHpdIntMask     = 0x00cu;
constexpr uint32_t kDpAuxRegHpdRefTimer    = 0x018u;
constexpr uint32_t kDpAuxRegHpdEventTime0  = 0x01cu;
constexpr uint32_t kDpAuxRegHpdEventTime1  = 0x020u;

constexpr uint32_t kDpAuxRegCtrl          = 0x030u;
constexpr uint32_t kDpAuxCtrlEnable       = 1u << 0; // DP_AUX_CTRL_ENABLE
constexpr uint32_t kDpAuxCtrlReset        = 1u << 1; // DP_AUX_CTRL_RESET
constexpr uint32_t kDpAuxRegData          = 0x034u;
constexpr uint32_t kDpAuxDataRead         = 1u << 0;
constexpr uint32_t kDpAuxDataWrite        = 0u;
constexpr uint32_t kDpAuxDataOffset       = 8u;
constexpr uint32_t kDpAuxDataMask         = 0x0000ff00u;
constexpr uint32_t kDpAuxDataIndexOffset  = 16u;
constexpr uint32_t kDpAuxDataIndexMask    = 0x00ff0000u;
constexpr uint32_t kDpAuxDataIndexWrite   = 1u << 31;

constexpr uint32_t kDpAuxRegTransCtrl     = 0x038u;
constexpr uint32_t kDpAuxTransCtrlI2c      = 1u << 8;
constexpr uint32_t kDpAuxTransCtrlGo       = 1u << 9;
constexpr uint32_t kDpAuxTransCtrlNoSendAddr = 1u << 10;
constexpr uint32_t kDpAuxTransCtrlNoSendStop = 1u << 11;

constexpr uint32_t kDpAuxRegTimeoutCount  = 0x03cu;
constexpr uint32_t kDpAuxRegLimits        = 0x040u;
constexpr uint32_t kDpAuxRegStatus        = 0x044u;
constexpr uint32_t kDpAuxRegPhyIntClear  = 0x04cu;
constexpr uint32_t kDpAuxRegPhyIntStatus = 0x0bcu;

// [DPCAT] dp_catalog_aux_clear_hw_interrupts(): read PHY_AUX_INTERRUPT_STATUS,
// then write 0x1f, 0x9f, 0 to PHY_AUX_INTERRUPT_CLEAR. These are the only
// clearing values used by Linux; don't invent bit meanings for them.
constexpr uint32_t kDpAuxPhyIntClearSeq0 = 0x1fu;
constexpr uint32_t kDpAuxPhyIntClearSeq1 = 0x9fu;

// [DPAUX] msm_dp_aux_enable()/dp_catalog_aux_enable(): TIMEOUT_COUNT and
// AUX_LIMITS are both set to 0xffff before enabling AUX.
constexpr uint32_t kDpAuxTimeoutCountVal = 0xffffu;
constexpr uint32_t kDpAuxLimitsVal       = 0xffffu;
constexpr uint32_t kDpAuxResetDelayUs    = 1000u; // dp_aux.c:75-89

// HPD REFTIMER enable. [DPREG] line 88-89. The gaokun3 fork's
// msm_dp_aux_enable() keeps the 1us AUX/HPD reference timer running even when
// internal HPD is not used (dp_aux.c:91-107); mainline dp_catalog_aux_enable()
// only programs TIMEOUT_COUNT/LIMITS/ENABLE. We set REFTIMER_ENABLE as the
// fork does and record it, but never enable HPD interrupts here.
constexpr uint32_t kDpAuxHpdRefTimerEnable = 1u << 16;

// DP_AUX_STATUS (0x44) is only a register offset in upstream dp_reg.h; no
// reply-code field is documented there. The prior unixnu-elden (SM8750)
// implementation used bits[5:4] (0 ACK, 1 NACK, 2 DEFER) to distinguish a
// native NACK/DEFER when DP_INTR_NACK_DEFER is set (EldenDpAux.c:13-18,167-175),
// BUT coreboot's QCOM eDP driver reads AUX+0x44 as an 8-bit event mirror
// (bit0 DONE, bit1 wrong addr, bit2 timeout, bit3 NACK_DEFER, bit4 wrong
// data cnt, bit5 I2C NACK, bit6 I2C DEFER, bit7 AUX/PHY error). That directly
// conflicts with reply=[5:4]. Linux/OpenBSD never read AUX_STATUS for AUX
// completion. Therefore these constants are kept only for an opt-in,
// diagnostics-only experiment (DpAuxConfig.readAuxStatusForReply=false by
// default); do NOT use them to make a success/failure decision. Verify on
// live E Go with a sink that actively sends AUX_DEFER before promotion.
// Files to check: gaokun3/linux drivers/gpu/drm/msm/dp/dp_reg.h,
// coreboot src/soc/qualcomm/sc7280/display/edp_aux.c, torvalds/linux
// drivers/gpu/drm/display/drm_dp_helper.c.
constexpr uint32_t kDpAuxStatusReplyShift  = 4u;
constexpr uint32_t kDpAuxStatusReplyMask   = 0x30u;
constexpr uint32_t kDpAuxStatusReplyDefer  = 0x20u;

// AUX payload sizes. [DPAUX] dp_aux_transfer() caps native at 16 and I2C at
// 128; dp_aux_write() caps the command FIFO write payload at 128-4 = 124
// bytes. The FIFO size comment is "depth of 144 bytes" (dp_aux.c:150-167).
constexpr uint32_t kDpAuxMaxNativePayload = 16u;
constexpr uint32_t kDpAuxMaxI2cPayload    = 128u;
constexpr uint32_t kDpAuxMaxI2cWritePayload = 124u;

// --------------------------------------------------------------------------
// TLMM / SBU direction select (C0 GPIO164, C1 GPIO47 only for reference)
// --------------------------------------------------------------------------
// [DTS-BOARD] usb0-sbu-mux: compatible "pericom,pi3usb102","gpio-sbu-mux";
// select-gpios = <&tlmm 164 GPIO_ACTIVE_HIGH>; pinctrl usb0_sbu_default:
// function "gpio", drive-strength <16>, bias-disable.
// [DTS-BOARD] usb1-sbu-mux uses TLMM GPIO47; M1 never touches it.
constexpr uint32_t kTlmmBase = 0x0f100000u;
constexpr uint32_t kTlmmLen  = 0x00300000u;
constexpr uint32_t kTlmmGpioSbuC0 = 164u;
constexpr uint32_t kTlmmGpioSbuC1 = 47u;

// [PINCTRL] pinctrl-sc8280xp.c:13-51:
//   REG_SIZE=0x1000, ctl_reg=REG_SIZE*id, io_reg=0x4+REG_SIZE*id,
//   mux_bit=2, pull_bit=0, drv_bit=6, oe_bit=9, in_bit=0, out_bit=1.
// [MSMGPIO] pinctrl-msm.c:336-340,455-490,586-611,639-659:
//   pull field 2 bits: 0=no pull, 1=pull down, 3=pull up;
//   drive 16mA -> (16/2)-1 = 7 in the 3-bit drive field;
//   output value is io_reg bit1; output enable is ctl_reg bit9.
constexpr uint32_t kTlmmGpioRegStride = 0x1000u;
constexpr uint32_t kTlmmGpioCtlOff    = 0x000u;
constexpr uint32_t kTlmmGpioIoOff     = 0x004u;
constexpr uint32_t kTlmmGpioPullShift = 0u;
constexpr uint32_t kTlmmGpioPullMask  = 3u << kTlmmGpioPullShift;
constexpr uint32_t kTlmmGpioMuxShift  = 2u;
constexpr uint32_t kTlmmGpioMuxMask   = 7u << kTlmmGpioMuxShift;
constexpr uint32_t kTlmmGpioDriveShift= 6u;
constexpr uint32_t kTlmmGpioDriveMask = 7u << kTlmmGpioDriveShift;
constexpr uint32_t kTlmmGpioOeBit     = 9u;
constexpr uint32_t kTlmmGpioOeMask    = 1u << kTlmmGpioOeBit;
constexpr uint32_t kTlmmGpioInBit     = 0u;
constexpr uint32_t kTlmmGpioOutBit    = 1u;
constexpr uint32_t kTlmmGpioFuncGpio  = 0u;
constexpr uint32_t kTlmmGpioPullDisable = 0u;
constexpr uint32_t kTlmmGpioDrive16mA = 7u;

// [SBU] gpio-sbu-mux.c:25-57: gpiod_set_value(select_gpio, swapped), where
// normal orientation => swapped=false, reverse => swapped=true. DTS declares
// the select GPIO GPIO_ACTIVE_HIGH, so physical level is: cc=0 normal -> 0,
// cc=1 reverse -> 1. (Linux gpiolib maps logical false/true to active-high
// physical low/high.) This is the SBU polarity used by gaokun3's Linux DT.
constexpr uint32_t kSbuGpioSelectNormal  = 0u;
constexpr uint32_t kSbuGpioSelectReverse = 1u;
constexpr uint32_t kSbuSettleUs = 1000u;

constexpr uint32_t tlmmGpioCtlAddr(uint32_t gpio) {
    return kTlmmBase + gpio * kTlmmGpioRegStride + kTlmmGpioCtlOff;
}
constexpr uint32_t tlmmGpioIoAddr(uint32_t gpio) {
    return kTlmmBase + gpio * kTlmmGpioRegStride + kTlmmGpioIoOff;
}

// Desired SBU mux GPIO configuration: function=gpio, no pull, 16 mA drive,
// output enabled. Bits outside {pull,mux,drive,oe} are preserved from the
// saved original (e.g. eGPIO bits, if any).
constexpr uint32_t kSbuGpioCtlValueMask =
    kTlmmGpioPullMask | kTlmmGpioMuxMask | kTlmmGpioDriveMask | kTlmmGpioOeMask;
constexpr uint32_t kSbuGpioCtlDesired =
    (kTlmmGpioPullDisable << kTlmmGpioPullShift) |
    (kTlmmGpioFuncGpio << kTlmmGpioMuxShift) |
    (kTlmmGpioDrive16mA << kTlmmGpioDriveShift) |
    (1u << kTlmmGpioOeBit);

// --------------------------------------------------------------------------
// DP controller local resets (AHB block)
// --------------------------------------------------------------------------
// [DPREG] dp_reg.h:17-22; [DPCAT] dp_catalog_ctrl_reset()/ctrl_phy_reset().
constexpr uint32_t kDpAhbSwResetDp = 1u << 0;        // REG_DP_SW_RESET bit0
constexpr uint32_t kDpAhbPhyResetPll = 1u << 0;      // REG_DP_PHY_CTRL bit0
constexpr uint32_t kDpAhbPhyReset = 1u << 2;         // REG_DP_PHY_CTRL bit2

// --------------------------------------------------------------------------
// DISPCC0 (0x0af00000): DP0 core clocks, shared-state checks, no shared writes
// --------------------------------------------------------------------------
// [DTS-FORK] sc8280xp.dtsi dispcc0: reg <0x0af00000 0x20000>.
// [DISPCC] torvalds/linux v6.12 drivers/clk/qcom/dispcc-sc8280xp.c:
//   * disp0_cc_mdss_dptx0_aux_clk branch: halt/enable_reg 0x206c, bit0 enable,
//     CLK_OFF bit31; parent disp0_cc_mdss_dptx0_aux_clk_src.
//   * disp0_cc_mdss_dptx0_aux_clk_src RCG: cmd_rcgr 0x2238, CFG_RCGR 0x223c;
//     only parent BI_TCXO (19.2 MHz); Linux enables branch only (no rate set).
//   * disp0_cc_mdss_ahb_clk branch: halt/enable_reg 0x20bc; SHARED with
//     mdss0, mdss0_mdp, mdss0_dsi0/1, mdss0_dp1/2/3. Never gate/reset.
//   * disp0_cc_mdss_ahb_clk_src RCG: 0x2364/0x2368 (read-only diagnostics).
//   * disp0_mdss_gdsc: GDSCR 0x3000, PWR_ON bit31, SW_COLLAPSE bit0; SHARED
//     with internal display (mdss0). Read bit31 only; never write.
//   * disp0_mdss_int2_gdsc: GDSCR 0xa000; no DT consumer; diagnostic only.
//   * DISP_CC_MDSS_CORE_BCR: 0x2000 bit0; mdss0 global reset; NEVER write.
//   * DISP_CC_MDSS_XO_CLK: 0x605c bit0 always-on; never clear.
//   * No DPTX0 GDSC exists; link/intf/pixel clocks (0x205c/0x2060/0x2070/
//     0x2074) are only enabled by Linux in mainlink/stream setup, NOT in
//     host_init/AUX path (dp_ctrl_core_clk_enable -> core_iface, core_aux only).
// [CLKFW] clk-branch.h: CBCR bit0=enable request, bit31=CLK_OFF, bits30:28=NOC
//   FSM status (FSM ON == value 2); clk-rcg2: CMD bit31=ROOT_OFF, bit0=UPDATE.
constexpr uint32_t kDispcc0Base = 0x0af00000u;
constexpr uint32_t kDispcc0Len  = 0x00020000u;
constexpr uint32_t kDispccRegXoCbcr        = 0x0000605cu;
constexpr uint32_t kDispccRegMdssGdscr     = 0x00003000u;
constexpr uint32_t kDispccRegMdssInt2Gdscr = 0x0000a000u;
constexpr uint32_t kDispccRegMdssCoreBcr   = 0x00002000u;
constexpr uint32_t kDispccRegMdssAhbCbcr   = 0x000020bcu;
constexpr uint32_t kDispccRegMdssAhbCmd    = 0x00002364u;
constexpr uint32_t kDispccRegMdssAhbCfg    = 0x00002368u;
constexpr uint32_t kDispccRegDptx0AuxCbcr  = 0x0000206cu;
constexpr uint32_t kDispccRegDptx0AuxCmd   = 0x00002238u;
constexpr uint32_t kDispccRegDptx0AuxCfg   = 0x0000223cu;

constexpr uint32_t kCbcrClockEnable  = 1u << 0;
constexpr uint32_t kCbcrClkOff       = 1u << 31;
constexpr uint32_t kCbcrNocFsmMask   = 7u << 28;
constexpr uint32_t kCbcrNocFsmOn     = 2u << 28; // FSM_STATUS_ON == BIT(1) in field
constexpr uint32_t kRcgRootOff       = 1u << 31;
constexpr uint32_t kGdscPwrOnBit     = 1u << 31;
constexpr uint32_t kGdscSwCollapseBit= 1u << 0;

// GCC base and QMP0 clocks/resets/GDSC. Every offset relative to GCC base.
// [DTS-FORK] gcc: clock-controller@100000 reg <0x00100000 0x1f0000>.
// [GCC] torvalds/linux v6.12 drivers/clk/qcom/gcc-sc8280xp.c (fork identical):
//   GCC_USB3_PRIM_PHY_AUX_CLK    CBCR 0x0f054 (parent RCG cmd 0x0f068/cfg 0x0f06c)
//   GCC_USB3_PRIM_PHY_COM_AUX_CLK CBCR 0x0f058 (same RCG parent)
//   GCC_USB3_PRIM_PHY_PIPE_CLK   CBCR 0x0f05c (BRANCH_HALT_DELAY: enable-bit
//                                             check only, no CLK_OFF poll)
//   GCC_USB4_EUD_CLKREF_CLK      CBCR 0x08c02c (DTS name "ref"; root branch)
//   USB30_PRIM_GDSC              GDSCR 0x0f004 (PWR_ON bit31; SW_COLLAPSE bit0)
//   GCC_USB3_PHY_PRIM_BCR        0x050000 bit0 (DTS reset-name "phy"; 1=assert)
//   GCC_USB4_DP_PHY_PRIM_BCR     0x04a008 bit0 (DTS reset-name "common")
// QMP driver (phy-qcom-qmp-combo.c:4126-4147) assert+deasserts both resets then
// enables aux/ref/com_aux and the pipe clock. GDSC is genpd-managed; native code
// only verifies it is already ON and never calls gdsc_power_off/collapse.
constexpr uint32_t kGccBase = 0x00100000u;
constexpr uint32_t kGccLen  = 0x001f0000u;
constexpr uint32_t kGccRegUsb3PrimPhyAuxCbcr    = 0x0000f054u;
constexpr uint32_t kGccRegUsb3PrimPhyComAuxCbcr = 0x0000f058u;
constexpr uint32_t kGccRegUsb3PrimPhyPipeCbcr   = 0x0000f05cu;
constexpr uint32_t kGccRegUsb4EudClkrefCbcr     = 0x0008c02cu;
constexpr uint32_t kGccRegUsb3PrimPhyAuxCmd     = 0x0000f068u;
constexpr uint32_t kGccRegUsb3PrimPhyAuxCfg     = 0x0000f06cu;
constexpr uint32_t kGccRegUsb30PrimGdscr        = 0x0000f004u;
constexpr uint32_t kGccRegUsb3PhyPrimBcr        = 0x00050000u;
constexpr uint32_t kGccRegUsb4DpPhyPrimBcr      = 0x0004a008u;

// --------------------------------------------------------------------------
// QMP0 combo PHY (usb_0_qmpphy, 0x088eb000/0x4000; DP0 combo)
// --------------------------------------------------------------------------
// [DTS-FORK] sc8280xp.dtsi usb_0_qmpphy: reg <0x088eb000 0x4000>,
// qcom,sc8280xp-qmp-usb43dp-phy; [DTS-BOARD] usb_0_qmpphy_dp_in -> mdss0_dp0_out.
// [QMP] gaokun3/linux fc0dc32e drivers/phy/qualcomm/phy-qcom-qmp-combo.c:
//   sc8280xp_usb43dpphy_cfg uses qmp_combo_offsets_v5:
//     com=0x0000, usb3_serdes=0x1000, usb3_pcs=0x1400, dp_serdes=0x2000,
//     dp_dp_phy=0x2200, txa=0x0400, txb=0x0a00 (mainlink TX only).
//   The AUX-only path is exactly phy_init -> qmp_combo_dp_init ->
//   qmp_combo_com_init() + cfg->dp_aux_init (= qmp_v4_dp_aux_init).
//   phy_power_on (DP SERDES/PLL/TX tables) and link/pixel clocks are NOT
//   needed for DPCD/EDID: gaokun3 dp_display.c reads DPCD/EDID in the HPD path
//   before link training, and mainline v6.12 has the same ordering.
// [QMP] qmp_v4_dp_aux_init (fork lines 3748-3774) writes only:
//   dp_dp_phy+PD_CTL=0x67; dp_serdes+0x44=0x17; AUX_CFG0..9 at 0x2220..0x2244
//   (00 13 a4 00 0a 26 0a 03 b7 03); AUX_INTERRUPT_MASK (0x2254)=0x1f.
constexpr uint32_t kQmp0Base = 0x088eb000u;
constexpr uint32_t kQmp0Len  = 0x00004000u;
constexpr uint32_t kQmpComRegPhyModeCtrl   = 0x0000u;
constexpr uint32_t kQmpComRegSwReset       = 0x0004u;
constexpr uint32_t kQmpComRegPowerDownCtrl = 0x0008u;
constexpr uint32_t kQmpComRegSwiCtrl       = 0x000cu;
constexpr uint32_t kQmpComRegTypecCtrl     = 0x0010u;
constexpr uint32_t kQmpComRegResetOvrdCtrl = 0x001cu;
constexpr uint32_t kQmpDpSerdesRegBiasEnClkbuflrEn = 0x00002044u; // dp_serdes 0x2000 + 0x44
constexpr uint32_t kQmpDpPhyRegPdCtl       = 0x00002218u; // dp_dp_phy 0x2200 + 0x18
constexpr uint32_t kQmpDpPhyRegAuxCfg0     = 0x00002220u;
constexpr uint32_t kQmpDpPhyRegAuxCfg9     = 0x00002244u;
constexpr uint32_t kQmpDpPhyRegAuxIntMask  = 0x00002254u;
constexpr uint32_t kQmpDpPhyRegAuxIntStatus= 0x000022d8u; // diagnostic after init
constexpr uint32_t kQmpDpPhyRegStatus      = 0x000022dcu; // mainlink only; diagnostic

// [QMP] phy-qcom-qmp-combo.c:61-82 bit definitions; phy-qcom-qmp-dp-com-v3.h:
// COM offsets; phy-qcom-qmp-dp-phy.h bit definitions; phy-qcom-qmp.h SW_PWRDN.
constexpr uint32_t kQmpPhyModeDpOnly       = 1u << 1; // DP_MODE (USB3_MODE bit0 not set)
constexpr uint32_t kQmpComPowerDownSw      = 1u << 0; // SW_PWRDN (copy Linux polarity verbatim)
constexpr uint32_t kQmpComResetDp          = 0x03u;   // SW_DPPHY_RESET_MUX | SW_DPPHY_RESET
constexpr uint32_t kQmpComResetUsb3        = 0x0cu;   // SW_USB3PHY_RESET_MUX | SW_USB3PHY_RESET
// Fork (gaokun3/linux) com_init sets bits0..5 (DP, USB3 and USB4 reset/mux);
// mainline v6.12 only sets bits0..3 (DP+USB3). Target is the gaokun3 fork and
// the existing native USB3 path also uses all 0x3f, so M1 follows the fork:
//   RESET_OVRD_CTRL |= 0x3f; then release only DP bits (~0x03) => 0x3c left.
constexpr uint32_t kQmpComResetAllMask  = 0x3fu; // fork qmp-combo.c:4152-4155
constexpr uint32_t kQmpComResetMainlineMask = 0x0fu; // mainline v6.12:2707-2716, for reference only
constexpr uint32_t kQmpComSwiMask          = 0x03u;   // clear bits[1:0]
constexpr uint32_t kQmpComSwResetBit       = 1u << 0; // clear SW_RESET
constexpr uint32_t kQmpTypecSwMux          = 1u << 1; // SW_PORTSELECT_MUX
constexpr uint32_t kQmpTypecSwVal          = 1u << 0; // SW_PORTSELECT_VAL (reverse)
constexpr uint32_t kQmpTypecNormal         = kQmpTypecSwMux;                    // 0x02
constexpr uint32_t kQmpTypecReverse        = kQmpTypecSwMux | kQmpTypecSwVal;    // 0x03
// sc8280xp cfg does not set invert_cc_polarity (only sar2130p does); bit2 must
// not be set by us. Existing GaokunCoverPhy::qmpOrientation preserves upper
// bits and writes low two bits = 2 | reverse, matching Linux 4163-4175.
constexpr uint32_t kQmpDpPhyPdCtlVal       = 0x00000067u; // qmp_v4_dp_aux_init: PWRDN|PSR|AUX|PLL_PWRDN|CLAMP_EN
constexpr uint32_t kQmpDpSerdesBiasVal     = 0x00000017u;
constexpr uint32_t kQmpDpPhyAuxIntMaskVal  = 0x0000001fu;

struct DpRegisterWrite {
    uint32_t address;
    uint32_t value;
};

// Exact qmp_v4_dp_aux_init() body, in Linux order. Addresses are absolute
// QMP0 registers. This is the complete DP AUX analog initialisation; no DP
// PLL/mainlink table, no DP_PHY_CFG/DP_PHY_MODE, no TXA/TXB register.
inline constexpr DpRegisterWrite kQmpDpAuxInitTable[] = {
    {0x088ed218u, kQmpDpPhyPdCtlVal},          // dp_dp_phy+0x18 PD_CTL = 0x67
    {0x088ed044u, kQmpDpSerdesBiasVal},        // dp_serdes+0x44 BIAS = 0x17
    {0x088ed220u, 0x00u},                      // AUX_CFG0
    {0x088ed224u, 0x13u},                      // AUX_CFG1
    {0x088ed228u, 0xa4u},                      // AUX_CFG2
    {0x088ed22cu, 0x00u},                      // AUX_CFG3
    {0x088ed230u, 0x0au},                      // AUX_CFG4
    {0x088ed234u, 0x26u},                      // AUX_CFG5
    {0x088ed238u, 0x0au},                      // AUX_CFG6
    {0x088ed23cu, 0x03u},                      // AUX_CFG7
    {0x088ed240u, 0xb7u},                      // AUX_CFG8
    {0x088ed244u, 0x03u},                      // AUX_CFG9
    {0x088ed254u, kQmpDpPhyAuxIntMaskVal},     // AUX_INTERRUPT_MASK = 0x1f
};

// Writable QMP0 registers that this M1 probe snapshots BEFORE the BCR reset
// pulse / ANY QMP write and restores on teardown. The first six are the COM
// control registers saved by
// existing GaokunCoverPhy::prepareExternalUsbC(); the DP PHY/BIAS set is
// added because qmp_v4_dp_aux_init() writes them. PCS 0x1440 is intentionally
// not touched: qmp_combo_com_init's PCS powerdown write is optional for AUX
// and would drag in USB3 PCS state (qmp research §3.3 C8).
inline constexpr uint32_t kQmpSnapshotOffsets[] = {
    0x0000u, 0x0004u, 0x0008u, 0x000cu, 0x0010u, 0x001cu,
    0x2044u,
    0x2218u, 0x2220u, 0x2224u, 0x2228u, 0x222cu, 0x2230u,
    0x2234u, 0x2238u, 0x223cu, 0x2240u, 0x2244u,
    0x2254u,
};
constexpr uint32_t kQmpSnapshotCount =
    (uint32_t)(sizeof(kQmpSnapshotOffsets) / sizeof(kQmpSnapshotOffsets[0]));

// DP controller polling / reset timing constants used by the probe.
constexpr uint32_t kQmpResetPulseUs    = 20u;   // existing qmpResetBcr + Linux reset
constexpr uint32_t kDpSwResetUs        = 1000u; // dp_catalog_ctrl_reset
constexpr uint32_t kDpPhyResetUs       = 1000u; // dp_catalog_ctrl_phy_reset
constexpr uint32_t kClockPollStepUs    = 10u;
constexpr uint32_t kClockTimeoutUs     = 2000u;
constexpr uint32_t kPipeSettleUs       = 10u;

// Required MMIO windows for the future kernel adapter. The adapter maps
// these physical windows and dispatches MmioBus reads/writes by address.
struct DpMmioWindow {
    uint32_t base;
    uint32_t length;
    const char *name;
};
inline constexpr DpMmioWindow kDpProbeWindows[] = {
    {kDp0AhbBase, kDp0AhbLen, "dp0_ahb"},
    {kDp0AuxBase, kDp0AuxLen, "dp0_aux"},
    {kTlmmBase,   kTlmmLen,   "tlmm"},
    {kQmp0Base,   kQmp0Len,   "qmp0"},
    {kGccBase,    kGccLen,    "gcc"},
    {kDispcc0Base,kDispcc0Len,"dispcc0"},
};
constexpr uint32_t kDpProbeWindowCount =
    (uint32_t)(sizeof(kDpProbeWindows) / sizeof(kDpProbeWindows[0]));

// --------------------------------------------------------------------------
// Declarative M1 initialization tables (kept next to the constants so future
// GaokunCover/sysctl glue cannot reorder clocks or skip a shared-state check).
// The executable ordering lives in gaokunDpProbeRun() / Exec in GaokunDpProbe.cpp.
// --------------------------------------------------------------------------
struct DpClockDesc {
    uint32_t cbcrAddr; // absolute CBCR address (bit0 enable, bit31 CLK_OFF)
    bool isPipe;       // true: BRANCH_HALT_DELAY, check enable bit only
    bool dp0Only;      // true: DP0-private AUX clock (ours to gate); false: QMP0/shared
    const char *name;
    const char *source;
};
// Order = enable order in Probe (and Linux clk_bulk order). Rollback walks it
// backwards and only touches a branch whose bit0 was 0 before the probe.
inline constexpr DpClockDesc kDpProbeClockSequence[] = {
    {kDispcc0Base + kDispccRegDptx0AuxCbcr, false, true,
     "dispcc_dptx0_aux", "dispcc-sc8280xp.c:1544-1560; dp_ctrl.c core_aux"},
    {kGccBase + kGccRegUsb3PrimPhyAuxCbcr, false, false,
     "gcc_usb3_prim_phy_aux", "gcc-sc8280xp.c:6159-6175; qmp-combo.c:4141"},
    {kGccBase + kGccRegUsb4EudClkrefCbcr, false, false,
     "gcc_usb4_eud_clkref", "gcc-sc8280xp.c:6516-6527; qmp-combo.c:4141"},
    {kGccBase + kGccRegUsb3PrimPhyComAuxCbcr, false, false,
     "gcc_usb3_prim_phy_com_aux", "gcc-sc8280xp.c:6177-6193; qmp-combo.c:4141"},
    {kGccBase + kGccRegUsb3PrimPhyPipeCbcr, true, false,
     "gcc_usb3_prim_phy_pipe", "gcc-sc8280xp.c:6195-6213; qmp-combo.c:4143 (TODO(verify))"},
};
constexpr uint32_t kDpProbeClockCount =
    (uint32_t)(sizeof(kDpProbeClockSequence) / sizeof(kDpProbeClockSequence[0]));

enum class DpProbeStage : uint32_t {
    Gate = 0,
    SharedPreflight,
    SbuGpio164,
    Dp0AuxClock,
    GccQmpClocks,
    DpSwReset,
    DpPhyReset,
    QmpResetPulse,
    QmpComInit,
    QmpDpAuxInit,
    AuxInit,
    DpcdRead,
    EdidRead,
    Rollback,
};
struct DpProbeStageDesc {
    DpProbeStage stage;
    const char *name;
    const char *source;
};
// This is the complete, ordered M1 path. Every stage has bounded polling or
// a finite write count; failures after the first write enter Rollback.
inline constexpr DpProbeStageDesc kDpProbeStages[] = {
    {DpProbeStage::Gate, "gate", "boot-arg + EC 0xD3 + usb3Owned; no MMIO"},
    {DpProbeStage::SharedPreflight, "preflight",
     "XO/MDSS_GDSC/AHB/MDSS_CORE_BCR/USB30_PRIM_GDSC read-only check"},
    {DpProbeStage::SbuGpio164, "sbu_gpio164",
     "TLMM GPIO164 io bit1 then ctl=(old&~0x3df)|0x3c0"},
    {DpProbeStage::Dp0AuxClock, "dp0_aux_clock",
     "DISPCC 0x206c bit0; clk RCG 0x2238/0x223c untouched (TODO(verify) root)"},
    {DpProbeStage::GccQmpClocks, "gcc_qmp_clocks",
     "GCC 0xf054,0x8c02c,0xf058,0xf05c (pipe last, no CLK_OFF poll)"},
    {DpProbeStage::DpSwReset, "dp_sw_reset",
     "AHB+0x10 bit0 pulse, 1 ms (dp_catalog_ctrl_reset)"},
    {DpProbeStage::DpPhyReset, "dp_phy_reset",
     "AHB+0x14 bits0|2 pulse, 1 ms (dp_catalog_ctrl_phy_reset)"},
    {DpProbeStage::QmpResetPulse, "qmp_reset_pulse",
     "GCC BCR 0x50000/0x4a008 bit0 assert 20us -> deassert 20us"},
    {DpProbeStage::QmpComInit, "qmp_com_init",
     "QMP0 COM 0x08,0x1c,0x10,0x00,0x1c,0x0c,0x04 (DP_ONLY)"},
    {DpProbeStage::QmpDpAuxInit, "qmp_dp_aux_init",
     "kQmpDpAuxInitTable[] (qmp_v4_dp_aux_init; no PLL/mainlink)"},
    {DpProbeStage::AuxInit, "aux_init",
     "DP AUX reset, TIMEOUT_COUNT/LIMITS=0xffff, ENABLE, REFTIMER, clear PHY ints"},
    {DpProbeStage::DpcdRead, "dpcd_read", "native AUX 0x000..0x00f (16 bytes)"},
    {DpProbeStage::EdidRead, "edid_read",
     "E-DDC 0x50 16-byte chunks, base + optional extension block 1"},
    {DpProbeStage::Rollback, "rollback",
     "reverse: AUX disable, DP regs, QMP snapshot, SBU, BCR, GCC clocks, DISPCC AUX"},
};
constexpr uint32_t kDpProbeStageCount =
    (uint32_t)(sizeof(kDpProbeStages) / sizeof(kDpProbeStages[0]));

// --------------------------------------------------------------------------
// Explicit hardware-unverified items (E Go was offline for this milestone).
// Everything marked here is copied from the cited Linux/gaokun3 source path,
// but has NOT been observed on the SC8280XP gaokun3 hardware.
// --------------------------------------------------------------------------
// TODO(verify) 1. QMP0 rail prerequisite: PMIC supplies (vreg_l9d/vreg_l4d in
//   the DTS) and USB30_PRIM_GDSC are assumed already enabled by UEFI. This
//   code checks GDSCR bit31=1/bit0=0 and aborts if off; it deliberately does
//   not enable or collapse the PMIC rails or shared GDSC.
// TODO(verify) 2. Pipe clock: the gaokun3 fork enables GCC_USB3_PRIM_PHY_PIPE
//   even in DP_ONLY ("still required for USB2"; qmp-combo.c:4143), whereas
//   mainline v6.12 only enables aux/ref/com_aux in com_init. We follow the
//   fork and enable the pipe branch as a best-effort extra; mainline evidence
//   says it may be optional. Readback is checked but no CLK_OFF poll is done.
// TODO(verify) 3. RCG root state: Linux clk_rcg2 has no enable op and relies
//   on the bootloader/always-on roots. For DISPCC DPTX0_AUX and GCC USB3 AUX
//   we enable only their CBCR branch bits and poll CLK_OFF. If a root is
//   actually off, the probe fails safely (FailedClock, aux_clock_stuck) rather
//   than writing an unverified CMD_ROOT_EN/CFG sequence on shared clock roots.
// TODO(verify) 4. QMP PD_CTL=0x67 / COM SW_PWRDN=1 / PHY_CTRL SW_RESET bits:
//   the bit names look like "power down"/"reset", but Linux writes these exact
//   values/sequences for DP AUX and mainline link bring-up; copy them verbatim
//   and do not invert based on names.
// TODO(verify) 5. qmp_combo_com_init also writes QPHY_PCS_POWER_DOWN_CONTROL
//   (PCS 0x1440 bit0). qmp0-dp-aux.md §3.3 C8 marks it optional for AUX and
//   potentially USB3-PCS state-bearing, so M1 intentionally does not touch
//   PCS. If AUX reads time out on hardware, this is one candidate to revisit.
// TODO(verify) 6. SBU GPIO164 drive strength 16 mA (drive=7), pull disable,
//   and the cc=0 low / cc=1 high polarity come from board DTS + Linux
//   gpio-sbu-mux/pinctrl-msm code. Electrical behaviour on this board has not
//   been measured; SBU and QMP TYPEC_CTRL get the same orientation.
// TODO(verify) 7. Rollback writes raw pre-values and requires exact readback
//   for the QMP snapshot/BCR/SBU/DP registers. If a hardware register has
//   read-only/reserved bits that differ from the snapshot, rollbackOk will be
//   false and rollbackErrors incremented; capture the diagnostic result.
// TODO(verify) 8. qmp_v4_calibrate_dp_phy(): the gaokun3 fork dropped it from
//   the AUX-only path; mainline v6.12 still calls it only inside
//   phy_power_on/configure (mainlink), never for DPCD/EDID. M1 does not use it.
// TODO(verify) 9. QMP BCR assertion is assumed to reset COM/DP PHY register
//   state (Linux always re-inits after the pulse). snapshotQmp() therefore
//   takes the rollback snapshot BEFORE pulseQmpResets(); initQmp() reads a
//   fresh post-reset view for its RMW base. If this silicon retains registers
//   across BCR, the post-reset read is still equivalent to the original.
// TODO(verify) 10. RESET_OVRD_CTRL mask differs between trees: gaokun3 fork
//   qmp_combo_com_init (lines 4152-4155) ORs DP+USB3+USB4 bits = 0x3f, while
//   mainline v6.12 only ORs DP+USB3 = 0x0f. M1 follows the target fork
//   (|= 0x3f, &= ~0x03 -> leaves 0x3c, USB3/USB4 held in reset). If hardware
//   proves USB4 bits must be preserved/0, fall back to 0x0f.

} // namespace GaokunDp
