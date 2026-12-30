// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding SC8280XP CDSP0 (remoteproc_nsp0) isolated Stage-1 4 KiB
// dynamic multi-buffer SMMU-500 domain & masked-SMR (0x0420) stream binder.
//
// Builds directly on UniXNU's ArmSmmu4KProgram + ArmSmmu4KLive kits,
// GaokunCdspIova.h ([0x10000000, 0xf0000000), 16 KiB aligned, (cb_reg<<32)|iova),
// and GaokunCdspDma.h (masked-SMR 0x0420 overlap guard, CB105..112 pool).
//
// Zero kernel headers — host-tested under ASan+UBSan in tests/cdsp_dma_host.cpp
// and instantiated for real apps_smmu@15000000 hardware in GaokunVideoDma.cpp.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "ArmSmmu4KLive.h"
#include "GaokunCdspDma.h"
#include "GaokunCdspIova.h"

namespace gaokun::cdsp {

constexpr uint32_t kSmmuAperture    = 1U << 20;
constexpr uint32_t kSmmuPage        = 4096U;
constexpr uint32_t kSmmuPollBudget  = 100000U;
constexpr uint32_t kSmmuOutputBits  = 36U; // SC8280XP ID2.OAS == 1 (36-bit PA)
constexpr uint32_t kSmmuExpectedCr0Mask = 0xfff0ffffU;
constexpr uint32_t kSmmuExpectedCr0Val  = 0x00200406U;
constexpr uint32_t kSmmuExpectedId0 = 0x7c017ed4U;
constexpr uint32_t kSmmuExpectedId1 = 0x6000007fU;
constexpr uint32_t kSmmuExpectedId2 = 0x00005111U;
constexpr size_t   kMaxCdspBanks    = kCdspBankLast - kCdspBankFirst + 1U; // 8 (CB105..112)

constexpr bool smmuGlobalPolicy(uint32_t cr0) {
    return (cr0 & kSmmuExpectedCr0Mask) == kSmmuExpectedCr0Val;
}

constexpr uint32_t cdspContextOffset(uint32_t bank) {
    return kSmmuAperture / 2U + bank * kSmmuPage;
}

constexpr uint32_t cdspAttrOffset(uint32_t bank) {
    return kSmmuPage + 4U * bank;
}

// Narrow 64-bit TLBIVAL write-gate for a CDSP compute bank.
// Bits 63:48 carry ASID (== bank), bits 43:0 carry 4 KiB page number strictly
// inside [GAOKUN_CDSP_IOVA_MIN, GAOKUN_CDSP_IOVA_MAX_EXCL).
constexpr bool ownsCdspTlbival(uint32_t bank, size_t off, uint64_t val) {
    if (!isCdspCandidateBank(bank)) return false;
    if (off != static_cast<size_t>(cdspContextOffset(bank)) + 0x620U) return false;
    if ((val >> 48) != bank) return false;
    const uint64_t page = val & UINT64_C(0x0000ffffffffffff);
    return page >= (uint64_t(GAOKUN_CDSP_IOVA_MIN) >> 12) &&
           page < (uint64_t(GAOKUN_CDSP_IOVA_MAX_EXCL) >> 12);
}

struct CdspPhysSegment {
    uint64_t physical = 0ULL; // 4 KiB aligned PA (< 1<<36)
    uint64_t bytes    = 0ULL; // 4 KiB aligned, non-zero
};

struct CdspDomainMemory {
    void *cookie = nullptr;
    void *(*alloc)(void *cookie, size_t bytes) = nullptr;
    void (*free)(void *cookie, void *ptr, size_t bytes) = nullptr;
};

struct CdspBankReport {
    uint32_t phase      = 0U;
    uint32_t cbReg      = 0U;
    uint32_t bank       = kSmmuBanks;
    uint32_t slot       = kSmmuGroups;
    uint32_t smrValue   = 0U;
    uint32_t fault      = 0U;
    uint32_t gfsr       = 0U;
    uint32_t lastStatus = 0U;
    bool     attached   = false;
    bool     retained   = false;
    bool     restored   = false;
};

// Dynamic Stage-1 4 KiB SMMU domain for one SC8280XP CDSP0 compute-cb@<cbReg>
// bound to one masked SMR (mask 0x0420) and one physical bank in CB105..112.
class CdspSmmuDomain {
public:
    CdspDomainMemory        mem{};
    ArmSmmu4KIo             io{};
    ArmSmmu4KLiveArena      arena{};
    ArmSmmu4KLiveState      state{};
    ArmSmmu4KLiveVisibility visibility{};
    ArmSmmu4KContextConfig  context{};
    IovaAllocator<256U>     iova{};

