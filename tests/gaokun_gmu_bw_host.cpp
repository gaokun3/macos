// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit tests for Adreno 690 (SC8280XP) GMU HFI_H2F_MSG_BW_TABLE
// builder and runtime HFI_H2F_MSG_GX_VOTE bw_index policy (gpu/native/GaokunGmuBw.h).
#include "GaokunGmuBw.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

namespace {

namespace bw = gaokun::gmu_bw;

// Mirror of AdrenoHfiStartupConfig bandwidth fields for standalone host testing.
struct FakeHfiConfig {
    unsigned bandwidth_count = 0U;
    unsigned ddr_count = 0U;
    uint32_t ddr_wait_mask = 0U;
    uint32_t ddr_addresses[8]{};
    uint32_t ddr_data[16][8]{};
};

// Exact SC8280XP cmd-db values pinned in board/a690-live.json.
constexpr uint32_t kSh0Addr = 0x50004U;
constexpr uint32_t kMc0Addr = 0x50000U;
constexpr uint32_t kAcvAddr = 0x500acU;
constexpr uint8_t kAuxSh0[8] = {0x40, 0x54, 0x89, 0x00, 0x80, 0x00, 0x01, 0x00};
constexpr uint8_t kAuxMc0[8] = {0x40, 0x16, 0x40, 0x00, 0x20, 0x00, 0x00, 0x00};
constexpr uint32_t kGpuPeak[9] = {
    0U, 1804000U, 6220000U, 6220000U, 6220000U,
    10944000U, 10944000U, 10944000U, 10944000U
};

static void testAuxDecode() {
    bw::BcmAux sh0{}, mc0{}, bad{};
    assert(bw::decodeBcmAux(kAuxSh0, sh0));
    assert(sh0.unit == 9000000U && sh0.width == 128U && sh0.vcd == 1U);
    assert(bw::decodeBcmAux(kAuxMc0, mc0));
    assert(mc0.unit == 4200000U && mc0.width == 32U && mc0.vcd == 0U);

    const uint8_t zeroUnit[8] = {0, 0, 0, 0, 128, 0, 1, 0};
    const uint8_t zeroWidth[8] = {0x40, 0x54, 0x89, 0x00, 0, 0, 1, 0};
    assert(!bw::decodeBcmAux(nullptr, bad));
    assert(!bw::decodeBcmAux(zeroUnit, bad));
    assert(!bw::decodeBcmAux(zeroWidth, bad));
}

static void testBuildTableActiveAndKillSwitch() {
    FakeHfiConfig cfg{};
    // Pre-fill garbage to prove unused rows/cols are strictly zeroed.
    memset(&cfg, 0xa5, sizeof(cfg));

    // 1. Default-ON (enabled=true): 4 strictly ascending rows, ddr_wait_mask = 0x7.
    assert(bw::buildTable(cfg, kSh0Addr, kAuxSh0, kMc0Addr, kAuxMc0, kAcvAddr, kGpuPeak, true));
    assert(cfg.bandwidth_count == 4U);
    assert(cfg.ddr_count == 3U);
    assert(cfg.ddr_wait_mask == 0x7U);
    assert(cfg.ddr_addresses[0] == kSh0Addr);
    assert(cfg.ddr_addresses[1] == kMc0Addr);
    assert(cfg.ddr_addresses[2] == kAcvAddr);
    for (unsigned c = 3U; c < 8U; ++c) assert(cfg.ddr_addresses[c] == 0U);

    // Row 0 (OFF/IFPC): commit=1, valid=0, x=0, y=0 -> 0x40000000.
    assert(cfg.ddr_data[0][0] == 0x40000000U);
    assert(cfg.ddr_data[0][1] == 0x40000000U);
    assert(cfg.ddr_data[0][2] == 0x40000000U);
    // Row 1 (1,804,000 kB/s): SH0=1603 (0x643), MC0=3436 (0xd6c), ACV=BIT(3).
    assert(cfg.ddr_data[1][0] == 0x60000643U);
    assert(cfg.ddr_data[1][1] == 0x60000d6cU);
    assert(cfg.ddr_data[1][2] == 0x60000008U);
    // Row 2 (6,220,000 kB/s): SH0=5528 (0x1598), MC0=11847 (0x2e47), ACV=BIT(3).
    assert(cfg.ddr_data[2][0] == 0x60001598U);
    assert(cfg.ddr_data[2][1] == 0x60002e47U);
    assert(cfg.ddr_data[2][2] == 0x60000008U);
    // Row 3 (10,944,000 kB/s): SH0=9728 (0x2600), MC0=16383 (0x3fff), ACV=BIT(3).
    assert(cfg.ddr_data[3][0] == 0x60002600U);
    assert(cfg.ddr_data[3][1] == 0x60003fffU);
    assert(cfg.ddr_data[3][2] == 0x60000008U);

    // Verify all unused cols (3..7) and unused rows (4..15) are strictly zero.
    for (unsigned r = 0U; r < 16U; ++r) {
        for (unsigned c = (r < 4U ? 3U : 0U); c < 8U; ++c) {
            assert(cfg.ddr_data[r][c] == 0U);
        }
    }
    assert(bw::tableValid(cfg, kSh0Addr, kMc0Addr, kAcvAddr));

    // 2. Kill-switch (enabled=false, gk-gmu-bw=0): exact 1-row off table.
    memset(&cfg, 0x5a, sizeof(cfg));
    assert(bw::buildTable(cfg, kSh0Addr, kAuxSh0, kMc0Addr, kAuxMc0, kAcvAddr, kGpuPeak, false));
    assert(cfg.bandwidth_count == 1U);
    assert(cfg.ddr_count == 3U);
    assert(cfg.ddr_wait_mask == 0x1U);
    assert(cfg.ddr_addresses[0] == kSh0Addr);
    assert(cfg.ddr_addresses[1] == kMc0Addr);
    assert(cfg.ddr_addresses[2] == kAcvAddr);
    assert(cfg.ddr_data[0][0] == 0x40000000U);
    assert(cfg.ddr_data[0][1] == 0x40000000U);
    assert(cfg.ddr_data[0][2] == 0x40000000U);
    for (unsigned r = 1U; r < 16U; ++r) {
        for (unsigned c = 0U; c < 8U; ++c) assert(cfg.ddr_data[r][c] == 0U);
    }
    assert(bw::tableValid(cfg, kSh0Addr, kMc0Addr, kAcvAddr));
}

static void testValidationAndBuildRejections() {
    FakeHfiConfig good{};
    assert(bw::buildTable(good, kSh0Addr, kAuxSh0, kMc0Addr, kAuxMc0, kAcvAddr, kGpuPeak, true));

    // Negative tableValid() controls.
    { FakeHfiConfig t = good; t.ddr_count = 2U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); }
    { FakeHfiConfig t = good; t.ddr_addresses[0] = kMc0Addr; t.ddr_addresses[1] = kSh0Addr; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); }
    { FakeHfiConfig t = good; t.ddr_wait_mask = 0x1U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); }
    { FakeHfiConfig t = good; t.bandwidth_count = 3U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); }
    { FakeHfiConfig t = good; t.bandwidth_count = 1U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); } // wait_mask still 0x7!
    { FakeHfiConfig t = good; t.ddr_data[0][2] = 0x60000008U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); }
    { FakeHfiConfig t = good; t.ddr_data[1][0] |= (1603U << 14); assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); } // A7xx vote_x rejected on A690
    { FakeHfiConfig t = good; t.ddr_data[2][2] = 0x60000000U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); } // missing ACV BIT(3)
    { FakeHfiConfig t = good; t.ddr_data[2][0] = 0x60000600U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); } // non-monotonic SH0
    { FakeHfiConfig t = good; t.ddr_data[3][1] = 0x60001000U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); } // non-monotonic MC0
    { FakeHfiConfig t = good; t.ddr_data[1][1] = 0x60000000U; assert(!bw::tableValid(t, kSh0Addr, kMc0Addr, kAcvAddr)); } // zero MC0 peak

    // Negative buildTable() controls.
    FakeHfiConfig tmp{};
    assert(!bw::buildTable(tmp, 0U, kAuxSh0, kMc0Addr, kAuxMc0, kAcvAddr, kGpuPeak, true));
    assert(!bw::buildTable(tmp, kSh0Addr + 2U, kAuxSh0, kMc0Addr, kAuxMc0, kAcvAddr, kGpuPeak, true));
    assert(!bw::buildTable(tmp, kSh0Addr, kAuxSh0, kSh0Addr, kAuxMc0, kAcvAddr, kGpuPeak, true));
    uint8_t sameVcd[8];
    memcpy(sameVcd, kAuxMc0, sizeof(sameVcd));
    sameVcd[6] = kAuxSh0[6];
    assert(!bw::buildTable(tmp, kSh0Addr, kAuxSh0, kMc0Addr, sameVcd, kAcvAddr, kGpuPeak, true));

    uint32_t badPeak0[9];
    memcpy(badPeak0, kGpuPeak, sizeof(badPeak0));
    badPeak0[0] = 100U;
    assert(!bw::buildTable(tmp, kSh0Addr, kAuxSh0, kMc0Addr, kAuxMc0, kAcvAddr, badPeak0, true));

    uint32_t unsortedPeak[9];
    memcpy(unsortedPeak, kGpuPeak, sizeof(unsortedPeak));
    unsortedPeak[5] = 5000000U;
    assert(!bw::buildTable(tmp, kSh0Addr, kAuxSh0, kMc0Addr, kAuxMc0, kAcvAddr, unsortedPeak, true));

    uint32_t wrongCountPeak[9] = {0U, 1804000U, 1804000U, 1804000U, 1804000U, 6220000U, 6220000U, 6220000U, 6220000U};
    assert(!bw::buildTable(tmp, kSh0Addr, kAuxSh0, kMc0Addr, kAuxMc0, kAcvAddr, wrongCountPeak, true));
}

