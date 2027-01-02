// SPDX-License-Identifier: BSD-2-Clause-Patent
// Per-process SMMU pagetable + ASID pool for Adreno 690 (SC8280XP CB0).
// Supports dual-mode TTBR0 switching:
//   gpu-ttbr=2: hardware CP_SMMU_TABLE_UPDATE (verified at boot by checkCpSwitch)
//   gpu-ttbr=1: CPU idle ArmSmmu4KWriteContextTtbr0 fallback
// Each app process gets its own detached NativeAdrenoVm + ASID + keepStreamsOnFailure().
#pragma once

namespace perproc {

struct ProcessVm {
    NativeAdrenoTablePages tables;
    ArmSmmu4KLiveArena arena{};
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility{};
    ArmSmmu4KContextConfig config{};
    NativeAdrenoVm vm;
    unsigned asid = 0;
    bool attached = false;
};

static ArmSmmu4KRange savedCpFixed[5]{};
static size_t savedCpCount = 0;
static uint64_t asidBitmap[1024]{};
static uint32_t liveVms = 0;
static uint64_t lastSubmitUs = 0;
static unsigned ttbrMode = 0; // 0=legacy slots, 1=CPU writeTtbr0, 2=HW CP_SMMU_TABLE_UPDATE

static void reserveAsid(unsigned asid) {
    if (asid < 65536u) asidBitmap[asid >> 6] |= (1ull << (asid & 63u));
}

static void saveCpFixed(const ArmSmmu4KRange *fixed, size_t count,
                        unsigned asid0, unsigned asid1) {
    // Reserve ASIDs 0..15 and both hardware bank ASIDs.
    asidBitmap[0] |= 0xffffull;
    reserveAsid(asid0);
    reserveAsid(asid1);
    if (fixed && (count == 4 || count == 5)) {
        for (size_t i = 0; i < count; ++i) savedCpFixed[i] = fixed[i];
        savedCpCount = count;
    }
}

static unsigned allocAsid() {
    for (unsigned a = 16; a < 65536u; ++a) {
        if (!((asidBitmap[a >> 6] >> (a & 63u)) & 1ull)) {
            asidBitmap[a >> 6] |= (1ull << (a & 63u));
            return a;
        }
    }
    return 0;
}

static void freeAsid(unsigned a) {
    if (a >= 16u && a < 65536u) asidBitmap[a >> 6] &= ~(1ull << (a & 63u));
}

} // namespace perproc

extern "C" unsigned gaokun_ttbr_mode(void);
extern "C" unsigned gaokun_ttbr_mode(void) {
    return __atomic_load_n(&perproc::ttbrMode, __ATOMIC_ACQUIRE);
}

extern "C" void gaokun_perproc_note_submit(void);
extern "C" void gaokun_perproc_note_submit(void) {
    __atomic_store_n(&perproc::lastSubmitUs, NmPort::monotonicUs(), __ATOMIC_RELEASE);
}

extern "C" bool gaokun_perproc_active(void);
extern "C" bool gaokun_perproc_active(void) {
    const uint64_t last = __atomic_load_n(&perproc::lastSubmitUs, __ATOMIC_ACQUIRE);
    return GaokunPanelMode::perProcSubmitActive(last, NmPort::monotonicUs());
}

extern "C" IOReturn gaokun_write_ttbr0(uint64_t ttbr0);
extern "C" IOReturn gaokun_write_ttbr0(uint64_t ttbr0) {
    auto *s = desktop;
    if (!s || !s->device || !s->smmu.stateHandle()->context_offset) return kIOReturnNotReady;
    ArmSmmu4KProgramResult r{};
    const auto st = ArmSmmu4KWriteContextTtbr0(&s->device->lease.io,
        s->smmu.stateHandle()->context_offset, ttbr0, &r);
    return st == ArmSmmu4KSuccess ? kIOReturnSuccess : kIOReturnIOError;
}

