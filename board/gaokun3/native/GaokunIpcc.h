// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared SC8280XP (gaokun3) Qualcomm IPCC MPROC doorbell demux and APPS-serialized
// TCSR hardware mutex 3 (SMEM lock) interface and pure freestanding core.
//
// Grounded in gaokun3-linux sc8280xp.dtsi:
//   - ipcc: mailbox@408000 (0x00408000, len 0x1000, MPROC proto 0, GIC_SPI 229 -> INTID 261)
//   - tcsr_mutex: hwlock@1f40000 (stride 0x1000 -> mutex 3 at 0x01F43000, len 0x1000)
//   - Clients: AOP=0, TZ=1, MPSS=2, LPASS=3 (ADSP), SLPI=4, CDSP=6, NSP1=18
//   - MPROC signals: GLINK_QMP=0, TZ=1, SMP2P=2, PING=3
//
// Single-TU Ownership Invariant:
//   - NEVER declare static mutable state in this header.
//   - All kernel singleton state (MMIO maps, armcpu_spi_attach(261), dispatch
//     table, APPS-side IOLocks) lives exclusively in GaokunIpcc.cpp.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::ipcc {

// SC8280XP hardware constants (sc8280xp.dtsi)
constexpr uint64_t kIpccBase        = 0x00408000ULL;
constexpr size_t   kIpccLen         = 0x00001000U;
constexpr uint32_t kIpccSpi         = 229U;
constexpr uint32_t kIpccIntId       = 32U + kIpccSpi; // 261

constexpr uint64_t kTcsrMutex3Base  = 0x01F43000ULL; // 0x01F40000 + 3 * 0x1000
constexpr size_t   kTcsrMutexLen    = 0x00001000U;
constexpr uint32_t kTcsrAppsPid     = 1U;            // QCOM_MUTEX_APPS_PROC_ID
constexpr unsigned kTcsrMaxSpins    = 1000U;         // 1000 * 10 us = 10 ms max
constexpr unsigned kTcsrSpinDelayUs = 10U;

// IPCC MPROC register offsets (qcom-ipcc.c / QcomScm.h)
constexpr uint32_t kRegSend         = 0x0CU;
constexpr uint32_t kRegRecvId       = 0x10U;
constexpr uint32_t kRegRecvEnable   = 0x14U;
constexpr uint32_t kRegRecvDisable  = 0x18U;
constexpr uint32_t kRegRecvClear    = 0x1CU;
constexpr uint32_t kNoPendingIrq    = 0xFFFFFFFFU;

// SC8280XP mailbox@408000 maps only MPROC protocol 0 (0x1000 bytes).
constexpr uint16_t kProtoMproc      = 0U;

// IPCC client IDs (include/dt-bindings/mailbox/qcom-ipcc.h)
constexpr uint16_t kClientAop       = 0U;
constexpr uint16_t kClientTz        = 1U;
constexpr uint16_t kClientMpss      = 2U;
constexpr uint16_t kClientLpass     = 3U;
constexpr uint16_t kClientSlpi      = 4U;
constexpr uint16_t kClientCdsp      = 6U;
constexpr uint16_t kClientNsp1      = 18U;
constexpr uint16_t kMaxClients      = 64U;

// MPROC signal IDs (include/dt-bindings/mailbox/qcom-ipcc.h)
constexpr uint16_t kSignalGlinkQmp  = 0U;
constexpr uint16_t kSignalTz        = 1U;
constexpr uint16_t kSignalSmp2p     = 2U;
constexpr uint16_t kSignalPing      = 3U;

// Bounded drain per primary-IRQ invocation (level-triggered SPI re-fires if more remain).
constexpr unsigned kMaxDrainPerIrq  = 64U;

constexpr uint32_t makeId(uint16_t client, uint16_t signal) {
    return (static_cast<uint32_t>(client) << 16) | static_cast<uint32_t>(signal);
}

constexpr uint16_t idClient(uint32_t id) {
    return static_cast<uint16_t>(id >> 16);
}

constexpr uint16_t idSignal(uint32_t id) {
    return static_cast<uint16_t>(id & 0xFFFFU);
}

