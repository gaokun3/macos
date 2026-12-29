// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <kern/thread.h>

// XNU exports _kernel_thread_start_priority (osfmk/kern/thread.c) globally,
// while <kern/thread.h> guards the prototype under MACH_KERNEL_PRIVATE.
// Under AMP Edge (sched_clutch.c:sched_clutch_thread_bucket_map), a TH_MODE_FIXED
// kernel thread with pri < BASEPRI_FOREGROUND (47) is mapped through
// sched_convert_pri_to_bucket(pri):
//   - 37 (BASEPRI_USER_INITIATED) -> TH_BUCKET_SHARE_IN (P-core, below FG/WindowServer)
//   - 20 (BASEPRI_UTILITY)        -> TH_BUCKET_SHARE_UT (E-core, background housekeeping)
extern "C" kern_return_t kernel_thread_start_priority(
    thread_continue_t continuation,
    void *parameter,
    integer_t priority,
    thread_t *new_thread);

constexpr integer_t kGaokunPriFrameWorker = 37;
constexpr integer_t kGaokunPriUtility = 20;
