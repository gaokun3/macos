// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Single firmware display, one serial copy path. These observations never
// grant ownership of an IOSurface or substitute for the producer fence.
extern "C" uint32_t gk_display_submit;
struct GaokunScanout {
    const void *reading;
    uint32_t gated, ahead, afterGate, duringCopy, revalidated;

    static uint32_t issued() {
        return __atomic_load_n(&gk_display_submit,__ATOMIC_ACQUIRE);
    }
    static void bump(uint32_t &v) { __atomic_fetch_add(&v,1u,__ATOMIC_RELAXED); }
    void validated(const void *surface) {
        // Compare identity only. Never dereference or journal this pointer.
        if(surface && surface==__atomic_load_n(&reading,__ATOMIC_ACQUIRE))bump(revalidated);
    }
    uint32_t begin(const void *surface) {
        __atomic_store_n(&reading,surface,__ATOMIC_RELEASE);
        return issued();
    }
    void end(bool copied,bool checked,uint32_t target,uint32_t gate,uint32_t before) {
        const uint32_t after=issued();
        __atomic_store_n(&reading,static_cast<const void *>(nullptr),__ATOMIC_RELEASE);
        if(!copied || !checked)return;
        bump(gated);
        if(gate && int32_t(gate-target)>0)bump(ahead);
        if(after!=gate)bump(afterGate);
        if(after!=before)bump(duringCopy);
    }
};
extern GaokunScanout gkScanout;
