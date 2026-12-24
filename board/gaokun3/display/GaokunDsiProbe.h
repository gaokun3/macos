// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDsiProbe.h: SC8280XP DSI6G v2.x read-only controller/panel-ID probe and
// MSM DSI6G DCS packet formatter for HX83121A 60/120 Hz TDDI bring-up.
//
// Grounded strictly in gaokun3-linux:
//   - drivers/gpu/drm/msm/dsi/dsi_cfg.h:39        (DSI_6G_REG_SHIFT = 4)
//   - drivers/gpu/drm/msm/registers/display/dsi.xml
//   - drivers/gpu/drm/msm/dsi/dsi_host.c:1355-1376, 1515-1524, 2199-2385
//   - drivers/gpu/drm/panel/panel-himax-hx83121a.c:416-644, 815-851
//   - arch/arm64/boot/dts/qcom/sc8280xp-huawei-gaokun3.dts:999-1020
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "GaokunDpuProbe.h"
#if defined(KERNEL) || defined(GK3_MAIN)
#include <sys/systm.h>
#else
#include <stdio.h>
#endif

namespace GaokunDsiProbe {

// SC8280XP DSI0 / DSI1 controller bases (4 KiB each) and TLMM base.
constexpr uint32_t kDsi0Base = 0x0ae94000U;
constexpr uint32_t kDsi1Base = 0x0ae96000U;
constexpr uint32_t kDsiLen   = 0x00001000U;
constexpr uint32_t kTlmmBase = 0x0f100000U;
constexpr uint32_t kTlmmLen  = 0x000c0000U;

// panel-id-gpios in sc8280xp-huawei-gaokun3.dts:1016-1017
constexpr uint32_t kPanelId0Gpio = 102U;
constexpr uint32_t kPanelId1Gpio = 91U;

// DSI6G v2.x register offsets (DSI_6G_REG_SHIFT = 4 applied to all except HW_VERSION).
constexpr uint32_t kRegHwVer        = 0x000U;
constexpr uint32_t kRegCtrl         = 0x004U; // bit0=EN, bit1=VID_EN, bit2=CMD_EN
constexpr uint32_t kRegStatus0      = 0x008U; // bit0=CMD_ENG, bit1=CMD_DMA, bit3=VID_ENG, bit4=DSI_BUSY
constexpr uint32_t kRegVidCfg0      = 0x010U; // bit12=BLLP_PWR_STOP, bit15=EOF_BLLP_PWR_STOP
constexpr uint32_t kRegActiveV      = 0x028U;
constexpr uint32_t kRegTotal        = 0x02cU;
constexpr uint32_t kRegCmdDmaCtrl   = 0x03cU; // bit31=BCAST, bit28=FROM_FB, bit26=LOW_PWR
constexpr uint32_t kRegDmaBase      = 0x048U; // MDSS SMMU IOVA of command DMA buffer
constexpr uint32_t kRegDmaLen       = 0x04cU;
constexpr uint32_t kRegAckErrStatus = 0x068U;
constexpr uint32_t kRegRdbkData0    = 0x06cU;
constexpr uint32_t kRegRdbkData1    = 0x070U;
constexpr uint32_t kRegRdbkData2    = 0x074U;
constexpr uint32_t kRegRdbkData3    = 0x078U;
constexpr uint32_t kRegTrigCtrl     = 0x084U; // bits[2:0]=DMA_TRIGGER, bit12=BLOCK_DMA_WITHIN_FRAME
constexpr uint32_t kRegTrigDma      = 0x090U;
constexpr uint32_t kRegIntrCtrl     = 0x110U;
constexpr uint32_t kRegClkCtrl      = 0x11cU;
constexpr uint32_t kRegClkStatus    = 0x120U;
constexpr uint32_t kRegRdbkDataCtrl = 0x1d4U; // bit0=CLR, bits[23:16]=COUNT

// MIPI DSI data types used for HX83121A DCS inspection and mode switching.
constexpr uint8_t kDsiDcsShortWrite0 = 0x05U;
constexpr uint8_t kDsiDcsShortWrite1 = 0x15U;
constexpr uint8_t kDsiDcsRead0       = 0x06U;
constexpr uint8_t kDsiSetMaxRetPkt   = 0x37U;
constexpr uint8_t kDsiDcsLongWrite   = 0x39U;

// HX83121A DCS registers from panel-himax-hx83121a.c:418-634
constexpr uint8_t kHxRegSetExtc      = 0xb9U; // unlock: 83 12 1a 55 00; lock: 00 00 00
constexpr uint8_t kHxRegBank         = 0xbdU; // bank select 0..3
constexpr uint8_t kHxRegModeE2       = 0xe2U; // Linux: DSC works at either refresh, not a rate detector.
constexpr uint8_t kHxRegTpTimingE7   = 0xe7U; // Vendor sequence only. No live write.

enum class PanelVendor : uint8_t { Unknown = 0, Csot = 1, Boe = 2 };

struct DsiState {
    bool mapped;
    uint32_t hwVer;
    uint32_t ctrl;
    uint32_t total;
    uint32_t cmdDmaCtrl;
    uint32_t dmaBase;
    uint32_t dmaLen;
    bool dmaPresent;
    bool dmaKnown;
};

struct PanelSurvey {
    PanelVendor vendor;
    uint8_t id0;
    uint8_t id1;
    bool idsValid;
    DsiState dsi0;
    DsiState dsi1;
};

inline PanelVendor classifyPanelVendor(uint8_t id0, uint8_t id1) {
    // panel-himax-hx83121a.c:818-850:
    // ID0=0, ID1=1 -> BOE; ID0=0, ID1=0 -> CSOT; ID0=1 -> neither.
    if (id0 == 0U && id1 == 1U) return PanelVendor::Boe;
    if (id0 == 0U && id1 == 0U) return PanelVendor::Csot;
    return PanelVendor::Unknown;
}

inline const char *vendorName(PanelVendor v) {
    switch (v) {
        case PanelVendor::Csot: return "csot";
        case PanelVendor::Boe:  return "boe";
        default:                return "unk";
    }
}

template <typename RoBus>
inline bool readDsiState(RoBus &bus, uint32_t base, DsiState &out) {
    out = {};
    if (!bus.map(base, kDsiLen)) return false;
    const uint32_t ver = bus.read(kRegHwVer);
    if (!ver || ver == UINT32_MAX) return false;
    out.hwVer      = ver;
    out.ctrl       = bus.read(kRegCtrl);
    if (out.ctrl == UINT32_MAX || (out.ctrl & 3U) != 3U) return false;
    out.mapped     = true;
    out.total      = bus.read(kRegTotal);
    out.cmdDmaCtrl = bus.read(kRegCmdDmaCtrl);
    const uint32_t baseReg = bus.read(kRegDmaBase);
    const uint32_t lenReg  = bus.read(kRegDmaLen);
    out.dmaPresent = baseReg && baseReg != UINT32_MAX;
    out.dmaKnown = baseReg != UINT32_MAX && lenReg != UINT32_MAX &&
                   (baseReg || !lenReg) && uint64_t(baseReg) + lenReg <= (1ULL << 32);
    out.dmaBase    = out.dmaPresent ? baseReg : 0U;
    out.dmaLen     = (out.dmaPresent && lenReg != UINT32_MAX) ? lenReg : 0U;
    return true;
}

// Pure read-only hardware survey: zero writes to DSI or TLMM.
template <typename RoBus>
inline void surveyDsiAndPanel(RoBus &tlmm, RoBus &dsi0Bus, RoBus &dsi1Bus, PanelSurvey &out) {
    out = {};
    if (tlmm.map(kTlmmBase, kTlmmLen)) {
        const uint32_t ctl0 = tlmm.read(kPanelId0Gpio * 0x1000U);
        const uint32_t ctl1 = tlmm.read(kPanelId1Gpio * 0x1000U);
        // Only trust pins already in GPIO input mode (pinctrl-sc8280xp.c).
        if (!((ctl0 | ctl1) & ((1U << 9) | (15U << 2)))) {
            const auto a=tlmm.read(kPanelId0Gpio * 0x1000U + 4U);
            const auto b=tlmm.read(kPanelId1Gpio * 0x1000U + 4U);
            if (a!=UINT32_MAX && b!=UINT32_MAX) {
                out.id0 = a & 1U;
                out.id1 = b & 1U;
                out.idsValid = true;
                out.vendor = classifyPanelVendor(out.id0, out.id1);
            }
        }
    }
    (void)readDsiState(dsi0Bus, kDsi0Base, out.dsi0);
    (void)readDsiState(dsi1Bus, kDsi1Base, out.dsi1);
}

inline void formatSurveyRow(const PanelSurvey &s, char *row, size_t len) {
    if (!row || !len) return;
    snprintf(row, len,
             "DSIP panel=%u live=%u/%u ctl0=%x ctl1=%x cmd0=%x cmd1=%x dma=%u/%u",
             unsigned(s.vendor),unsigned(s.dsi0.mapped),unsigned(s.dsi1.mapped),
             s.dsi0.ctrl, s.dsi1.ctrl, s.dsi0.cmdDmaCtrl, s.dsi1.cmdDmaCtrl,
             unsigned(s.dsi0.dmaPresent), unsigned(s.dsi1.dmaPresent));
}

// Linux fc0dc32e1 dpu_hw_intf.c: CONFIG[31], PROG_FETCH_START.
// Capture the original timing only. Never infer/modify the firmware's fetch.
template<class ReadBus>
inline void fetchRow(ReadBus &bus,char *row,size_t len) {
    using namespace GaokunDpuProbe;
    if (!row || !len || !bus.map(kDpu0Base,kDpu0Len)) return;
    const auto a=bus.read(kIntf1Base+4),b=bus.read(kIntf2Base+4);
    if (a==UINT32_MAX || b==UINT32_MAX) return;
    snprintf(row,len,"DFET en=%u/%u start=%u/%u ht=%u/%u",a>>31,b>>31,
             bus.read(kIntf1Base+0x170U),bus.read(kIntf2Base+0x170U),
             bus.read(kIntf1Base+kIntfHsyncCtlOff)>>16,bus.read(kIntf2Base+kIntfHsyncCtlOff)>>16);
}

// MDSS top-level + DPU 8.0 VIG0/1 UBWC4 & QSEED4 read-only hardware survey.
// Offsets from gaokun3-linux mdss.xml:22-35, dpu_hw_sspp.c:36-57, dpu_hw_catalog.c:240, dpu_hw_util.c:17-25.
constexpr uint32_t kMdssUbwcDecVerOff = 0x058U;
constexpr uint32_t kMdssUbwcStaticOff = 0x144U;
constexpr uint32_t kMdssUbwcCtrl2Off  = 0x150U;
constexpr uint32_t kMdssUbwcPredOff   = 0x154U;
constexpr uint32_t kSsppUbwcStaticOff = 0x044U;
constexpr uint32_t kSsppFetchCfgOff   = 0x048U;
constexpr uint32_t kSsppUbwcErrOff    = 0x138U;
constexpr uint32_t kVigQseed3BaseOff  = 0x0a00U;
constexpr uint32_t kQseed3HwVerOff    = 0x000U;
constexpr uint32_t kQseed3OpModeOff   = 0x004U;
constexpr uint32_t kQseed3PreloadOff  = 0x020U;

struct UbwcSurvey {
    bool valid;
    uint32_t decHwVer;
    uint32_t ubwcStatic;
    uint32_t ubwcCtrl2;
    uint32_t predictionMode;
    uint8_t  highestBankBit;
    uint8_t  swizzle;
    bool     bankSpread;
    bool     macrotileMode;
    uint32_t vig0Static;
    uint32_t vig1Static;
    uint32_t vig0FetchCfg;
    uint32_t vig1FetchCfg;
    uint32_t vig0Err;
    uint32_t vig1Err;
    uint32_t qseed0Ver;
    uint32_t qseed1Ver;
};

template <typename MdssRoBus, typename DpuRoBus>
inline bool surveyUbwc(MdssRoBus &mdss, DpuRoBus &dpu, UbwcSurvey &out) {
    using namespace GaokunDpuProbe;
    out = {};
    if (!mdss.map(kMdss0Base, kMdss0Len) || !dpu.map(kDpu0Base, kDpu0Len)) return false;
    const uint32_t hw = mdss.read(kMdssHwVersion);
    if (hw != 0x80000000U) return false;
    out.decHwVer       = mdss.read(kMdssUbwcDecVerOff);
    out.ubwcStatic     = mdss.read(kMdssUbwcStaticOff);
    out.ubwcCtrl2      = mdss.read(kMdssUbwcCtrl2Off);
    out.predictionMode = mdss.read(kMdssUbwcPredOff);
    if (out.decHwVer == UINT32_MAX || out.ubwcStatic == UINT32_MAX) return false;
    out.swizzle        = static_cast<uint8_t>(out.ubwcStatic & 0x7U);
    out.bankSpread     = ((out.ubwcStatic >> 3) & 1U) != 0U;
    out.highestBankBit = static_cast<uint8_t>(((out.ubwcStatic >> 4) & 0x7U) + 13U);
    out.macrotileMode  = ((out.ubwcStatic >> 12) & 1U) != 0U;

    const uint32_t v0 = kVigBase;
    const uint32_t v1 = kVigBase + kSsppStride;
    out.vig0Static   = dpu.read(v0 + kSsppUbwcStaticOff);
    out.vig1Static   = dpu.read(v1 + kSsppUbwcStaticOff);
    out.vig0FetchCfg = dpu.read(v0 + kSsppFetchCfgOff);
    out.vig1FetchCfg = dpu.read(v1 + kSsppFetchCfgOff);
    out.vig0Err      = dpu.read(v0 + kSsppUbwcErrOff);
    out.vig1Err      = dpu.read(v1 + kSsppUbwcErrOff);
    out.qseed0Ver    = dpu.read(v0 + kVigQseed3BaseOff + kQseed3HwVerOff);
    out.qseed1Ver    = dpu.read(v1 + kVigQseed3BaseOff + kQseed3HwVerOff);
    out.valid        = true;
    return true;
}

inline void formatUbwcRow(const UbwcSurvey &u, char *row, size_t len) {
    if (!row || !len) return;
    if (!u.valid) {
        snprintf(row, len, "DUBWC unavailable");
        return;
    }
    snprintf(row, len, "DUBWC dec=%x st=%x hbb=%u sw=%u mt=%u c2=%x pred=%x",
             u.decHwVer, u.ubwcStatic, unsigned(u.highestBankBit), unsigned(u.swizzle),
             unsigned(u.macrotileMode), u.ubwcCtrl2, u.predictionMode);
}

inline void formatVigRow(const UbwcSurvey &u, char *row, size_t len) {
    if (!row || !len) return;
    if (!u.valid) {snprintf(row, len, "DVIG unavailable");return;}
    // Keep both paths separate and stay inside a 96-byte journal row even on a bad read.
    snprintf(row, len, "DVIG q0=%x q1=%x e0=%x e1=%x vs=%x fc=%x diff=%u",
             u.qseed0Ver, u.qseed1Ver, u.vig0Err, u.vig1Err, u.vig0Static,
             u.vig0FetchCfg, unsigned(u.vig0Static!=u.vig1Static || u.vig0FetchCfg!=u.vig1FetchCfg));
}

// UEFI Display Reserved 36 MiB carveout (0xc6200000..0xc8600000) & DSI DMA collision audit.
// Never reads/writes unverified pages and never logs raw addresses outside relative carveout KiB.
constexpr uint32_t kCarveoutBase       = 0xc6200000U;
constexpr uint32_t kCarveoutBytes      = 0x02400000U; // 36 MiB = 36,864 KiB = 2,304 x 16 KiB
constexpr uint32_t kCarveoutEnd        = kCarveoutBase + kCarveoutBytes;
constexpr uint32_t kCarveoutPageBytes  = 16384U;
// gaokun3-linux fc0dc32e1 dpu_formats.c:119-139, Mesa 85fda3b
// fd6_layout.c: cpp=4, one level, 16x4 blocks, 64-byte pitch and 16 rows.
// Meta goes first, RGB data starts at +77824. Only the next slot rounds to 16 KiB.
constexpr uint32_t alignTo(uint32_t n,uint32_t a) {return (n+a-1U)/a*a;}
constexpr uint32_t kMetaBytes = alignTo(alignTo(2560U/16U,64U)*alignTo(1600U/4U,16U),4096U);
constexpr uint32_t kUbwc32SurfaceKiB = alignTo(2560U*1600U*4U+kMetaBytes,kCarveoutPageBytes)/1024U;
constexpr uint32_t kDualUbwc32NeedKiB = 2U*kUbwc32SurfaceKiB;
static_assert(kMetaBytes==77824U && kDualUbwc32NeedKiB==32160U);

struct CarveoutSurvey {
    unsigned managedPages;
    unsigned tailPages;    // pmap_valid_page outside the original 16,384,000 bytes
    unsigned known;        // valid DSI snapshots, NOT Stage-2 translations
    uint32_t freeKiB;
    uint8_t  dsiInMask;  // bit0=DSI0 overlaps carveout, bit1=DSI1 overlaps carveout
    uint8_t  dsiClass;   // 2 bits per DSI: 0=none, 1=<0xc6200000, 2=inside, 3=>=0xc8600000
    uint32_t d0OffKiB;
    uint32_t d0Len;
    uint32_t d1OffKiB;
    uint32_t d1Len;
    bool     fitsDualUbwc32;
};

template <typename IsManagedFn>
inline void surveyCarveout(const PanelSurvey &panel, IsManagedFn isManaged, CarveoutSurvey &out) {
    out = {};
    for (uint32_t pa = kCarveoutBase; pa < kCarveoutEnd; pa += kCarveoutPageBytes) {
        if (isManaged(pa)) {
            ++out.managedPages;
            if (pa >= kCarveoutBase + 1600U*2560U*4U) ++out.tailPages;
        }
    }
    // Track up to two reserved sub-intervals [loKiB, hiKiB) inside the 36,864 KiB carveout.
    constexpr uint32_t totalKiB = kCarveoutBytes >> 10;
    uint32_t lo[2]{totalKiB, totalKiB}, hi[2]{totalKiB, totalKiB};
    const DsiState *dsis[2] = {&panel.dsi0, &panel.dsi1};
    for (unsigned i = 0; i < 2; ++i) {
        const auto &d = *dsis[i];
        if (!d.mapped || !d.dmaKnown) continue;
        out.known |= 1U<<i;
        if (!d.dmaPresent || !d.dmaBase) continue;
        const uint64_t start = d.dmaBase;
        const uint64_t span  = d.dmaLen ? uint64_t(d.dmaLen) : 4096ULL;
        const uint64_t end   = start + span;
        uint8_t cls = 0U;
        if (end <= kCarveoutBase) cls = 1U;
        else if (start >= kCarveoutEnd) cls = 3U;
        else {
            cls = 2U;
            out.dsiInMask |= static_cast<uint8_t>(1U << i);
            const uint64_t clipLo = start > kCarveoutBase ? start - kCarveoutBase : 0ULL;
            const uint64_t clipHi = end < kCarveoutEnd ? end - kCarveoutBase : uint64_t(kCarveoutBytes);
            lo[i] = static_cast<uint32_t>(clipLo >> 14)*16U;
            hi[i] = static_cast<uint32_t>((clipHi + 16383ULL) >> 14)*16U;
            if (hi[i] <= lo[i]) hi[i] = lo[i] + 1U;
            if (hi[i] > totalKiB) hi[i] = totalKiB;
            if (i == 0) { out.d0OffKiB = lo[0]; out.d0Len = d.dmaLen; }
            else        { out.d1OffKiB = lo[1]; out.d1Len = d.dmaLen; }
        }
        out.dsiClass |= static_cast<uint8_t>(cls << (i * 2U));
    }
    if (lo[0] > lo[1]) {
        const uint32_t tl = lo[0], th = hi[0];
        lo[0] = lo[1]; hi[0] = hi[1];
        lo[1] = tl;    hi[1] = th;
    }
    // Compute largest contiguous KiB window inside [0, totalKiB) avoiding in-carveout DSI DMA.
    uint32_t best = lo[0];
    uint32_t cur  = hi[0] < totalKiB ? hi[0] : totalKiB;
    if (lo[1] > cur && lo[1] - cur > best) best = lo[1] - cur;
    if (hi[1] > cur) cur = hi[1];
    if (totalKiB > cur && totalKiB - cur > best) best = totalKiB - cur;
    // This largest DSI-free gap includes the current GOP. Even a fit does
    // not assert EL2 reachability, ownership or that this space is free.
    out.freeKiB = out.known==3U ? best : 0U;
    out.fitsDualUbwc32 = (out.managedPages == 0U) && (out.freeKiB >= kDualUbwc32NeedKiB);
}

inline void formatCarveoutRow(const CarveoutSurvey &c, char *row, size_t len) {
    if (!row || !len) return;
    snprintf(row, len,
             "DCARV vm=%u tail=%u ok=%u gap=%u fit=%u cls=%u d0=%u/%u d1=%u/%u",
             c.managedPages, c.tailPages, c.known, c.freeKiB, unsigned(c.fitsDualUbwc32),
             unsigned(c.dsiClass), c.d0OffKiB, c.d0Len, c.d1OffKiB, c.d1Len);
}

// Encode a single MSM DSI6G command DMA buffer entry per dsi_host.c:1355-1372.
// Short packet: 4 bytes {data0, data1, dataType|(vc<<6), flags}.
// Long packet:  4-byte header {wcLo, wcHi, dataType|(vc<<6), flags|BIT(6)} + payload padded to 4B with 0xff.
// Returns encoded byte length (multiple of 4), or 0 on invalid arguments.
inline size_t encodeShortCmd(uint8_t *out, size_t cap, uint8_t dataType,
                             uint8_t d0, uint8_t d1, bool isRead, uint8_t vc = 0U) {
    if (!out || cap < 4U || vc > 3U) return 0U;
    out[0] = d0;
    out[1] = d1;
    out[2] = static_cast<uint8_t>((dataType & 0x3fU) | ((vc & 3U) << 6));
    out[3] = static_cast<uint8_t>(0x80U | (isRead ? 0x20U : 0x00U));
    return 4U;
}

inline size_t encodeLongCmd(uint8_t *out, size_t cap, uint8_t dataType,
                            const uint8_t *payload, size_t payloadLen, uint8_t vc = 0U) {
    if (!out || !payload || !payloadLen || payloadLen > 0xffffU || vc > 3U) return 0U;
    const size_t aligned = (4U + payloadLen + 3U) & ~size_t(3U);
    if (aligned > cap) return 0U;
    out[0] = static_cast<uint8_t>(payloadLen & 0xffU);
    out[1] = static_cast<uint8_t>((payloadLen >> 8) & 0xffU);
    out[2] = static_cast<uint8_t>((dataType & 0x3fU) | ((vc & 3U) << 6));
    out[3] = 0xc0U; // BIT(7) last packet | BIT(6) long packet
    for (size_t i = 0; i < payloadLen; ++i) out[4U + i] = payload[i];
    for (size_t i = 4U + payloadLen; i < aligned; ++i) out[i] = 0xffU;
    return aligned;
}

// Decode 1-byte or 2-byte DCS short-read response from RDBK_DATA0 (big-endian wire word).
// dsi_host.c:1515-1519 converts RDBK_DATA with ntohl(); buf[0]=respType, buf[1]=byte0, buf[2]=byte1.
inline bool decodeShortRead1(uint32_t rdbkData0, uint8_t &valueOut) {
    const uint8_t b0 = static_cast<uint8_t>((rdbkData0 >> 24) & 0xffU);
    const uint8_t b1 = static_cast<uint8_t>((rdbkData0 >> 16) & 0xffU);
    // MIPI_DSI_RX_DCS_SHORT_READ_RESPONSE_1BYTE (0x21) or GENERIC (0x11)
    if (b0 != 0x21U && b0 != 0x11U) return false;
    valueOut = b1;
    return true;
}

} // namespace GaokunDsiProbe
