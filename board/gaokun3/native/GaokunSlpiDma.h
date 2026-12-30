// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP SLPI FastRPC compute-cb@1 (SID 0x0521, apps_smmu CB 104) isolated
// Stage-1 4 KiB DMA domain. Mirrors GaokunAdspDma.h: maps ONLY a single pinned
// 64 KiB non-executable WC buffer at IOVA 0x10000000 (DSP addr 0x110000000)
// via ArmSmmu4K, coordinated with Iris (CB101/102) and ADSP (CB103) under
// gaokun::mediaRoutes. Never uses S2-bypass.
#pragma once

#include "GaokunVideoDma.h"
#include "IrisStreams.h"

namespace gaokun::slpi {

struct SlpiMapResult {
    uint32_t phase = 0U;
    uint32_t slot = video::kSmmuGroups;
    uint32_t leaves = 0U;
    uint32_t fault = 0U;
    // Survey diagnostics captured on every acquireSlpiDma() call so any
    // SMMU rejection is immediately self-diagnosing in kern.gaokun_slpi_info.
    uint32_t diagFlags = 0U; // bit0=audit.ok, bit1=globalPolicy, bit2=complete, bit3=available
    uint32_t diagMatches = 0U;
    uint32_t diagUsers = 0U;
    uint32_t diagNested = 0U;
    uint32_t diagAttr = 0U;
    uint32_t diagAttr2 = 0U;
    uint32_t diagMatchSmr = 0U;
    uint32_t diagMatchS2cr = 0U;
    bool retained = false;
    bool restored = false;
};

struct SlpiDma {
    // sc8280xp.dtsi: remoteproc_slpi -> fastrpc -> compute-cb@1 { reg = <1>; iommus = <&apps_smmu 0x0521 0x0>; }
    static constexpr uint32_t sid = 0x0521U;
    // CB104 sits immediately adjacent to the proven NS Stage-1 idle banks
    // (CB100 Cover, CB101/102 Iris, CB103 ADSP; CB105..119 UsbStore, CB120+ firmware).
    static constexpr uint32_t bank = 104U;
    static constexpr uint32_t iova = 0x10000000U;
    static constexpr uint64_t address = (uint64_t(sid & 15U) << 32) | iova; // 0x110000000ULL
    static constexpr uint32_t bytes = 16U * 4096U; // 64 KiB (4 x 16 KiB XNU pages = 16 x 4 KiB leaves)
    static constexpr uint32_t pool = 16384U;       // 16 KiB table pool (L1 + L2 + L3 = 3 x 4 KiB pages)
    static constexpr uint32_t context = video::kAperture / 2U + bank * video::kPage;
    static constexpr uint32_t attr = video::kPage + 4U * bank;
    static constexpr uint32_t budget = 100000U;

    static_assert(bank != video::kVideoBank &&
                  bank != video::kVideoFwCandidate &&
                  bank != video::kVideoFwBank &&
                  bank != video::kArpBank &&
                  bank != 100U &&
                  bank != 103U &&
                  bank < video::kSmmuBanks);
    static_assert((sid & 15U) == 1U && address == 0x110000000ULL);

    static bool available(const video::StreamSurvey &s) {
        return s.complete && s.sid == sid && s.bank == bank && !s.matches &&
               !s.users && !s.nested && s.attr == video::kFault && !s.attr2;
    }

    static bool allows(unsigned slot, uint32_t old, size_t off, uint32_t value) {
        if (slot >= video::kSmmuGroups || (old && old != video::kFault)) return false;
        if (off == 0x800U + 4U * slot) return !value || value == (0x80000000U | sid);
        if (off == 0xc00U + 4U * slot) return value == video::kFault || value == bank || value == old;
        return false;
    }

    const ArmSmmu4KIo &io;
    SlpiMapResult &r;
    uint64_t *cpu = nullptr;
    uint64_t tablePa = 0ULL;
    uint64_t dataPa = 0ULL;
    ArmSmmu4KConfig lower{};
    ArmSmmu4KResult result{};
    ArmSmmu4KContextConfig config{};
    ArmSmmu4KStreamState streams{};
    uint32_t saved = 0U;
    uint32_t policy = 0U;
    bool armed = false;
    bool programmed = false;

    uint32_t read(size_t off) const {
        uint32_t value = 0U;
        return io.read32(io.cookie, off, &value) ? UINT32_MAX : value;
    }

    bool put(size_t off, uint32_t value) const {
        return !io.write32(io.cookie, off, value) && !io.barrier(io.cookie) && read(off) == value;
    }

    bool stable() const {
        if (read(0U) != policy || read(0x48U) != 0U) return false;
        for (unsigned i = 0U; i < video::kSmmuBanks; ++i) {
            const uint32_t c = read(0x1000U + i * 4U);
            if (c == UINT32_MAX || (((c >> 16) & 3U) == 3U && ((c >> 8) & 255U) == bank)) {
                return false;
            }
        }
        return true;
    }

    bool healthy() {
        ArmSmmu4KProgramResult verified{};
        r.fault = read(context + 0x58U);
        return !(r.fault & video::kContextFaults) && stable() &&
               !ArmSmmu4KObserveOwnedContext(&io, bank, &config, &verified);
    }

