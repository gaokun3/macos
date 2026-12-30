// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++17 multi-consumer RPMh DRV2 shadow state aggregator, .keepalive
// invariant enforcer, dirty-only TCS batch planner, Iris/SCM PAS refcounter,
// and Phase A software demand-coupled Uncore stepper for SC8280XP (gaokun3).
// Zero XNU header dependencies: compiles identically on host ASan/UBSan/TSan
// and arm64e XNU (-ffreestanding -mgeneral-regs-only -fno-exceptions -fno-rtti).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::rsc {

// -----------------------------------------------------------------------------
// SC8280XP cmd-db & Linux drivers/interconnect/qcom/sc8280xp.c constants
// -----------------------------------------------------------------------------
inline constexpr uint32_t kBcmMaxVote = 0x3fffu;
inline constexpr uint32_t kBcmCommitBit = 1u << 30;
inline constexpr uint32_t kBcmValidBit = 1u << 29;
inline constexpr uint32_t kAcvEnableMask = 1u << 3; // ACV BIT(3)

// SC8280XP cmd-db BCM aux parameters (verified against board/a690-live.json & sc8280xp.c):
//   MC0 (ebi):      unit=4,200,000, width=32, node buswidth=4,  channels=8, keepalive=true, vcd=0
//   SH0 (qns_llcc): unit=9,000,000, width=128,node buswidth=16, channels=8, keepalive=true, vcd=1
//   SN0 (qns_gemnoc_sf): keepalive=true,  vcd=3 (shares VCD 3 with SN4 -> commit=0 on SN0)
//   SN4 (qns_a2noc_snoc): keepalive=false, vcd=3 (last in VCD 3 -> commit=1 on SN4)
//   CE0 (qxm_crypto):     keepalive=false, vcd=6 (commit=1)
//   CN1 / MM1:            keepalive=false, distinct VCDs (commit=1 each)
inline constexpr uint32_t kMc0Unit = 4200000u;
inline constexpr uint32_t kMc0Width = 32u;
inline constexpr uint32_t kMc0BusWidth = 4u;
inline constexpr uint32_t kMc0Channels = 8u;

inline constexpr uint32_t kSh0Unit = 9000000u;
inline constexpr uint32_t kSh0Width = 128u;
inline constexpr uint32_t kSh0BusWidth = 16u;
inline constexpr uint32_t kSh0Channels = 8u;

// DPU 8.0 Dual-DSI HX83121A bright-screen scanout floors (kB/s, sc8280xp.dtsi llcc_bwmon OPPs):
//   60 Hz:  1,720,000 kB/s peak (983,000 kB/s raw scanout + 1.5x burst margin)
//   120 Hz: 2,929,000 kB/s peak (1,966,000 kB/s raw scanout + burst margin)
inline constexpr uint32_t kDpuScanout60PeakKbps = 1720000u;
inline constexpr uint32_t kDpuScanout60AvgKbps = 983000u;
inline constexpr uint32_t kDpuScanout120PeakKbps = 2929000u;
inline constexpr uint32_t kDpuScanout120AvgKbps = 1966000u;
inline constexpr uint32_t kDisplaySh0PeakKbps = 2288000u; // cpu_bwmon OPP 0
inline constexpr uint32_t kDisplaySh0AvgKbps = 1000000u;

// ARC voltage corner levels (RPMH_REGULATOR_LEVEL_* in sc8280xp.dtsi).
inline constexpr uint32_t kCornerLowSvs = 64u;
inline constexpr uint32_t kCornerSvs = 128u;
inline constexpr uint32_t kCornerSvsL1 = 192u;  // DPU 8.0 DSC 324 MHz bright-screen MMCX floor
inline constexpr uint32_t kCornerSvsL2 = 224u;
inline constexpr uint32_t kCornerNom = 256u;
inline constexpr uint32_t kCornerNomL1 = 320u;
inline constexpr uint32_t kCornerTurbo = 384u;

// Exact SC8280XP ARC level indices from board/a690-live.json:
//   cx.lvl: [0, 16, 64, 128, 192, 256, 384, 416, 480] (count=9)
//   mx.lvl: [0, 16, 128, 192, 224, 256, 320, 384, 416, 480] (count=10)
inline constexpr uint32_t kCxIdxLowSvs = 2u;
inline constexpr uint32_t kCxIdxSvs = 3u;
inline constexpr uint32_t kCxIdxSvsL1 = 4u;
inline constexpr uint32_t kCxIdxNom = 5u;

inline constexpr uint32_t kMxIdxSvs = 2u;
inline constexpr uint32_t kMxIdxSvsL1 = 3u;
inline constexpr uint32_t kMxIdxSvsL2 = 4u;
inline constexpr uint32_t kMxIdxNom = 5u;
inline constexpr uint32_t kMxIdxNomL1 = 6u;
inline constexpr uint32_t kMxIdxTurbo = 7u;

// Step-gated Uncore unlock bitmask for single-boot rail-by-rail verification.
// Order: MMCX -> MC0/SH0 -> CX/SN0/SN4/CE0 -> MX -> orphan GCC GDSC.
inline constexpr uint32_t kStepMmcx = 1u << 0;    // 0x01
inline constexpr uint32_t kStepMc0Sh0 = 1u << 1;  // 0x02
inline constexpr uint32_t kStepCxSn = 1u << 2;    // 0x04
inline constexpr uint32_t kStepMx = 1u << 3;      // 0x08
inline constexpr uint32_t kStepGdsc = 1u << 4;    // 0x10
inline constexpr uint32_t kStepAll = kStepMmcx | kStepMc0Sh0 | kStepCxSn | kStepMx | kStepGdsc;

