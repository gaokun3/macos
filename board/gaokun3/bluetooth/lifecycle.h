// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <signal.h>
#include <time.h>

static uint64_t uptime_ms(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC) / NSEC_PER_MSEC;
}

static dispatch_source_t termination;
static dispatch_source_t timer;

static int observe_shutdown(dispatch_queue_t queue) {
    if (signal(SIGTERM, SIG_IGN) == SIG_ERR) return -1;
    termination = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, queue);
    timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    if (!termination || !timer) return -1;
    dispatch_source_set_event_handler(timer, ^{
        int status = stop_tick(uptime_ms());
        if (status != EAGAIN) _exit(status == 0 ? 0 : 75);
    });
    dispatch_source_set_event_handler(termination, ^{
        if (stopping) return;
        begin_stop(uptime_ms());
        dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC, 5 * NSEC_PER_MSEC);
        dispatch_resume(timer);
    });
    dispatch_resume(termination);
    return 0;
}
