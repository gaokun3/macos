// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunA690.h"
#if GK3_DEVICE
#include "GaokunDesktop.h"
#if GK3_MAIN
extern "C" bool PE_parse_boot_argn(const char *, void *, int);
#endif
#endif
#include "NativeAdrenoSha256.h"
#include "AdrenoHfiVotes.h"
#include "GaokunGmuBw.h"
#include "Profile.inc"
#include "RawDb.inc"

namespace gaokun {
static_assert(sizeof(void *) == 8);
static bool equal(const uint8_t *a, const uint8_t *b, size_t length) {
    for (size_t i = 0; i < length; ++i)
        if (a[i] != b[i])
            return false;
    return true;
}
static bool pinned(Image im, size_t n, const uint8_t expected[32]) {
    if (!im.data || im.bytes != n)
        return false;
    uint8_t digest[32];
    NativeAdrenoSha256::hash(im.data, n, digest);
    return equal(digest, expected, sizeof(digest));
}
static bool overlap(uint64_t a, size_t n, uint64_t b, size_t m) { return a <= b ? b - a < n : a - b < m; }
static bool memory(const Device &d, const Inputs &in) {
    const Span spans[] = {in.heap, in.command, in.pt[0], in.pt[1]};
    const size_t sizes[] = {heapBytes, in.command.bytes==priority::bytes ? priority::bytes : commandBytes,
                            tableBytes, tableBytes};
    const Image images[] = {in.gmu, in.sqe, in.zap};
    for (unsigned i = 0; i < 4; i++) {
        const auto &s = spans[i];
        const auto va = uintptr_t(s.cpu);
        if (!va || !s.pa || ((va | s.pa) & 0x3fff) || s.bytes != sizes[i] || va > UINTPTR_MAX - s.bytes ||
            s.pa > (1ULL << 36) - s.bytes || overlap(s.pa, s.bytes, 0x8bf00000, 0x2000) ||
            overlap(va, s.bytes, uintptr_t(&d), sizeof(d)) ||
            overlap(va, s.bytes, uintptr_t(&in), sizeof(in)))
            return false;
        for (auto im : images)
            if (overlap(va, s.bytes, uintptr_t(im.data), im.bytes))
                return false;
        for (unsigned j = 0; j < i; ++j)
            if (overlap(va, s.bytes, uintptr_t(spans[j].cpu), spans[j].bytes) ||
                overlap(s.pa, s.bytes, spans[j].pa, spans[j].bytes))
                return false;
    }
    return true;
}

// Reconcile cmd-db with the pinned profile before accepting an RPMh lease.
// A new GMxC rail changes Linux's choice of secondary rail and needs a new plan.
bool verifyCmdDb(const uint8_t *data, size_t bytes) {
    if (!data || bytes != GPB_CMD_DB_BYTES) return false;
    gpb_cmd_db_entry v{};
    if (gpb_cmd_db_find(data, bytes, "gmxc.lvl", &v) != 1) return false;
    for (const auto &spec : resources) {
        if (gpb_cmd_db_find(data, bytes, spec.name, &v) || v.address != spec.address ||
            v.aux_bytes != spec.size || !equal(v.aux, spec.aux, spec.size)) return false;
    }
    return true;
}

// Linux SC8280XP qnm_gpu -> qns_llcc -> llcc_mc -> ebi. Peak votes
// use the node bus width, not channels * width (the latter is for average).
static uint32_t peak(const uint8_t (&aux)[8], unsigned busBytes, unsigned kbps) {
    AdrenoHfiBcm bcm{};
    if (!busBytes || !kbps || AdrenoHfiBcmAux(&bcm, aux, 8) || !bcm.width || !bcm.unit)
        return 0;
    uint64_t scaled = uint64_t(kbps) * bcm.width / busBytes;
    const uint64_t y = (scaled ? scaled : 1) * 1000 / bcm.unit;
    return y > 0x3fff ? 0x3fff : (y ? uint32_t(y) : 1);
}
static bool powerPlan(Device &d) {
    auto &t = d.hfi;
    t = {};
    uint32_t votes[16] = {};
    if (AdrenoHfiArcVotes(gpu_level, 9, gfx, sizeof gfx, mx, sizeof mx, votes, 16))
        return false;
    t.gpu_count = 9;
    for (unsigned i = 0; i < 9; i++)
        t.gpu[i] = {gpu_hz[i], votes[i]};
    if (AdrenoHfiArcVotes(gmu_level, 3, cx, sizeof cx, mx, sizeof mx, votes, 16))
        return false;
    t.gmu_count = 3;
    for (unsigned i = 0; i < 3; i++)
        t.gmu[i] = {gmu_hz[i], votes[i]};
    // Linux a690_build_bw_table / a6xx_gmu_rpmh_bw_votes_init.
    // SH0 precedes MC0 on SC8280XP; row 0 is OFF (0x40000000 for IFPC/idle),
    // rows 1..3 map GPU OPP peak bandwidth tiers to {SH0, MC0, ACV}.
    bool bwTableOn = false;
#if GK3_DEVICE && GK3_MAIN
    {
        unsigned bwArg = 1u;
        PE_parse_boot_argn("gk-gmu-bw", &bwArg, sizeof(bwArg));
        bwTableOn = (bwArg != 0u);
    }
#endif
    if (!gmu_bw::buildTable(t, SH0, aux_SH0, MC0, aux_MC0, ACV, gpu_peak, bwTableOn))
        return false;
    A690GmuBootBwIndex = (t.bandwidth_count > 1u) ? 1u : 0u;
    t.cnoc_count = t.cnoc_wait_mask = 1;
    t.cnoc_addresses[0] = CN0;
    t.cnoc_data[0][0] = 0x40000000;
    t.cnoc_data[1][0] = 0x60000001;
    const auto gv = t.gpu[1].vote, cv = t.gmu[1].vote;
    const unsigned gmx = (gv >> 8) & 255, cmx = (cv >> 8) & 255;
    d.request = {gv & 255, cv & 255, gmx > cmx ? gmx : cmx, gpu_peak[1], t.gpu[1].hz, t.gmu[1].hz, {}};
    auto &bcm = d.request.bcm;
    // AP-side resource order is by virtual clock domain: MC0, SH0, ACV.
    // The GMU boot table above has its own distinct order.
    bcm[0] = {MC0, peak(aux_MC0, 4, gpu_peak[1])};
    bcm[1] = {SH0, peak(aux_SH0, 16, gpu_peak[1])};
    bcm[2] = {ACV, 1u << 3};
    if (!bcm[0].peak || !bcm[1].peak)
        return false;
    return AdrenoHfiStartupValidate(&t) == AdrenoHfiStartupSuccess;
}
static int readImage(void *cookie, uint64_t off, void *to, size_t bytes) {
    const auto &v = *static_cast<Image *>(cookie);
    if (off > v.bytes || bytes > v.bytes - off)
        return -1;
    __builtin_memcpy(to, v.data + off, bytes);
    return 0;
}
static bool firmware(Device &d) {
    const auto &i = d.in;
    if (!pinned(i.gmu, 55252, hash_gmu) || !pinned(i.sqe, 43292, hash_sqe) ||
        !pinned(i.zap, 14392, hash_zap))
        return false;
    if (qcom_mdt_parse(&d.zap, i.zap.bytes, readImage, &d.in.zap))
        return false;
    d.metadataBytes = qcom_mdt_metadata_size(&d.zap);
    if (d.metadataBytes != 6708 || qcom_mdt_span(&d.zap) != 4096 ||
        qcom_mdt_metadata(&d.zap, readImage, &d.in.zap, d.metadata, sizeof(d.metadata)))
        return false;
    for (unsigned n = 0; n < d.zap.count; n++) {
        if (!d.zap.segment[n].load)
            continue;
        uint64_t offset;
        if (qcom_mdt_place(&d.zap, n, 0x8bf00000, 0x2000, &offset) || offset ||
            d.zap.segment[n].file_size > d.zap.segment[n].memory_size)
            return false;
        ++d.segments;
    }
    return d.segments == 1;
}
struct Layout {
    const uint64_t g, c;
    const bool ifpc;
    static constexpr unsigned R = ArmSmmu4KRead, W = R | ArmSmmu4KWrite, P = ArmSmmu4KPrivileged;
    static constexpr unsigned cpLeafPages(bool withIfpc) { return withIfpc ? 22u : 21u; }
    // 16 KiB CPU allocations, 4 KiB GPU leaf entries. Leave debug padding unmapped.
    // a6xx_gmu_memory_alloc sets MSM_BO_MAP_PRIV for fixed IOVA requests.
    // The log and HFI allocations intentionally have different access bits.
    const ArmSmmu4KRange gmu[5] = {{0x4000, g, 0xffc000, W | P | ArmSmmu4KExecute, 0, 2},
                                  {0x60000000, g + 0xffc000, 0x4000, W | P, 0, 2},
                                  {0x60004000, g + 0x1000000, 0x4000, W, 0, 2},
                                  {0x60008000, g + 0x1004000, 0x4000, W, 0, 2},
                                  {0x60400000, g + 0x1008000, 0x7000, W | P, 0, 2}};
    // When IFPC is active (gk-ifpc=1), expand cp[1] from 0x1000 -> 0x2000 (W|P) so
    // pwrupVa = fenceVa + 0x1000 is mapped identically in CB0 and every gpu-ttbr=2
    // process VM (CP_APRIV_CNTL=0x6e prevents unprivileged writes while allowing
    // SQE cpu_gpu_lock spinlock updates on IFPC exit).
    const ArmSmmu4KRange cp[4] = {{ringVa, c, 0x8000, R | P, 0, 2},
                                 {fenceVa, c + 0x8000, ifpc ? 0x2000u : 0x1000u, W | P, 0, 2},
                                 {scratchVa, c + (scratchVa - ringVa), 0x1000, W, 0, 2},
                                 {sqeVa, c + 0x14000, 0xb000, R | ArmSmmu4KExecute, 0, 2}};
};

#if GK3_DEVICE
int installDesktopRanges(Device &d) {
    if (d.in.command.bytes == priority::bytes) {
        const Layout layout{d.in.heap.pa, d.in.command.pa, true};
        ArmSmmu4KRange ranges[5]{};
        for (unsigned i=0;i<4;++i) ranges[i]=layout.cp[i];
        ranges[4]={ringVa+commandBytes, d.in.command.pa+commandBytes,
                   priority::bytes-commandBytes, Layout::W|Layout::P, 0, 2};
        return attachDesktopBank(d, ranges, 5);
    }
    const Layout layout{d.in.heap.pa, d.in.command.pa, A690GmuEnableIfpc != 0u};
    return attachDesktopBank(d, layout.cp, 4);
}
#endif
// The SMMU uses 4 KiB descriptors inside two independent 16 KiB-aligned
// allocations. Read the actual descriptor graph. Never rebuild it to verify it.
int auditTables(Device &d, bool hardware) {
    const auto &v = d.in;
    const bool ifpc = A690GmuEnableIfpc != 0u;
    const Layout layout{v.heap.pa, v.command.pa, ifpc};
    constexpr unsigned pages = tableBytes / 4096;
    ArmSmmu4KTableMemory memory{};
    memory.count = 2;
    for (unsigned n=0;n<2;++n) {
        if (v.pt[n].bytes != tableBytes || v.pt[n].pa != d.bank[n].cfg.table_physical)
            return ArmSmmu4KBadRange;
        memory.pools[n]={static_cast<const volatile uint64_t *>(v.pt[n].cpu),v.pt[n].pa,pages};
    }
    ArmSmmu4KAuditConfig plan{};
    if (int rc=ArmSmmu4KBindTableMemory(&memory,&plan.io)) return rc;
    for (unsigned n=0;n<2;++n) {
#if GK3_DEVICE
        // The small CB0 table remains the audited cold-start template.
        // Only the live, initially empty root is ever programmed on hardware.
        if(hardware && !n) {
            if(int rc=checkDesktopBank(d))return rc;
            continue;
        }
#endif
        Bank &bank=d.bank[n];
        if (bank.ctx.lower != &bank.cfg || bank.ctx.lower_tables != &bank.tables ||
            bank.ctx.upper || bank.ctx.upper_tables) return ArmSmmu4KStateMismatch;
        unsigned char visited[pages]{};
        const ArmSmmu4KAuditRegion region{n ? layout.gmu : layout.cp,n ? 5u : 4u,
            pages,pages*512,visited,sizeof(visited)};
        plan.lower=&region;
        if (hardware && (!d.claimed || d.step != Step::Translation || d.poisoned ||
            !d.owner.healthy || d.owner.healthy(d.owner.cookie))) return ArmSmmu4KBusy;
        int rc=hardware ?
            ArmSmmu4KObserveAuditedContext(&d.lease.io,n,&bank.ctx,&plan,&bank.audit) :
            ArmSmmu4KAuditDeclaredContext(&bank.ctx,&plan,&bank.audit);
        if (rc) return rc;
        const auto &walk=bank.audit.lower;
        if (!bank.audit.complete || !walk.complete || walk.leaf_pages != (n ? 4111u : Layout::cpLeafPages(ifpc)) ||
            walk.descriptor_reads != bank.tables.table_pages * 512) return ArmSmmu4KStateMismatch;
    }
    return ArmSmmu4KSuccess;
}
static bool planTables(Device &d) {
    auto &v = d.in;
    const uint64_t g = v.heap.pa;
    const bool ifpc = A690GmuEnableIfpc != 0u;
    const Layout layout{g, v.command.pa, ifpc};
    const auto &gmu = layout.gmu;
    const auto &cp = layout.cp;
    // SC8280XP uses a 16 KiB dummy allocation, so there are two more
    // 4 KiB leaves than in the former 8 KiB layout.
    constexpr unsigned gmuPages = (0xffc000 + 3 * 0x4000 + 0x7000) / 4096;
    static_assert(gmuPages == 4111);
    for (unsigned n = 0; n < 2; n++) {
        Bank &b = d.bank[n];
        b.cfg = {n ? 32u : 34u, 36, v.pt[n].pa, n ? gmuPages : Layout::cpLeafPages(ifpc)};
        if (ArmSmmu4KBuild(&b.cfg, n ? gmu : cp, n ? 5 : 4, static_cast<uint64_t *>(v.pt[n].cpu),
                           v.pt[n].bytes / 4096, &b.tables) ||
            b.tables.leaf_pages != b.cfg.leaf_budget)
            return false;
        b.ctx.lower = &b.cfg;
        b.ctx.lower_tables = &b.tables;
        b.ctx.coherent_walk = 1;
        b.count = n ? 1 : 2;
        for (unsigned j = 0; j < b.count; j++)
            b.routes[j].sid = uint16_t(n ? 5 : j);
    }
    auto *p = static_cast<uint8_t *>(v.heap.cpu);
    auto &cfg = d.conf;
    cfg.chip_id = A690_GMU_CHIP_ID;
    cfg.firmware = v.gmu.data;
    cfg.firmware_bytes = v.gmu.bytes;
    cfg.poll_budget = 101;
    A690GmuMemory *regions[] = {&cfg.icache, &cfg.dummy, &cfg.log, &cfg.hfi};
    for (unsigned i = 0; i < 4; i++)
        *regions[i] = {reinterpret_cast<volatile uint32_t *>(p + (gmu[i].physical - g)),
                       size_t(gmu[i].bytes), gmu[i].iova};
    __builtin_memset(p + 0x1008000, 0, 0x8000);
    __builtin_memset(v.command.cpu, 0, v.command.bytes);
    // The SQE file starts with a version word. The instruction base skips it.
    __builtin_memcpy(static_cast<uint8_t *>(v.command.cpu) + 0x14000, v.sqe.data + 4, v.sqe.bytes - 4);
    return true;
}
Failure prepare(Device &d, const Inputs &in) {
    if (d.step != Step::Empty || d.poisoned || d.retain)
        return Failure::State;
    d.step = Step::Preparing;
    if (!memory(d, in))
        return d.error = Failure::InvalidMemory;
    d.in = in;
    if (!firmware(d))
        return d.error = Failure::Firmware;
    if (!powerPlan(d))
        return d.error = Failure::Board;
#if GK3_DEVICE && GK3_MAIN
    {
        unsigned ifpcArg = 1u;
        PE_parse_boot_argn("gk-ifpc", &ifpcArg, sizeof(ifpcArg));
        A690GmuEnableIfpc = (ifpcArg != 0u) ? 1u : 0u;
    }
#endif
    if (!planTables(d) || auditTables(d, false))
        return d.error = Failure::Table;
    d.step = Step::Prepared;
    return Failure::None;
}
} // namespace gaokun