// Primary-IRQ callback invoked lock-free for each drained signal belonging to `client`.
// Must be IRQ-safe (no sleep, no IOLock, no heap allocation).
using ClientHandler = void (*)(uint16_t client, uint16_t signal, void *ctx);

struct Stats {
    uint32_t irqCalls;
    uint32_t drained;
    uint32_t unclaimed;
    uint32_t clientIrqs;
    uint32_t tcsrLocks;
    uint32_t tcsrTimeouts;
};

// Pure freestanding per-client lock-free IPCC dispatch table and register protocol.
// Registration calls MUST be serialized externally; handleIrq() is lock-free and
// primary-IRQ-safe.
struct Demux {
    struct Slot {
        ClientHandler handler = nullptr;
        void *ctx = nullptr;
        uint32_t irqs = 0U;
    };

    Slot slots[kMaxClients]{};
    uint32_t irqCalls = 0U;
    uint32_t drained = 0U;
    uint32_t unclaimed = 0U;

    // Register a permanent client callback under the caller's registration lock.
    // Once published, (handler, ctx) is immutable so primary-IRQ dispatch needs no lock.
    // Returns 0 on fresh or idempotent registration, -22 (-EINVAL) on bad arguments,
    // or -16 (-EBUSY) if already owned by a different (handler, ctx).
    int registerClientLocked(uint16_t client, ClientHandler handler, void *ctx,
                             bool *freshOut = nullptr) {
        if (freshOut) *freshOut = false;
        if (client >= kMaxClients || handler == nullptr) return -22;
        Slot &slot = slots[client];
        ClientHandler existing = __atomic_load_n(&slot.handler, __ATOMIC_ACQUIRE);
        if (existing != nullptr) {
            void *existingCtx = __atomic_load_n(&slot.ctx, __ATOMIC_RELAXED);
            return (existing == handler && existingCtx == ctx) ? 0 : -16;
        }
        __atomic_store_n(&slot.ctx, ctx, __ATOMIC_RELAXED);
        __atomic_store_n(&slot.handler, handler, __ATOMIC_RELEASE);
        if (freshOut) *freshOut = true;
        return 0;
    }

    // Roll back a freshly added slot ONLY before SPI 261 is attached (under reg lock).
    void rollbackClientLocked(uint16_t client) {
        if (client >= kMaxClients) return;
        __atomic_store_n(&slots[client].handler, static_cast<ClientHandler>(nullptr),
                         __ATOMIC_RELEASE);
        __atomic_store_n(&slots[client].ctx, static_cast<void *>(nullptr),
                         __ATOMIC_RELAXED);
    }

    bool hasClient(uint16_t client) const {
        if (client >= kMaxClients) return false;
        return __atomic_load_n(&slots[client].handler, __ATOMIC_ACQUIRE) != nullptr;
    }

    template <class Io>
    bool enableSignal(Io &io, uint16_t client, uint16_t signal) const {
        if (!hasClient(client)) return false;
        io.write32(kRegRecvEnable, makeId(client, signal));
        io.barrier();
        return true;
    }

    template <class Io>
    bool disableSignal(Io &io, uint16_t client, uint16_t signal) const {
        if (client >= kMaxClients) return false;
        io.write32(kRegRecvDisable, makeId(client, signal));
        io.barrier();
        return true;
    }

    template <class Io>
    bool send(Io &io, uint16_t proto, uint16_t client, uint16_t signal) const {
        if (proto != kProtoMproc || client >= kMaxClients) return false;
        // Order prior SMEM payload writes before ringing the remote doorbell.
        io.barrier();
        io.write32(kRegSend, makeId(client, signal));
        io.barrier();
        return true;
    }

