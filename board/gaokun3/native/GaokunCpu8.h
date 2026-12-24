// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by the 26C62 topology parser and the host fault-injection tests.
// PSCI IDs/results: gaokun3-linux 40e39f45 include/uapi/linux/psci.h.
// Like hakios cd0835c xnuloader/loader.c, never take an ON or pending PE.
#pragma once
#include <stdint.h>

enum {
    GK8_TARGET = 0x100, GK8_OFF = 1, GK8_UNASKED = -999,
    GK8_PROBE = 1, GK8_FULL = 2, GK8_PARK = 1, GK8_GO = 2
};
#define GK8_VERSION  0x84000000U
#define GK8_CPU_OFF  0x84000002U
#define GK8_CPU_ON   0xc4000003U
#define GK8_AFFINITY 0xc4000004U
#define GK8_FEATURES 0x8400000aU

struct gk8_report {
    int mode, before, rc, at_return, ack, at_wait, after, admit, issued;
    const char *reason;
};

// One naturally aligned word on a separate cache line. Only the target
// writes it after launch. Low bits report x0 == 0 and observation of PARK.
static inline int
gk8_ack_valid(uint64_t word)
{
    return (word & ~(uint64_t)1) == GK8_TARGET;
}

#ifdef GK8_IMPLEMENTATION
// These callbacks operate on one fixed PE and one private kernel mailbox.
// No mutable topology until the target itself acknowledges from EL1.
static inline void
gk8_run(struct gk8_report *r, unsigned mode, int eligible)
{
    if (r->mode || (mode != GK8_PROBE && mode != GK8_FULL)) return;
    r->mode = (int)mode;
    r->rc = r->before = r->at_return = r->at_wait = r->after = GK8_UNASKED;
    r->reason = "topology";
    if (!eligible) return;
    r->reason = "version";
    int ver = gk8_smc(GK8_VERSION, 0, 0, 0);
    if (ver < 2) return;
    r->reason = "affinity";
    r->before = gk8_smc(GK8_AFFINITY, GK8_TARGET, 0, 0);
    if (r->before != GK8_OFF) return;
    r->reason = "features";
    if (ver >= 0x10000 && (gk8_smc(GK8_FEATURES, GK8_CPU_ON, 0, 0) < 0 ||
                           gk8_smc(GK8_FEATURES, GK8_CPU_OFF, 0, 0) < 0)) return;
    uint64_t entry = 0, box = 0;
    r->reason = "entry";
    if (!gk8_prepare(&entry, &box) || !entry || !box || (entry & 4095) || (box & 255)) return;
    r->reason = "changed";
    r->after = gk8_smc(GK8_AFFINITY, GK8_TARGET, 0, 0);
    if (r->after != GK8_OFF) return;
    r->issued = 1;
    // Same convention as the six working ArmCpu secondaries and Linux
    // __psci_cpu_on(). Firmware never supplies a mailbox address.
    r->rc = gk8_smc(GK8_CPU_ON, GK8_TARGET, entry, 0);
    r->reason = "rejected";
    if (r->rc) {
        r->after = gk8_smc(GK8_AFFINITY, GK8_TARGET, 0, 0);
        return;
    }
    // One immediate read can distinguish an observed ON/ON_PENDING from
    // OFF at both samples. This is never a substitute for the AP's ACK.
    r->at_return = gk8_smc(GK8_AFFINITY, GK8_TARGET, 0, 0);
    r->ack = gk8_wait_ack();
    // Preserve the state observed BEFORE sending PARK. The final OFF
    // observation alone cannot explain a missed ACK (boot #87915).
    r->at_wait = r->after = gk8_smc(GK8_AFFINITY, GK8_TARGET, 0, 0);
    if (mode == GK8_FULL && (unsigned)r->at_return <= 2 && r->ack == 1 && r->after == 0) {
        r->admit = 1;
        r->reason = "ready";
        return;
    }
    // An accepted CPU_ON can arrive late. Leave a permanent stop token,
    // not a pointer to a reclaimed boot stack or a partially registered CPU.
    gk8_signal(GK8_PARK);
    r->after = gk8_wait_off();
    r->reason = r->after != GK8_OFF ? "off-timeout" :
        ((unsigned)r->at_return > 2 ? "bad-state" :
        (!r->ack ? "no-ack" : (mode == GK8_PROBE ? "probed" : "lost")));
}

#endif

static inline int
gk8_lane(unsigned domain, unsigned lane, int online)
{
    return domain != 4096 || lane != 1 || online;
}