// Map optional boot-arg `gkpw=<hex>` (bits 4..7 = stages 1..4) to step mask.
// When `gkpw` is omitted (0 B daily boot-args), boot stepMask stays 0 until stepped via sysctl.
constexpr uint32_t stepMaskFromGkpw(uint32_t gkpw) {
    uint32_t mask = (gkpw >> 4) & 0x0fu;
    if (mask & kStepMmcx) mask |= kStepGdsc;
    return mask;
}
static_assert(stepMaskFromGkpw(0u) == 0u);
static_assert(stepMaskFromGkpw(0x10u) == (kStepMmcx | kStepGdsc));
static_assert(stepMaskFromGkpw(0x30u) == (kStepMmcx | kStepMc0Sh0 | kStepGdsc));
static_assert(stepMaskFromGkpw(0xf0u) == kStepAll);

// -----------------------------------------------------------------------------
// BCM bandwidth-to-vote math (exact ceiling division matching Linux bcm-voter.c)
// -----------------------------------------------------------------------------
constexpr uint32_t bcmAvgVoteFromKbps(uint32_t kbps, uint32_t bcmWidth,
                                      uint32_t busWidth, uint32_t channels,
                                      uint32_t unit) {
    if (!kbps || !bcmWidth || !busWidth || !channels || !unit) return 0u;
    const uint64_t denom = uint64_t(busWidth) * uint64_t(channels);
    const uint64_t scaled = (uint64_t(kbps) * uint64_t(bcmWidth) + denom - 1ULL) / denom;
    const uint64_t ticks = (scaled * 1000ULL + uint64_t(unit) - 1ULL) / uint64_t(unit);
    if (ticks > kBcmMaxVote) return kBcmMaxVote;
    return ticks ? uint32_t(ticks) : 1u;
}

constexpr uint32_t bcmPeakVoteFromKbps(uint32_t kbps, uint32_t bcmWidth,
                                       uint32_t busWidth, uint32_t unit) {
    if (!kbps || !bcmWidth || !busWidth || !unit) return 0u;
    const uint64_t scaled = (uint64_t(kbps) * uint64_t(bcmWidth) + uint64_t(busWidth) - 1ULL) /
                            uint64_t(busWidth);
    const uint64_t ticks = (scaled * 1000ULL + uint64_t(unit) - 1ULL) / uint64_t(unit);
    if (ticks > kBcmMaxVote) return kBcmMaxVote;
    return ticks ? uint32_t(ticks) : 1u;
}

constexpr uint32_t mc0AvgVote(uint32_t kbps) {
    return bcmAvgVoteFromKbps(kbps, kMc0Width, kMc0BusWidth, kMc0Channels, kMc0Unit);
}
constexpr uint32_t mc0PeakVote(uint32_t kbps) {
    return bcmPeakVoteFromKbps(kbps, kMc0Width, kMc0BusWidth, kMc0Unit);
}
constexpr uint32_t sh0AvgVote(uint32_t kbps) {
    return bcmAvgVoteFromKbps(kbps, kSh0Width, kSh0BusWidth, kSh0Channels, kSh0Unit);
}
constexpr uint32_t sh0PeakVote(uint32_t kbps) {
    return bcmPeakVoteFromKbps(kbps, kSh0Width, kSh0BusWidth, kSh0Unit);
}

// Verify exact SC8280XP vote ticks against GaokunPlan.cpp & Linux sc8280xp.c.
inline constexpr uint32_t kMc0Display60Peak = mc0PeakVote(kDpuScanout60PeakKbps);
inline constexpr uint32_t kMc0Display60Avg = mc0AvgVote(kDpuScanout60AvgKbps);
inline constexpr uint32_t kMc0Display120Peak = mc0PeakVote(kDpuScanout120PeakKbps);
inline constexpr uint32_t kMc0Display120Avg = mc0AvgVote(kDpuScanout120AvgKbps);
inline constexpr uint32_t kSh0DisplayPeak = sh0PeakVote(kDisplaySh0PeakKbps);
inline constexpr uint32_t kSh0DisplayAvg = sh0AvgVote(kDisplaySh0AvgKbps);

static_assert(kMc0Display60Peak == 3277u && kMc0Display60Avg == 235u);
static_assert(kMc0Display120Peak == 5580u && kMc0Display120Avg == 469u);
static_assert(kSh0DisplayPeak == 2034u && kSh0DisplayAvg == 112u);
static_assert(mc0PeakVote(1804000u) == 3437u); // >= GaokunPlan floor 3436
static_assert(sh0PeakVote(1804000u) == 1604u); // >= GaokunPlan floor 1603
static_assert(mc0PeakVote(10944000u) == kBcmMaxVote);

// -----------------------------------------------------------------------------
// BCM TCS word encoding (matches Linux drivers/interconnect/qcom/bcm-voter.c:126-136)
// -----------------------------------------------------------------------------
struct BcmPair {
    uint32_t avg = 0;  // 14-bit vote_x
    uint32_t peak = 0; // 14-bit vote_y
    constexpr bool operator==(const BcmPair &o) const { return avg == o.avg && peak == o.peak; }
    constexpr bool operator!=(const BcmPair &o) const { return !(*this == o); }
};

constexpr BcmPair maxBcm(BcmPair a, BcmPair b) {
    return {a.avg > b.avg ? a.avg : b.avg, a.peak > b.peak ? a.peak : b.peak};
}

