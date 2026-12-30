"""Unit tests for the Gaokun3 M-Pencil (HX83121A slave + HPP3 integer solver + HID wiring)."""
from pathlib import Path
import subprocess, tempfile

root = Path(__file__).resolve().parents[1]
native = root / "board/gaokun3/native"

touch_src = (native / "GaokunTouch.cpp").read_text()
hid_src = (native / "GaokunBoardHid.cpp").read_text()
pen_src = (native / "GaokunPen.inc").read_text()
abi_src = (root / "tools/_lib/device_abi.py").read_text()

# Static wiring invariants
assert '#include "GaokunPen.inc"' in touch_src
assert "ego_pen::start();" in touch_src
assert "ego_pen::palmActive()" in touch_src
assert "gaokun_pen_report(pkt,n);" in hid_src
assert "gaokun_pen_disconnected();" in hid_src
assert 'verify_hid(hid, prior, "__ZTV9GaokunPen")' in abi_src
assert "gaokun_pen_stream" in pen_src
assert "gaokun_pen_frame" in pen_src and "gaokun_pen_diag" in pen_src and "gaokun_pen_ctrl" in pen_src
assert "kTlmmSpan = 0x60000" in pen_src
assert "gaokun_ec_is_lid_closed()" in pen_src
assert "kGaokunPriHidPoll" in pen_src
assert "kTlmmFallingRawLatch" in pen_src and "savedIrqCfg" in pen_src
assert "GaokunPenIrqLatch" in pen_src and "GaokunPenCsumBad" in pen_src and "GaokunPenBusFiller" in pen_src
assert "EGO_PEN_HAS_STYLUS_NOISE_GATE" in pen_src and "setStylusNoiseHigh" in pen_src
assert "isStylusNoiseGated" in pen_src and "GaokunPenNoiseDrops" in pen_src
assert "requestExitIdle" in touch_src and "requestFreqPoint" in touch_src and "requestClearStatus" in touch_src