    uint32_t cbReg      = 0U;
    uint32_t bank       = kSmmuBanks;
    uint32_t slot       = kSmmuGroups;
    uint32_t smrValue   = 0U;
    uint32_t priorS2cr  = 0U;
    uint32_t policyCr0  = 0U;

    bool prepared       = false;
    bool armed          = false;
    bool programmed     = false;
    bool streamAttached = false;
    bool poisoned       = false;
    bool retained       = false;

    ArmSmmu4KRange *ranges         = nullptr;
    size_t          rangeCount     = 0U;
    size_t          rangeCap       = 0U;
    ArmSmmu4KRange *changes        = nullptr;
    size_t          changeCap      = 0U;
    ArmSmmu4KStatus lastStatus     = ArmSmmu4KSuccess;

    uint32_t rd32(size_t off) const {
        uint32_t v = 0U;
        return (io.read32 && io.read32(io.cookie, off, &v) == 0) ? v : UINT32_MAX;
    }

    bool wr32(size_t off, uint32_t val) const {
        return io.write32 && io.barrier &&
               io.write32(io.cookie, off, val) == 0 &&
               io.barrier(io.cookie) == 0 &&
               rd32(off) == val;
    }

    bool stableGlobal() const {
        if (rd32(0x000U) != policyCr0) return false;
        if (rd32(0x020U) != kSmmuExpectedId0) return false;
        if (rd32(0x048U) != 0U) return false;
        for (uint32_t b = 0U; b < kSmmuBanks; ++b) {
            const uint32_t c = rd32(0x1000U + 4U * b);
            if (c == UINT32_MAX) return false;
            if (((c >> 16) & 3U) == 3U && ((c >> 8) & 0xffU) == bank) return false;
        }
        return true;
    }

    bool healthyContext(CdspBankReport &rep) const {
        if (poisoned || retained || !programmed) return false;
        rep.gfsr = rd32(0x048U);
        rep.fault = rd32(static_cast<size_t>(cdspContextOffset(bank)) + 0x58U);
        if (rep.gfsr != 0U || (rep.fault & kSmmuFaultBits) != 0U || !stableGlobal()) {
            return false;
        }
        ArmSmmu4KProgramResult obs{};
        return ArmSmmu4KObserveOwnedContext(&io, bank, &context, &obs) == ArmSmmu4KSuccess;
    }

    bool verifyMaskedStreams(bool expectAttached) const {
        if (!smrValue || slot >= kSmmuGroups || !isCdspCandidateBank(bank)) return false;
        for (uint32_t i = 0U; i < kSmmuGroups; ++i) {
            const uint32_t m = rd32(0x800U + 4U * i);
            const uint32_t r = rd32(0xc00U + 4U * i);
            if (m == UINT32_MAX || r == UINT32_MAX) return false;
            if (i == slot) {
                if (expectAttached) {
                    if (m != smrValue || r != bank) return false;
                } else {
                    if (r != kSmmuFaultAttr) return false;
                    if ((m & kSmrValidBit) && m != smrValue) return false;
                }
            } else if (m & kSmrValidBit) {
                if (((r >> 16) & 3U) == 0U && (r & 0xffU) == bank) return false;
                if (smrSetsOverlap(m, smrValue)) return false;
            }
        }
        return true;
    }

