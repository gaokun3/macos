// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../gpu/native/GaokunGpuPerfStats.h"
#include <cassert>
#include <cstdio>

using namespace gaokun::perfstats;

int main() {
    // 1. Initial publish before any GMU sample omits utilization (utilValid=false)
    //    while still publishing pool memory and recovery count.
    Tracker tr{};
    Snapshot s{};
    assert(tr.observe(0, false, 0ULL, 128, 512ULL << 20, 0, s, true));
    assert(!s.utilValid && s.deviceUtilPct == 0);
    assert(s.inUseBytes == (128ULL << 20) && s.allocBytes == (512ULL << 20) && s.recoveryCount == 0);

    // 2. Valid GMU sample clamps >100 to 100 and lifts allocBytes when inUse > poolBytes.
    assert(tr.observe(155, true, 600000ULL, 900, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 100);
    assert(s.inUseBytes == (900ULL << 20) && s.allocBytes == s.inUseBytes && s.recoveryCount == 3);

    // 3. Throttle suppresses redundant IORegistry updates inside 500 ms.
    assert(!tr.observe(85, true, 900000ULL, 128, 512ULL << 20, 3, s, false));
    assert(tr.observe(88, true, 1100000ULL, 128, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 88);

    // 4. Bounded invalid-sample expiry by consecutive count (kMaxInvalidHold = 3):
    //    transient misses (1, 2) hold last reading; 3rd miss immediately expires
    //    utilValid -> false (bypassing throttle so a stale 88% reading is never left live).
    assert(!tr.observe(101, false, 1150000ULL, 128, 512ULL << 20, 3, s, false));
    assert(tr.hasValidUtil && tr.lastUtilPct == 88);
    assert(!tr.observe(101, false, 1200000ULL, 128, 512ULL << 20, 3, s, false));
    assert(tr.hasValidUtil && tr.lastUtilPct == 88);
    assert(tr.observe(101, false, 1250000ULL, 128, 512ULL << 20, 3, s, false));
    assert(!s.utilValid && s.deviceUtilPct == 0);

    // 5. Clean recovery on next valid sample once throttle window opens.
    assert(tr.observe(42, true, 1800000ULL, 256, 512ULL << 20, 4, s, false));
    assert(s.utilValid && s.deviceUtilPct == 42 && s.recoveryCount == 4);

    // 6. Bounded invalid-sample expiry by wall age (>= kInvalidExpireUs = 1.5 s)
    //    even on a single slow invalid poll.
    assert(tr.observe(101, false, 1800000ULL + kInvalidExpireUs, 256, 512ULL << 20, 4, s, false));
    assert(!s.utilValid && s.deviceUtilPct == 0);

    puts("PASS gaokun_gpu_perf_stats_host");
    return 0;
}