constexpr BcmPair clampBcm(BcmPair v, bool keepalive) {
    uint32_t x = v.avg > kBcmMaxVote ? kBcmMaxVote : v.avg;
    uint32_t y = v.peak > kBcmMaxVote ? kBcmMaxVote : v.peak;
    if (keepalive && x == 0u && y == 0u) y = 1u;
    return {x, y};
}

constexpr uint32_t encodeBcmTcsCmd(BcmPair v, bool commit, bool keepalive) {
    const BcmPair c = clampBcm(v, keepalive);
    const bool valid = keepalive || (c.avg != 0u) || (c.peak != 0u);
    return (commit ? kBcmCommitBit : 0u) | (valid ? kBcmValidBit : 0u) |
           ((c.avg & kBcmMaxVote) << 14) | (c.peak & kBcmMaxVote);
}

// Keepalive BCMs ALWAYS set VALID=1 and peak>=1 even on zero input.
static_assert(encodeBcmTcsCmd({0u, 0u}, true, true) == 0x60000001u);
static_assert(encodeBcmTcsCmd({0u, 0u}, false, true) == 0x20000001u);
// Non-keepalive BCMs clear VALID=0 when both avg and peak are 0 (commit=1 -> 0x40000000).
static_assert(encodeBcmTcsCmd({0u, 0u}, true, false) == 0x40000000u);
static_assert(encodeBcmTcsCmd({kBcmMaxVote, kBcmMaxVote}, false, true) == 0x2fffffffu);
static_assert(encodeBcmTcsCmd({kBcmMaxVote, kBcmMaxVote}, true, false) == 0x6fffffffu);

// -----------------------------------------------------------------------------
// Multi-consumer shadow state & batch planner
// -----------------------------------------------------------------------------
enum class Client : unsigned {
    BootKeepalive = 0,
    Display = 1,
    Gpu = 2,
    IrisVpu = 3,
    Uncore = 4,
    ScmPas = 5,
    Count = 6,
};

struct ClientVote {
    uint32_t cx = 0;
    uint32_t mx = 0;
    uint32_t gfx = 0;
    uint32_t mmcx = 0;
    BcmPair mc0{};
    BcmPair sh0{};
    uint32_t acv = 0; // bitmask (kAcvEnableMask = 8)
    BcmPair sn0{};
    BcmPair sn4{};
    BcmPair ce0{};
    BcmPair cn1{};
    BcmPair mm1{};
};

struct VoterConfig {
    uint32_t cxAddr = 0x30000u;
    uint32_t mxAddr = 0x30010u;
    uint32_t gfxAddr = 0x30050u;
    uint32_t mc0Addr = 0x50000u;
    uint32_t sh0Addr = 0x50004u;
    uint32_t acvAddr = 0x500acu;
    uint32_t sn0Addr = 0x50010u;
    uint32_t sn4Addr = 0x5001cu;
    uint32_t ce0Addr = 0x50054u;
    // Dynamically discovered from cmd-db at voter init:
    uint32_t mmcxAddr = 0u;
    uint32_t cn1Addr = 0u;
    uint32_t mm1Addr = 0u;
    bool mediaValid = false;

    uint32_t cxCount = 9u;
    uint32_t mxCount = 10u;
    uint32_t gfxCount = 9u;
    uint32_t gfxBootIdx = 1u;
    uint32_t cxMinFloor = kCxIdxLowSvs; // >= d.request.cx_index (2)
    uint32_t mxMinFloor = kMxIdxSvs;    // >= d.request.mx_index (2)
    uint32_t mmcxDisplayIdx = 0u;       // >= SVS_L1 (192)
    uint32_t mmcxTurboIdx = 0u;         // TURBO_L1 / max (256..512)
};

struct AggregatedState {
    uint32_t cx = 0;
    uint32_t mx = 0;
    uint32_t gfx = 0;
    uint32_t mmcx = 0;
    BcmPair mc0{};
    BcmPair sh0{};
    uint32_t acv = 0;
    BcmPair sn0{};
    BcmPair sn4{};
    BcmPair ce0{};
    BcmPair cn1{};
    BcmPair mm1{};
    bool mediaCommitted = false;
};

enum class BatchKind : unsigned {
    None = 0,
    CoreRailsRaise = 1,  // Raise MX / CX / GFX before BCMs
    CoreRailsLower = 2,  // Lower CX / MX / GFX after BCMs
    CoreMemory = 3,      // MC0 / SH0 / ACV
    SystemNoc = 4,       // SN0 (commit=0) / SN4 (commit=1) / CE0 (commit=1)
    MediaRaise = 5,      // Raise MMCX before CN1 / MM1
    MediaLower = 6,      // Lower CN1 / MM1 before MMCX
};

inline constexpr unsigned kMaxPlannedBatches = 6u;

struct PlannedBatch {
    BatchKind kind = BatchKind::None;
    uint32_t address[3]{};
    uint32_t value[3]{};
};

struct UncoreDemand {
    uint64_t nowUs = 0;
    uint32_t panelHz = 120u;        // 60 or 120 (0 -> conservative 120)
    bool perfValid = false;         // gaokun_perf_power_telemetry valid
    uint32_t eKHz = 0;
    uint32_t pKHz = 0;
    uint32_t l3KHz = 0;
    uint32_t eBusyPermille = 0;
    uint32_t pBusyPermille = 0;
    uint32_t gpuLevel = 1u;         // 0..6 (0 = DCVS inactive -> conservative L1)
    bool gpuIfpcActive = false;
    bool gpuOobHeld = true;
};

