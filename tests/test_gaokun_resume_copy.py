"""Compile the one-shot restore path directly from the ArmCpu board patch."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class ResumeCopyTest(unittest.TestCase):
    def test_snapshot(self):
        root = Path(__file__).resolve().parents[1]
        patch = (root / "board/gaokun3/patches/armcpu/nap.patch").read_text()
        added = "\n".join(line[1:] for line in patch.splitlines() if line.startswith(("+", " ")))
        start = added.index("struct alignas(128) GaokunResumeCopy")
        stop = added.index("static volatile GaokunResumeCopy", start)
        restore = added.index("static void sleepRestoreSpis")
        finish = added.index("\n}", added.index("void gaokunReinitPending", restore)) + 2
        source = """
#include <cassert>
#include <initializer_list>
#include <cstdint>
#define ARMCPU_SLEEP_SPI_WORDS 32u
#define ARMCPU_SLEEP_SPURIOUS 1023u
""" + added[start:stop] + """
static volatile GaokunResumeCopy gResumeCopy;
static unsigned gDist = 1, width = 31, writes, waited;
static uint32_t hardware[32];
static unsigned gCounterHz = 19200000, gSleepWakeAfterS = 120, finished;
static bool gGaokunNap = true, busy, corrupt;
static uint32_t pending = 2;
static uint64_t now = 300;
static uint64_t counter() { return now; }
static uint64_t armcpu_sleep_deadline(uint64_t t, unsigned seconds, uint64_t hz) {
    return t + seconds * hz;
}
static constexpr uint64_t deadline = 100 + 120ull * 19200000;
static unsigned gaokun_resume_check;
static constexpr unsigned ArmcpuWakeNone = 0, ArmcpuWakeSource = 1, ArmcpuWakeTimer = 2, kVirtualTimerPpi = 27;
static struct armcpu_sleep_stats {
    unsigned phase = 4, last_intid, last_reason, entries, unarmed;
    uint64_t asleep_ticks;
} armcpu_sleep_stats{};
static void gaokun_nap_finish() {
    assert(armcpu_sleep_stats.phase == 5 && armcpu_sleep_stats.entries == 1);
    ++finished;
}
static uint32_t read32(unsigned base, unsigned offset) {
    assert(base == gDist);
    if (offset == 4) return width - 1;
    if (offset == 0x240) return pending;
    if (offset == 0) assert(waited);
    if (offset == 0) return busy ? (1u << 31) : 0;
    assert(offset >= 0x104 && offset < 0x17c && offset % 4 == 0);
    return hardware[(offset - 0x100) / 4] ^ (waited && corrupt && offset == 0x104);
}
static bool waitClear(unsigned base, unsigned offset, uint32_t mask) {
    assert(base == gDist && offset == 0 && mask == (1u << 31));
    assert(!waited && writes == 30);
    ++waited;
    return true;
}
static void write32(unsigned base, unsigned offset, uint32_t value) {
    assert(base == gDist && offset % 4 == 0);
    unsigned word = (offset % 128) / 4;
    assert(word > 0 && word < 31);
    if (!waited) {
        assert(offset >= 0x180 && offset < 0x200 && value == UINT32_MAX);
        hardware[word] &= ~value;
    } else {
        assert(offset >= 0x100 && offset < 0x180 && value != 0);
        hardware[word] |= value;
    }
    ++writes;
}
""" + added[restore:finish] + """
int main() {
    for (unsigned i = 0; i < 32; ++i) {
        gaokun_resume_check = gaokunSpiReady ^ (1u << i);
        gaokunReinitPending();
        assert(!finished && !writes && gaokun_resume_check == (gaokunSpiReady ^ (1u << i)));
    }
    gaokun_resume_check = 0;
    volatile GaokunResumeCopy copy{};
    uint32_t values[32]{};
    for (unsigned i = 0; i < 32; ++i) values[i] = i * 1234567;
    for (unsigned n = 2; n <= 32; ++n) {
        copy.save(100, 200, n, values);
        assert(copy.matches(100, 200, n, values));
        assert(!copy.matches(99, 200, n, values));
        assert(!copy.matches(100, 201, n, values));
        assert(!copy.matches(100, 200, n - 1, values));
        for (unsigned i = 0; i < 32; ++i) {
            values[i] ^= 1u;
            assert(copy.matches(100, 200, n, values) == (i == 0 || i >= n));
            values[i] ^= 1u;
        }
        copy.words = UINT32_MAX;
        assert(!copy.matches(100, 200, n, values));
    }
    const unsigned invalid[] = {0u, 1u, 33u, UINT32_MAX};
    for (unsigned n : invalid) {
        copy.save(0, 0, n, nullptr);
        assert(!copy.matches(0, 0, n, nullptr));
        assert(copy.words == 0);
    }
    values[16] |= 2;
    values[7] = 0;
    for (width = 1; width <= 32; ++width) {
        if (width == 31) continue;
        gResumeCopy.save(100, deadline, 31, values);
        assert(!gaokunResumePending(513) && !writes && !waited);
        gResumeCopy.save(100, deadline, width, values);
        assert(!gaokunResumePending(513) && !writes && !waited);
    }
    width = 31;
    for (unsigned i = 1; i < width; ++i) {
        for (unsigned bit = 0; bit < 32; ++bit) {
            gResumeCopy.save(100, deadline, width, values);
            gResumeCopy.inverse[i] ^= 1u << bit;
            assert(!gaokunResumePending(513) && !writes && !waited);
            gResumeCopy.save(100, deadline, width, values);
            gResumeCopy.enabled[i] ^= 1u << bit;
            assert(!gaokunResumePending(513) && !writes && !waited);
            gResumeCopy.save(100, deadline, width, values);
            gResumeCopy.staged[i] ^= 1u << bit;
            assert(!gaokunResumePending(513) && !writes && !waited);
        }
    }
    for (uint64_t bit = 1; bit; bit <<= 1) {
        gResumeCopy.save(100, deadline, width, values);
        gResumeCopy.startCheck ^= bit;
        assert(!gaokunResumePending(513) && !gaokun_resume_check);
        gResumeCopy.save(100, deadline, width, values);
        gResumeCopy.deadlineCheck ^= bit;
        assert(!gaokunResumePending(513) && !gaokun_resume_check);
    }
    // Timer fallback can validate the pre-staged copy once. A fresh
    // save must replace every staged word even on the following cycle.
    gResumeCopy.save(100, deadline, width, values);
    assert(gResumeCopy.take(width) && !gResumeCopy.take(width));
    values[29] ^= 0xf0fu;
    gResumeCopy.save(100, deadline, width, values);
    assert(gResumeCopy.ready(width) && gResumeCopy.staged[29] == values[29]);
    assert(!gResumeCopy.take(32) && !gResumeCopy.take(width));
    assert(!writes && !waited && !finished && !gaokun_resume_check);
    values[16] &= ~2u;
    gResumeCopy.save(100, deadline, width, values);
    assert(!gaokunResumePending(513) && !writes && !waited);
    values[16] |= 2;
    gResumeCopy.save(100, deadline, width, values);
    for (uint32_t bit = 1; bit; bit <<= 1) {
        if (bit == 2) continue;
        pending = bit;
        assert(!gaokunResumePending(513));
    }
    pending = 0;
    assert(!gaokunResumePending(513));
    pending = 2;
    now = 99;
    assert(!gaokunResumePending(513));
    now = deadline;
    assert(!gaokunResumePending(513));
    now = 300;
    gResumeCopy.deadline++;
    assert(!gaokunResumePending(513));
    gResumeCopy.deadline--;
    gSleepWakeAfterS = 20;
    assert(!gaokunResumePending(513));
    gSleepWakeAfterS = 120;
    armcpu_sleep_stats.phase = 3;
    assert(!gaokunResumePending(513));
    assert(!writes && !waited && !finished && !gaokun_resume_check);
    auto stage = [&]() {
        now = 300;
        armcpu_sleep_stats = {};
        finished = writes = waited = gaokun_resume_check = 0;
        for (auto &entry : hardware) entry = 0;
        hardware[16] = 2;
        gResumeCopy.save(100, deadline, width, values);
        pending = 2;
        assert(gaokunResumePending(513));
        assert(!writes && !waited && !finished && !gResumeCopy.words);
        assert(gaokun_resume_check == gaokunSpiReady && armcpu_sleep_stats.phase == 4);
        assert(armcpu_sleep_stats.last_intid == 513 && armcpu_sleep_stats.last_reason == 1);
        assert(armcpu_sleep_stats.asleep_ticks == 200);
        assert(!gaokunResumePending(513));
    };
    auto complete = [&](unsigned report) {
        gaokunReinitPending();
        assert(finished == 1 && waited == 1 && armcpu_sleep_stats.phase == 5);
        assert(gaokun_resume_check == ((31u << 16) | report));
        assert(hardware[0] == 0 && hardware[31] == 0);
        for (unsigned i = 1; i < width; ++i) assert(hardware[i] == values[i]);
        const unsigned before = writes;
        gaokunReinitPending();
        assert(writes == before && finished == 1);
    };
    // A masked timer alone cannot select the late path. The counter must
    // be in the first second of expiry with the PMIC line clear.
    auto timerStage = [&](unsigned seconds) {
        gSleepWakeAfterS = seconds;
        now = armcpu_sleep_deadline(100, seconds, gCounterHz);
        armcpu_sleep_stats = {};
        finished = writes = waited = gaokun_resume_check = pending = 0;
        for (auto &entry : hardware) entry = 0;
        hardware[16] = 2;
        gResumeCopy.save(100, now, width, values);
    };
    for (unsigned seconds : {20u,120u}) {
        timerStage(seconds);
        now--;
        assert(!gaokunResumePending(27));
        now++;
        assert(!gaokunResumePending(513) && !gaokunResumePending(26));
        pending = 2;
        assert(!gaokunResumePending(27));
        pending = 0;
        now += gCounterHz;
        assert(!gaokunResumePending(27));
        assert(!gaokun_resume_check && !writes && !finished && !armcpu_sleep_stats.entries);
        for (unsigned offset : {0u, gCounterHz-1}) {
            timerStage(seconds);
            now += offset;
            assert(gaokunResumePending(27));
            assert(!gaokunResumePending(27) && !gaokunResumePending(513));
            assert(!writes && !finished && armcpu_sleep_stats.entries==1);
            assert(armcpu_sleep_stats.last_intid==27 && armcpu_sleep_stats.last_reason==2);
            assert(armcpu_sleep_stats.asleep_ticks==now-100);
            complete(0xf7f);
        }
        timerStage(seconds);
        assert(gaokunResumePending(27));
        pending = 2;
        complete(0xfff);
        assert(pending==2);
        timerStage(seconds);
        gResumeCopy.staged[16] ^= 2;
        assert(!gaokunResumePending(27) && !gaokun_resume_check);
        timerStage(seconds);
        gResumeCopy.deadlineCheck ^= 1;
        assert(!gaokunResumePending(27) && !gaokun_resume_check);
    }
    timerStage(3);
    assert(!gaokunResumePending(27));
    timerStage(120);
    gResumeCopy.save(UINT64_MAX-100,120ull*gCounterHz-101,width,values);
    now = UINT64_MAX;
    assert(!gaokunResumePending(27));
    now = 300;
    // No return value from the WFI stack is passed to the reinit hook.
    auto arm = [&](unsigned seconds) {
        timerStage(seconds);
        assert(!gaokunArmResume(width));
        armcpu_sleep_stats.phase = 3;
        assert(gaokunArmResume(width) && gaokun_resume_check == gaokunArmed);
        assert(!gaokunArmResume(width) && !writes && !finished);
    };
    for (unsigned seconds : {20u, 120u}) {
        arm(seconds);
        complete(0x1f7f);
        assert(armcpu_sleep_stats.last_intid == 27 && armcpu_sleep_stats.last_reason == 2);
        assert(armcpu_sleep_stats.asleep_ticks == now - 100 && !armcpu_sleep_stats.unarmed);
        arm(seconds);
        pending = 2;
        now = 300;
        complete(0x17ff);
        assert(armcpu_sleep_stats.last_intid == 513 && armcpu_sleep_stats.last_reason == 1);
        assert(armcpu_sleep_stats.asleep_ticks == 200 && !armcpu_sleep_stats.unarmed);
    }
    for (unsigned i = 0; i < 32; ++i) {
        for (unsigned fault = 0; fault < 4; ++fault) {
            arm(120);
            if (fault == 0) gResumeCopy.sequence = 1u << i;
            if (fault == 1) gResumeCopy.sequenceCheck = ~(1u << i);
            if (fault == 2) gaokun_resume_check ^= 1u << i;
            if (fault == 3) armcpu_sleep_stats.entries = 1u << i;
            gaokunReinitPending();
            gaokunReinitPending();
            assert(!writes && !finished && !waited);
        }
    }
    for (unsigned fault = 0; fault < 6; ++fault) {
        arm(120);
        if (fault == 0) pending = 2; // PMIC and deadline coincide.
        if (fault == 1) --now;       // Early with no PMIC pending.
        if (fault == 2) --gCounterHz;
        if (fault == 3) gResumeCopy.staged[2] = ~values[2];
        if (fault == 4) gResumeCopy.inverse[2] = values[2];
        if (fault == 5) now += gCounterHz;
        complete(fault == 0 ? 0x23cc : (fault == 3 || fault == 4) ? 0x214c : 0x234c);
        assert(armcpu_sleep_stats.unarmed == 1 && !armcpu_sleep_stats.asleep_ticks);
        assert(armcpu_sleep_stats.last_intid == ARMCPU_SLEEP_SPURIOUS);
        assert(armcpu_sleep_stats.last_reason == ArmcpuWakeNone);
        gCounterHz = 19200000;
    }
    timerStage(120);
    armcpu_sleep_stats.phase = 3;
    armcpu_sleep_stats.entries = UINT32_MAX;
    assert(!gaokunArmResume(width) && !gaokun_resume_check);
    for (unsigned flags = 0; flags < 16; ++flags) {
        busy = flags & 1;
        corrupt = flags & 2;
        stage();
        if (flags & 4) pending = 0;
        if (flags & 8) hardware[4] = 1;
        complete(0x7ffu ^ ((flags & 3) << 2) ^ ((flags & 12) << 5));
    }
    busy = corrupt = false;
    for (unsigned i = 1; i < width; ++i) {
        for (uint32_t bit = 1; bit; bit <<= 1) {
            stage();
            gResumeCopy.staged[i] ^= bit;
            complete(0x5ff);
            stage();
            gResumeCopy.enabled[i] ^= bit;
            complete(0x5ff);
            stage();
            gResumeCopy.inverse[i] ^= bit;
            complete(0x5ff);
        }
    }
    for (unsigned fault = 0; fault < 3; ++fault) {
        stage();
        if (fault == 0) width = 30;
        if (fault == 1) {
            gResumeCopy.staged[30] ^= 1;
            gResumeCopy.enabled[30] ^= 2;
        }
        if (fault == 2) gDist = 0;
        gaokunReinitPending();
        gaokunReinitPending();
        assert(!writes && !waited && finished == 1);
        assert(gaokun_resume_check == (gaokunSpiReady | 64u));
        width = 31;
        gDist = 1;
    }
}
"""
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "check"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2",
                            "-Wall", "-Wextra", "-Werror", "-x", "c++", "-",
                            "-o", binary], input=source, text=True, check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()