    int prepare(const CdspDomainMemory &allocMem,
                const ArmSmmu4KTablePages *pages,
                const ArmSmmu4KLiveVisibility &vis,
                uint32_t cbRegVal) {
        if (!allocMem.alloc || !allocMem.free || !pages || !pages->allocate ||
            !pages->find || !pages->overlaps || !vis.publish_table_page) {
            return -22; // -EINVAL
        }
        if (!gaokun_cdsp_valid_cb_reg(cbRegVal)) return -22;
        if (prepared || programmed) return -16; // -EBUSY

        mem = allocMem;
        visibility = vis;
        cbReg = cbRegVal;
        smrValue = encodeMaskedSmr(cbRegVal);
        if (!smrValue || !iova.init(cbRegVal)) return -22;

        uint64_t rootPa = 0ULL;
        volatile uint64_t *rootVa = nullptr;
        if (pages->allocate(pages->cookie, &rootPa, &rootVa) != 0) return -12; // -ENOMEM

        arena = {};
        arena.config.input_bits = 32U;
        arena.config.output_bits = kSmmuOutputBits;
        arena.config.table_physical = rootPa;
        arena.config.leaf_budget = GAOKUN_CDSP_IOVA_SPAN / kSmmuPage;
        arena.iova = GAOKUN_CDSP_IOVA_MIN;
        arena.bytes = GAOKUN_CDSP_IOVA_SPAN;
        arena.upper_region = 0U;
        arena.pages = pages;

        state = {};
        lastStatus = ArmSmmu4KLivePrepare(&arena, &state);
        if (lastStatus != ArmSmmu4KSuccess) return -5;

        ArmSmmu4KLiveResult auditRes{};
        lastStatus = ArmSmmu4KLiveAudit(&arena, &state, nullptr, 0U, &auditRes);
        if (lastStatus != ArmSmmu4KSuccess) return -5;
        if (visibility.publish_table_page(visibility.cookie, rootVa, kSmmuPage) != 0) return -5;

        prepared = true;
        return 0;
    }

