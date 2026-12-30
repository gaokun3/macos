// SPDX-License-Identifier: BSD-2-Clause-Patent
// Linux rpmh-rsc.c and bcm-voter.c, SC8280XP DRV2. Active requests only.
// The platform owns interrupt routing and cleanup after any uncertain command.
#include "GaokunRsc.h"
#include "GaokunGmuBw.h"
#include "Profile.inc"
#if GK3_MAIN
#include "GaokunBcmPlan.h"
#endif

namespace gaokun {
namespace {
constexpr size_t tcsBase = 0xd00;
constexpr uint32_t response = (1u << 16) | (1u << 8);
constexpr uint32_t bcmMax = 0x3fff;
uint32_t larger(uint32_t a, uint32_t b) { return a > b ? a : b; }
bool valid(const RscLease &l, const Power &p) {
    if (!l.exclusive || !l.known || l.tcs > 1 ||
        p.gpu_hz != gpu_hz[1] || p.gmu_hz != gmu_hz[1] || p.peak_kbps != gpu_peak[1] ||
        p.bcm[0].address != MC0 || p.bcm[1].address != SH0 || p.bcm[2].address != ACV ||
        p.bcm[2].peak != 8 || p.gfx_index != 1 || p.cx_index != 2 || p.mx_index != 2)
        return false;
    if (l.gfx >= gfxCount || l.cx >= cxCount || l.mx >= mxCount) return false;
    for (unsigned i = 0; i < 3; ++i)
        if (!p.bcm[i].peak ||
            (l.average[i] | l.peak[i] | p.bcm[i].peak) > bcmMax)
            return false;
    return true;
}

int send(Rsc &r, const uint32_t (&addr)[3], const uint32_t (&data)[3]) {
    auto &io = r.io;
    auto read = [&](size_t off, uint32_t &v) {
        return !r.healthy(r.cookie) && !io.read32(io.cookie, off, &v) &&
               !io.barrier(io.cookie) && v != UINT32_MAX;
    };
    auto write = [&](size_t off, uint32_t value, bool verify) {
        uint32_t seen = 0;
        return !r.healthy(r.cookie) && !io.write32(io.cookie, off, value) &&
               !io.barrier(io.cookie) && (!verify || (read(off, seen) && value == seen));
    };
    uint32_t id = 0, cfg = 0;
    if (!read(0, id) || !read(12, cfg)) return -42;
    if (!supportsAppsRsc(id,cfg) || (r.drvId && r.drvId!=id)) return -43;
    if (r.lease.drvId && r.lease.drvId!=id) return -56;
    r.drvId = id;
    const QcomRscLayout layout = qcom_rsc_layout(id);
    const unsigned slot = r.lease.tcs, mask = 1u << slot;
    // The two active slots share one address space. Never erase stale events
    // or interfere with commands left in flight by another client.
    uint32_t enabled = 0;
    if (!read(tcsBase, enabled) ||
        !read(tcsBase + layout.irq_status, r.irq) || (r.irq & 3)) return -44;
    for (unsigned t = 0; t < 2; t++) {
        size_t base = tcsBase + t * layout.tcs_stride;
        uint32_t idle = 0, commands = 0, ctrl = 0;
        if (!read(base + layout.status, idle) || !idle ||
            !read(base + layout.cmd_enable, commands) || commands ||
            !read(base + layout.control, ctrl) || (t == slot && ctrl)) return -45;
    }
    // Unmask only this active TCS in the RSC. The distributor line
    // remains reserved and disabled, so the completion is consumed here.
    if (!(enabled&mask) && !write(tcsBase,enabled|mask,true)) return -57;
    QcomRpmhWrite words[15]{};
    const unsigned n = qcom_rpmh_active_request(&layout, slot, addr, data, 3, words, 15);
    if (n != 15) return -46;
    for (unsigned i = 0; i < n; ++i) {
        const auto &w = words[i];
        const bool clear = w.offset == layout.irq_clear;
        if (!write(tcsBase + w.offset, w.value, !clear && i + 1 != n)) return -47;
        if (clear && (!read(tcsBase + layout.irq_status, r.irq) || (r.irq & mask))) return -48;
    }
    uint64_t begin = 0;
    if (r.nowUs(r.cookie, &begin)) return -49;
    for (unsigned poll = 0; ; ++poll) {
        uint64_t now = 0;
        if (!read(tcsBase + layout.irq_status, r.irq)) return -50;
        if (r.irq & mask) break;
        if (poll >= 10000 || r.nowUs(r.cookie, &now) || now < begin ||
            now - begin >= 100000 || r.waitUs(r.cookie, 10)) return -51;
    }
    // Require a fresh done IRQ and both ISSUED and COMPL on every command.
    const size_t base = tcsBase + slot * layout.tcs_stride;
    for (unsigned c = 0; c < 3; ++c) {
        const size_t status = base + c * layout.cmd_stride + layout.cmd_data + 4;
        if (!read(status, r.status[c]) || (r.status[c] & response) != response) return -52;
    }
    if (qcom_rpmh_finish(&layout, slot, words, 15) != 3) return -53;
    // Drop trigger before AMC enable, and acknowledge the owned IRQ last.
    if (!write(base + layout.control, 1u << 16, true) ||
        !write(tcsBase + words[1].offset, words[1].value, true) ||
        !write(tcsBase + words[2].offset, words[2].value, true) ||
        !write(base + layout.wait_for_cmpl, 0, true) ||
        !write(tcsBase + words[0].offset, words[0].value, false)) return -54;
    uint32_t idle = 0;
    if (!read(tcsBase + layout.irq_status, r.irq) || (r.irq & mask) ||
        !read(base + layout.status, idle) || !idle || r.healthy(r.cookie)) return -55;
    if (!(enabled&mask) && !write(tcsBase,enabled,true)) return -58;
    r.confirmed += 3;
    return 0;
}
} // namespace

#if GK3_MAIN
// Publish once, after both bandwidth batches have completed. No MMIO
// readback of old command data can reconstruct the active requests.
static bcm::Word bootBcm[6];
static unsigned bootState;

extern "C" int gaokun_bcm_check(void);
extern "C" int gaokun_bcm_check(void) {
    const unsigned state=__atomic_load_n(&bootState,__ATOMIC_ACQUIRE);
    if (state!=2) return int(state);
    bcm::Plan copy{};
    if (!bcm::mirror(bootBcm,copy)) return 3;
    return bcm::matches(bootBcm,copy) ? 6 : 4;
}
#endif

int voteRsc(Rsc &r, Vote phase, const Power &p, Grant &g) {
    const auto &l = r.lease;
    if (!valid(l, p) || r.io.register_bytes != 65536 || !r.io.read32 || !r.io.write32 ||
        !r.io.barrier || !r.healthy || !r.nowUs || !r.waitUs ||
        (phase == Vote::Rails ? r.stage != Rsc::Idle :
         phase != Vote::Bandwidth || r.stage != Rsc::RailsAck)) return -40;
    Grant agreed{};
    agreed.mx = larger(l.mx, p.mx_index);
    agreed.cx = larger(l.cx, p.cx_index);
    agreed.gfx = larger(l.gfx, p.gfx_index);
    // Dependency first. The TCS wait mask serializes dependent requests.
    uint32_t addresses[] = {mxAddress, cxAddress, gfxAddress};
    uint32_t values[] = {agreed.mx, agreed.cx, agreed.gfx};
    if (phase == Vote::Bandwidth) {
        if (g.gfx != agreed.gfx || g.mx != agreed.mx || g.cx != agreed.cx) return -41;
        for (unsigned i = 0; i < 3; ++i) {
            addresses[i] = p.bcm[i].address;
            uint32_t peak = i == 2 ? (l.peak[i] | p.bcm[i].peak) : larger(l.peak[i], p.bcm[i].peak);
            // Each resource ends its own virtual clock domain (0, 1, 15).
            values[i] = 0x60000000u | (l.average[i] << 14) | peak;
        }
        agreed.mc0 = values[0] & bcmMax;
        agreed.sh0 = values[1] & bcmMax;
        agreed.acv = values[2] & bcmMax;
        agreed.peakKbps = p.peak_kbps;
    }
    r.stage = Rsc::Sending;
    r.error = send(r, addresses, values);
    if (!r.error && phase==Vote::Bandwidth && l.drvId) {
        // SCM PAS uses MASTER_CRYPTO -> qns_a2noc_snoc -> qns_gemnoc_sf
        // -> LLCC -> EBI. MC0/SH0/ACV are already held. SN0 and SN4
        // share VCD 3, so only the second command commits that domain.
        const uint32_t scmAddr[]={SN0,SN4,CE0};
        const uint32_t scmValues[]={0x2fffffffu,0x6fffffffu,0x6fffffffu};
        r.error=send(r,scmAddr,scmValues);
#if GK3_MAIN
        unsigned expected=0;
        if (!r.error && r.confirmed==9 && r.drvId==0x20400 && l.drvId==r.drvId &&
            __atomic_compare_exchange_n(&bootState,&expected,1u,false,
                                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            for (unsigned i=0;i<3;++i) {
                bootBcm[i]={addresses[i],values[i]};
                bootBcm[3+i]={scmAddr[i],scmValues[i]};
            }
            __atomic_store_n(&bootState,2u,__ATOMIC_RELEASE);
        }
#endif
    }
    if (r.error) {
        r.stage = Rsc::Failed;
        return r.error;
    }
    r.stage = phase == Vote::Rails ? Rsc::RailsAck : Rsc::Ready;
    g = agreed;
    return 0;
}
} // namespace gaokun

#if GK3_MAIN
#include "RawDb.inc"
#include "../../board/gaokun3/native/GaokunRscVoter.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>

namespace gaokun {
namespace {
// Serialize all post-boot DRV2 TCS submissions with a sleeping IOLock and RAII
// guard. Replaces the old non-blocking __atomic_exchange_n (-62 contention loss
// and error-path locked=1 leak). Strict leaf lock: never nests other driver locks.
IOLock *gDrv2Lock = nullptr;
rsc::RscVoterCore gVoter{};

IOLock *ensureDrv2Lock() {
    IOLock *l = __atomic_load_n(&gDrv2Lock, __ATOMIC_ACQUIRE);
    if (l) return l;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gDrv2Lock, &expected, fresh, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(fresh);
        return expected;
    }
    return fresh;
}

struct Drv2LockGuard {
    IOLock *lock = nullptr;
    explicit Drv2LockGuard(IOLock *l) : lock(l) {
        if (lock) IOLockLock(lock);
    }
    ~Drv2LockGuard() {
        if (lock) IOLockUnlock(lock);
    }
    Drv2LockGuard(const Drv2LockGuard &) = delete;
    Drv2LockGuard &operator=(const Drv2LockGuard &) = delete;
};

struct RscBatch {
    uint32_t address[3], value[3];
};

// Caller MUST hold gDrv2Lock.
int applyVotesLocked(const Rsc &owner, const RscBatch *requests, unsigned count) {
    if (!requests || !count || !owner.healthy || owner.healthy(owner.cookie)) return -60;
    Rsc batch = owner;
    const auto layout = qcom_rsc_layout(owner.drvId);
    const size_t slot = tcsBase + owner.lease.tcs * layout.tcs_stride;
    auto read = [&](size_t off, uint32_t &out) {
        return !owner.healthy(owner.cookie) && !owner.io.read32(owner.io.cookie, off, &out) &&
               !owner.io.barrier(owner.io.cookie) && out != UINT32_MAX;
    };
    uint32_t saved = 0, seen = 0;
    if (!read(tcsBase, saved) || !read(slot + layout.wait_for_cmpl, seen) || seen) return -60;
    for (unsigned i = 0; i < count; ++i)
        if (int rc = send(batch, requests[i].address, requests[i].value)) return rc;
    if (!read(tcsBase, seen) || seen != saved ||
        !read(slot + layout.wait_for_cmpl, seen) || seen ||
        !read(slot + layout.cmd_enable, seen) || seen ||
        !read(slot + layout.control, seen) || seen ||
        !read(slot + layout.status, seen) || !(seen & 1u) ||
        batch.confirmed - owner.confirmed != 3 * count)
        return -61;
    return 0;
}

int applyVotes(const Rsc &owner, const RscBatch *requests, unsigned count) {
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    return applyVotesLocked(owner, requests, count);
}

bool activeLease(const Rsc &owner, const Image &db) {
    return owner.stage == Rsc::Ready && owner.lease.exclusive && owner.lease.known &&
           owner.lease.tcs <= 1 && owner.drvId == 0x20400 && !owner.error &&
           owner.confirmed >= 9 && owner.healthy && !owner.healthy(owner.cookie) &&
           verifyCmdDb(db.data, db.bytes);
}

// Discover mmcx.lvl, CN1, and MM1 from the verified cmd-db copy, checking slave
// IDs, alignment, reserved-address disjointness, distinct VCDs, and ARC corners.
int discoverMediaResources(const Image &db, rsc::VoterConfig &cfg) {
    QcomRpmhResource mmcx{};
    uint32_t turboIdx = 0, displayIdx = 0;
    if (qcom_cmd_db_find(db.data, db.bytes, "mmcx.lvl", &mmcx) ||
        qcom_rpmh_level_index(&mmcx, UINT32_MAX, &turboIdx) || !turboIdx ||
        mmcx.levels[turboIdx] < 256 || mmcx.levels[turboIdx] > 512)
        return -2;
    if (qcom_rpmh_level_index(&mmcx, rsc::kCornerSvsL1, &displayIdx) || !displayIdx ||
        displayIdx > turboIdx || mmcx.levels[displayIdx] < rsc::kCornerSvsL1)
        return -3;
    const char *names[] = {"mmcx.lvl", "CN1", "MM1"};
    uint32_t addrs[3]{};
    uint8_t vcds[2]{};
    for (unsigned i = 0; i < 3; ++i) {
        gpb_cmd_db_entry v{};
        if (gpb_cmd_db_find(db.data, db.bytes, names[i], &v) || v.slave != (i ? 5u : 3u) ||
            (v.address >> 16) != v.slave || (v.address & 3) || (i && v.aux_bytes != 8) ||
            (!i && v.address != mmcx.address))
            return -10 - int(i);
        constexpr uint32_t reserved[] = {MC0, SH0, ACV, SN0, SN4, CE0, CN0,
                                         gfxAddress, cxAddress, mxAddress};
        for (auto address : reserved)
            if (address == v.address) return -20 - int(i);
        for (unsigned j = 0; j < i; ++j)
            if (addrs[j] == v.address) return -30 - int(i);
        addrs[i] = v.address;
        if (i) vcds[i - 1u] = v.aux[6];
    }
    // CN1 and MM1 are each committed with BIT(30)=1 and must reside in distinct VCDs.
    if (vcds[0] == vcds[1]) return -35;
    cfg.mmcxAddr = addrs[0];
    cfg.cn1Addr = addrs[1];
    cfg.mm1Addr = addrs[2];
    cfg.mmcxDisplayIdx = displayIdx;
    cfg.mmcxTurboIdx = turboIdx;
    cfg.mediaValid = true;
    return 0;
}

int syncVoterLocked(const Rsc &owner) {
    return gVoter.sync([&](const rsc::PlannedBatch &b) -> int {
        const RscBatch req{{b.address[0], b.address[1], b.address[2]},
                           {b.value[0], b.value[1], b.value[2]}};
        return applyVotesLocked(owner, &req, 1);
    });
}
} // namespace

// Relaxed DCVS budget verification: requires committed rails >= requiredFloor
// (never hard-asserts == max) so stepped Uncore unlock works cleanly while
// failing closed on DRV2 faults, poison, or .keepalive violations.
bool dcvsBudget(const Rsc &r, const Device &d, unsigned level) {
    if (level < 1 || level > 6) return false;
    const auto &l = r.lease;
    const auto &g = d.grant;
    if (!valid(l, d.request) || r.stage != Rsc::Ready || r.error ||
        r.drvId != 0x20400 || r.confirmed < 9 || !r.healthy || r.healthy(r.cookie) ||
        l.peak[0] < 1u || l.peak[0] > bcmMax || l.peak[1] < 1u || l.peak[1] > bcmMax ||
        !(l.peak[2] & 8u) ||
        d.hfi.gpu_count != 9 || !gmu_bw::tableValid(d.hfi, SH0, MC0, ACV) ||
        !d.gmu.startup.completed || d.start.protocol.acknowledged_stages != 0xc6 ||
        d.hfi.gpu[level].hz != gpu_hz[level] || !gpu_peak[level])
        return false;

    const uint32_t vote = d.hfi.gpu[level].vote;
    const unsigned primary = vote & 255u, secondary = (vote >> 8) & 255u;
    auto corner = [](const uint8_t *table, unsigned index) {
        return unsigned(table[2 * index]) | (unsigned(table[2 * index + 1]) << 8);
    };
    if (!primary || primary >= gfxCount || !secondary || secondary >= mxCount ||
        (vote >> 16) != gpu_level[level] || corner(gfx, primary) != gpu_level[level] ||
        corner(mx, secondary) < gpu_level[level])
        return false;

    // Check live committed voter state once initialized; before init, fall back
    // to the cold-boot Grant using the same relaxed >= requiredFloor contract.
    if (IOLock *lock = __atomic_load_n(&gDrv2Lock, __ATOMIC_ACQUIRE)) {
        Drv2LockGuard guard(lock);
        if (gVoter.initialized) {
            return gVoter.budgetSatisfies(d.request.cx_index, d.request.mx_index,
                                          d.request.gfx_index);
        }
    }
    return g.cx >= d.request.cx_index && g.cx < cxCount &&
           g.mx >= d.request.mx_index && g.mx < mxCount &&
           g.gfx >= d.request.gfx_index && g.gfx < gfxCount &&
           g.mc0 >= 1u && g.mc0 <= bcmMax &&
           g.sh0 >= 1u && g.sh0 <= bcmMax &&
           (g.acv & 8u) != 0u;
}

int initRscVoter(const Rsc &owner, const Device &d, uint32_t initialStepMask, uint32_t panelHz) {
    if (!activeLease(owner, d.lease.cmdDb)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (gVoter.initialized) return 0;

    rsc::VoterConfig cfg{};
    cfg.cxAddr = cxAddress;
    cfg.mxAddr = mxAddress;
    cfg.gfxAddr = gfxAddress;
    cfg.mc0Addr = MC0;
    cfg.sh0Addr = SH0;
    cfg.acvAddr = ACV;
    cfg.sn0Addr = SN0;
    cfg.sn4Addr = SN4;
    cfg.ce0Addr = CE0;
    cfg.cxCount = cxCount;
    cfg.mxCount = mxCount;
    cfg.gfxCount = gfxCount;
    cfg.gfxBootIdx = d.request.gfx_index;
    cfg.cxMinFloor = d.request.cx_index;
    cfg.mxMinFloor = d.request.mx_index;

    const int mediaRc = discoverMediaResources(d.lease.cmdDb, cfg);
    if (mediaRc) return mediaRc;

    const rsc::BcmPair bootMc0{owner.lease.average[0], d.grant.mc0};
    const rsc::BcmPair bootSh0{owner.lease.average[1], d.grant.sh0};
    gVoter.init(cfg, d.grant.cx, d.grant.mx, d.grant.gfx, bootMc0, bootSh0, d.grant.acv,
                initialStepMask, panelHz, d.hfi.bandwidth_count > 1u);
    return syncVoterLocked(owner);
}

int acquireVideoRails(const Rsc &owner, const Device &d) {
    if (!activeLease(owner, d.lease.cmdDb)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (!gVoter.initialized) return -4;
    if (!gVoter.acquireIris()) return -5;
    const int rc = syncVoterLocked(owner);
    if (rc) (void)gVoter.releaseIris();
    return rc;
}

int releaseVideoRails(const Rsc &owner, const Device &d) {
    if (!activeLease(owner, d.lease.cmdDb)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (!gVoter.initialized || !gVoter.releaseIris()) return -4;
    return syncVoterLocked(owner);
}

int acquireScmPasRails(const Rsc &owner, const Device &d) {
    if (!activeLease(owner, d.lease.cmdDb)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (!gVoter.initialized) return 0; // Pre-voter boot envelope already holds SN0/SN4/CE0 at max.
    if (!gVoter.acquireScmPas()) return -5;
    const int rc = syncVoterLocked(owner);
    if (rc) (void)gVoter.releaseScmPas();
    return rc;
}

int releaseScmPasRails(const Rsc &owner, const Device &d) {
    if (!activeLease(owner, d.lease.cmdDb)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (!gVoter.initialized) return 0;
    if (!gVoter.releaseScmPas()) return -4;
    return syncVoterLocked(owner);
}

int updateUncoreDemand(const Rsc &owner, const Device &d, const rsc::UncoreDemand &demand) {
    if (!activeLease(owner, d.lease.cmdDb)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (!gVoter.initialized) return -4;
    rsc::UncoreDemand effective = demand;
    effective.gpuGmuBwActive = (d.hfi.bandwidth_count > 1u);
    gVoter.updateDemand(effective);
    return syncVoterLocked(owner);
}

int notifyPanelHz(const Rsc &owner, const Device &d, uint32_t panelHz) {
    if (!activeLease(owner, d.lease.cmdDb)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (!gVoter.initialized) return 0; // Pre-voter cold-boot envelope already holds MC0 at max.
    const uint32_t prevHz = gVoter.lastPanelHz;
    const bool prevPin = gVoter.panelSwitchPin120;
    gVoter.notifyPanelHz(panelHz);
    if (!(gVoter.stepMask & rsc::kStepMc0Sh0)) return 0;
    const int rc = syncVoterLocked(owner);
    if (rc && panelHz == 120u) {
        // Upshift failed before DPU/DSI writes: clear pre-upshift pin and restore
        // prior display floor (retaining faulted=true / lastError=rc for diagnostics).
        gVoter.panelSwitchPin120 = (prevHz == 120u) ? prevPin : false;
        gVoter.refreshDisplay(prevHz);
    }
    return rc;
}

int setUncoreStepMask(const Rsc &owner, const Device &d, uint32_t mask,
                      const rsc::UncoreDemand *demand) {
    if (!activeLease(owner, d.lease.cmdDb)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (!gVoter.initialized) return -4;
    if (demand) {
        rsc::UncoreDemand effective = *demand;
        effective.gpuGmuBwActive = (d.hfi.bandwidth_count > 1u);
        gVoter.updateDemand(effective);
    }
    gVoter.setStepMask(mask);
    return syncVoterLocked(owner);
}

uint32_t getUncoreStepMask() {
    IOLock *lock = __atomic_load_n(&gDrv2Lock, __ATOMIC_ACQUIRE);
    if (!lock) return 0u;
    Drv2LockGuard guard(lock);
    return gVoter.initialized ? gVoter.stepMask : 0u;
}

int formatRscStatus(char *out, size_t cap) {
    if (!out || !cap) return 0;
    IOLock *lock = __atomic_load_n(&gDrv2Lock, __ATOMIC_ACQUIRE);
    if (!lock) {
        const int n = snprintf(out, cap, "ok=0");
        return n > 0 && size_t(n) < cap ? n + 1 : 0;
    }
    Drv2LockGuard guard(lock);
    if (!gVoter.initialized) {
        const int n = snprintf(out, cap, "ok=0");
        return n > 0 && size_t(n) < cap ? n + 1 : 0;
    }
    const auto &c = gVoter.committed;
    const auto &s = gVoter.stats;
    const int n = snprintf(
        out, cap,
        "ok=%u fault=%u mask=%x cx=%u mx=%u gfx=%u mmcx=%u mc0=%u/%u sh0=%u/%u "
        "sn0=%u/%u sn4=%u/%u ce0=%u/%u cn1=%u/%u mm1=%u/%u "
        "iris=%u pas=%u hz=%u tier=%u gbw=%u commits=%u skips=%u tx=%u err=%u last=%d",
        1u, gVoter.faulted ? 1u : 0u, gVoter.stepMask,
        c.cx, c.mx, c.gfx, c.mmcx,
        c.mc0.avg, c.mc0.peak, c.sh0.avg, c.sh0.peak,
        c.sn0.avg, c.sn0.peak, c.sn4.avg, c.sn4.peak, c.ce0.avg, c.ce0.peak,
        c.cn1.avg, c.cn1.peak, c.mm1.avg, c.mm1.peak,
        gVoter.irisRefCount, gVoter.scmPasRefCount, gVoter.lastPanelHz, gVoter.uncoreTier,
        gVoter.lastGpuGmuBwActive ? 1u : 0u,
        s.commits, s.noopSkips, s.batchesSent, s.errors, s.lastError);
    return n > 0 && size_t(n) < cap ? n + 1 : 0;
}

// Legacy single-shot video rail helper preserved for compatibility; routes
// through the IOLock-serialized voter once initialized.
int voteVideoRails(const Rsc &owner, const Image &db) {
    if (!activeLease(owner, db)) return -1;
    IOLock *lock = ensureDrv2Lock();
    if (!lock) return -62;
    Drv2LockGuard guard(lock);
    if (gVoter.initialized) {
        if (!gVoter.acquireIris()) return -5;
        const int rc = syncVoterLocked(owner);
        if (rc) (void)gVoter.releaseIris();
        return rc;
    }
    rsc::VoterConfig cfg{};
    const int mediaRc = discoverMediaResources(db, cfg);
    if (mediaRc) return mediaRc;
    const RscBatch request{{cfg.mmcxAddr, cfg.cn1Addr, cfg.mm1Addr},
                           {cfg.mmcxTurboIdx, 0x6fffffffu, 0x6fffffffu}};
    return applyVotesLocked(owner, &request, 1);
}

int voteCoverRails(const Rsc &owner, const Image &db) {
    if (!activeLease(owner, db)) return -1;
    constexpr struct {
        const char *name;
        uint32_t mv;
    } rails[] = {
        {"ldod10", 912}, {"ldoc8", 1800}, {"ldod2", 3072},
        {"ldob1", 912},  {"ldod8", 912},  {"ldoc1", 1800}, {"ldod7", 3072},
    };
    uint32_t base[7]{};
    for (unsigned i = 0; i < 7; ++i) {
        gpb_cmd_db_entry v{};
        if (gpb_cmd_db_find(db.data, db.bytes, rails[i].name, &v) || v.slave != 4 ||
            !v.address || v.address > UINT32_MAX - 8 || (v.address & 3))
            return -10 - int(i);
        // Check all three VRM words against the other DRV2 clients.
        constexpr uint32_t reserved[] = {MC0, SH0, ACV, SN0, SN4, CE0, CN0,
                                         gfxAddress, cxAddress, mxAddress};
        for (auto address : reserved)
            if (address >= v.address && address <= v.address + 8) return -30 - int(i);
        for (unsigned j = 0; j < i; ++j)
            if (base[j] <= v.address + 8 && v.address <= base[j] + 8) return -20 - int(i);
        base[i] = v.address;
    }
    RscBatch requests[7]{};
    for (unsigned i = 0; i < 7; ++i)
        requests[i] = {{base[i], base[i] + 8, base[i] + 4}, {rails[i].mv, 7, 1}};
    return applyVotes(owner, requests, 7);
}
} // namespace gaokun
#endif
