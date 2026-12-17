// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private register and HFI peer for local tests only. Never linked into the kernel.
#include "GaokunA690.h"
#include "Profile.inc"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>
#include <string>
using namespace gaokun;
alignas(16384) static unsigned char heap[heapBytes], cp[commandBytes], pt[2][tableBytes];
static uint8_t db[0x20000];
static uint32_t mmu[0x20000 / 4], gcc[0x80000 / 4], cc[0x9000 / 4], regs[3][0x34000 / 4];
static unsigned writes, requests, powerCalls, doorbells, mode;
static uint64_t now;
static void initialize() {
    memset(db, 0, sizeof db);
    auto u16 = [](size_t at, uint16_t v) { memcpy(db + at, &v, 2); };
    auto u32 = [](size_t at, uint32_t v) { memcpy(db + at, &v, 4); };
    u32(4, QCOM_CMD_DB_MAGIC);
    u16(8, 1);
    u16(12, 256);
    u16(14, 7);
    for (unsigned i = 0; i < 7; ++i) {
        const auto &r = resources[i];
        size_t slot = 144 + 24 * i;
        memcpy(db + slot, r.name, strlen(r.name));
        u32(slot + 16, r.address);
        u16(slot + 20, r.size);
        u16(slot + 22, 32 * i);
        memcpy(db + 400 + 32 * i, r.aux, r.size);
    }
    memset(gcc, 0, sizeof gcc);
    memset(cc, 0, sizeof cc);
    memset(regs, 0, sizeof regs);
    memset(mmu, 0, sizeof mmu);
    mmu[0] = 0x002f0406;
    mmu[8] = 0x4c017e18;
    mmu[9] = 0x3000000c;
    mmu[10] = 0x1433;
    for (unsigned i = 0; i < 24; i++)
        mmu[0xc00 / 4 + i] = 0x20000;
    cc[0x1540 / 4] = 1u << 31;
    regs[0][0x5000] = 1;
    writes = requests = powerCalls = doorbells = mode = 0;
    now = 0;
}
static int srd(void *, size_t a, uint32_t *v) {
    assert(!(a % 4) && a <= sizeof(mmu) - 4);
    *v = mmu[a / 4];
    return 0;
}
static int swr(void *, size_t a, uint32_t v) {
    assert(!(a % 4) && a <= sizeof(mmu) - 4);
    ++writes;
    if ((a & 0xfff) == 0x58 && a >= 0x10000)
        mmu[a / 4] &= ~v;
    else
        mmu[a / 4] = v;
    return 0;
}
static int s64(void *, size_t a, uint64_t *v) {
    assert(!(a % 8) && a <= sizeof(mmu) - 8);
    memcpy(v, mmu + a / 4, 8);
    return 0;
}
static int w64(void *, size_t a, uint64_t v) {
    assert(!(a % 8) && a <= sizeof(mmu) - 8);
    ++writes;
    memcpy(mmu + a / 4, &v, 8);
    return 0;
}
static int ok(void *) { return 0; }
static int claim(void *, const Inputs *, Lease *l) {
    ++requests;
    l->cmdDb = {db, sizeof db};
    l->asids[0] = 1;
    l->asids[1] = 2;
    for (unsigned i = 0; i < 12; i++)
        l->slots[i] = i;
    if (mode == 1)
        l->slots[11] = 0;
    l->io = {nullptr, sizeof mmu, srd, s64, swr, w64, ok};
    return 0;
}
static int power(void *, Vote phase, const Power *p, Grant *grant) {
    ++powerCalls;
    if (phase == Vote::Rails) {
        assert(powerCalls == 1 && !writes);
        *grant = {1, 2, mode == 13 ? 1u : 2u, 0, 0, 0, 0};
        return mode == 2 ? -90 : 0;
    }
    assert(powerCalls == 2 && (cc[0x5000 / 4] & 1) && (gcc[0x71010 / 4] & 1));
    assert(!doorbells && !grant->mc0 && !grant->peakKbps);
    assert(p->gfx_index == 1 && p->cx_index == 2 && p->mx_index == 2);
    assert(p->gpu_hz == 270000000 && p->gmu_hz == 200000000 && p->peak_kbps == 1804000);
    assert(p->bcm[0].address == 0x50000 && p->bcm[0].peak == 3436);
    assert(p->bcm[1].address == 0x50004 && p->bcm[1].peak == 1603);
    assert(p->bcm[2].address == 0x500ac && p->bcm[2].peak == 8);
    *grant = {1, 2, 2, 1804000, 3436, 1603, 8};
    if (mode == 10)
        --grant->mc0;
    if (mode == 11)
        --grant->sh0;
    if (mode == 12)
        grant->acv = 1;
    return 0;
}
static int publish(void *, const Span *s) {
    if (mode == 19 && s->cpu == pt[0]) pt[0][0] ^= 1;
    if (mode == 20 && s->cpu == pt[1]) pt[1][4096-8] ^= 1;
    return 0;
}
static uint32_t &cell(Window w, size_t off) {
    assert(!(off & 3));
    if (w == Window::Gcc) {
        assert(off < sizeof gcc);
        return gcc[off / 4];
    }
    if (w == Window::Gpucc) {
        assert(off < sizeof cc);
        return cc[off / 4];
    }
    unsigned n = unsigned(w) - 2;
    assert(n < 3 && off < (n ? 0x10000 : 0x34000));
    return regs[n][off / 4];
}
static int rd(void *, Window w, size_t off, uint32_t *v) {
    *v = cell(w, off);
    if (w == Window::Gcc && mode == 3)
        *v = UINT32_MAX;
    return 0;
}
// Pipa A650GmuTests-style HFI peer. Test command shape before returning
// a simulated completion; the timeout control never invokes this path.
static void reply() {
    static const unsigned ids[] = {4, 3, 14, 10, 30}, sizes[] = {59, 160, 2, 1, 4};
    auto *q = reinterpret_cast<uint32_t *>(heap + 0x1004000);
    unsigned index = doorbells - 1;
    assert(index < 5 && q[16] < 1024 && q[16] != q[17]);
    uint32_t at = q[16], header = q[1024 + at];
    assert((header & 255) == ids[index] && ((header >> 8) & 255) == sizes[index]);
    if (index == 4)
        assert(q[1025 + at] == 1 && q[1026 + at] == 1 && q[1027 + at] == 0);
    q[16] = q[17];
    at = q[29];
    assert(at <= 1020);
    q[2048 + at] = (3u << 8) | 126u;
    q[2049 + at] = header;
    q[2050 + at] = (mode == 7 && index == 1) ? 37 : 0;
    q[2051 + at] = 0xfafafafa;
    q[29] = (at + 4) & 1023;
    if (mode == 8 && index == 4)
        regs[0][0x5192] |= 1u << 31;
}
static int wr(void *, Window w, size_t off, uint32_t v) {
    ++writes;
    auto &value = cell(w, off);
    value = v;
    if (w == Window::Gpucc && (off == 0x1120 || off == 0x117c))
        value &= ~1u;
    if (w == Window::Gmu) {
        if (off / 4 == 0x9307 && v == 1 && mode != 5)
            regs[1][4] |= 1u << 16;
        if (off / 4 == 0x9307 && v == 2)
            regs[0][0x9308] |= 2;
        if (off / 4 == 0x5000 && !v)
            regs[0][0x501c] = regs[0][0x1c00 + 0xff8] <= 0x20010004u ? 0xbabeface : 0x100;
        if (off / 4 == 0x5186 && v)
            regs[0][0x5180] = 1;
        if (off / 4 == 0x5194) {
            if (v == 1) {
                ++doorbells;
                if (mode >= 7)
                    reply();
            } else {
                assert(v == (1u << 30) && (mode == 9 || mode == 21 || mode == 22) && doorbells == 5);
                regs[0][0x5192] |= 1u << 31;
            }
        }
        if (off / 4 == 0x5191)
            regs[0][0x5192] &= ~v;
    }
    return 0;
}
static int getTime(void *, uint64_t *t) {
    *t = now;
    return 0;
}
static int wait(void *, unsigned us) {
    now += us;
    return 0;
}
static int arm(void *, Step step) {
    assert(powerCalls == 2);
    if (step == Step::Translation) {
        assert(!doorbells && !mmu[0x10000/4] && (cc[0x5000/4] & 1));
        return mode == 17 ? -104 : 0;
    }
    assert(step == Step::Gmu && doorbells == 4);
    return mode == 18 ? -104 : 0;
}
static Owner provider = {nullptr, claim, ok, power, publish, rd, wr, ok, getTime, wait, arm};
static void checkPlan(Device &d) {
    assert(d.metadataBytes == 6708 && d.segments == 1);
    assert(!memcmp(cp + 0x14000, d.in.sqe.data + 4, 43288));
    assert(d.bank[0].tables.leaf_pages == 21 && d.bank[1].tables.leaf_pages == 4111);
    assert(d.bank[0].tables.root_physical == d.in.pt[0].pa &&
           d.bank[1].tables.root_physical == d.in.pt[1].pa);
    for (unsigned i = 0; i < 4; i++) {
        assert(d.bank[0].routes[i].sid == 1024 * i && d.bank[0].routes[i + 4].sid == 1024 * i + 1);
        assert(d.bank[1].routes[i].sid == 1024 * i + 5);
    }
    uint32_t msg[159], id;
    size_t count;
    assert(!AdrenoHfiStartupEncode(&d.hfi, AdrenoHfiStagePerformance, &id, msg, 159, &count));
    assert(id == 4 && count == 58 && msg[0] == 9 && msg[1] == 3 && msg[5] == 0x400201 && msg[7] == 270000 &&
           msg[28] == 690000 && msg[53] == 200000 && msg[55] == 500000);
    assert(!AdrenoHfiStartupEncode(&d.hfi, AdrenoHfiStageBandwidth, &id, msg, 159, &count));
    assert(id == 3 && count == 159 && msg[5] == 0x5003c && msg[23] == 0x50004 && msg[24] == 0x50000 &&
           msg[25] == 0x500ac && msg[31] == 0x40000000 && msg[33] == 0x40000000);
    assert(!AdrenoHfiStartupEncode(&d.hfi, AdrenoHfiStageCoreStart, &id, msg, 159, &count) && id == 14 &&
           count == 1);
    assert(!AdrenoHfiStartupEncode(&d.hfi, AdrenoHfiStageStart, &id, msg, 159, &count) && id == 10 &&
           !count);
}
void rscTests(const Power &);
void zapTests(const Device &);
void irqTests();
int main(int argc, char **argv) {
    assert(argc == 2);
    auto file = [&](const char *n) {
        std::ifstream in(std::string(argv[1]) + "/" + n, std::ios::binary);
        assert(in);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
    };
    auto gm = file("a660_gmu.bin"), sq = file("a660_sqe.fw"), zap = file("qcdxkmsuc8280.mbn");
    Inputs in = {{gm.data(), gm.size()},
                 {sq.data(), sq.size()},
                 {zap.data(), zap.size()},
                 {heap, 0x120000000, heapBytes},
                 {cp, 0x140000000, commandBytes},
                 {{pt[0], 0x150000000, tableBytes}, {pt[1], 0x150010000, tableBytes}}};
    initialize();
    assert(verifyCmdDb(db, sizeof db));
    for (unsigned i=0; i<7; ++i) {
        const auto off = 400 + 32 * i + (resources[i].size == 8 ? 6 : 2);
        db[off] ^= 8;
        assert(!verifyCmdDb(db,sizeof db));
        db[off] ^= 8;
    }
    assert(!verifyCmdDb(nullptr,sizeof db) && !verifyCmdDb(db,sizeof db-1));
    puts("PASS cmd-db raw ARC and BCM fields, including bytes after zero words");
    initialize();
    for (auto *data : {&gm, &sq, &zap}) {
        Device bad{};
        (*data)[20] ^= 1;
        assert(prepare(bad, in) == Failure::Firmware);
        (*data)[20] ^= 1;
    }
    Device alias{};
    Inputs overlap = in;
    overlap.pt[1].pa = in.pt[0].pa;
    assert(prepare(alias, overlap) == Failure::InvalidMemory);
    Device d{};
    auto initial = prepare(d, in);
    fprintf(stderr, "prepare=%u metadata=%llu loads=%u tables=%zu,%zu\n", unsigned(initial),
            (unsigned long long)d.metadataBytes, d.segments, d.bank[0].tables.leaf_pages,
            d.bank[1].tables.leaf_pages);
    assert(initial == Failure::None);
    checkPlan(d);
    for (unsigned i = 0; i < 2; ++i) {
        auto &b=d.bank[i];
        assert(b.audit.complete && b.audit.lower.descriptor_reads == b.tables.table_pages*512);
        const uint64_t pa=i ? in.heap.pa : in.command.pa;
        auto *words=reinterpret_cast<uint64_t *>(pt[i]);
        size_t j=0;
        for (; j<b.tables.table_pages*512; ++j)
            if ((words[j]&0x0000fffffffff000ULL)==pa) break;
        assert(j < b.tables.table_pages*512);
        for (const uint64_t bit : {1ULL, 1ULL<<7, 1ULL<<12, 1ULL<<54}) {
            words[j]^=bit;
            assert(auditTables(d,false)!=ArmSmmu4KSuccess);
            words[j]^=bit;
        }
        assert(!auditTables(d,false));
    }
    printf("PASS SMMU walks %zu/%zu descriptors, stale permission, PA and XN rejected\n",
           d.bank[0].audit.lower.descriptor_reads,d.bank[1].audit.lower.descriptor_reads);
    rscTests(d.request);
    zapTests(d);
    irqTests();
    assert(start(d, {}) == Failure::NoOwner && !writes && !d.retain);
    puts("PASS Huawei GMU/SQE/ZAP pinned, MDT span 4096, 6708 metadata bytes, 21/4111 leaves, 12 SIDs, 9/3 "
         "HFI levels");
    for (unsigned i = 1; i <= 26; i++) {
        initialize();
        mode = i;
        Device boot{};
        assert(prepare(boot, in) == Failure::None);
        if (i == 4)
            mmu[0x800 / 4 + 16] = (1u << 31) | 0xc05;
        if (i == 4)
            mmu[0xc00 / 4 + 16] = 3;
        if (i == 14) mmu[0x11000 / 4] = 1;
        if (i == 15) mmu[0x11058 / 4] = 2;
        if (i == 16) mmu[9] = 0x30000001;
        if (i==21 || i==22) {
            const bool exids=i==22;
            if (exids) { mmu[8] |= 1u<<8; mmu[0] |= 8; }
            // Reverse order across banks. For the EXIDS case, leave the
            // middle six entries disabled to exercise the mixed algorithm.
            for (unsigned j=0;j<12;++j) {
                if (exids && j>=3 && j<=8) continue;
                const auto sid=boot.bank[j>=8].routes[j<8 ? j : j-8].sid;
                mmu[0x800/4 + 11-j] = sid | (exids ? 0 : 1u<<31);
                if (exids) mmu[0xc00/4 + 11-j] |= 1u<<10;
            }
        }
        if (i==23) mmu[0x800/4+1]=mmu[0x800/4+2]=1u<<31;
        if (i==24) mmu[0x800/4+2]=(1u<<31) | 0xc00u<<16;
        if (i==25) mmu[0xc00/4+2]=0;
        if (i==26) mmu[8] = (mmu[8]&~255u)|11;
        Failure result = start(boot, provider);
        printf("control=%u step=%u result=%u detail=%d writes=%u load=%u messages=%u\n", i,
               unsigned(boot.step), unsigned(result), boot.detail, writes, boot.start.load.phase,
               doorbells);
        fflush(stdout);
        assert(boot.retain && requests == 1);
        if (i != 9 && i!=21 && i!=22)
            assert(boot.poisoned);
        if (i >= 10 && i <= 12)
            assert(result == Failure::Rails && boot.detail == -15 && boot.step == Step::Bandwidth &&
                   writes && !doorbells && !boot.bank[0].program.writes && !boot.bank[1].program.writes);
        if (i == 13)
            assert(result == Failure::Rails && boot.detail == -15 && !writes);
        if (i == 7)
            assert(result == Failure::Hfi && doorbells == 2 && boot.start.protocol.firmware_error == 37);
        if (i == 8)
            assert(result == Failure::Graphics && doorbells == 5 && !boot.gx.gx_on);
        if (i==21 || i==22) {
            assert(result==Failure::None && boot.step==Step::GxReady);
            unsigned used=0;
            for (unsigned j=0;j<12;++j) {
                const auto &route=boot.bank[j>=8].routes[j<8 ? j : j-8];
                const unsigned wanted=(i==22 && j>=3 && j<=8) ? j : 11-j;
                assert(route.slot==wanted && !(used & (1u<<wanted)));
                assert((mmu[0x800/4+wanted]&0xffff)==route.sid);
                used |= 1u<<wanted;
            }
            assert(used==0xfff);
        }
        if (i == 9)
            assert(result == Failure::None && boot.step == Step::GxReady && boot.gx.gx_on &&
                   !boot.poisoned && doorbells == 5 && boot.start.protocol.published_commands == 4 &&
                   (cc[0x1064 / 4] & 1) && boot.start.load.blocks == 15);
        if (i == 1)
            assert(result == Failure::Ownership && !powerCalls && !writes);
        if (i == 2)
            assert(result == Failure::Rails && !writes);
        if (i == 3)
            assert(result == Failure::Clock && !writes);
        if (i == 17 || i == 18)
            assert(result == Failure::Ownership && boot.detail == -104 && doorbells == (i==17 ? 0u : 4u));
        if (i == 4 || (i >= 14 && i <= 16) || (i>=19 && i<=20) || i>=23)
            assert(result == Failure::Smmu && !boot.bank[0].program.writes && !boot.bank[1].program.writes);
        if (i == 5)
            assert(result == Failure::Hfi && boot.start.load.phase == 2 && !doorbells);
        if (i == 6) {
            assert(result == Failure::Hfi && boot.start.protocol_status == AdrenoHfiStartupTimeout);
            assert(doorbells == 1 && !boot.start.protocol.acknowledged_stages && !boot.gx.gx_on);
            assert(regs[0][0x5182] == 0x06090000 && regs[0][0x5185] == 0x60008000);
            assert(regs[0][0x5100] == 0x60004003);
            assert(!memcmp(heap, gm.data() + 11 * 16 + 16 + 476 + 16, 54472));
        }
        unsigned last = writes;
        assert(start(boot, provider) == Failure::State && last == writes);
    }
    puts("PASS leased SMR reorder, mixed EXIDS, duplicates, masks, occupied slots and short bank");
    puts("PASS both context banks checked before writes, including busy/faulted/missing CB1");
    puts("PASS MC0/SH0/ACV/MX insufficient votes stopped before SMMU, MX checked before clocks");
    puts("PASS test peer only: 4 HFI startup messages + initial vote + GX handshake; firmware rejection "
         "and stale ACK stopped");
    puts("PASS isolated failures: invalid lease, denied power, clock read, conflicting SID, RSCC timeout, "
         "missing HFI ACK, no replay");
}
