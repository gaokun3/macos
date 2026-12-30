// SPDX-License-Identifier: GPL-2.0-only
// Adapted from UniXNU-sheng/package/tests/video_platform.c for the SC8280XP
// Lucid 5LPE, shared RCG and GDSCR (without POLL_CFG_GDSCR) model.
#include "GaokunVideoPower.h"
#include <assert.h>
#include <stdio.h>
using namespace gaokun::video;

namespace {
using Window = sm8550_video_cc_window;
constexpr uint32_t kPllLatchAckBit   = 1u << 13;
constexpr uint32_t kPllLatchInputBit = 1u << 14;
constexpr uint32_t kPllFsmBit        = 1u << 21;

struct Model {
    uint32_t gcc[kGccVideoPageSize/4]{}, cc[kVideoccSize/4]{};
    unsigned stuck = UINT32_MAX, delays = 0, pulses = 0, writes = 0, ccWrites = 0;
    bool jamOff = false;
    bool jamLatchAck = false;
    bool jamRelock = false;
    bool latchSeen = false;
    bool faultPreMode = false;
    bool faultPollMode = false;
    bool jamLatchClear = false;
    bool jamAlphaRestore = false;

    Model() {
        gcc[kGccVideoAxi0Cbcr/4] = 0x80000220;
        gcc[kGccVideoAhbCbcr/4] = 0x80000008;
        gcc[kGccVideoXoCbcr/4] = kCbcrClkOff;
        cc[kVccMvs0cGdscr/4] = cc[kVccMvs0Gdscr/4] = kGdscSwCollapse;
        cc[kVccMvs0cDiv/4] = 1;
        cc[kVccMvs0Div/4] = 2;
    }
    uint32_t &reg(Window w, uint32_t off) {
        assert(!(off & 3));
        if (w == Sm8550VideoGcc) { assert(off < sizeof gcc); return gcc[off/4]; }
        assert(w == Sm8550VideoCc && off < sizeof cc);
        assert(cbcrRunning(gcc[kGccVideoAhbCbcr/4]) && cbcrRunning(gcc[kGccVideoXoCbcr/4]));
        return cc[off/4];
    }
    static uint32_t rd(void *p, Window w, uint32_t off) {
        auto &m = *static_cast<Model *>(p);
        uint32_t &r = m.reg(w, off);
        auto high = [&](bool set) { r = (r & 0x7fffffff) | (uint32_t(set) << 31); };
        if (w == Sm8550VideoCc) {
            if (off == kVccPll0Base) {
                if (m.faultPreMode) return UINT32_MAX;
                if (m.faultPollMode && (r & kPllLatchInputBit)) return UINT32_MAX;
                const bool locked = m.stuck != off && !(m.jamRelock && m.latchSeen) &&
                                    (m.cc[(off+kVccPllOpmodeOff)/4] & 1);
                high(locked);
                if ((r & kPllLatchInputBit) && !m.jamLatchAck) r |= kPllLatchAckBit;
                else r &= ~kPllLatchAckBit;
            }
            if (off == kVccMvs0CmdRcgr) {
                if (m.stuck != off) r &= ~1u;
                high(!(r & 2));
            }
            if (off == kVccMvs0cGdscr || off == kVccMvs0Gdscr)
                high(m.stuck != off && !(r & kGdscSwCollapse));
        }
        if ((w == Sm8550VideoGcc && off != 0) || off == kVccMvs0cCbcr ||
            off == kVccMvs0Cbcr || off == kVccAhbCbcr || off == kVccXoCbcr)
            high(m.stuck == off || !(r & kCbcrEnable));
        return r;
    }
    static void wr(void *p, Window w, uint32_t off, uint32_t val) {
        auto &m = *static_cast<Model *>(p);
        auto &r = m.reg(w, off);
        ++m.writes;
        if (w == Sm8550VideoCc) ++m.ccWrites;
        if (w == Sm8550VideoCc && off == kVccPll0Base && (val & kPllLatchInputBit))
            m.latchSeen = true;
        if (m.jamLatchClear && w == Sm8550VideoCc && off == kVccPll0Base &&
            (r & kPllLatchInputBit) && !(val & kPllLatchInputBit))
            val |= kPllLatchInputBit;
        if (m.jamAlphaRestore && w == Sm8550VideoCc && off == kVccPll0Base + kVccPllAlphaOff &&
            m.latchSeen && val == 0x8000u)
            return;
        if (m.jamOff && off == kVccMvs0Cbcr && (r & 1)) return;
        r = val;
    }
    static void delay(void *p, unsigned us) {
        auto &m = *static_cast<Model *>(p);
        m.delays += us;
        if (us == 400) ++m.pulses;
    }
    sm8550_video_cc_io io{this, rd, wr, delay};
    void checkOff() {
        assert(gcc[kGccVideoAxi0Cbcr/4] == 0x80000220);
        assert(gcc[kGccVideoAhbCbcr/4] == 0x80000008);
        assert(gcc[kGccVideoXoCbcr/4] == kCbcrClkOff);
        assert(!(cc[kVccPll0Base/4] & 1));
        assert((cc[kVccMvs0cGdscr/4] & 1) && (cc[kVccMvs0Gdscr/4] & 1));
    }
};

void testOppRatesAndLiveScaling() {
    // 1. Supported vs rejected SC8280XP OPPs (533/560 MHz strictly forbidden).
    for (uint32_t hz : kVideoSourceRatesHz) assert(sm8550_video_cc_mvs0_rate_supported(hz));
    assert(!sm8550_video_cc_mvs0_rate_supported(0u));
    assert(!sm8550_video_cc_mvs0_rate_supported(500000000u));
    assert(!sm8550_video_cc_mvs0_rate_supported(1599000000u)); // 533 MHz excluded
    assert(!sm8550_video_cc_mvs0_rate_supported(1680000000u)); // 560 MHz excluded

    // 2. Startup at every verified OPP + VideoShutdown::hardwareMode(true/false).
    const struct { uint32_t src, core, l, alpha; } kOpps[4] = {
        { 720000000u, 240000000u, 0x25u, 0x8000u},
        {1014000000u, 338000000u, 0x34u, 0xd000u},
        {1098000000u, 366000000u, 0x39u, 0x3000u},
        {1332000000u, 444000000u, 0x45u, 0x6000u},
    };
    for (const auto &opp : kOpps) {
        Model m;
        ClockRun run;
        assert(run.prepare(m.io) && run.inspect(m.io));
        assert(run.start(m.io, opp.src));
        assert(run.cc.mvs0_hz == opp.src && run.cc.mvs0_hz / run.cc.mvs0_div == opp.core);
        assert((m.cc[(kVccPll0Base + kVccPllLValOff)/4] & 0xffffu) == opp.l);
        assert(m.cc[(kVccPll0Base + kVccPllAlphaOff)/4] == opp.alpha);
        const VideoShutdown sh{run, m.io};
        assert(sh.hardwareMode(true));
        assert(sh.hardwareMode(false));
        assert(sh.stopHardware());
        assert(run.finish(m.io) && run.restored);
        m.checkOff();
    }

    // 3. Unsupported startup rate fails without touching VideoCC registers.
    {
        Model m;
        ClockRun run;
        assert(run.prepare(m.io) && run.inspect(m.io));
        const unsigned before = m.ccWrites;
        assert(!run.start(m.io, 1599000000u) && !run.vccTouched && m.ccWrites == before);
        assert(run.finish(m.io) && run.restored);
        m.checkOff();
    }

    // 4. Live PLL0 scaling across all 4 OPPs while MVS0 is in HW_CONTROL mode.
    {
        Model m;
        ClockRun run;
        assert(run.prepare(m.io) && run.inspect(m.io) && run.start(m.io));
        const VideoShutdown sh{run, m.io};
        assert(sh.hardwareMode(true));
        const unsigned seq[] = {1u, 2u, 3u, 1u, 0u};
        for (unsigned idx : seq) {
            const auto &opp = kOpps[idx];
            const unsigned d0 = m.delays;
            assert(run.setRate(m.io, opp.src));
            assert(run.cc.mvs0_hz == opp.src);
            assert(run.cc.mvs0_hz / run.cc.mvs0_div == opp.core);
            assert((m.cc[(kVccPll0Base + kVccPllLValOff)/4] & 0xffffu) == opp.l);
            assert(m.cc[(kVccPll0Base + kVccPllAlphaOff)/4] == opp.alpha);
            assert(!(m.cc[kVccPll0Base/4] & kPllLatchInputBit));
            assert(m.delays - d0 >= 101u); // >= 1 us latch + 100 us stabilization
        }
        // Same-rate no-op touches zero registers.
        const unsigned w0 = m.ccWrites;
        assert(run.setRate(m.io, 720000000u) && m.ccWrites == w0);
        // Unsupported live rate rejected without touching registers (recoverable Sm8550VideoStepRate).
        assert(!run.setRate(m.io, 1599000000u) && m.ccWrites == w0 &&
               run.cc.failed_step == Sm8550VideoStepRate);
        assert(!run.setRate(m.io, 1680000000u) && m.ccWrites == w0 &&
               run.cc.failed_step == Sm8550VideoStepRate);
        // Scale to 444 MHz and verify clean teardown from max OPP.
        assert(run.setRate(m.io, 1332000000u));
        assert(sh.hardwareMode(false) && sh.stopHardware());
        assert(run.finish(m.io) && run.restored);
        m.checkOff();
    }

    // 5. setRate failure handling: pre-write faults, ACK_LATCH clean vs dirty rollback,
    // post-latch UINT32_MAX bus fault (zero blind writes), post-ACK latch stuck, PLL relock timeout.
    {
        Model m;
        ClockRun run;
        assert(run.prepare(m.io) && run.inspect(m.io) && run.start(m.io));

        // 5a. Pre-write FSM mode rejection (0 writes -> Sm8550VideoStepRate).
        m.cc[(kVccPll0Base + 0x0cu)/4] |= kPllFsmBit;
        unsigned w0 = m.ccWrites;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == Sm8550VideoStepRate && m.ccWrites == w0);
        assert(run.cc.mvs0_hz == 720000000u);
        m.cc[(kVccPll0Base + 0x0cu)/4] &= ~kPllFsmBit;

        // 5b. Pre-write UINT32_MAX read rejection (0 writes -> Sm8550VideoStepRate).
        m.faultPreMode = true;
        w0 = m.ccWrites;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == Sm8550VideoStepRate &&
               run.cc.failed_value == UINT32_MAX && m.ccWrites == w0);
        m.faultPreMode = false;