    // Lock-free primary-IRQ drain loop: clears each pending (client, signal) in
    // hardware before dispatching to its registered client handler so no client
    // swallows another client's doorbells and unclaimed signals cannot storm.
    template <class Io>
    uint32_t handleIrq(Io &io) {
        uint32_t count = 0U;
        for (unsigned n = 0U; n < kMaxDrainPerIrq; ++n) {
            const uint32_t id = io.read32(kRegRecvId);
            if (id == kNoPendingIrq) break;
            io.write32(kRegRecvClear, id);
            io.barrier();
            ++count;
            const uint16_t client = idClient(id);
            const uint16_t signal = idSignal(id);
            bool dispatched = false;
            if (client < kMaxClients) {
                ClientHandler fn = __atomic_load_n(&slots[client].handler, __ATOMIC_ACQUIRE);
                if (fn != nullptr) {
                    void *ctx = __atomic_load_n(&slots[client].ctx, __ATOMIC_RELAXED);
                    __atomic_add_fetch(&slots[client].irqs, 1U, __ATOMIC_RELAXED);
                    fn(client, signal, ctx);
                    dispatched = true;
                }
            }
            if (!dispatched) {
                __atomic_add_fetch(&unclaimed, 1U, __ATOMIC_RELAXED);
            }
        }
        if (count != 0U) {
            __atomic_add_fetch(&drained, count, __ATOMIC_RELAXED);
        }
        __atomic_add_fetch(&irqCalls, 1U, __ATOMIC_RELAXED);
        return count;
    }

    uint32_t clientIrqCount(uint16_t client) const {
        if (client >= kMaxClients) return 0U;
        return __atomic_load_n(&slots[client].irqs, __ATOMIC_RELAXED);
    }
};

// Pure freestanding APPS-serialized Qualcomm TCSR hardware mutex protocol.
// Acquires `HostLock` before writing PID 1 so two APPS CPUs cannot both read
// back PID 1 and enter SMEM concurrently; releases hardware mutex (with full
// barrier + readback completion) before releasing `HostLock`.
struct TcsrMutex {
    bool hwHeld = false; // protected by HostLock
    uint32_t locks = 0U;
    uint32_t timeouts = 0U;

    template <class HostLock, class Io>
    bool lock(HostLock &hostLock, Io &io,
              unsigned maxSpins = kTcsrMaxSpins,
              unsigned delayUs = kTcsrSpinDelayUs) {
        hostLock.lock();
        if (hwHeld) {
            hostLock.unlock();
            return false;
        }
        bool acquired = false;
        for (unsigned i = 0U; i < maxSpins; ++i) {
            io.write32(0U, kTcsrAppsPid);
            io.barrier();
            if (io.read32(0U) == kTcsrAppsPid) {
                acquired = true;
                break;
            }
            if (i + 1U < maxSpins && delayUs != 0U) {
                io.delayUs(delayUs);
            }
        }
        if (!acquired) {
            __atomic_add_fetch(&timeouts, 1U, __ATOMIC_RELAXED);
            hostLock.unlock();
            return false;
        }
        hwHeld = true;
        __atomic_add_fetch(&locks, 1U, __ATOMIC_RELAXED);
        return true;
    }

    template <class HostLock, class Io>
    void unlock(HostLock &hostLock, Io &io) {
        if (!hwHeld) return;
        // Flush all SMEM stores before releasing hardware mutex 3.
        io.barrier();
        io.write32(0U, 0U);
        io.barrier();
        // Readback ensures the posted write completes before another APPS CPU
        // acquires HostLock and writes kTcsrAppsPid.
        (void)io.read32(0U);
        io.barrier();
        hwHeld = false;
        hostLock.unlock();
    }
};

// Kernel single-TU API (implemented exclusively in GaokunIpcc.cpp).
int registerClient(uint16_t client, ClientHandler handler, void *ctx);
bool enableSignal(uint16_t client, uint16_t signal);
bool disableSignal(uint16_t client, uint16_t signal);
bool send(uint16_t proto, uint16_t client, uint16_t signal);

// Shared APPS-serialized TCSR hardware mutex 3 (thread context only; non-recursive).
bool ensureSmemMutex();
bool lockSmemMutex();
void unlockSmemMutex();

class ScopedSmemMutex {
    bool held_ = false;
public:
    ScopedSmemMutex() : held_(lockSmemMutex()) {}
    ~ScopedSmemMutex() {
        if (held_) unlockSmemMutex();
    }
    ScopedSmemMutex(const ScopedSmemMutex &) = delete;
    ScopedSmemMutex &operator=(const ScopedSmemMutex &) = delete;
    bool locked() const { return held_; }
};

void getStats(Stats &out, uint16_t client = kMaxClients);

} // namespace gaokun::ipcc