struct VoterStats {
    uint32_t commits = 0;        // total synchronize calls that emitted >=1 batch
    uint32_t noopSkips = 0;      // synchronize calls with 0 dirty batches
    uint32_t batchesSent = 0;    // total 3-cmd TCS batches sent
    uint32_t errors = 0;         // total hardware send failures
    uint32_t irisAcquires = 0;
    uint32_t irisReleases = 0;
    uint32_t pasAcquires = 0;
    uint32_t pasReleases = 0;
    int32_t lastError = 0;
};

struct RscVoterCore {
    static constexpr uint64_t kDownHoldUs = 500000ULL; // 500 ms step-down hysteresis

    VoterConfig cfg{};
    ClientVote clients[unsigned(Client::Count)]{};
    AggregatedState committed{};
    VoterStats stats{};

    uint32_t stepMask = 0u;
    uint32_t irisRefCount = 0u;
    uint32_t scmPasRefCount = 0u;
    uint32_t lastPanelHz = 120u;
    uint32_t uncoreTier = 3u; // 0=quiet, 1=light, 2=medium, 3=heavy
    uint64_t downHoldUntilUs = 0u;
    bool panelSwitchPin120 = false;
    bool initialized = false;
    bool faulted = false;

    static constexpr uint32_t umax(uint32_t a, uint32_t b) { return a > b ? a : b; }
    static constexpr uint32_t clampIdx(uint32_t v, uint32_t count) {
        return !count ? 0u : (v >= count ? count - 1u : v);
    }

    uint32_t cxMax() const { return cfg.cxCount ? cfg.cxCount - 1u : 0u; }
    uint32_t mxMax() const { return cfg.mxCount ? cfg.mxCount - 1u : 0u; }

    // Seed from the already-confirmed cold boot voteRsc() state.
    void init(const VoterConfig &config, uint32_t bootCx, uint32_t bootMx, uint32_t bootGfx,
              BcmPair bootMc0, BcmPair bootSh0, uint32_t bootAcv,
              uint32_t initialStepMask = 0u, uint32_t panelHz = 120u) {
        *this = RscVoterCore{};
        cfg = config;
        stepMask = initialStepMask & kStepAll;
        lastPanelHz = (panelHz == 60u) ? 60u : 120u;
        initialized = true;

        // Cold boot voteRsc() has already confirmed CoreRails, CoreMemory, and SystemNoc (max).
        committed.cx = clampIdx(bootCx, cfg.cxCount);
        committed.mx = clampIdx(bootMx, cfg.mxCount);
        committed.gfx = clampIdx(bootGfx, cfg.gfxCount);
        committed.mc0 = clampBcm(bootMc0, true);
        committed.sh0 = clampBcm(bootSh0, true);
        committed.acv = bootAcv ? bootAcv : kAcvEnableMask;
        committed.sn0 = {kBcmMaxVote, kBcmMaxVote};
        committed.sn4 = {kBcmMaxVote, kBcmMaxVote};
        committed.ce0 = {kBcmMaxVote, kBcmMaxVote};
        committed.mmcx = 0u;
        committed.cn1 = {0u, 0u};
        committed.mm1 = {0u, 0u};
        committed.mediaCommitted = false;

        refreshBootKeepalive();
        refreshDisplay(lastPanelHz);
        // Seed GPU client with boot floor until first demand tick.
        ClientVote gpu{};
        gpu.gfx = clampIdx(cfg.gfxBootIdx, cfg.gfxCount);
        gpu.cx = clampIdx(kCxIdxSvs, cfg.cxCount);
        gpu.mx = clampIdx(kMxIdxSvs, cfg.mxCount);
        gpu.mc0 = {mc0AvgVote(900000u), mc0PeakVote(1804000u)};
        gpu.sh0 = {sh0AvgVote(900000u), sh0PeakVote(1804000u)};
        gpu.acv = kAcvEnableMask;
        clients[unsigned(Client::Gpu)] = gpu;

        // Seed Uncore client conservatively until EPSS telemetry arrives.
        uncoreTier = 2u;
        clients[unsigned(Client::Uncore)] = uncoreVoteForTier(uncoreTier);
    }

    void refreshBootKeepalive() {
        ClientVote b{};
        b.gfx = clampIdx(cfg.gfxBootIdx, cfg.gfxCount);
        b.acv = kAcvEnableMask;
        if (!(stepMask & kStepMmcx) && cfg.mediaValid && committed.mediaCommitted) {
            // Once media rails have been raised while MMCX unlock is off, keep legacy latch.
            b.mmcx = cfg.mmcxTurboIdx;
            b.cn1 = {kBcmMaxVote, kBcmMaxVote};
            b.mm1 = {kBcmMaxVote, kBcmMaxVote};
        }
        if (!(stepMask & kStepMc0Sh0)) {
            b.mc0 = {kBcmMaxVote, kBcmMaxVote};
            b.sh0 = {kBcmMaxVote, kBcmMaxVote};
        }
        if (!(stepMask & kStepCxSn)) {
            b.cx = cxMax();
            b.sn0 = {kBcmMaxVote, kBcmMaxVote};
            b.sn4 = {kBcmMaxVote, kBcmMaxVote};
            b.ce0 = {kBcmMaxVote, kBcmMaxVote};
        }
        if (!(stepMask & kStepMx)) {
            b.mx = mxMax();
        }
        clients[unsigned(Client::BootKeepalive)] = b;
    }