extern "C" IOReturn gaokun_read_ttbr0(uint64_t *out);
extern "C" IOReturn gaokun_read_ttbr0(uint64_t *out) {
    if (!out) return kIOReturnBadArgument;
    *out = 0;
    auto *s = desktop;
    if (!s || !s->device || !s->smmu.stateHandle()->context_offset) return kIOReturnNotReady;
    const auto &io = s->device->lease.io;
    const size_t off = size_t(s->smmu.stateHandle()->context_offset);
    uint32_t lo = 0, hi = 0;
    if (io.read32(io.cookie, off + 0x20, &lo) || io.read32(io.cookie, off + 0x24, &hi))
        return kIOReturnIOError;
    *out = uint64_t(lo) | (uint64_t(hi) << 32);
    return kIOReturnSuccess;
}

extern "C" IOReturn gaokun_create_process_vm(void **outHandle, NativeAdrenoVm **outVm);
extern "C" IOReturn gaokun_create_process_vm(void **outHandle, NativeAdrenoVm **outVm) {
    if (!outHandle || !outVm) return kIOReturnBadArgument;
    *outHandle = nullptr;
    *outVm = nullptr;
    auto *s = desktop;
    if (!s || !s->device || !s->smmu.configHandle()->ttbr0_switched ||
        !perproc::savedCpCount)
        return kIOReturnNotReady;

    const unsigned asid = perproc::allocAsid();
    if (!asid) return kIOReturnNoResources;

    auto *p = new perproc::ProcessVm;
    if (!p) {
        perproc::freeAsid(asid);
        return kIOReturnNoMemory;
    }

    const auto limit = desktopLimit(*s->device);
    IOReturn rc = NativeAdrenoPrepareSmmuMemory(&p->tables, 34, 36, 0, limit,
        0, size_t(limit / 4096), &p->arena, &p->state, &p->visibility);
    if (!rc) {
        p->config = *s->smmu.configHandle();
        p->config.lower = &p->arena.config;
        p->config.lower_tables = &p->state.tables;
        p->config.asid = asid;
        p->config.ttbr0_switched = 1;
        p->state.detached = 1;
        p->state.context_offset = s->smmu.stateHandle()->context_offset;
        NativeAdrenoVmRegion lower{&p->tables, &p->arena, &p->state};
        p->vm.keepStreamsOnFailure();
        rc = p->vm.attach(&s->device->lease.io, &p->config, &s->device->bank[0].state,
                          &lower, nullptr, 131072, 262144);
        if (!rc) {
            p->attached = true;
            (void)p->vm.prepareCacheIndex();
        }
    }
    if (!rc) rc = p->vm.installCp(perproc::savedCpFixed, perproc::savedCpCount);
    if (rc) {
        if (!p->vm.poisoned()) {
            bool clean = true;
            if (p->attached) {
                (void)p->vm.removeCp();
                if (p->vm.detach()) clean = false;
            }
            if (clean && !p->tables.release()) {
                perproc::freeAsid(asid);
                delete p;
                return rc;
            }
        }
        return rc;
    }

    p->asid = asid;
    const uint32_t live = __atomic_add_fetch(&perproc::liveVms, 1u, __ATOMIC_RELEASE);
    gaokun_gpu_log("GKPT createVm asid=%u live=%u ttbr=%llx",
                   asid, live, (unsigned long long)p->vm.ttbr0());
    *outHandle = p;
    *outVm = &p->vm;
    return kIOReturnSuccess;
}

