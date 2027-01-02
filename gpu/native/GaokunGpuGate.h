// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
// Included in the single desktop translation unit and in the DCVS host harness.
namespace gaokun::lifecycle {
enum Phase : unsigned { Running, Quiescing, Asleep, Restoring, Failed };
static unsigned phase, readers, resetMode, sleepMode;
static bool blocked() {return __atomic_load_n(&phase,__ATOMIC_SEQ_CST)!=Running;}
[[maybe_unused]] static void enter(Phase v) {__atomic_store_n(&phase,unsigned(v),__ATOMIC_SEQ_CST);}
struct Access {
    bool active=false;
    Access() {
        if(resetMode || sleepMode) {
            __atomic_fetch_add(&readers,1u,__ATOMIC_SEQ_CST);
            active=true;
        }
    }
    ~Access() {if(active)__atomic_fetch_sub(&readers,1u,__ATOMIC_RELEASE);}
};

} // namespace gaokun::lifecycle