    int open(const ArmSmmu4KIo &smmuIo, uint32_t chosenBank, uint32_t chosenSlot,
             uint32_t savedS2cr, CdspBankReport &rep) {
        rep = {};
        rep.cbReg = cbReg;
        rep.bank = chosenBank;
        rep.slot = chosenSlot;
        rep.smrValue = smrValue;
        rep.phase = 1U;

        if (!prepared || programmed || poisoned || retained) return -16;
        if (!isCdspCandidateBank(chosenBank) || chosenSlot >= kSmmuGroups || !smrValue) return -22;
        if (savedS2cr != 0U && savedS2cr != kSmmuFaultAttr) return -16;
        if (!smmuIo.read32 || !smmuIo.read64 || !smmuIo.write32 ||
            !smmuIo.write64 || !smmuIo.barrier) {
            return -22;
        }

        io = smmuIo;
        bank = chosenBank;
        slot = chosenSlot;
        priorS2cr = savedS2cr;

        const uint32_t cr0 = rd32(0x000U);
        const uint32_t id0 = rd32(0x020U);
        const uint32_t id1 = rd32(0x024U);
        const uint32_t id2 = rd32(0x028U);
        const uint32_t gfsr = rd32(0x048U);
        rep.gfsr = gfsr;
        if (!smmuGlobalPolicy(cr0) || id0 != kSmmuExpectedId0 ||
            id1 != kSmmuExpectedId1 || id2 != kSmmuExpectedId2 || gfsr != 0U) {
            return -16;
        }
        policyCr0 = cr0;

        const uint32_t attrOff = cdspAttrOffset(bank);
        const uint32_t ctxOff = cdspContextOffset(bank);
        const uint32_t smrOff = 0x800U + 4U * slot;
        const uint32_t s2crOff = 0xc00U + 4U * slot;

        if (!stableGlobal() ||
            rd32(smrOff) != 0U || rd32(s2crOff) != priorS2cr ||
            rd32(attrOff) != kSmmuFaultAttr || rd32(attrOff + 0x800U) != 0U) {
            return -16;
        }
        const uint32_t sctlr = rd32(ctxOff);
        const uint32_t fsr = rd32(ctxOff + 0x58U);
        rep.fault = fsr;
        if (sctlr == UINT32_MAX || fsr == UINT32_MAX ||
            (sctlr == 0U && fsr == 0U) || (sctlr & 1U) != 0U ||
            (fsr & kSmmuFaultBits) != 0U) {
            return -16;
        }

        // Phase 2: Reserve the SMRG slot in faulted state and verify zero overlap across all 212 SMRGs.
        rep.phase = 2U;
        armed = true;
        if (!wr32(s2crOff, kSmmuFaultAttr) || !verifyMaskedStreams(false)) {
            (void)close(rep);
            return -16;
        }

        // Phase 3: Program disabled Stage-1 context bank with empty live root table.
        rep.phase = 3U;
        context = {};
        context.lower = &arena.config;
        context.lower_tables = &state.tables;
        context.asid = bank;
        ArmSmmu4KProgramResult pr{};
        lastStatus = ArmSmmu4KProgramDisabledContext(&io, bank, &context, kSmmuPollBudget, &pr);
        rep.lastStatus = static_cast<uint32_t>(lastStatus);
        if (lastStatus != ArmSmmu4KSuccess) {
            if (pr.writes || pr.must_retain_tables) {
                poisoned = true;
                retained = true;
                rep.retained = true;
            } else {
                (void)close(rep);
            }
            return -5;
        }
        programmed = true;

        // Phase 4: Attach masked SMR (SMR[31]=1, SMR[30:16]=0x0420, SMR[14:0]=0x3180|cb_reg).
        // Write S2CR=bank BEFORE making SMR valid so no transaction sees stale S2CR.
        rep.phase = 4U;
        if (!healthyContext(rep) || !wr32(s2crOff, bank)) {
            (void)close(rep);
            return -5;
        }
        if (!wr32(smrOff, smrValue)) {
            poisoned = true;
            (void)wr32(s2crOff, kSmmuFaultAttr);
            (void)close(rep);
            return -5;
        }
        streamAttached = true;
        if (!healthyContext(rep) || !verifyMaskedStreams(true)) {
            (void)close(rep);
            return -5;
        }

        rep.attached = true;
        rep.phase = 5U;
        return 0;
    }

