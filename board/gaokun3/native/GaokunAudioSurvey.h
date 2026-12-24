// SPDX-License-Identifier: BSD-2-Clause-Patent
// B3 AudioReach survey admission policy (host-safe, memory-only).
//
// There is no audited, proven-safe read-only MMIO entry for the ADSP/LPASS
// subsystem on this board.  The DSP owns its clocks (q6prm PRM votes), RPMh
// LCX/LMX power domains, LPASS macro votes and the GLINK/GPR transport; Linux
// brings them up through PAS/SCM and protected-domain services.  A bare
// APPS-side read can raise SError on a gated aperture (same class of fault
// that made BT/USB-C gate on GCC CBCR first), and no local evidence proves
// power or ownership for any audio register.  The q6prm/q6apm 'queries' are
// active GPR requests, not read-only register reads.  This survey therefore
// performs zero MMIO, DMA, IRQ, reset or firmware operations and reports
// only its own admission decision.  No address, SID, payload or device
// identity is ever placed in the row.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gaokun::audio_survey {

// Current evidence: no hardware access can be audited as safe.  Compile-time
// constant so the gated path cannot accidentally start a probe.
constexpr bool kAuditedHardwareAccess = false;

enum class State : uint8_t { Disabled = 0, Invalid, Guard, Unstarted };

// Conflict bits, lowest bit wins the reason token.  The session sets these
// from boot-args that already claim audio resources or a shared bus/IOMMU.
enum Conflict : uint32_t {
    kConflictUsbc   = 1U << 0,
    kConflictUsb    = 1U << 1,
    kConflictWifi   = 1U << 2,
    kConflictAudio  = 1U << 3,
    kConflictSurvey = 1U << 4,
};

struct Plan {
    State state = State::Disabled;
    const char *reason = "none";
    bool emit() const { return state != State::Disabled; }
    bool selected() const { return state == State::Unstarted; }
};

inline const char *conflictReason(uint32_t conflicts) {
    if (conflicts & kConflictUsbc) return "usbc";
    if (conflicts & kConflictUsb) return "usb";
    if (conflicts & kConflictWifi) return "wifi";
    if (conflicts & kConflictAudio) return "audio";
    if (conflicts & kConflictSurvey) return "survey";
    return "conflict";
}

// Only the exact documented value 1 opts in.  Omitted/0 keeps the baseline
// log byte-identical; any other non-zero value is refused as invalid.
inline Plan plan(bool present, unsigned value, uint32_t conflicts) {
    Plan p{};
    if (!present || value == 0U) return p;
    if (value != 1U) { p.state = State::Invalid; p.reason = "value"; return p; }
    if (conflicts != 0U) { p.state = State::Guard; p.reason = conflictReason(conflicts); return p; }
    p.state = State::Unstarted;
    p.reason = "none";
    return p;
}

inline void append(char *buf, size_t cap, size_t &used, const char *s) {
    while (*s && used + 1U < cap) buf[used++] = *s++;
}

// Fixed, bounded A0 template (<96 B):
//   A0 ok=0 state=<guard|unstarted|invalid> audit=mem reason=<token> mmio=0 dma=0 irq=0
// All text is constant; truncation is safe and always NUL-terminated.
inline void formatRow(char *row, size_t size, const Plan &p) {
    if (!row || !size) return;
    row[0] = '\0';
    if (!p.emit()) return;
    const char *state = "unstarted";
    if (p.state == State::Guard) state = "guard";
    else if (p.state == State::Invalid) state = "invalid";
    char buf[112];
    size_t used = 0;
    append(buf, sizeof(buf), used, "A0 ok=0 state=");
    append(buf, sizeof(buf), used, state);
    append(buf, sizeof(buf), used, " audit=mem reason=");
    append(buf, sizeof(buf), used, p.reason ? p.reason : "none");
    append(buf, sizeof(buf), used, " mmio=0 dma=0 irq=0");
    buf[used] = '\0';
    const size_t copy = used < size - 1U ? used : size - 1U;
    for (size_t i = 0; i < copy; ++i) row[i] = buf[i];
    row[copy] = '\0';
}

} // namespace gaokun::audio_survey
