// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP board envelope for UniXNU-sm8550-common's video clock sequencer.
// Keep discovery, clocks, translation, PAS and the VT service separate.
#pragma once
#include "GaokunVideoBoard.h"
#include "GaokunThermalMap.h"
#include "../../../gpu/native/GaokunDcvs.h"
#include "Sm8550VideoCc.h"

namespace gaokun::video {
static_assert(SM8550_GCC_BASE == kGccVideoPagePa && SM8550_GCC_SIZE == kGccVideoPageSize);
static_assert(SM8550_VIDEO_CC_BASE == kVideoccBasePa && SM8550_VIDEO_CC_SIZE == kVideoccSize);

// gaokun_video_supply refuses the shared GPU budget before voting any rail.
inline constexpr int kVideoBudgetHold = -90;
inline constexpr int kVideoThermalHold = -102;

// For VT, stop at the first board SoC escalation on either local sensor.
// Manual probes and incomplete snapshots keep the original cold limit.
constexpr bool canStartVideo(unsigned gpuMask, int gpu, bool service,
                             int video, uint32_t pressure) {
    if (gpuMask!=0xffu || gpu<1) return false;
    if (!service) return gpu<=dcvs::cool;
    constexpr int warmLimit=thermal::PressureGovernor::kSocEsc[0];
    if (gpu>=warmLimit || video>=warmLimit) return false;
    if (video!=thermal::kInvalidDeciC && video<1) return false;
    if (pressure!=UINT32_MAX && pressure>=thermal::kLevelTrapping) return false;
    if (video==thermal::kInvalidDeciC || pressure==UINT32_MAX)
        return gpu<=dcvs::cool && video<=dcvs::cool;
    return true;
}

inline bool firmwareRoute(const SmmuAudit &a) {
    // Initial readback on this UEFI: only the firmware stream is live.
    // Neither the clock test nor the DMA path may retarget CB120.
    return a.ok && !a.dma.hits && a.fw.hits == 3 && a.fw.smr == 0x84002a02u &&
           a.fw.s2cr == 0x03000078u;
}

inline constexpr unsigned kVideoOppCount = 4u;
// SC8280XP iris_opp_table (sc8280xp.dtsi:4292-4326, fixed MVS0_DIV == 3):
//   Gear 0:  720 MHz PLL0 -> 240 MHz core (default boot / <= 1440p60 / <= 4K30)
//   Gear 1: 1014 MHz PLL0 -> 338 MHz core (4K30 high-bitrate Main10 / multi-1080p)
//   Gear 2: 1098 MHz PLL0 -> 366 MHz core (4K50 / heavy multi-session)
//   Gear 3: 1332 MHz PLL0 -> 444 MHz core (4K60 / 4K60 Main10; SC8280XP hard cap)
// 533/560 MHz are excluded per sc8280xp.dtsi (VSP stalls; Windows caps at 444 MHz).
inline constexpr uint32_t kVideoSourceRatesHz[kVideoOppCount] = {
    720000000u, 1014000000u, 1098000000u, 1332000000u
};
inline constexpr uint32_t kVideoCoreRatesHz[kVideoOppCount] = {
    240000000u, 338000000u, 366000000u, 444000000u
};
inline constexpr uint32_t kVideoDefaultSourceHz = kVideoSourceRatesHz[0];
inline constexpr uint32_t kVideoMaxCoreHz       = kVideoCoreRatesHz[kVideoOppCount - 1u];
inline constexpr uint32_t kVideoMbCyclesVpp     = 200u; // iris_platform_vpu2.c
inline constexpr uint32_t kVideoMbCyclesVsp     = 25u;
inline constexpr uint32_t kVideoDefaultFps      = 60u;
inline constexpr uint32_t kVideoMaxFps          = 240u;
inline constexpr uint32_t kVideoMaxEdge         = 4096u;
inline constexpr uint64_t kVideoMaxBytesPerSec  = 250000000ULL; // 2 Gbps clamp

struct SessionDemand {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;            // 0 = unmeasured (uses kVideoDefaultFps)
    uint32_t bytesPerSec = 0;    // measured compressed input throughput
    uint32_t peakFrameBytes = 0; // largest recent AU bytes (burst VSP floor)
    bool tenBit = false;         // HEVC Main10 (P010 / TP10 UBWC)
};

// Mirrors gaokun3/linux iris_vpu2_calculate_frequency() in overflow-safe uint64_t
// with a 10% VPP margin for 10-bit TP10/P010 decode. Saturated to kVideoMaxCoreHz.
inline uint32_t calculateSessionCoreHz(const SessionDemand &d) {
    if (!d.width || !d.height) return 0u;
    const uint32_t w = d.width > kVideoMaxEdge ? kVideoMaxEdge : d.width;
    const uint32_t h = d.height > kVideoMaxEdge ? kVideoMaxEdge : d.height;
    const uint64_t mbpf = uint64_t((w + 15u) / 16u) * uint64_t((h + 15u) / 16u);
    const uint32_t fps = d.fps ? (d.fps > kVideoMaxFps ? kVideoMaxFps : d.fps) : kVideoDefaultFps;
    const uint64_t mbsPerSec = mbpf * uint64_t(fps);

    uint64_t vppHz = mbsPerSec * kVideoMbCyclesVpp;
    vppHz += vppHz / 20ULL; // 21/20 VPP overhead factor (iris_vpu_common.c)
    if (d.tenBit) vppHz += vppHz / 10ULL;

    uint64_t effBps = uint64_t(d.bytesPerSec);
    const uint64_t burstBps = (uint64_t(d.peakFrameBytes) * uint64_t(fps)) / 4ULL;
    if (burstBps > effBps) effBps = burstBps;
    if (effBps > kVideoMaxBytesPerSec) effBps = kVideoMaxBytesPerSec;
    const uint64_t vspHz = mbsPerSec * kVideoMbCyclesVsp + (effBps * 80ULL) / 7ULL;

    const uint64_t req = vppHz > vspHz ? vppHz : vspHz;
    return req >= kVideoMaxCoreHz ? kVideoMaxCoreHz : uint32_t(req);
}

inline unsigned videoGearForSourceHz(uint32_t sourceHz) {
    for (unsigned i = 0; i < kVideoOppCount; ++i)
        if (kVideoSourceRatesHz[i] == sourceHz) return i;
    return 0u;
}

inline uint32_t selectSourceHzForCoreHz(uint32_t totalCoreHz,
                                        uint32_t maxCoreHz = kVideoMaxCoreHz) {
    const uint32_t cap = (maxCoreHz && maxCoreHz < kVideoMaxCoreHz) ? maxCoreHz : kVideoMaxCoreHz;
    const uint32_t target = totalCoreHz > cap ? cap : totalCoreHz;
    unsigned chosen = 0u;
    for (unsigned i = 0; i < kVideoOppCount; ++i) {
        if (kVideoCoreRatesHz[i] > cap) break;
        chosen = i;
        if (kVideoCoreRatesHz[i] >= target) break;
    }
    return kVideoSourceRatesHz[chosen];
}

// Asymmetric fast-up / slow-down VideoCC governor (pure header, host-testable).
// Ramps up immediately on demand increase; holds at least kDownHoldMs before
// stepping down one OPP at a time (or directly to 240 MHz when completely idle).
struct VideoClockGovernor {
    static constexpr uint64_t kDownHoldMs = 500ULL;
    bool enabled = true;
    uint32_t maxCoreHz = kVideoMaxCoreHz;
    uint32_t currentSourceHz = kVideoDefaultSourceHz;
    uint64_t holdUntilMs = 0;

