// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpPort.h: SC8280XP gaokun3 external Type-C DP port map.
//
// C0 = mdss0_dp0 + usb_0_qmpphy + DPU INTF0 + SBU GPIO164 + external USB owner 0
// C1 = mdss0_dp1 + usb_1_qmpphy + DPU INTF4 + SBU GPIO47  + external USB owner 1
//
// Only C0 is exercised by the M1 AUX probe and the first host-test target.
// C1 entries are provided so ownership/SBU/link-clock code is port-generic
// instead of hard-coding C0, and are marked TODO(verify) on hardware.
//
// Sources (mainline v6.12 / gaokun3 fork fc0dc32e):
//   arch/arm64/boot/dts/qcom/sc8280xp.dtsi:
//     mdss0_dp0 @0x0ae90000 (interrupts=<12>), mdss0_dp1 @0x0ae98000 (<13>),
//     usb_0_qmpphy @0x088eb000, usb_1_qmpphy @0x08903000.
//   drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_8_0_sc8280xp.h:
//     intf_0 @0x34000 type INTF_DP controller 0; intf_4 @0x38000 INTF_DP ctrl 1.
//   drivers/clk/qcom/dispcc-sc8280xp.c:
//     DPTX0 AUX 0x206c / LINK 0x205c / LINK_INTF 0x2060 / PIXEL0 0x2070 /
//     PIXEL1 0x2074; DPTX0 AUX RCG 0x2238, LINK RCG 0x21a4, PIXEL0 RCG 0x21d8.
//     DPTX1 AUX 0x20a0 / LINK 0x2084 / LINK_INTF 0x2088 / PIXEL0 0x2078 /
//     PIXEL1 0x236c; DPTX1 AUX RCG 0x22d0, LINK RCG 0x2268, PIXEL0 RCG 0x2250.
//   drivers/clk/qcom/gcc-sc8280xp.c:
//     USB3_PRIM_PHY_AUX 0x0f054, COM_AUX 0x0f058, PIPE 0x0f05c, EUD_REF 0x08c02c,
//     USB30_PRIM_GDSC 0x0f004, PHY BCR 0x050000, COMMON BCR 0x04a008.
//     USB3_SEC_PHY_AUX 0x10054, COM_AUX 0x10058, PIPE 0x1005c, REF 0x08c010,
//     USB30_SEC_GDSC 0x10004, PHY BCR 0x05000c, COMMON BCR 0x0b9020.
//   board DTS: usb0-sbu-mux GPIO164, usb1-sbu-mux GPIO47.
//   drivers/usb/typec/mux/gpio-sbu-mux.c: select=0 normal, select=1 reverse.
#pragma once
#include <stdint.h>

namespace GaokunDp {

struct DpPortMap {
    uint8_t port;               // 0=C0/DP0, 1=C1/DP1
    const char *name;
    // DP controller windows (physical addresses).
    uint32_t dpAhbBase;
    uint32_t dpAuxBase;
    uint32_t dpLinkBase;
    uint32_t dpP0Base;
    uint32_t dpPhyBase;
    uint32_t qmpBase;
    uint32_t qmpLen;
    // Platform wiring.
    uint32_t sbuGpio;
    uint32_t dpuIntfBase;       // absolute DPU INTF base
    uint8_t dpuIntfIndex;       // 0 for C0, 4 for C1
    uint8_t mdssIrqIndex;       // mdss0 interrupt index (12/13)
    uint8_t usbOwnerIndex;      // gaokun_ext_usb_* index (0/1)
    // GCC QMP clocks/resets/GDSC.
    uint32_t gccPhyBcr;
    uint32_t gccComBcr;
    uint32_t gccAuxCbcr;
    uint32_t gccRefCbcr;
    uint32_t gccComAuxCbcr;
    uint32_t gccPipeCbcr;
    uint32_t gccAuxCmdRcg;
    uint32_t gccAuxCfgRcg;
    uint32_t gccUsb30Gdsc;
    // DISPCC DP0/DP1 clock branches and RCGs.
    uint32_t dispccAuxCbcr;
    uint32_t dispccLinkCbcr;
    uint32_t dispccLinkIntfCbcr;
    uint32_t dispccPixel0Cbcr;
    uint32_t dispccPixel1Cbcr;
    uint32_t dispccAuxCmdRcg;
    uint32_t dispccAuxCfgRcg;
    uint32_t dispccLinkCmdRcg;
    uint32_t dispccPixel0CmdRcg;
};

// Addresses from the sources above. DISPCC/GCC additions are relative to
// kDispcc0Base (0x0af00000) / kGccBase (0x00100000); DP/QMP bases absolute.
inline constexpr DpPortMap kDpPortC0 = {
    0u, "C0",
    0x0ae90000u, 0x0ae90200u, 0x0ae90400u, 0x0ae91000u, 0x0ae91400u,
    0x088eb000u, 0x00004000u,
    164u, 0x0ae35000u, 0u, 12u, 0u,
    0x00050000u, 0x0004a008u,
    0x0000f054u, 0x0008c02cu, 0x0000f058u, 0x0000f05cu,
    0x0000f068u, 0x0000f06cu, 0x0000f004u,
    0x0000206cu, 0x0000205cu, 0x00002060u, 0x00002070u, 0x00002074u,
    0x00002238u, 0x0000223cu, 0x000021a4u, 0x000021d8u,
};

inline constexpr DpPortMap kDpPortC1 = {
    1u, "C1",
    0x0ae98000u, 0x0ae98200u, 0x0ae98400u, 0x0ae99000u, 0x0ae99400u,
    0x08903000u, 0x00004000u,
    47u, 0x0ae39000u, 4u, 13u, 1u,
    0x0005000cu, 0x000b9020u,
    0x00010054u, 0x0008c010u, 0x00010058u, 0x0001005cu,
    0x00010068u, 0x0001006cu, 0x00010004u,
    0x000020a0u, 0x00002084u, 0x00002088u, 0x00002078u, 0x0000236cu,
    0x000022d0u, 0x000022d4u, 0x00002268u, 0x00002250u,
};

inline const DpPortMap *dpPortMap(uint8_t port) {
    if (port == 0u) return &kDpPortC0;
    if (port == 1u) return &kDpPortC1;
    return nullptr;
}

inline uint32_t dpPortAuxCfgRcg(const DpPortMap &p, uint32_t dispccBase) {
    return dispccBase + p.dispccAuxCfgRcg;
}

} // namespace GaokunDp
