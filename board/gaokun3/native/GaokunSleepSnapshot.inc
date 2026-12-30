// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read CPU counters already published by the pinned ArmCpu driver. No MMIO,
// wake requests, firmware calls, interrupt configuration or policy changes.
#include "ArmCpuSleep.h"
static_assert(sizeof(struct armcpu_sleep_stats) == ARMCPU_SLEEP_STATS_SIZE, "ArmCpu sleep ABI");
extern "C" {
extern uint32_t gaokun_nap_masks[8];
extern volatile struct armcpu_sleep_stats armcpu_sleep_stats;
extern volatile uint32_t armcpu_smp_step[8], armcpu_smp_fail[8], armcpu_core_timer[8];
extern volatile uint32_t armcpu_smp_conduit, armcpu_smp_running, armcpu_cpu_init_completed;
extern volatile uint32_t armcpu_quiesce_calls, armcpu_halt_calls;
extern void (*arm64_platform_sleep_hook)(boolean_t);
int gaokun_sleep_read(char *, size_t);
}

static uint32_t napMask(unsigned i) {
    return __atomic_load_n(&gaokun_nap_masks[i], __ATOMIC_RELAXED);
}

extern "C" int gaokun_sleep_read(char *text, size_t cap) {
    uint32_t disabled = ~0u;
    if (!PE_get_default("sleep-disabled", &disabled, sizeof(disabled))) disabled = ~0u;
    uint64_t hz, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    uint32_t ready = 0, fail = 0;
    for (unsigned i=0; i<8; ++i) {
        if (armcpu_smp_step[i] == 7) ready |= 1u << i;
        if (armcpu_smp_fail[i]) fail |= 1u << i;
    }
    const auto &s = armcpu_sleep_stats;
    const auto &io = gSleepIo;
    const int len = snprintf(text, cap,
        "v=1 dt=%u hook=%u psci=%u secondary=%u init=%u step7=%x fail=%x hz=%llu now=%llu "
        "timers=%u/%u/%u/%u/%u/%u/%u/%u quiesce=%u halt=%u phase=%u entries=%u "
        "reason=%u ticks=%llu unarmed=%u offerr=%u outstanding=%u active=%u/%u/%u done=%u hqsi=%x/%x/%x/%x first=%x offcall=%x aff=%x/%x errors=%u",
        disabled, unsigned(arm64_platform_sleep_hook != nullptr), armcpu_smp_conduit,
        armcpu_smp_running, armcpu_cpu_init_completed, ready, fail,
        (unsigned long long)hz, (unsigned long long)now,
        armcpu_core_timer[0],armcpu_core_timer[1],armcpu_core_timer[2],armcpu_core_timer[3],
        armcpu_core_timer[4],armcpu_core_timer[5],armcpu_core_timer[6],armcpu_core_timer[7],
        armcpu_quiesce_calls, armcpu_halt_calls, s.phase, s.entries, s.last_reason,
        (unsigned long long)s.asleep_ticks, s.unarmed, s.cpu_off_failures,
        io.get(io.outstanding), io.get(io.active[0]), io.get(io.active[1]), io.get(io.active[2]),
        io.get(io.completed), napMask(0), napMask(1), napMask(2), napMask(3), napMask(4),
        napMask(5), napMask(6), napMask(7), io.get(io.failed));
    return len > 0 && size_t(len) < cap ? len+1 : 0;
}
