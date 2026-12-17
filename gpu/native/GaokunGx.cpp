// SPDX-License-Identifier: BSD-2-Clause-Patent
// A690 cold GX configuration. Tables imported from EwokOS, checked against
// gaokun3-dev/linux 63f4921. Register numbers are dwords within each window.
#include "GaokunCp.h"
namespace gaokun::gx {
constexpr uint32_t span(bool noRead, uint32_t reg, uint32_t last) {
    return (uint32_t(noRead) << 31) | (last << 18) | reg;
}
} // namespace gaokun::gx
#include "Gx.inc"

namespace gaokun {
int configureGx(const Device &d, const NativeAdrenoRingIo &io) {
    using namespace gx;
    if (d.step != Step::CpPrepare || !d.gx.gx_on || !d.claimed || d.poisoned ||
        !d.owner.read32 || !d.owner.write32 || !d.owner.healthy || !io.read32 ||
        !io.write32 || !io.barrier || !io.fence_status) return -60;
    const auto &o = d.owner;
    auto fault = [&]() { return o.healthy(o.cookie) != 0; };
    auto write = [&](uint32_t reg, uint32_t value) {
        return reg < 0x10000 && !fault() && !io.write32(io.cookie, reg, value) &&
               !io.barrier(io.cookie);
    };
    auto matches = [&](uint32_t reg, uint32_t want) {
        uint32_t value = 0;
        return reg < 0x10000 && !fault() && !io.read32(io.cookie, reg, &value) && value == want;
    };
    auto wide = [&](uint32_t reg, uint64_t v) {
        return write(reg, uint32_t(v)) && write(reg+1, uint32_t(v >> 32));
    };
    auto gmu = [&](uint32_t reg, uint32_t v) {
        return reg < 0x9800 && !fault() && !o.write32(o.cookie, Window::Gmu, reg * 4, v) &&
               !io.barrier(io.cookie);
    };
    auto update = [&](uint32_t reg, uint32_t mask, uint32_t v) {
        uint32_t old = 0;
        return reg < 0x9800 && !fault() && !o.read32(o.cookie, Window::Gmu, reg * 4, &old) &&
               old != UINT32_MAX && gmu(reg, (old & ~mask) | v);
    };
    // Only an unused cold engine. Do not replace any existing trusted region.
    uint32_t pending = 0;
    if (fault() || io.fence_status(io.fence_cookie, 0, &pending) || pending ||
        !matches(REG_A6XX_CP_RB_RPTR, 0) || !matches(REG_A6XX_CP_RB_WPTR, 0) ||
        !matches(REG_A6XX_RBBM_SECVID_TSB_CNTL, 0) ||
        !matches(REG_A6XX_RBBM_SECVID_TSB_TRUSTED_SIZE, 0)) return -61;
    constexpr uint32_t halt[] = {REG_A6XX_GBIF_HALT, REG_A6XX_RBBM_GBIF_HALT};
    for (uint32_t r : halt)
        if (!write(r, 0) || !matches(r, 0)) return -62;
    constexpr uint32_t addressModes[] = {
        REG_A6XX_CP_ADDR_MODE_CNTL, REG_A6XX_VSC_ADDR_MODE_CNTL, REG_A6XX_GRAS_ADDR_MODE_CNTL,
        REG_A6XX_RB_ADDR_MODE_CNTL, REG_A6XX_PC_ADDR_MODE_CNTL, REG_A6XX_HLSQ_ADDR_MODE_CNTL,
        REG_A6XX_VFD_ADDR_MODE_CNTL, REG_A6XX_VPC_ADDR_MODE_CNTL, REG_A6XX_UCHE_ADDR_MODE_CNTL,
        REG_A6XX_SP_ADDR_MODE_CNTL, REG_A6XX_TPL1_ADDR_MODE_CNTL, REG_A6XX_RBBM_SECVID_TSB_ADDR_MODE_CNTL};
    for (uint32_t r : addressModes) if (!write(r, 1)) return -63;
    if (!gmu(REG_A6XX_GPU_GMU_AO_GMU_CGC_MODE_CNTL, 0x20200) ||
        !gmu(REG_A6XX_GPU_GMU_AO_GMU_CGC_DELAY_CNTL, 0x10111) ||
        !gmu(REG_A6XX_GPU_GMU_AO_GMU_CGC_HYST_CNTL, 0x5555)) return -64;
    uint32_t clock = 0;
    if (fault() || io.read32(io.cookie, REG_A6XX_RBBM_CLOCK_CNTL, &clock) || clock == UINT32_MAX)
        return -65;
    constexpr uint32_t on = 0x8aa8aa82;
    static_assert(sizeof(hwcg)/sizeof(Pair) == 50 && sizeof(protect)/sizeof(uint32_t) == 35);
    if (clock != on) {
        if (!update(REG_A6XX_GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL, 1, 0)) return -66;
        for (auto q : hwcg) if (!write(q.reg, q.val)) return -67;
        if (!update(REG_A6XX_GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL, 0, 1) ||
            !write(REG_A6XX_RBBM_CLOCK_CNTL, on) || !matches(REG_A6XX_RBBM_CLOCK_CNTL, on)) return -68;
    }
    for (unsigned j=0; j<4; ++j)
        if (!write(REG_A6XX_GBIF_QSB_SIDE0+j, 0x71620)) return -69;
    if (!write(REG_A6XX_RBBM_GBIF_CLIENT_QOS_CNTL, 3) ||
        !write(REG_A6XX_RBBM_PERFCTR_GPU_BUSY_MASKED, UINT32_MAX) ||
        !wide(REG_A6XX_UCHE_WRITE_RANGE_MAX, trap + 0xfc0) ||
        !wide(REG_A6XX_UCHE_TRAP_BASE, trap) || !wide(REG_A6XX_UCHE_WRITE_THRU_BASE, trap))
        return -70;
    // A690, UBWC 4.0. The running MSM reports HBB 16, level 2+3 swizzling
    // and eight channels. LPAC and CP_SEL offsets follow a6xx.xml.
    static_assert(bank == 3 && macroTile == 1);
    constexpr Pair setup[] = {
        {REG_A6XX_UCHE_FILTER_CNTL,0x804}, {REG_A6XX_UCHE_CACHE_WAYS,4},
        {REG_A6XX_CP_ROQ_THRESHOLDS_2,0x02000140}, {REG_A6XX_CP_ROQ_THRESHOLDS_1,0x8040362c},
        {0x0b34,0x20}, {REG_A6XX_CP_MEM_POOL_SIZE,128}, {REG_A6XX_PC_DBG_ECO_CNTL,0x00800200},
        {REG_A6XX_CP_AHB_CNTL,1}, {REG_A6XX_RBBM_PERFCTR_CNTL,1}, {0x08d0,0},
        {REG_A6XX_RB_NC_MODE_CNTL,0x810 | (bank << 1)}, {REG_A6XX_TPL1_NC_MODE_CNTL,bank << 1},
        {REG_A6XX_SP_NC_MODE_CNTL,0x20 | (bank << 1)}, {REG_A6XX_UCHE_MODE_CNTL,bank << 21},
        {REG_A6XX_RBBM_NC_MODE_CNTL,macroTile}, {REG_A6XX_RBBM_INTERFACE_HANG_INT_CNTL,0x404fffff},
        {REG_A6XX_UCHE_CLIENT_PF,0x81}};
    for (auto q : setup) if (!write(q.reg, q.val)) return -71;
    // The A6xx bicubic table starts at 0xb608. 0xb606 is the A8xx variant.
    constexpr uint32_t weights[] = {0,0x3fe05ff4,0x3fa0ebee,0x3f5193ed,0x3f0243f0};
    for (unsigned j=0; j<5; ++j) if (!write(0xb608+j, weights[j])) return -72;
    if (!gmu(REG_A6XX_GPU_GMU_AO_GPU_CX_BUSY_MASK,0xff000000) ||
        !update(REG_A6XX_GMU_CX_GMU_POWER_COUNTER_SELECT_0,0xff,0x20) ||
        !gmu(REG_A6XX_GMU_CX_GMU_POWER_COUNTER_ENABLE,1)) return -73;
    if (!write(REG_A6XX_CP_PROTECT_CNTL,11)) return -74;
    for (unsigned i=0; i<35; ++i) {
        const uint32_t reg = REG_A6XX_CP_PROTECT_REG + (i == 34 ? 47 : i);
        if (!write(reg,protect[i]) || !matches(reg,protect[i])) return -75;
    }
    if (!matches(REG_A6XX_CP_PROTECT_CNTL,11) || !write(REG_A6XX_CP_CHICKEN_DBG,0x28801) ||
        !write(REG_A6XX_RBBM_GBIF_CLIENT_QOS_CNTL,0) || !write(REG_A6XX_UCHE_CMDQ_CONFIG,0x90) ||
        !write(REG_A6XX_CP_APRIV_CNTL,0x6e) || !matches(REG_A6XX_CP_APRIV_CNTL,0x6e) ||
        !matches(REG_A6XX_RB_NC_MODE_CNTL,0x816) || !matches(REG_A6XX_RBBM_NC_MODE_CNTL,1))
        return -76;
    // The owning board must have registered its interrupt handler before entry.
    if (io.fence_status(io.fence_cookie,0,&pending) || pending ||
        !write(REG_A6XX_RBBM_INT_0_MASK,0x03d0e242) || fault()) return -77;
    return 0;
}
} // namespace gaokun