# Host C++ verification of protocol, 16-bit zero-sum checksum, 0xEC dead-bus
# filler rejection, GPIO39 latch pacing, 4-slot pressure decode, and HPP3 solver
test_cpp = r"""
#include "GaokunPenProtocol.h"
#include "GaokunPenSolver.h"
#include <cassert>
#include <cstdio>
#include <cstring>

static void put16(uint8_t *p, int16_t v) {
    uint16_t u = static_cast<uint16_t>(v);
    p[0] = uint8_t(u & 0xffu);
    p[1] = uint8_t(u >> 8);
}

static void signSlaveFrame(uint8_t *frame) {
    frame[0] = 0x5a;
    frame[1] = 0xa5;
    frame[2] = 0;
    frame[3] = 0;
    uint32_t sum = 0;
    for (unsigned off = 4; off < ego_pen::FrameBytes; off += 2) {
        sum += ego_pen::le16(frame + off);
    }
    const uint16_t csum = static_cast<uint16_t>((0x10000u - (sum & 0xffffu)) & 0xffffu);
    frame[2] = uint8_t(csum & 0xffu);
    frame[3] = uint8_t(csum >> 8);
}

int main() {
    using namespace ego_pen;
    using namespace ego_pen::solver;

    // 1. Struct layout invariants (preserve userspace gk3pend_macos & InkPDF ABI)
    static_assert(sizeof(Snapshot) == 384);
    static_assert(sizeof(PenCtrl) == 32);
    static_assert(sizeof(PenDiag) == 144);
    static_assert(FrameBytes == 336);
    static_assert(kTlmmFallingRawLatch == 0x1aU);
    static_assert((kTlmmFallingRawLatch & 1U) == 0U); // INTR_ENABLE must stay 0

    // 2. Frame validation: 16-bit zero-sum checksum over bytes[2..335] + 0xEC filler
    uint8_t frame[FrameBytes] = {};
    assert(classifyFrame(frame, sizeof(frame)) == kFrameAllZero);
    assert(!frameValid(frame, sizeof(frame)));
    assert(classifyFrame(nullptr, sizeof(frame)) == kFrameBadHeader);
    assert(classifyFrame(frame, FrameBytes - 1) == kFrameBadHeader);

    // 5a a5 + all-zero payload -> AllZero
    frame[0] = 0x5a; frame[1] = 0xa5;
    assert(classifyFrame(frame, sizeof(frame)) == kFrameAllZero);
    assert(!frameValid(frame, sizeof(frame)));

    // 0xEC dead-bus filler (both full-frame 0xEC and 5a a5 + 0xEC body)
    memset(frame, kBusFillerByte, sizeof(frame));
    assert(classifyFrame(frame, sizeof(frame)) == kFrameBusFiller);
    assert(!frameValid(frame, sizeof(frame)));
    frame[0] = 0x5a; frame[1] = 0xa5;
    assert(classifyFrame(frame, sizeof(frame)) == kFrameBusFiller);
    assert(!frameValid(frame, sizeof(frame)));

    // Floating-high 0xFF bus -> BadHeader (not filler, not zero)
    memset(frame, 0xff, sizeof(frame));
    assert(classifyFrame(frame, sizeof(frame)) == kFrameBadHeader);
    assert(!frameValid(frame, sizeof(frame)));

    // Valid no-pen SPI frame (0x00FF anchors + valid two's-complement checksum)
    memset(frame, 0, sizeof(frame));
    frame[4] = 0xff; frame[6] = 0xff;
    frame[4 + 83 * 2] = 0xff; frame[6 + 83 * 2] = 0xff;
    signSlaveFrame(frame);
    assert(classifyFrame(frame, sizeof(frame)) == kFrameValid);
    assert(frameValid(frame, sizeof(frame)));

    // Valid pen frame + single-bit corruption rejected by 16-bit checksum
    memset(frame, 0, sizeof(frame));
    frame[4] = 20; frame[6] = 30;
    put16(frame + 8 + 40 * 2, 1200);
    signSlaveFrame(frame);
    assert(classifyFrame(frame, sizeof(frame)) == kFrameValid);
    assert(frameValid(frame, sizeof(frame)));
    frame[8 + 40 * 2] ^= 0x01; // 1-bit flip -> torn read
    assert(classifyFrame(frame, sizeof(frame)) == kFrameBadChecksum);
    assert(!frameValid(frame, sizeof(frame)));

    // Valid frame whose payload words sum to exact 0x10000 (checksum word == 0x0000)
    memset(frame, 0, sizeof(frame));
    put16(frame + 4, static_cast<int16_t>(0x8000u));
    put16(frame + 6, static_cast<int16_t>(0x8000u));
    signSlaveFrame(frame);
    assert(frame[2] == 0 && frame[3] == 0);
    assert(classifyFrame(frame, sizeof(frame)) == kFrameValid);
    assert(frameValid(frame, sizeof(frame)));

    // Non-zero checksum word with all-zero payload must be rejected
    memset(frame, 0, sizeof(frame));
    frame[0] = 0x5a; frame[1] = 0xa5; frame[2] = 0x12; frame[3] = 0x34;
    assert(classifyFrame(frame, sizeof(frame)) == kFrameBadChecksum);
    assert(!frameValid(frame, sizeof(frame)));

    // 2b. GPIO39 TLMM falling-edge raw-status latch wait state machine
    // (a) Active mode ignores post-read level-low and waits strictly for falling edge
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            /*fast=*/true, /*hot=*/true, /*pauseMs=*/5U, /*consecutiveBad=*/0U,
            [&]() { return elapsed >= 4U; },
            []() { return true; }, // stuck low immediately after read: MUST be ignored!
            []() { return false; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitIrqHit && elapsed == 4U);
    }
    // (b) Active mode hits kActiveGuardMs (12 ms) when edge stalls (never blocks emitLeave)
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            true, true, 5U, 0U,
            []() { return false; },
            []() { return true; },
            []() { return false; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitGuard && elapsed == kActiveGuardMs);
    }
    // (b2) Active mode uses shorter kGlitchGuardMs (10 ms) on lone glitch (consecutiveBad == 1)
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            true, true, 5U, 1U,
            []() { return false; },
            []() { return true; },
            []() { return false; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitGuard && elapsed == kGlitchGuardMs);
    }
    // (c) Active mode backs off pauseMs on consecutiveBad >= 2 before edge wait
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            true, true, 5U, 2U,
            [&]() { return elapsed >= 7U; },
            []() { return false; },
            []() { return false; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitIrqHit && elapsed == 7U);
    }
    // (d) Idle with active master (240 Hz edges): sleeps pauseMs (40 ms) first so
    //     active-master finger scrolling NEVER wakes gaokun-pen at 240 Hz!
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            /*fast=*/false, /*hot=*/false, /*pauseMs=*/40U, /*consecutiveBad=*/0U,
            []() { return true; }, // 240 Hz edge already latched during 40 ms sleep
            []() { return true; },
            []() { return false; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitIrqHit && elapsed == 40U);
    }
    // (e) Idle during HX83121A hardware IDLE (~1.5 s slave heartbeat): sleeps quietly
    //     until GPIO39 falling edge fires at 1500 ms (zero SPI20 polling in between!)
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            false, false, 40U, 0U,
            [&]() { return elapsed >= 1500U; },
            []() { return false; },
            []() { return false; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitIrqHit && elapsed >= 1500U && elapsed <= 1508U);
    }
    // (f) Idle wakes immediately (<=8 ms) on MCU pressure / hint / stop during IDLE sleep
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            false, false, 40U, 0U,
            []() { return false; },
            []() { return false; },
            [&]() { return elapsed >= 200U; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitWake && elapsed >= 200U && elapsed <= 208U);
    }
    // (g) Idle hits guard timeout at 40 + 3500 ms if completely silent
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            false, false, 40U, 0U,
            []() { return false; },
            []() { return false; },
            []() { return false; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitGuard && elapsed == 40U + kIdleGuardMs);
    }
    // (h) Hot mode sleeps 8 ms then wakes on post-pace level-low or edge within 20 ms
    {
        unsigned elapsed = 0;
        const auto res = waitForSlaveFrame(
            false, true, 8U, 0U,
            []() { return false; },
            [&]() { return elapsed >= 12U; },
            []() { return false; },
            [&](unsigned ms) { elapsed += ms; });
        assert(res == kWaitIrqHit && elapsed == 12U);
    }

    // 3. 4-slot USB IF#0 pressure decode (0x55 report, 11 bytes)
    uint8_t rep[11] = {0x55, 0x00, 0x00, 0x64, 0x00, 0x64, 0x00, 0xc8, 0x00, 0xc8, 0x00};
    uint16_t slots[4] = {};
    assert(decodePressure4(0x55, rep, sizeof(rep), slots));
    assert(slots[0] == 100 && slots[1] == 100 && slots[2] == 200 && slots[3] == 200);
    assert(!decodePressure4(0x55, rep, 10, slots));
    assert(!decodePressure4(0x54, rep, sizeof(rep), slots));
    unsigned latest = 0;
    assert(decodePressure(0x55, rep, sizeof(rep), latest) && latest == 200);
    uint8_t repHi[11] = {0x55, 0, 0, 0xff, 0x1f, 0xff, 0x1f, 0xff, 0x2f, 0xff, 0x2f};
    assert(decodePressure4(0x55, repHi, sizeof(repHi), slots));
    assert(slots[0] == 0x1fff && slots[3] == 0x2fff);
    for (int i = 0; i < 4; ++i) assert(mapPressure(slots[i]) == 4095);

    // 4. Pure-integer HPP3 local region solver (9x9 TX1 grid centered at (4,4))
    int grid[81] = {};
    grid[4 * 9 + 4] = 1500;
    grid[4 * 9 + 3] = 600;
    grid[4 * 9 + 5] = 750;
    grid[3 * 9 + 4] = 500;
    grid[5 * 9 + 4] = 800;
    int col = 0, row = 0;
    solveLocalRegion(grid, 20, 30, col, row, 1);
    assert(col > 3 * kUnit && col < 6 * kUnit);
    assert(row > 3 * kUnit && row < 6 * kUnit);

    // 5. Pressure LUT monotonicity & bounds
    int prevP = 0;
    for (int p = 0; p <= 4095; p += 17) {
        int mp = mapPressure(p);
        assert(mp >= prevP && mp <= 4095);
        prevP = mp;
    }
    assert(mapPressure(0) == 0 && mapPressure(4095) == 4095);

    // 6. Tilt solver & integer asin LUT bounds (-90..90 deg)
    assert(tiltDeg(0, kTiltLenCols) == 0);
    assert(tiltDeg(kTiltLenCols, kTiltLenCols) == 90);
    assert(tiltDeg(-kTiltLenCols, kTiltLenCols) == -90);
    TiltState ts{};
    for (int i = 0; i < 6; ++i) {
        ts.update(30 * kUnit, 20 * kUnit, 30 * kUnit - 400, 20 * kUnit + 300, 1500, 1200, 800);
        assert(ts.outC >= -90 && ts.outC <= 90 && ts.outR >= -90 && ts.outR <= 90);
    }

    // 7. Stale & smooth filters
    StaleFilter sf{};
    assert(!sf.check(grid, 20, 30));
    assert(sf.check(grid, 20, 30)); // identical second frame flagged stale
    SmoothFilter sm{};
    int sx = 10000, sy = 8000;
    sm.apply(sx, sy, true);
    assert(sx == 10000 && sy == 8000);
    int nx = 10100, ny = 8100;
    sm.apply(nx, ny, false);
    assert(nx > 10000 && nx <= 10100 && ny > 8000 && ny <= 8100);

    puts("PASS GaokunPen protocol, checksum, 0xEC filler, GPIO39 latch wait, 4-slot pressure & HPP3 solver (ASan/UBSan)");
    return 0;
}
"""

with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "test_pen.cpp"
    exe = src.with_suffix(".exe")
    src.write_text(test_cpp)
    subprocess.run(
        [
            "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-I", str(native), str(src), "-o", str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)