    bool build() {
        constexpr uint64_t limit = 1ULL << 36;
        if (!cpu || !tablePa || !dataPa || ((tablePa | dataPa) & 0x3fffULL) ||
            tablePa > limit - pool || dataPa > limit - bytes ||
            (tablePa < dataPa + bytes && dataPa < tablePa + pool)) {
            return false;
        }
        lower = {32U, 36U, tablePa, bytes / video::kPage};
        // Non-executable RW WC range matching PinnedDma WC pages (attr_index=0 -> 0x44 NC, outer shareable).
        const ArmSmmu4KRange range{iova, dataPa, bytes, ArmSmmu4KRead | ArmSmmu4KWrite, 0U, 2U};
        if (ArmSmmu4KBuild(&lower, &range, 1U, cpu, pool / video::kPage, &result) != ArmSmmu4KSuccess) {
            return false;
        }
        r.leaves = static_cast<uint32_t>(result.leaf_pages);
        if (r.leaves != bytes / video::kPage || result.table_pages != 3U ||
            result.mair != 0xff44ULL || io.barrier(io.cookie)) {
            return false;
        }
        config = {};
        config.lower = &lower;
        config.lower_tables = &result;
        config.asid = bank;
        return true;
    }

    bool close() {
        if (r.retained || streams.poisoned || !stable()) {
            r.restored = false;
            r.retained = true;
            return false;
        }
        ArmSmmu4KStreamResult checked{};
        if (streams.attached &&
            (!healthy() ||
             ArmSmmu4KObserveStreams(&io, &streams, &config, &checked) ||
             ArmSmmu4KFaultStreams(&io, &streams, &checked))) {
            r.restored = false;
            r.retained = true;
            return false;
        }
        if (programmed) {
            ArmSmmu4KProgramResult off{};
            if (!healthy() ||
                ArmSmmu4KDisableOwnedContext(&io, bank, &config, budget, &off) ||
                off.must_retain_tables || !off.disabled_verified ||
                (read(context) & 1U) ||
                !put(attr, video::kFault) || !put(attr + 0x800U, 0U)) {
                r.restored = false;
                r.retained = true;
                return false;
            }
            programmed = false;
        }
        if (armed) {
            const uint32_t at = 4U * r.slot;
            const uint32_t match = read(0x800U + at);
            if (read(0xc00U + at) != video::kFault ||
                (match && (match != (0x80000000U | sid) || !put(0x800U + at, 0U))) ||
                !put(0xc00U + at, saved)) {
                r.restored = false;
                r.retained = true;
                return false;
            }
            armed = false;
        }
        const bool ok = (read(attr) == video::kFault && read(attr + 0x800U) == 0U && stable());
        r.restored = ok;
        if (!ok) r.retained = true;
        return ok;
    }

    // Activate CB104 + SID 0x0521 under gaokun::mediaRoutes. On any partial
    // failure rolls back cleanly before returning; sets r.retained if teardown fails.
    int open(const video::StreamSurvey &s, uint32_t cr0, uint32_t slot, uint32_t original) {
        if (r.phase || r.retained) return -1;
        r.phase = 1U;
        if (!available(s) || !video::globalPolicy(cr0) || slot >= video::kSmmuGroups) return -2;
        r.slot = slot;
        policy = cr0;
        saved = original;
        const uint32_t at = 4U * slot;
        if (read(0xc00U + at) != saved || !stable() || read(0x800U + at) != 0U ||
            (saved && saved != video::kFault) ||
            read(attr) != video::kFault || read(attr + 0x800U) != 0U ||
            (read(context) & 1U) || (read(context + 0x58U) & video::kContextFaults)) {
            return -3;
        }
        if (!build()) return -4;

        r.phase = 2U;
        if (read(0x800U + at) != 0U || read(0xc00U + at) != saved || !stable()) return -5;
        armed = true;
        if (!put(0xc00U + at, video::kFault)) {
            (void)close();
            return -6;
        }
        ArmSmmu4KStream stream{slot, sid};
        ArmSmmu4KStreamResult sr{};
        if (ArmSmmu4KCheckFaultedStreams(&io, &stream, 1U, bank, &sr)) {
            (void)close();
            return -7;
        }
        r.phase = 3U;
        ArmSmmu4KProgramResult pr{};
        if (ArmSmmu4KProgramDisabledContext(&io, bank, &config, budget, &pr)) {
            r.retained = pr.writes || pr.must_retain_tables;
            if (!r.retained) (void)close();
            return -8;
        }
        programmed = true;
        r.phase = 4U;
        if (!healthy() ||
            ArmSmmu4KAttachStreams(&io, &streams, &stream, 1U, bank, &config, &sr) ||
            ArmSmmu4KObserveStreams(&io, &streams, &config, &sr)) {
            (void)close();
            return -9;
        }
        r.phase = 5U;
        return 0;
    }
};

// Kernel single-TU entry points implemented in GaokunVideoDma.cpp (sharing MediaRoutes + PinnedDma).
int acquireSlpiDma(uint8_t **outVa, uint64_t *outDspAddr, SlpiMapResult &r);
bool releaseSlpiDma(SlpiMapResult &r);

} // namespace gaokun::slpi