    void reset(uint32_t initialSourceHz = kVideoDefaultSourceHz) {
        currentSourceHz = sm8550_video_cc_mvs0_rate_supported(initialSourceHz)
            ? initialSourceHz : kVideoDefaultSourceHz;
        holdUntilMs = 0;
    }

    uint32_t step(uint64_t nowMs, uint32_t totalCoreHz) {
        if (!enabled) {
            currentSourceHz = kVideoDefaultSourceHz;
            holdUntilMs = 0;
            return currentSourceHz;
        }
        const uint32_t want = selectSourceHzForCoreHz(totalCoreHz, maxCoreHz);
        const unsigned curIdx = videoGearForSourceHz(currentSourceHz);
        const unsigned wantIdx = videoGearForSourceHz(want);
        if (wantIdx > curIdx) {
            currentSourceHz = kVideoSourceRatesHz[wantIdx];
            holdUntilMs = nowMs + kDownHoldMs;
        } else if (wantIdx == curIdx) {
            if (curIdx > 0u) holdUntilMs = nowMs + kDownHoldMs;
        } else {
            if (!holdUntilMs) holdUntilMs = nowMs + kDownHoldMs;
            if (nowMs >= holdUntilMs) {
                if (totalCoreHz == 0u) {
                    currentSourceHz = kVideoDefaultSourceHz;
                    holdUntilMs = 0;
                } else {
                    const unsigned nextIdx = curIdx > 0u ? curIdx - 1u : 0u;
                    currentSourceHz = kVideoSourceRatesHz[nextIdx];
                    holdUntilMs = nextIdx > wantIdx ? nowMs + kDownHoldMs : 0;
                }
            }
        }
        return currentSourceHz;
    }
};

struct ClockRun {
    sm8550_video_cc_state cc{};
    uint32_t gccAhb = 0, gccXo = 0, ahb = 0, xo = 0, pllOp = 0, pllUser = 0;
    uint32_t divC = 0, div = 0, cfg = 0;
    bool gccTouched = false, vccTouched = false, restored = false;