    int mapSegments(const CdspPhysSegment *segs, size_t segCount,
                    bool readOnly, bool coherent, uint32_t align,
                    uint32_t &iovaOut, uint64_t &dspAddrOut, uint32_t &mappedSizeOut,
                    bool executable = false) {
        iovaOut = 0U;
        dspAddrOut = 0ULL;
        mappedSizeOut = 0U;
        if (!programmed || !streamAttached || poisoned || retained) return -5;
        if (!segs || segCount == 0U) return -22;

        uint64_t total = 0ULL;
        size_t runs = 0U;
        const uint64_t physLimit = UINT64_C(1) << kSmmuOutputBits;
        for (size_t i = 0U; i < segCount; ++i) {
            const uint64_t pa = segs[i].physical;
            const uint64_t len = segs[i].bytes;
            if (len == 0U || ((pa | len) & (kSmmuPage - 1U)) != 0U) return -22;
            if (pa >= physLimit || len > physLimit - pa) return -14; // -EFAULT
            if (len > GAOKUN_CDSP_IOVA_SPAN || total > GAOKUN_CDSP_IOVA_SPAN - len) return -22;
            if (i == 0U || segs[i - 1U].physical + segs[i - 1U].bytes != pa) ++runs;
            total += len;
        }
        if (total == 0U || (total & (GAOKUN_CDSP_PAGE_ALIGN - 1U)) != 0U ||
            total > GAOKUN_CDSP_IOVA_SPAN) {
            return -22;
        }
        if (!reserve(changes, changeCap, 0U, runs) ||
            !reserve(ranges, rangeCap, rangeCount, rangeCount + runs)) {
            return -12;
        }

        uint32_t base = 0U, actualSize = 0U;
        uint64_t dsp = 0ULL;
        if (!iova.alloc(static_cast<uint32_t>(total), base, &dsp, align, &actualSize)) {
            return -12;
        }
        if (actualSize != static_cast<uint32_t>(total)) {
            (void)iova.free(base, actualSize);
            return -22;
        }

        const unsigned perms = ArmSmmu4KRead |
                               (readOnly ? 0U : ArmSmmu4KWrite) |
                               (executable ? ArmSmmu4KExecute : 0U);
        const unsigned wb = coherent ? kPteCoherentAttrIdx : kPteNonCoherentAttrIdx;
        const unsigned sh = coherent ? kPteCoherentShare : kPteNonCoherentShare;

        size_t n = 0U;
        uint64_t at = base;
        for (size_t i = 0U; i < segCount; ++i) {
            if (n > 0U && changes[n - 1U].physical + changes[n - 1U].bytes == segs[i].physical) {
                changes[n - 1U].bytes += segs[i].bytes;
            } else {
                changes[n] = {at, segs[i].physical, segs[i].bytes, perms, wb, sh};
                ++n;
            }
            at += segs[i].bytes;
        }

        const ArmSmmu4KLiveRegion lower{&arena, &state, ranges, rangeCount};
        ArmSmmu4KLiveResult lr{};
        // Use full alias-checked LiveUpdateContextBatch (not Exclusive) so any
        // mixed coherent/non-coherent physical alias is refused cleanly.
        lastStatus = ArmSmmu4KLiveUpdateContextBatch(
            &io, bank, &context, &lower, nullptr, 0U,
            &visibility, changes, n, 1U, kSmmuPollBudget, &lr);
        if (lastStatus != ArmSmmu4KSuccess) {
            // Only state.poisoned indicates a failure after modifying tables/MMIO;
            // pre-write refusals (e.g. conflicting cache alias or OOM) leave the
            // domain consistent so the IOVA reservation can be returned cleanly.
            if (state.poisoned) {
                poisoned = true;
                retained = true;
            } else {
                (void)iova.free(base, actualSize);
            }
            return statusToErrno(lastStatus);
        }

        const size_t pos = lowerBound(base);
        if (pos < rangeCount) {
            memmove(ranges + pos + n, ranges + pos, (rangeCount - pos) * sizeof(*ranges));
        }
        memcpy(ranges + pos, changes, n * sizeof(*ranges));
        rangeCount += n;

        iovaOut = base;
        dspAddrOut = dsp;
        mappedSizeOut = actualSize;
        return 0;
    }

    int unmapIova(uint32_t baseIova, uint32_t bytes) {
        if (!programmed || !streamAttached || poisoned || retained) return -5;
        if (!gaokun_cdsp_valid_iova_range(baseIova, bytes)) return -22;

        const size_t first = lowerBound(baseIova);
        size_t last = first;
        uint64_t covered = 0ULL;
        while (last < rangeCount &&
               ranges[last].iova == uint64_t(baseIova) + covered &&
               covered < bytes) {
            covered += ranges[last].bytes;
            ++last;
        }
        if (last == first || covered != bytes) return -22;

        const size_t n = last - first;
        if (!reserve(changes, changeCap, 0U, n)) return -12;
        memcpy(changes, ranges + first, n * sizeof(*changes));

        const ArmSmmu4KLiveRegion lower{&arena, &state, ranges, rangeCount};
        ArmSmmu4KLiveResult lr{};
        lastStatus = ArmSmmu4KLiveUpdateContextBatch(
            &io, bank, &context, &lower, nullptr, 0U,
            &visibility, changes, n, 0U, kSmmuPollBudget, &lr);
        if (lastStatus != ArmSmmu4KSuccess) {
            poisoned = true;
            retained = true;
            return statusToErrno(lastStatus);
        }

        if (last < rangeCount) {
            memmove(ranges + first, ranges + last, (rangeCount - last) * sizeof(*ranges));
        }
        rangeCount -= n;
        if (!iova.free(baseIova, bytes)) {
            poisoned = true;
            retained = true;
            return -5;
        }
        return 0;
    }