        // 5c. ACK timeout with readback-verified clean rollback -> Sm8550VideoStepRate.
        m.jamLatchAck = true;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == Sm8550VideoStepRate);
        assert(run.cc.mvs0_hz == 720000000u);
        assert(!(m.cc[kVccPll0Base/4] & kPllLatchInputBit));
        assert((m.cc[(kVccPll0Base + kVccPllLValOff)/4] & 0xffffu) == 0x25u);
        assert(m.cc[(kVccPll0Base + kVccPllAlphaOff)/4] == 0x8000u);

        // 5d. ACK timeout where ALPHA restore does not stick on readback -> VideoStepRateFault.
        m.latchSeen = false;
        m.jamAlphaRestore = true;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == VideoStepRateFault);
        assert(run.cc.mvs0_hz == 720000000u);
        m.jamAlphaRestore = false;
        m.cc[(kVccPll0Base + kVccPllAlphaOff)/4] = 0x8000u;

        // 5e. ACK timeout where LATCH_INPUT stays stuck high on readback -> VideoStepRateFault.
        m.latchSeen = false;
        m.jamLatchClear = true;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == VideoStepRateFault);
        m.jamLatchClear = false;
        m.cc[kVccPll0Base/4] &= ~kPllLatchInputBit;

        // 5f. ACK timeout where PLL loses lock during rollback -> VideoStepRateFault.
        m.latchSeen = false;
        m.jamRelock = true;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == VideoStepRateFault);
        m.jamRelock = false;
        m.jamLatchAck = false;

        // 5g. Post-latch UINT32_MAX read fault during ACK poll: ZERO writes after LATCH_INPUT, VideoStepRateFault!
        m.latchSeen = false;
        m.faultPollMode = true;
        w0 = m.ccWrites;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == VideoStepRateFault &&
               run.cc.failed_value == UINT32_MAX);
        assert(m.ccWrites == w0 + 3u); // strictly L_VAL, ALPHA, LATCH_INPUT; zero blind writes after UINT32_MAX!
        assert(run.cc.mvs0_hz == 720000000u);
        m.faultPollMode = false;
        m.cc[kVccPll0Base/4] &= ~kPllLatchInputBit;
        m.cc[(kVccPll0Base + kVccPllLValOff)/4] = 0x25u;
        m.cc[(kVccPll0Base + kVccPllAlphaOff)/4] = 0x8000u;

        // 5h. Post-ACK LATCH_INPUT stuck high on readback -> VideoStepRateFault.
        m.latchSeen = false;
        m.jamLatchClear = true;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == VideoStepRateFault);
        m.jamLatchClear = false;
        m.cc[kVccPll0Base/4] &= ~kPllLatchInputBit;

        // 5i. Post-ACK PLL lock timeout -> Sm8550VideoStepPll0Lock.
        m.latchSeen = false;
        m.jamRelock = true;
        assert(!run.setRate(m.io, 1332000000u) && run.cc.failed_step == Sm8550VideoStepPll0Lock);
        assert(run.cc.mvs0_hz == 720000000u);
        m.jamRelock = false;
        assert(run.finish(m.io) && run.restored);
        m.checkOff();
    }
}