    bool prepare(const sm8550_video_cc_io &io) {
        auto read = [&](unsigned offset) { return io.read(io.context, Sm8550VideoGcc, offset); };
        gccAhb = read(kGccVideoAhbCbcr);
        gccXo = read(kGccVideoXoCbcr);
        const unsigned axi = read(kGccVideoAxi0Cbcr);
        if (gccAhb == UINT32_MAX || gccXo == UINT32_MAX ||
            (read(kGccVideoBcr) & 1u) || (axi & (kCbcrEnable | kCbcrAres)) ||
            !(axi & kCbcrClkOff)) return false;
        gccTouched = true;
        return sc8280_video_gcc_on(&io, &cc) && cbcrRunning(read(kGccVideoAhbCbcr)) &&
               cbcrRunning(read(kGccVideoXoCbcr));
    }

    bool inspect(const sm8550_video_cc_io &io) {
        auto read = [&](unsigned offset) { return io.read(io.context, Sm8550VideoCc, offset); };
        ahb = read(kVccAhbCbcr);
        xo = read(kVccXoCbcr);
        divC = read(kVccMvs0cDiv);
        div = read(kVccMvs0Div);
        cfg = read(kVccMvs0CfgRcgr);
        pllOp = read(kVccPll0Base+kVccPllOpmodeOff);
        pllUser = read(kVccPll0Base+0x0c);
        return ahb != UINT32_MAX && xo != UINT32_MAX && divC != UINT32_MAX &&
               div != UINT32_MAX && cfg != UINT32_MAX && pllOp != UINT32_MAX && pllUser != UINT32_MAX;
    }

    bool start(const sm8550_video_cc_io &io, uint32_t sourceHz = kVideoDefaultSourceHz) {
        if (!sm8550_video_cc_mvs0_rate_supported(sourceHz)) return false;
        vccTouched = true;
        return sm8550_video_cc_configure(&io, &cc, sourceHz) &&
               sm8550_video_cc_controller_on(&io, &cc) &&
               sm8550_video_cc_hardware_on(&io, &cc);
    }

    bool setRate(const sm8550_video_cc_io &io, uint32_t sourceHz) {
        if (!cc.configured || !cc.controller_on || !cc.mvs0_div ||
            !sm8550_video_cc_mvs0_rate_supported(sourceHz) ||
            sourceHz / cc.mvs0_div > kVideoMaxCoreHz) {
            cc.failed_step = Sm8550VideoStepRate;
            cc.failed_value = sourceHz;
            return false;
        }
        return sm8550_video_cc_set_rate(&io, &cc, sourceHz);
    }