    // Irreversibly quarantine this bank (e.g. after FastRPC timeout where CDSP
    // may still hold IOVA references). Never unmaps, disables, or frees memory.
    void markQuarantined(CdspBankReport &rep) {
        poisoned = true;
        retained = true;
        rep.retained = true;
        rep.restored = false;
    }

    bool close(CdspBankReport &rep) {
        rep.cbReg = cbReg;
        rep.bank = bank;
        rep.slot = slot;
        rep.smrValue = smrValue;
        if (retained || poisoned || state.poisoned || rangeCount != 0U || !stableGlobal()) {
            retained = true;
            rep.retained = true;
            rep.restored = false;
            return false;
        }
        const uint32_t smrOff = 0x800U + 4U * slot;
        const uint32_t s2crOff = 0xc00U + 4U * slot;
        const uint32_t attrOff = cdspAttrOffset(bank);
        const uint32_t ctxOff = cdspContextOffset(bank);

        if (streamAttached) {
            if (!healthyContext(rep) || !verifyMaskedStreams(true)) {
                retained = true;
                rep.retained = true;
                rep.restored = false;
                return false;
            }
            // Stop translation FIRST (S2CR = FAULT), then clear SMR valid bit!
            if (!wr32(s2crOff, kSmmuFaultAttr) || !wr32(smrOff, 0U)) {
                poisoned = true;
                retained = true;
                rep.retained = true;
                rep.restored = false;
                return false;
            }
            streamAttached = false;
        }

        if (programmed) {
            ArmSmmu4KProgramResult offRes{};
            if (!healthyContext(rep) ||
                ArmSmmu4KDisableOwnedContext(&io, bank, &context, kSmmuPollBudget, &offRes) != ArmSmmu4KSuccess ||
                offRes.must_retain_tables || !offRes.disabled_verified ||
                (rd32(ctxOff) & 1U) != 0U ||
                !wr32(attrOff, kSmmuFaultAttr) || !wr32(attrOff + 0x800U, 0U)) {
                poisoned = true;
                retained = true;
                rep.retained = true;
                rep.restored = false;
                return false;
            }
            programmed = false;
        }

        if (armed) {
            const uint32_t curSmr = rd32(smrOff);
            if (rd32(s2crOff) != kSmmuFaultAttr ||
                (curSmr != 0U && (curSmr != smrValue || !wr32(smrOff, 0U))) ||
                !wr32(s2crOff, priorS2cr)) {
                poisoned = true;
                retained = true;
                rep.retained = true;
                rep.restored = false;
                return false;
            }
            armed = false;
        }

        const bool ok = (rd32(attrOff) == kSmmuFaultAttr &&
                         rd32(attrOff + 0x800U) == 0U &&
                         stableGlobal());
        rep.attached = false;
        rep.restored = ok;
        rep.retained = !ok;
        if (!ok) retained = true;
        return ok;
    }

