// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunA690.h"

namespace gaokun {
// Indices follow the GPU, GMU and SMMU nodes in the p12 device tree.
// Only the two owned context banks have fault routes here.
enum class Line : unsigned { Gpu, Hfi, Gmu, Global0, Global1, Cb0, Cb1, Count };
constexpr unsigned lineCount = unsigned(Line::Count);
constexpr uint32_t gicIds[lineCount] = {332, 336, 337, 704, 705, 712, 713};
struct Events;
struct Route {
    Events *owner;
    Line source;
    uint32_t intid, count, readback;
    uint64_t router;
};
struct Events {
    // No callbacks may sleep or acquire an IOLock in primary interrupt context.
    int (*mask)(uint32_t, bool);
    int (*attach)(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
    ArmSmmu4KIo gpu, gmu;
    Route line[lineCount];
    uint32_t installed, failed, masked, first, seen, completed, stopping;
    void (*onFault)(void *) = nullptr;
    void *onFaultCtx = nullptr;
    void (*delayUs)(unsigned) = nullptr;
    bool pollFence = false;
    uint32_t fencePolls = 0, fenceTimeouts = 0;
    uint32_t emptyIrqs = 0, emptyStreak = 0, fatalStatus = 0;
    uint32_t preemptEnabled = 0, preemptIrqs = 0;
    uint32_t paused = 0, handlers = 0;
};
bool faulted(const Events &);
void stopEvents(Events &);
int armEvents(Events &, Step);
} // namespace gaokun