    void refreshDisplay(uint32_t panelHz) {
        lastPanelHz = (panelHz == 60u) ? 60u : 120u;
        ClientVote d{};
        d.cx = clampIdx(kCxIdxSvs, cfg.cxCount);
        d.mx = clampIdx(kMxIdxSvs, cfg.mxCount);
        d.mmcx = cfg.mediaValid ? cfg.mmcxDisplayIdx : 0u;
        if (lastPanelHz == 60u) {
            d.mc0 = {kMc0Display60Avg, kMc0Display60Peak};
        } else {
            d.mc0 = {kMc0Display120Avg, kMc0Display120Peak};
        }
        d.sh0 = {kSh0DisplayAvg, kSh0DisplayPeak};
        d.sn0 = {0u, 1u}; // explicit .keepalive floor
        clients[unsigned(Client::Display)] = d;
    }

    ClientVote uncoreVoteForTier(uint32_t tier) const {
        ClientVote u{};
        switch (tier) {
            case 0u: // Quiet idle
                u.mc0 = {mc0AvgVote(800000u), mc0PeakVote(1720000u)};
                u.sh0 = {sh0AvgVote(1000000u), sh0PeakVote(2288000u)};
                u.cx = clampIdx(kCxIdxSvs, cfg.cxCount);
                u.mx = clampIdx(kMxIdxSvs, cfg.mxCount);
                break;
            case 1u: // Light UI / background
                u.mc0 = {mc0AvgVote(1400000u), mc0PeakVote(2929000u)};
                u.sh0 = {sh0AvgVote(2000000u), sh0PeakVote(4577000u)};
                u.cx = clampIdx(kCxIdxSvs, cfg.cxCount);
                u.mx = clampIdx(kMxIdxSvsL1, cfg.mxCount);
                break;
            case 2u: // Interactive / medium CPU+L3
                u.mc0 = {mc0AvgVote(2500000u), mc0PeakVote(5161000u)};
                u.sh0 = {sh0AvgVote(3500000u), sh0PeakVote(7110000u)};
                u.cx = clampIdx(kCxIdxSvsL1, cfg.cxCount);
                u.mx = clampIdx(kMxIdxNom, cfg.mxCount);
                break;
            default: // Heavy / Turbo CPU+L3
                u.mc0 = {mc0AvgVote(5000000u), mc0PeakVote(10437000u)};
                u.sh0 = {sh0AvgVote(6000000u), sh0PeakVote(12298000u)};
                u.cx = clampIdx(kCxIdxNom, cfg.cxCount);
                u.mx = clampIdx(kMxIdxTurbo, cfg.mxCount);
                break;
        }
        return u;
    }

    static uint32_t classifyCpuTier(const UncoreDemand &in) {
        if (!in.perfValid) return 2u; // fail-safe interactive floor
        if (in.pKHz > 2300000u || in.pBusyPermille >= 700u) return 3u;
        if (in.pKHz > 1650000u || in.l3KHz > 1400000u || in.pBusyPermille >= 400u) return 2u;
        if (in.pKHz > 1050000u || in.l3KHz > 1100000u ||
            in.pBusyPermille >= 150u || in.eBusyPermille >= 250u) return 1u;
        return 0u;
    }

    void notifyPanelHz(uint32_t panelHz) {
        if (!initialized) return;
        if (panelHz == 120u) {
            panelSwitchPin120 = true;
            refreshDisplay(120u);
        } else {
            panelSwitchPin120 = false;
            refreshDisplay(60u);
        }
    }

    void updateDemand(const UncoreDemand &in) {
        if (!initialized) return;
        if (panelSwitchPin120) {
            if (in.panelHz == 120u) panelSwitchPin120 = false;
            refreshDisplay(120u);
        } else {
            refreshDisplay(in.panelHz);
        }

        // GPU consumer slot (coupled to DCVS OPP & IFPC GX power-collapse state).
        ClientVote gpu{};
        gpu.gfx = clampIdx(cfg.gfxBootIdx, cfg.gfxCount);
        gpu.acv = kAcvEnableMask;
        if (in.gpuIfpcActive && !in.gpuOobHeld && in.gpuLevel <= 1u) {
            // GX is collapsed under IFPC; hold only GMU CX/MX minimum floors.
            gpu.cx = clampIdx(cfg.cxMinFloor, cfg.cxCount);
            gpu.mx = clampIdx(cfg.mxMinFloor, cfg.mxCount);
        } else {
            const uint32_t lv = in.gpuLevel ? in.gpuLevel : 1u;
            if (lv <= 1u) {
                gpu.cx = clampIdx(kCxIdxSvs, cfg.cxCount);
                gpu.mx = clampIdx(kMxIdxSvs, cfg.mxCount);
                gpu.mc0 = {mc0AvgVote(900000u), mc0PeakVote(1804000u)};
                gpu.sh0 = {sh0AvgVote(900000u), sh0PeakVote(1804000u)};
            } else if (lv <= 4u) {
                gpu.cx = clampIdx(kCxIdxSvsL1, cfg.cxCount);
                gpu.mx = clampIdx(kMxIdxSvsL2, cfg.mxCount);
                gpu.mc0 = {mc0AvgVote(3000000u), mc0PeakVote(6220000u)};
                gpu.sh0 = {sh0AvgVote(3000000u), sh0PeakVote(6220000u)};
            } else {
                gpu.cx = clampIdx(kCxIdxNom, cfg.cxCount);
                gpu.mx = clampIdx(kMxIdxNomL1, cfg.mxCount);
                gpu.mc0 = {mc0AvgVote(5500000u), mc0PeakVote(10944000u)};
                gpu.sh0 = {sh0AvgVote(5500000u), sh0PeakVote(10944000u)};
            }
        }
        clients[unsigned(Client::Gpu)] = gpu;

        // Uncore CPU/L3 consumer slot: fast ramp-up (0 ms), hysteresis ramp-down (500 ms).
        const uint32_t wantTier = classifyCpuTier(in);
        if (wantTier >= uncoreTier) {
            uncoreTier = wantTier;
            downHoldUntilUs = in.nowUs ? (in.nowUs + kDownHoldUs) : 0u;
        } else {
            if (!in.nowUs || !downHoldUntilUs || in.nowUs >= downHoldUntilUs) {
                uncoreTier = wantTier;
                downHoldUntilUs = in.nowUs ? (in.nowUs + kDownHoldUs) : 0u;
            }
        }
        clients[unsigned(Client::Uncore)] = uncoreVoteForTier(uncoreTier);
        refreshBootKeepalive();
    }