void testVideoClockPolicyAndGovernor() {
    // 720p60, 1080p60, 1080p60 Main10, 1440p60 -> all stay at 240 MHz (720 MHz PLL0).
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({1280, 720, 60, 0, 0, false})) == 720000000u);
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({1920, 1088, 60, 2000000, 100000, false})) == 720000000u);
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({1920, 1088, 60, 3000000, 120000, true})) == 720000000u);
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({2560, 1440, 60, 4000000, 150000, false})) == 720000000u);

    // 4K30 8-bit & standard Main10 fit in 240 MHz; high-bitrate 4K30 Main10 (160 Mbps) steps to 338 MHz.
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({3840, 2160, 30, 5000000, 200000, false})) == 720000000u);
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({3840, 2160, 30, 5000000, 200000, true})) == 720000000u);
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({3840, 2160, 30, 20000000, 400000, true})) == 1014000000u);

    // 4K50 -> 366 MHz (1098 MHz PLL0); 4K60 / 4K60 Main10 / unmeasured 4K -> 444 MHz (1332 MHz PLL0).
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({3840, 2160, 50, 8000000, 300000, false})) == 1098000000u);
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({3840, 2160, 60, 10000000, 400000, false})) == 1332000000u);
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({3840, 2160, 60, 10000000, 400000, true})) == 1332000000u);
    assert(selectSourceHzForCoreHz(calculateSessionCoreHz({3840, 2160, 0, 0, 0, false})) == 1332000000u);

    // Extreme values clamp safely without overflow.
    assert(calculateSessionCoreHz({0, 1080, 60, 0, 0, false}) == 0u);
    assert(calculateSessionCoreHz({UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, true}) == kVideoMaxCoreHz);

    // Asymmetric VideoClockGovernor: instant ramp-up, 500 ms hold, 1-gear step-down, direct idle drop.
    VideoClockGovernor gov{};
    gov.reset(720000000u);
    assert(gov.step(1000u, 100000000u) == 720000000u);  // 1080p stays at 240 MHz
    assert(gov.step(1020u, 410000000u) == 1332000000u); // 4K60 jumps immediately to 444 MHz
    assert(gov.step(1200u, 200000000u) == 1332000000u); // holds during < 500 ms window
    assert(gov.step(1519u, 200000000u) == 1332000000u); // still < 500 ms
    assert(gov.step(1520u, 200000000u) == 1098000000u); // steps down 1 gear: 444 -> 366
    assert(gov.step(2019u, 200000000u) == 1098000000u);
    assert(gov.step(2020u, 200000000u) == 1014000000u); // 366 -> 338
    assert(gov.step(2520u, 200000000u) == 720000000u);  // 338 -> 240
    // Idle drop (0 Hz demand) drops straight to 240 MHz after hold expires.
    assert(gov.step(3000u, 444000000u) == 1332000000u);
    assert(gov.step(3499u, 0u) == 1332000000u);
    assert(gov.step(3500u, 0u) == 720000000u);

    // Disabled rollback (gk-vcc-dvfs=0) always locks 720 MHz (240 MHz core).
    gov.enabled = false;
    assert(gov.step(4000u, 444000000u) == 720000000u);
}
}

