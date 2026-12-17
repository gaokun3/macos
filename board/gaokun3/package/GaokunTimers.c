// SPDX-License-Identifier: BSD-2-Clause-Patent
// Optional, one-shot test. The VM reads these masks through QMP.
#include <kern/clock.h>
#include <kern/timer_call.h>
#include <machine/cpu_number.h>
#include <machine/machine_routines.h>

static timer_call_data_t calls[8];
static unsigned ids[8];
uint32_t gaokun_timer_armed, gaokun_timer_fired, gaokun_timer_wrong;

static void tick(timer_call_param_t arg, timer_call_param_t unused)
{
    unsigned id = *(unsigned *)arg;
    uint32_t *mask = (unsigned)cpu_number() == id ? &gaokun_timer_fired : &gaokun_timer_wrong;
    __atomic_fetch_or(mask, 1u << id, __ATOMIC_RELAXED);
}

static void arm(void *context)
{
    unsigned id = (unsigned)cpu_number();
    if (id >= sizeof(calls) / sizeof(calls[0])) return;
    uint64_t deadline;
    clock_interval_to_deadline(1, 1000000, &deadline);
    timer_call_enter(&calls[id], deadline, TIMER_CALL_LOCAL | TIMER_CALL_SYS_CRITICAL);
    __atomic_fetch_or(&gaokun_timer_armed, 1u << id, __ATOMIC_RELAXED);
}

void gaokun_check_timers(void)
{
    for (unsigned i = 0; i < sizeof(calls) / sizeof(calls[0]); ++i) {
        ids[i] = i;
        timer_call_setup(&calls[i], tick, &ids[i]);
    }
    cpu_broadcast_xcall_simple(TRUE, arm, calls);
}