    void setStepMask(uint32_t mask) {
        stepMask = mask & kStepAll;
        refreshBootKeepalive();
    }

    bool acquireIris() {
        if (!initialized || !cfg.mediaValid || irisRefCount == UINT32_MAX) return false;
        ++irisRefCount;
        ++stats.irisAcquires;
        if (irisRefCount == 1u) {
            ClientVote v{};
            v.mmcx = cfg.mmcxTurboIdx;
            v.cn1 = {kBcmMaxVote, kBcmMaxVote};
            v.mm1 = {kBcmMaxVote, kBcmMaxVote};
            v.mc0 = {mc0AvgVote(3200000u), mc0PeakVote(6515000u)};
            v.sh0 = {sh0AvgVote(3500000u), sh0PeakVote(7110000u)};
            v.cx = clampIdx(kCxIdxNom, cfg.cxCount);
            v.mx = clampIdx(kMxIdxTurbo, cfg.mxCount);
            clients[unsigned(Client::IrisVpu)] = v;
        }
        return true;
    }

    bool releaseIris() {
        if (!initialized || !irisRefCount) return false;
        --irisRefCount;
        ++stats.irisReleases;
        if (irisRefCount == 0u) {
            clients[unsigned(Client::IrisVpu)] = ClientVote{};
            refreshBootKeepalive();
        }
        return true;
    }

    bool acquireScmPas() {
        if (!initialized || scmPasRefCount == UINT32_MAX) return false;
        ++scmPasRefCount;
        ++stats.pasAcquires;
        if (scmPasRefCount == 1u) {
            ClientVote p{};
            p.sn0 = {kBcmMaxVote, kBcmMaxVote};
            p.sn4 = {kBcmMaxVote, kBcmMaxVote};
            p.ce0 = {kBcmMaxVote, kBcmMaxVote};
            p.mc0 = {kBcmMaxVote, kBcmMaxVote};
            p.sh0 = {kBcmMaxVote, kBcmMaxVote};
            p.cx = cxMax();
            p.mx = mxMax();
            clients[unsigned(Client::ScmPas)] = p;
        }
        return true;
    }

    bool releaseScmPas() {
        if (!initialized || !scmPasRefCount) return false;
        --scmPasRefCount;
        ++stats.pasReleases;
        if (scmPasRefCount == 0u) {
            clients[unsigned(Client::ScmPas)] = ClientVote{};
        }
        return true;
    }

    // Override a specific client slot directly (useful for testing & extensions).
    void setClientVote(Client c, const ClientVote &v) {
        if (unsigned(c) < unsigned(Client::Count))
            clients[unsigned(c)] = v;
    }

    // Compute per-resource max() across all 6 consumers, strictly enforcing:
    //   - .keepalive = true for MC0, SH0, SN0 (never 0; valid=1, vote_y >= 1)
    //   - MC0 >= active DPU scanout floor (1720 MB/s @ 60 Hz, 2929 MB/s @ 120 Hz)
    //   - CX >= cxMinFloor, MX >= mxMinFloor, GFX >= gfxBootIdx, ACV & 8
    //   - MMCX >= mmcxDisplayIdx (SVS_L1) whenever media rails are active/unlocked
    //   - Only non-keepalive SN4, CE0, CN1, MM1 may drop to (0, 0).
    AggregatedState aggregate() const {
        AggregatedState out{};
        for (unsigned i = 0; i < unsigned(Client::Count); ++i) {
            const auto &c = clients[i];
            out.cx = umax(out.cx, c.cx);
            out.mx = umax(out.mx, c.mx);
            out.gfx = umax(out.gfx, c.gfx);
            out.mmcx = umax(out.mmcx, c.mmcx);
            out.mc0 = maxBcm(out.mc0, c.mc0);
            out.sh0 = maxBcm(out.sh0, c.sh0);
            out.acv |= c.acv;
            out.sn0 = maxBcm(out.sn0, c.sn0);
            out.sn4 = maxBcm(out.sn4, c.sn4);
            out.ce0 = maxBcm(out.ce0, c.ce0);
            out.cn1 = maxBcm(out.cn1, c.cn1);
            out.mm1 = maxBcm(out.mm1, c.mm1);
        }

        // Enforce mandatory hardware ARC/BCM floors and .keepalive invariants.
        out.cx = clampIdx(umax(out.cx, cfg.cxMinFloor), cfg.cxCount);
        out.mx = clampIdx(umax(out.mx, cfg.mxMinFloor), cfg.mxCount);
        out.gfx = clampIdx(umax(out.gfx, cfg.gfxBootIdx), cfg.gfxCount);
        out.acv = (out.acv | kAcvEnableMask) & kBcmMaxVote;

        // Enforce active DPU scanout floor on MC0 regardless of client overrides.
        const BcmPair dpuMc0 = (lastPanelHz == 60u)
            ? BcmPair{kMc0Display60Avg, kMc0Display60Peak}
            : BcmPair{kMc0Display120Avg, kMc0Display120Peak};
        out.mc0 = clampBcm(maxBcm(out.mc0, dpuMc0), true);
        out.sh0 = clampBcm(out.sh0, true);
        out.sn0 = clampBcm(out.sn0, true);

        // Non-keepalive BCMs may drop to {0, 0}.
        out.sn4 = clampBcm(out.sn4, false);
        out.ce0 = clampBcm(out.ce0, false);
        out.cn1 = clampBcm(out.cn1, false);
        out.mm1 = clampBcm(out.mm1, false);

        const bool wantMedia = cfg.mediaValid &&
                               (committed.mediaCommitted || irisRefCount > 0u ||
                                (stepMask & kStepMmcx) != 0u);
        if (wantMedia) {
            out.mmcx = umax(out.mmcx, cfg.mmcxDisplayIdx);
            if (out.mmcx > cfg.mmcxTurboIdx) out.mmcx = cfg.mmcxTurboIdx;
            out.mediaCommitted = true;
        } else {
            out.mmcx = 0u;
            out.cn1 = {0u, 0u};
            out.mm1 = {0u, 0u};
            out.mediaCommitted = false;
        }
        return out;
    }