extern "C" IOReturn gaokun_destroy_process_vm(void *handle);
extern "C" IOReturn gaokun_destroy_process_vm(void *handle) {
    auto *p = static_cast<perproc::ProcessVm *>(handle);
    if (!p || !p->attached) return kIOReturnBadArgument;
    if (p->vm.poisoned()) {
        // Poisoned process VM stays quarantined (never free its tables or reuse its ASID).
        gaokun_gpu_log("GKPT quarantine poisoned VM asid=%u", p->asid);
        return kIOReturnSuccess;
    }
    IOReturn rc = p->vm.removeCp();
    if (!rc) rc = p->vm.invalidateAsid();
    if (!rc) rc = p->vm.detach();
    if (!rc) {
        p->attached = false;
        rc = p->tables.release();
    }
    if (rc) return rc;
    const unsigned asid = p->asid;
    perproc::freeAsid(asid);
    uint32_t live = __atomic_load_n(&perproc::liveVms, __ATOMIC_ACQUIRE);
    if (live) live = __atomic_sub_fetch(&perproc::liveVms, 1u, __ATOMIC_RELEASE);
    gaokun_gpu_log("GKPT destroyVm asid=%u live=%u", asid, live);
    delete p;
    return kIOReturnSuccess;
}

extern "C" void gaokun_quarantine_process_vm(void *handle);
extern "C" void gaokun_quarantine_process_vm(void *handle) {
    auto *p = static_cast<perproc::ProcessVm *>(handle);
    if (!p || !p->attached) return;
    // TTBR0 switch-back or fence wait failed: retain tables & ASID permanently
    // so an IFPC exit or in-flight SQE walk can never UAF freed page tables.
    gaokun_gpu_log("GKPT quarantine unswitched VM asid=%u", p->asid);
}

namespace perproc {

static void initPerProc(Desktop &s, Device &d, const NativeAdrenoRingClock &clock) {
    unsigned req = 0;
    if (!PE_parse_boot_argn("gpu-ttbr", &req, sizeof(req)) || (req != 1u && req != 2u))
        return;
    if (!s.smmu.stateHandle()->context_offset || !savedCpCount) {
        gaokun_gpu_log("GKPT disabled: missing context_offset or CP ranges");
        return;
    }
    s.smmu.configHandle()->ttbr0_switched = 1;
    d.bank[0].ctx.ttbr0_switched = 1;

    if (req == 1u) {
        __atomic_store_n(&ttbrMode, 1u, __ATOMIC_RELEASE);
        gaokun_gpu_log("GKPT mode=1 (CPU idle TTBR0 switch)");
        return;
    }

    // req == 2: verify hardware CP_SMMU_TABLE_UPDATE with a real detached probe VM!
    void *h = nullptr;
    NativeAdrenoVm *pvm = nullptr;
    IOReturn rc = gaokun_create_process_vm(&h, &pvm);
    bool cpOk = false;
    uint64_t hwTtbr = 0;
    if (!rc && pvm && s.ring && !s.ring->poisoned()) {
        const uint64_t want = pvm->ttbr0();
        const uint64_t kern = s.vm.ttbr0();
        s.ring->useTable(want);
        const uint32_t nop = 0x70108000u; // Type7 CP_NOP (0 payload words)
        uint32_t fence = 0;
        rc = s.ring->submitFramed(&nop, 1, &fence);
        if (!rc) {
            const auto wst = s.ring->wait(fence, &clock, 500000, nullptr);
            if (wst == NativeAdrenoRingFenceComplete) {
                if (!gaokun_read_ttbr0(&hwTtbr) && hwTtbr == want) cpOk = true;
            }
        }
        // Switch back to kernel/WindowServer table before destroying probe VM.
        if (cpOk) {
            s.ring->useTable(kern);
            uint32_t backFence = 0;
            if (!s.ring->submitFramed(&nop, 1, &backFence))
                (void)s.ring->wait(backFence, &clock, 500000, nullptr);
        } else {
            (void)gaokun_write_ttbr0(kern);
            s.ring->tableInstalled(kern);
        }
        (void)gaokun_destroy_process_vm(h);
    }
    const unsigned chosen = cpOk ? 2u : 1u;
    __atomic_store_n(&ttbrMode, chosen, __ATOMIC_RELEASE);
    gaokun_gpu_log("GKPT checkCpSwitch=%s hw=%llx -> gpu-ttbr=%u",
                   cpOk ? "PASS" : "FALLBACK", (unsigned long long)hwTtbr, chosen);
}

} // namespace perproc
