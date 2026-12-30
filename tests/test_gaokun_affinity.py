"""Exercise the board's read-only PSCI samples with simulated CPU states."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class AffinityTest(unittest.TestCase):
    def test_sample(self):
        board = Path(__file__).resolve().parents[1] / "board/gaokun3"
        patch = (board / "patches/armcpu/nap.patch").read_text()
        added = "\n".join(line[1:] for line in patch.splitlines() if line.startswith("+"))
        start = added.index("static __attribute__((noinline)) unsigned gaokunSampleAffinity")
        end = added.index("\n}", start) + 2
        source = """
#include <cassert>
#include <cstdint>
static bool gGaokunNap, gSleepHvc;
static int armcpu_psci[2];
static unsigned armcpu_smp_mpidr[8], calls;
static int state[8];
static uint64_t psciCall(bool hvc, uint64_t op, uint64_t id, uint64_t level, uint64_t arg) {
    assert(!hvc && op == 0xc4000004ull && level == 0 && arg == 0);
    assert(id >= 256 && id <= 1792 && !(id & 255));
    unsigned bit = 1u << (id >> 8);
    assert(!(calls & bit));
    calls |= bit;
    return uint32_t(state[id >> 8]);
}
""" + added[start:end] + """
int main() {
    for (unsigned i = 1; i < 8; ++i) {
        armcpu_smp_mpidr[i] = i << 8;
        state[i] = 1;
    }
    assert(!gaokunSampleAffinity());
    gGaokunNap = true;
    assert(!gaokunSampleAffinity());
    armcpu_psci[0] = 2;
    assert(!gaokunSampleAffinity());
    armcpu_psci[1] = 0x10001;
    gSleepHvc = true;
    assert(!gaokunSampleAffinity() && !calls);
    gSleepHvc = false;
    assert(gaokunSampleAffinity() == 0xfe && calls == 0xfe);
    for (unsigned i = 1; i < 8; ++i) {
        const unsigned bit = 1u << i;
        for (int answer = -3; answer < 4; ++answer) {
            calls = 0;
            state[i] = answer;
            unsigned shift = answer < 0 || answer == 3 ? 24 : answer == 2 ? 16 : answer == 0 ? 8 : 0;
            assert(gaokunSampleAffinity() == ((0xfeu ^ bit) | (bit << shift)));
            assert(calls == 0xfe);
        }
        state[i] = 1;
        calls = 0;
        armcpu_smp_mpidr[i] = 0;
        assert(gaokunSampleAffinity() == ((0xfeu ^ bit) | (bit << 24)));
        assert(calls == (0xfeu ^ bit));
        armcpu_smp_mpidr[i] = i << 8;
    }
}
"""
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "affinity"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2",
                            "-Wall", "-Wextra", "-Werror", "-x", "c++", "-",
                            "-o", binary], input=source, text=True, check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    unittest.main()