    // Plan strictly dirty 3-command TCS batches with monotonic voltage-envelope order:
    //   1. CoreRailsRaise (only raises, MX->CX->GFX) before BCMs
    //   2. MediaRaise (MMCX->CN1->MM1, raises only) before BCMs
    //   3. CoreMemory (MC0/SH0/ACV) & SystemNoc (SN0[c=0]/SN4[c=1]/CE0[c=1])
    //   4. MediaLower (CN1->MM1->MMCX) after BCMs
    //   5. CoreRailsLower (CX->MX->GFX) after BCMs
    // Even on mixed raise+lower updates (e.g. CX up while MX down), no voltage rail
    // is ever lowered before all higher clocks/BCMs have been lowered.
    unsigned planBatches(const AggregatedState &desired,
                         PlannedBatch out[kMaxPlannedBatches]) const {
        unsigned n = 0u;
        const uint32_t hiMx = umax(committed.mx, desired.mx);
        const uint32_t hiCx = umax(committed.cx, desired.cx);
        const uint32_t hiGfx = umax(committed.gfx, desired.gfx);
        const bool needRailsRaise = (hiMx > committed.mx) || (hiCx > committed.cx) ||
                                    (hiGfx > committed.gfx);
        const bool needRailsLower = (desired.mx < hiMx) || (desired.cx < hiCx) ||
                                    (desired.gfx < hiGfx);

        const bool memDirty = (desired.mc0 != committed.mc0) ||
                              (desired.sh0 != committed.sh0) ||
                              (desired.acv != committed.acv);

        const bool snDirty = (desired.sn0 != committed.sn0) ||
                             (desired.sn4 != committed.sn4) ||
                             (desired.ce0 != committed.ce0);

        const bool mediaDirty = desired.mediaCommitted && cfg.mediaValid &&
                                (!committed.mediaCommitted ||
                                 desired.mmcx != committed.mmcx ||
                                 desired.cn1 != committed.cn1 ||
                                 desired.mm1 != committed.mm1);
        const uint32_t hiMmcx = umax(committed.mmcx, desired.mmcx);
        const BcmPair hiCn1 = maxBcm(committed.cn1, desired.cn1);
        const BcmPair hiMm1 = maxBcm(committed.mm1, desired.mm1);
        // On first-ever media commit while idle (Stage 1 unlock: CN1/MM1->0, MMCX->SVS_L1),
        // treat as a lower so CN1/MM1 drop BEFORE MMCX drops from UEFI boot level.
        const bool firstIdleMediaLower =
            mediaDirty && !committed.mediaCommitted &&
            desired.cn1.peak == 0u && desired.cn1.avg == 0u &&
            desired.mm1.peak == 0u && desired.mm1.avg == 0u &&
            desired.mmcx < cfg.mmcxTurboIdx;
        const bool needMediaRaise =
            mediaDirty && !firstIdleMediaLower &&
            (!committed.mediaCommitted || hiMmcx > committed.mmcx ||
             hiCn1 != committed.cn1 || hiMm1 != committed.mm1);
        const bool needMediaLower =
            mediaDirty &&
            (firstIdleMediaLower || desired.mmcx < hiMmcx ||
             desired.cn1 != hiCn1 || desired.mm1 != hiMm1);

        // 1. Voltage rails raising first (MX before CX before GFX).
        if (needRailsRaise) {
            PlannedBatch b{};
            b.kind = BatchKind::CoreRailsRaise;
            b.address[0] = cfg.mxAddr;  b.value[0] = hiMx;
            b.address[1] = cfg.cxAddr;  b.value[1] = hiCx;
            b.address[2] = cfg.gfxAddr; b.value[2] = hiGfx;
            out[n++] = b;
        }
        if (needMediaRaise) {
            PlannedBatch b{};
            b.kind = BatchKind::MediaRaise;
            b.address[0] = cfg.mmcxAddr; b.value[0] = hiMmcx;
            b.address[1] = cfg.cn1Addr;  b.value[1] = encodeBcmTcsCmd(hiCn1, true, false);
            b.address[2] = cfg.mm1Addr;  b.value[2] = encodeBcmTcsCmd(hiMm1, true, false);
            out[n++] = b;
        }

        // 2. BCM bandwidth batches (MC0/SH0/ACV and SN0/SN4/CE0).
        if (memDirty) {
            PlannedBatch b{};
            b.kind = BatchKind::CoreMemory;
            b.address[0] = cfg.mc0Addr;
            b.value[0] = encodeBcmTcsCmd(desired.mc0, true, true);
            b.address[1] = cfg.sh0Addr;
            b.value[1] = encodeBcmTcsCmd(desired.sh0, true, true);
            b.address[2] = cfg.acvAddr;
            b.value[2] = encodeBcmTcsCmd({0u, desired.acv}, true, true);
            out[n++] = b;
        }
        if (snDirty) {
            // SN0 and SN4 share VCD 3: SN0 MUST have commit=0, SN4 commit=1!
            PlannedBatch b{};
            b.kind = BatchKind::SystemNoc;
            b.address[0] = cfg.sn0Addr;
            b.value[0] = encodeBcmTcsCmd(desired.sn0, false, true);
            b.address[1] = cfg.sn4Addr;
            b.value[1] = encodeBcmTcsCmd(desired.sn4, true, false);
            b.address[2] = cfg.ce0Addr;
            b.value[2] = encodeBcmTcsCmd(desired.ce0, true, false);
            out[n++] = b;
        }

        // 3. Voltage rails lowering last (CN1/MM1 before MMCX; CX before MX).
        if (needMediaLower) {
            PlannedBatch b{};
            b.kind = BatchKind::MediaLower;
            b.address[0] = cfg.cn1Addr;  b.value[0] = encodeBcmTcsCmd(desired.cn1, true, false);
            b.address[1] = cfg.mm1Addr;  b.value[1] = encodeBcmTcsCmd(desired.mm1, true, false);
            b.address[2] = cfg.mmcxAddr; b.value[2] = desired.mmcx;
            out[n++] = b;
        }
        if (needRailsLower) {
            PlannedBatch b{};
            b.kind = BatchKind::CoreRailsLower;
            b.address[0] = cfg.cxAddr;  b.value[0] = desired.cx;
            b.address[1] = cfg.mxAddr;  b.value[1] = desired.mx;
            b.address[2] = cfg.gfxAddr; b.value[2] = desired.gfx;
            out[n++] = b;
        }
        return n;
    }