    void freeHostMeta() {
        if (mem.free) {
            if (ranges) mem.free(mem.cookie, ranges, rangeCap * sizeof(*ranges));
            if (changes) mem.free(mem.cookie, changes, changeCap * sizeof(*changes));
        }
        ranges = nullptr;
        changes = nullptr;
        rangeCount = 0U;
        rangeCap = 0U;
        changeCap = 0U;
    }

private:
    static int statusToErrno(ArmSmmu4KStatus s) {
        switch (s) {
        case ArmSmmu4KSuccess: return 0;
        case ArmSmmu4KCapacity:
        case ArmSmmu4KBudget: return -12; // -ENOMEM
        case ArmSmmu4KTimeout: return -60; // -ETIMEDOUT
        case ArmSmmu4KBusy: return -16; // -EBUSY
        case ArmSmmu4KIoError:
        case ArmSmmu4KFault:
        case ArmSmmu4KStateMismatch: return -5; // -EIO
        default: return -22; // -EINVAL
        }
    }

    size_t lowerBound(uint64_t keyIova) const {
        size_t lo = 0U, hi = rangeCount;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2U;
            if (ranges[mid].iova < keyIova) lo = mid + 1U;
            else hi = mid;
        }
        return lo;
    }

    bool reserve(ArmSmmu4KRange *&arr, size_t &cap, size_t used, size_t want) {
        if (want <= cap) return true;
        if (!mem.alloc || !mem.free) return false;
        size_t next = cap ? cap : 64U;
        while (next < want) {
            if (next > (SIZE_MAX / 2U) / sizeof(*arr)) return false;
            next *= 2U;
        }
        auto *buf = static_cast<ArmSmmu4KRange *>(mem.alloc(mem.cookie, next * sizeof(*arr)));
        if (!buf) return false;
        if (used > 0U && arr) memcpy(buf, arr, used * sizeof(*arr));
        if (arr) mem.free(mem.cookie, arr, cap * sizeof(*arr));
        arr = buf;
        cap = next;
        return true;
    }
};

#ifdef KERNEL
} // namespace gaokun::cdsp

class IOMemoryDescriptor;

namespace gaokun::cdsp {

struct CdspBankInfo {
    uint32_t handle    = 0U; // 1..kMaxCdspBanks
    uint32_t cbReg     = 0U;
    uint32_t bank      = kSmmuBanks;
    uint32_t slot      = kSmmuGroups;
    uint32_t sid       = 0U;
    bool     coherent  = true;
};

struct CdspPoolSurvey {
    bool     ok            = false;
    uint32_t freeSmrCount  = 0U;
    uint32_t freeBankCount = 0U;
    uint32_t firstFreeBank = kSmmuBanks;
    uint32_t overlapSmr    = 0U;
    uint32_t status        = 0U;
};

struct CdspBankFault {
    uint32_t fsr    = 0U;
    uint32_t fsynr0 = 0U;
    uint32_t gfsr   = 0U;
    uint32_t bank   = 0U;
    uint64_t far    = 0ULL;
};

// Kernel single-TU entry points implemented in GaokunVideoDma.cpp (sharing
// gaokun::mediaRoutes, TablePages, and ArmSmmu4KLive with Iris/ADSP/SLPI).
int  surveyCdspPool(uint32_t cbReg, CdspPoolSurvey &out);
int  acquireComputeBank(uint32_t cbReg, CdspBankInfo &out, CdspBankReport &rep);
int  mapComputeDescriptor(uint32_t handle, IOMemoryDescriptor *mem,
                          uint64_t offset, uint64_t length,
                          bool readOnly, bool forceNonCoherent,
                          uint32_t align,
                          uint32_t &iovaOut, uint64_t &dspAddrOut,
                          uint32_t &mappedSizeOut, bool &coherentOut,
                          bool executable = false);
int  unmapComputeIova(uint32_t handle, uint32_t iova, uint32_t mappedSize);
void quarantineComputeBank(uint32_t handle, CdspBankReport &rep);
bool releaseComputeBank(uint32_t handle, CdspBankReport &rep);
uint32_t readComputeBankFsr(uint32_t handle);
bool readComputeBankFault(uint32_t handle, CdspBankFault &out);
bool snapshotAnyCdspFault(CdspBankFault &out);

#endif // KERNEL

} // namespace gaokun::cdsp