    bool finish(const sm8550_video_cc_io &io) {
        if (restored) return true;
        auto putBack = [&](sm8550_video_cc_window win, unsigned off, uint32_t saved) {
            uint32_t now = io.read(io.context, win, off);
            if (now == UINT32_MAX) return false;
            if ((now^saved) & kCbcrEnable) {
                io.write(io.context, win, off, (now & ~kCbcrEnable) | (saved & kCbcrEnable));
                for (unsigned wait=0; wait<200; ++wait) {
                    now = io.read(io.context, win, off);
                    if (now == UINT32_MAX) return false;
                    if (!((now^saved) & (kCbcrEnable|kCbcrClkOff))) return true;
                    io.delay_us(io.context, 1);
                }
                return false;
            }
            return !((now ^ saved) & kCbcrClkOff);
        };
        if (vccTouched) {
            sm8550_video_cc_hardware_off(&io, &cc);
            sm8550_video_cc_controller_off(&io, &cc);
            auto read = [&](unsigned offset) { return io.read(io.context, Sm8550VideoCc, offset); };
            if ((read(kVccMvs0Gdscr) | read(kVccMvs0cGdscr)) & kGdscPwrOn ||
                ((read(kVccMvs0cCbcr) | read(kVccMvs0Cbcr)) & (kCbcrEnable | kCbcrAres)) ||
                (io.read(io.context, Sm8550VideoGcc, kGccVideoAxi0Cbcr) & (kCbcrEnable | kCbcrAres)) ||
                (read(kVccPll0Base) & 1u) || (read(kVccPll0Base+kVccPllOpmodeOff) & 1u) ||
                (read(kVccMvs0CmdRcgr) & 3u) ||
                (cc.configured && (read(kVccMvs0CfgRcgr) & (7u << 8))))
                return false;
            if (!putBack(Sm8550VideoCc, kVccXoCbcr, xo) || !putBack(Sm8550VideoCc, kVccAhbCbcr, ahb))
                return false;
        }
        if (gccTouched && (!putBack(Sm8550VideoGcc, kGccVideoXoCbcr, gccXo) ||
                           !putBack(Sm8550VideoGcc, kGccVideoAhbCbcr, gccAhb))) return false;
        restored = true;
        return true;
    }
};
// Linux iris_vpu_power_off: the hardware island is collapsed before
// the controller's LPI sequence. Do not gate MVS0C or its MMIO here.
struct VideoShutdown {
    ClockRun &run;
    const sm8550_video_cc_io &io;
    bool hardwareMode(bool enabled) const {
        if (!run.cc.hardware_on || !run.cc.controller_on || !run.cc.mvs0_div ||
            run.cc.mvs0_hz/run.cc.mvs0_div>444000000u) return false;
        if (!sm8550_video_cc_hardware_mode(&io,&run.cc,enabled)) return false;
        const auto gdsc=io.read(io.context,Sm8550VideoCc,kVccMvs0Gdscr);
        return gdsc!=UINT32_MAX && bool(gdsc&kGdscHwControl)==enabled &&
               !(gdsc&kGdscSwCollapse) && (enabled || gdscPowered(gdsc));
    }
    bool stopHardware() const {
        if (!run.cc.controller_on || !run.cc.hardware_on) return false;
        sm8550_video_cc_hardware_off(&io,&run.cc);
        const auto read=[&](unsigned off){return io.read(io.context,Sm8550VideoCc,off);};
        const auto ctl=read(kVccMvs0cGdscr);
        const auto hw=read(kVccMvs0Gdscr);
        return !run.cc.hardware_on && run.cc.controller_on && gdscPowered(ctl) &&
            !(ctl&kGdscSwCollapse) && cbcrRunning(read(kVccMvs0cCbcr)) &&
            (hw&(kGdscSwCollapse|kGdscPwrOn))==kGdscSwCollapse &&
            !(read(kVccMvs0Cbcr)&(kCbcrEnable|kCbcrAres));
    }
};
} // namespace gaokun::video