    // Apply a single confirmed batch to committed shadow state ONLY after hardware ACK.
    void markBatchCommitted(BatchKind kind, const AggregatedState &desired) {
        switch (kind) {
            case BatchKind::CoreRailsRaise:
                committed.cx = umax(committed.cx, desired.cx);
                committed.mx = umax(committed.mx, desired.mx);
                committed.gfx = umax(committed.gfx, desired.gfx);
                break;
            case BatchKind::CoreRailsLower:
                committed.cx = desired.cx;
                committed.mx = desired.mx;
                committed.gfx = desired.gfx;
                break;
            case BatchKind::CoreMemory:
                committed.mc0 = desired.mc0;
                committed.sh0 = desired.sh0;
                committed.acv = desired.acv;
                break;
            case BatchKind::SystemNoc:
                committed.sn0 = desired.sn0;
                committed.sn4 = desired.sn4;
                committed.ce0 = desired.ce0;
                break;
            case BatchKind::MediaRaise:
                committed.mmcx = umax(committed.mmcx, desired.mmcx);
                committed.cn1 = maxBcm(committed.cn1, desired.cn1);
                committed.mm1 = maxBcm(committed.mm1, desired.mm1);
                committed.mediaCommitted = desired.mediaCommitted;
                break;
            case BatchKind::MediaLower:
                committed.mmcx = desired.mmcx;
                committed.cn1 = desired.cn1;
                committed.mm1 = desired.mm1;
                committed.mediaCommitted = desired.mediaCommitted;
                break;
            case BatchKind::None:
                break;
        }
    }

    // Synchronize desired aggregate to hardware via caller-provided transport callback:
    //   int sendBatch(const PlannedBatch &b) -> 0 on ACK, negative errno on failure.
    // Caller MUST hold the DRV2 IOLock/mutex.
    template <typename SendFn>
    int sync(SendFn &&sendBatch) {
        if (!initialized) return -1;
        const AggregatedState desired = aggregate();
        PlannedBatch plan[kMaxPlannedBatches]{};
        const unsigned count = planBatches(desired, plan);
        if (!count) {
            ++stats.noopSkips;
            return 0;
        }
        for (unsigned i = 0; i < count; ++i) {
            const int rc = sendBatch(plan[i]);
            if (rc) {
                ++stats.errors;
                stats.lastError = rc;
                faulted = true;
                return rc;
            }
            markBatchCommitted(plan[i].kind, desired);
            ++stats.batchesSent;
        }
        faulted = false;
        ++stats.commits;
        refreshBootKeepalive();
        return 0;
    }

    // Relaxed DCVS budget check: verifies committed rails meet >= requiredFloor
    // (instead of hard-asserting == max), while failing closed on fault or keepalive violation.
    bool budgetSatisfies(uint32_t reqCx, uint32_t reqMx, uint32_t reqGfx) const {
        if (!initialized || faulted) return false;
        return committed.cx >= reqCx && committed.cx < cfg.cxCount &&
               committed.mx >= reqMx && committed.mx < cfg.mxCount &&
               committed.gfx >= reqGfx && committed.gfx < cfg.gfxCount &&
               committed.mc0.peak >= 1u && committed.mc0.peak <= kBcmMaxVote &&
               committed.sh0.peak >= 1u && committed.sh0.peak <= kBcmMaxVote &&
               committed.sn0.peak >= 1u && committed.sn0.peak <= kBcmMaxVote &&
               (committed.acv & kAcvEnableMask) != 0u;
    }
};

} // namespace gaokun::rsc
