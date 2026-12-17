// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunKit.h"
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);

namespace gaokun {
namespace {
struct Expected {
    uint64_t pa;
    size_t size, visible;
};
// GMU's DT window extends across GPUCC. Its actual registers in this path
// are below 0x03d90000. Do not let GMU offsets name clock controller registers.
constexpr Expected expected[] = {{0x100000, 0x1f0000, 0x80000}, {0x3d90000, 0x9000, 0x9000},
                                 {0x3d6a000, 0x34000, 0x26000}, {0x3de0000, 0x10000, 0x10000},
                                 {0xb290000, 0x10000, 0x10000}, {0x3da0000, 0x20000, 0x20000},
                                 {0x18220000, 0x10000, 0x10000}, {0x3d00000, 0x40000, 0x40000}};
int micros(void *, uint64_t *);
int wait(void *, unsigned);
int check(void *cookie) {
    auto &p = *static_cast<Platform *>(cookie);
    return !p.held || faulted(p.events) || p.healthy(p.cookie);
}
int arm(void *cookie, Step step) {
    auto &p = *static_cast<Platform *>(cookie);
    if (check(cookie) || !p.device || p.device->step != step ||
        !p.clocksAllowed || p.rsc.stage != Rsc::Ready) return -100;
    return armEvents(p.events, step);
}
int acquire(void *cookie, const Inputs *inputs, Lease *out) {
    auto &p = *static_cast<Platform *>(cookie);
    if (p.held || p.clocksAllowed)
        return -1;
    for (unsigned i = 0; i < sizeof(expected)/sizeof(*expected); i++) {
        auto *m = p.map[i];
        const auto &window = expected[i];
        if (!m || m->getPhysicalAddress() != window.pa || m->getLength() != window.size)
            return -2;
        p.mmio[i] = {reinterpret_cast<volatile unsigned char *>(m->getVirtualAddress()), window.visible};
        if (ArmSmmu4KBindMmio(&p.mmio[i], &p.io[i]))
            return -3;
    }
    if (int rc = p.reserve(p.cookie, inputs, out, &p.rsc.lease))
        return rc;
    out->io = p.io[5];
    p.events.gmu = p.io[2];
    p.events.gpu = p.io[7];
    p.events.attach = armcpu_spi_attach;
    p.events.mask = armcpu_spi_mask;
    p.rsc.io = p.io[6];
    p.rsc.cookie = &p;
    p.rsc.healthy = check;
    p.rsc.nowUs = micros;
    p.rsc.waitUs = wait;
    p.held = 1;
    return 0;
}
int vote(void *cookie, Vote phase, const Power *power, Grant *grant) {
    auto &p = *static_cast<Platform *>(cookie);
    if (check(cookie) || p.clocksAllowed != unsigned(phase == Vote::Bandwidth))
        return -1;
    if (int rc = voteRsc(p.rsc, phase, *power, *grant))
        return rc;
    if (check(cookie))
        return -2;
    p.clocksAllowed = 1;
    return 0;
}
int publish(void *cookie, const Span *s) {
    auto &p = *static_cast<Platform *>(cookie);
    if (check(cookie) || !p.clocksAllowed)
        return -1;
    return p.publish(p.cookie, s);
}
int get(void *cookie, Window block, size_t off, uint32_t *out) {
    auto &p = *static_cast<Platform *>(cookie);
    if (unsigned(block) >= 5 || !p.clocksAllowed || check(cookie))
        return -1;
    auto &io = p.io[unsigned(block)];
    int rc = io.read32(io.cookie, off, out);
    if (rc)
        return rc;
    return io.barrier(io.cookie);
}
int put(void *cookie, Window block, size_t off, uint32_t value) {
    auto &p = *static_cast<Platform *>(cookie);
    if (unsigned(block) >= 5 || !p.clocksAllowed || check(cookie))
        return -1;
    auto &io = p.io[unsigned(block)];
    return io.write32(io.cookie, off, value);
}
int barrier(void *cookie) {
    if (check(cookie))
        return -1;
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
int micros(void *cookie, uint64_t *out) {
    if (!out || check(cookie))
        return -1;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    *out = ns / 1000;
    return 0;
}
int wait(void *cookie, unsigned us) {
    // Only the bounded RSC and GMU register polls on the owner's worker thread.
    if (!us || us > 100 || check(cookie))
        return -1;
    IODelay(us);
    return check(cookie);
}
} // namespace
Failure startKit(Device &d, Platform &p) {
    if (!p.reserve || !p.healthy || !p.publish)
        return Failure::NoOwner;
    if (p.held || p.clocksAllowed || p.device != &d)
        return Failure::State;
    const Owner ops = {&p, acquire, check, vote, publish, get, put, barrier, micros, wait, arm};
    auto status = start(d, ops);
    if (status != Failure::None) stopEvents(p.events);
    return status;
}
} // namespace gaokun