int main() {
    Model m;
    for (unsigned pass = 0; pass < 3; ++pass) {
        ClockRun run;
        assert(run.prepare(m.io) && run.inspect(m.io));
        if (pass) {
            assert(run.start(m.io) && run.cc.hardware_on && run.cc.controller_on);
            assert(run.cc.mvs0_hz / run.cc.mvs0_div == 240000000);
            if (pass==2) {
                const VideoShutdown shutdown{run,m.io};
                assert(shutdown.hardwareMode(true));
                assert(m.cc[kVccMvs0Gdscr/4]&kGdscHwControl);
                assert(shutdown.hardwareMode(false));
                assert(!(m.cc[kVccMvs0Gdscr/4]&kGdscHwControl));
                assert(shutdown.stopHardware());
                assert(!run.cc.hardware_on && run.cc.controller_on && !run.restored);
                assert(!shutdown.stopHardware() && !shutdown.hardwareMode(true));
            }
            assert(m.pulses == 4*pass && (m.cc[kVccPll0Base/4] & (1u << 23)));
        }
        assert(run.finish(m.io) && run.restored);
        if (!pass) assert(!m.ccWrites);
        m.checkOff();
    }
    const unsigned faults[] = {kGccVideoXoCbcr, kGccVideoAhbCbcr, kVccAhbCbcr, kVccXoCbcr,
        kVccMvs0cGdscr, kGccVideoAxi0Cbcr, kVccPll0Base, kVccMvs0CmdRcgr, kVccMvs0cCbcr,
        kVccMvs0Gdscr, kVccMvs0Cbcr};
    for (unsigned off : faults) {
        ClockRun run;
        Model f;
        f.stuck = off;
        assert(!(run.prepare(f.io) && run.inspect(f.io) && run.start(f.io)));
        assert(run.cc.failed_step && f.delays < 10000);
        assert(run.finish(f.io) == (off != kVccMvs0CmdRcgr));
        if (run.restored) f.checkOff();
    }
    {
        ClockRun run;
        Model f;
        f.gcc[kGccVideoBcr/4] = 1;
        assert(!run.prepare(f.io) && !f.writes);
        f.gcc[kGccVideoBcr/4] = 0;
        f.cc[kVccMvs0Div/4] = UINT32_MAX;
        assert(run.prepare(f.io) && !run.inspect(f.io));
        f.cc[kVccMvs0Div/4] = 0;
        assert(run.inspect(f.io) && !run.start(f.io) && run.cc.failed_step == VideoStepDivider);
        f.cc[kVccPll0Base/4] = 1;
        assert(!run.start(f.io) && run.cc.failed_step == VideoStepOwned && !f.ccWrites);
    }
    {
        ClockRun run;
        Model f;
        assert(run.prepare(f.io) && run.inspect(f.io) && run.start(f.io));
        f.jamOff = true;
        assert(!run.finish(f.io) && !run.restored);
    }
    testOppRatesAndLiveScaling();
    testVideoClockPolicyAndGovernor();
    puts("PASS SC8280XP video clock sequencing, 4-OPP DVFS, governor, timeouts, ownership and shutdown");
}
