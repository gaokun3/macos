// SPDX-License-Identifier: GPL-2.0
// Linux qcom_scm.c + dc545f7f. QSEE OS and TZ_APPS use different SMCCC owners.
#pragma once
#include <stdint.h>

namespace gkfp {
constexpr uint32_t appStart = 0x72000101, appShutdown = 0x72000102;
constexpr uint32_t listenerResponse = 0x72000203, appSend = 0x70000001;
constexpr uint32_t imageSize = 4u << 20;
struct Reply { uint64_t result, type, data; };
struct Call { uint32_t fn, args; uint64_t a, b, c, ext; };
enum class Outcome { Success, Rejected, Uncertain };

inline bool dma32(uint64_t pa, uint64_t size) {
    return pa && size && pa < (1ull << 32) && size <= (1ull << 32) - pa;
}

template<class Monitor> Outcome invoke(Monitor &monitor, Call call, Reply &reply) {
    for (unsigned round = 0; ; ++round) {
        if (!monitor(call, reply)) return Outcome::Uncertain;
        if (reply.result == 0) return Outcome::Success;
        if (reply.result != 1)
            return reply.result == 0xffffffffu ? Outcome::Rejected : Outcome::Uncertain;
        if (reply.type != 0xee02 || reply.data > UINT32_MAX) return Outcome::Uncertain;
        // This TA treats failed storage lookups as first use. Never claim success
        // without a service, or strand an INCOMPLETE call by ignoring it.
        call = {listenerResponse, 2, reply.data, 1, 0, 0};
        if (round == 256) {
            monitor(call, reply);
            return Outcome::Uncertain;
        }
    }
}
} // namespace gkfp