static void testRuntimeBwPolicyAndClamping() {
    //OPP -> bw_index mapping across all 9 levels.
    assert(bw::bwIndexForLevel(0U, 4U, false) == 0U);
    assert(bw::bwIndexForLevel(1U, 4U, false) == 1U);
    for (unsigned lv = 2U; lv <= 4U; ++lv) assert(bw::bwIndexForLevel(lv, 4U, false) == 2U);
    for (unsigned lv = 5U; lv <= 8U; ++lv) assert(bw::bwIndexForLevel(lv, 4U, false) == 3U);

    // Idle drop and 1-row kill-switch always yield 0.
    for (unsigned lv = 0U; lv <= 8U; ++lv) {
        assert(bw::bwIndexForLevel(lv, 4U, true) == 0U);
        assert(bw::bwIndexForLevel(lv, 1U, false) == 0U);
        assert(bw::bwIndexForLevel(lv, 0U, false) == 0U);
    }

    // Clamping bounds.
    assert(bw::clampBwIndex(0U, 0U) == 0U);
    assert(bw::clampBwIndex(3U, 1U) == 0U);
    assert(bw::clampBwIndex(2U, 4U) == 2U);
    assert(bw::clampBwIndex(9U, 4U) == 3U);

    // shouldDropBwToZero: display ON vs OFF.
    constexpr unsigned kFloor = 1U, kQuiet = 4U, kHold = 3U;
    // Display ON: only drops on Quiet + floor + !demand + valid + busy==0 + !recheck.
    assert(bw::shouldDropBwToZero(kFloor, kFloor, kQuiet, kQuiet, false, true, 0U, false, false));
    assert(!bw::shouldDropBwToZero(kFloor, kFloor, kHold, kQuiet, false, true, 0U, false, false));
    assert(!bw::shouldDropBwToZero(kFloor, kFloor, kQuiet, kQuiet, true, true, 0U, false, false));
    assert(!bw::shouldDropBwToZero(kFloor, kFloor, kQuiet, kQuiet, false, true, 1U, false, false));
    assert(!bw::shouldDropBwToZero(kFloor, kFloor, kQuiet, kQuiet, false, false, 0U, false, false));
    assert(!bw::shouldDropBwToZero(2U, kFloor, kQuiet, kQuiet, false, true, 0U, false, false));
    assert(!bw::shouldDropBwToZero(kFloor, kFloor, kQuiet, kQuiet, false, true, 0U, false, true));

    // Display OFF: drops immediately at idle floor (even during Hold or invalid counters),
    // but NEVER starves active background GPU compute (demand / busy > 0 / level > floor).
    assert(bw::shouldDropBwToZero(kFloor, kFloor, kHold, kQuiet, false, true, 0U, true, false));
    assert(bw::shouldDropBwToZero(kFloor, kFloor, kHold, kQuiet, false, false, 0U, true, false));
    assert(!bw::shouldDropBwToZero(kFloor, kFloor, kHold, kQuiet, false, true, 10U, true, false));
    assert(!bw::shouldDropBwToZero(kFloor, kFloor, kHold, kQuiet, true, true, 0U, true, false));
    assert(!bw::shouldDropBwToZero(3U, kFloor, kHold, kQuiet, false, true, 0U, true, false));
    assert(!bw::shouldDropBwToZero(kFloor, kFloor, kHold, kQuiet, false, true, 0U, true, true));
}

} // namespace

int main() {
    testAuxDecode();
    testBuildTableActiveAndKillSwitch();
    testValidationAndBuildRejections();
    testRuntimeBwPolicyAndClamping();
    printf("PASS gaokun_gmu_bw_host\n");
    return 0;
}
