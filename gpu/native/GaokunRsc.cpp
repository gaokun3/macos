// SPDX-License-Identifier: BSD-2-Clause-Patent
// Linux rpmh-rsc.c and bcm-voter.c, SC8280XP DRV2. Active requests only.
// The platform owns interrupt routing and cleanup after any uncertain command.
#include "GaokunRsc.h"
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
namespace gaokun {
// GaokunCold holds the shared HLOS MX/CX and MC0/SH0 envelope until
// reboot. Verify it rather than reprogramming another client's BCM vote.
// The GMU owns the per-OPP ARC vote uploaded at cold start.
bool dcvsBudget(const Rsc &r, const Device &d, unsigned level) {
    if (level < 1 || level > 6) return false;
    const auto &l = r.lease;
    const auto &g = d.grant;
    if (!valid(l,d.request) || r.stage != Rsc::Ready || r.error ||
        r.drvId != 0x20400 || r.confirmed != 9 || !r.healthy || r.healthy(r.cookie) ||
        g.cx != cxCount-1 || g.mx != mxCount-1 || g.gfx != d.request.gfx_index ||
        g.mc0 != bcmMax || g.sh0 != bcmMax || !(g.acv & 8u) ||
        l.average[0] != bcmMax || l.average[1] != bcmMax ||
        l.peak[0] != bcmMax || l.peak[1] != bcmMax || !(l.peak[2] & 8u) ||
        d.hfi.gpu_count != 9 || d.hfi.bandwidth_count != 1 ||
        !d.gmu.startup.completed || d.start.protocol.acknowledged_stages != 0xc6 ||
        d.hfi.gpu[level].hz != gpu_hz[level] || !gpu_peak[level]) return false;
    const uint32_t vote = d.hfi.gpu[level].vote;
    const unsigned primary = vote & 255u, secondary = (vote >> 8) & 255u;
    auto corner = [](const uint8_t *table, unsigned index) {
        return unsigned(table[2*index]) | (unsigned(table[2*index+1]) << 8);
    };
    return primary && primary < gfxCount && secondary && secondary <= g.mx &&
           (vote >> 16) == gpu_level[level] && corner(gfx,primary) == gpu_level[level] &&
           corner(mx,secondary) >= gpu_level[level];
}

// Share the post-boot DRV2 lease. Do not overlap the MP and video clients
// or reuse an active slot whose completion is unknown.
struct RscBatch {
    uint32_t address[3], value[3];
};
static int applyVotes(const Rsc &owner,const RscBatch *requests,unsigned count) {
    static unsigned locked;
    if(__atomic_exchange_n(&locked,1u,__ATOMIC_ACQUIRE))return -62;
    Rsc batch=owner;
    const auto layout=qcom_rsc_layout(owner.drvId);
    const size_t slot=tcsBase+owner.lease.tcs*layout.tcs_stride;
    auto read=[&](size_t off,uint32_t &out) {
        return !owner.healthy(owner.cookie) && !owner.io.read32(owner.io.cookie,off,&out) &&
               !owner.io.barrier(owner.io.cookie) && out!=UINT32_MAX;
    };
    uint32_t saved=0,seen=0;
    if(!read(tcsBase,saved) || !read(slot+layout.wait_for_cmpl,seen) || seen)return -60;
    for(unsigned i=0;i<count;++i)
        if(int rc=send(batch,requests[i].address,requests[i].value))return rc;
    if(!read(tcsBase,seen) || seen!=saved ||
       !read(slot+layout.wait_for_cmpl,seen) || seen ||
       !read(slot+layout.cmd_enable,seen) || seen ||
       !read(slot+layout.control,seen) || seen ||
       !read(slot+layout.status,seen) || !(seen&1u) ||
       batch.confirmed-owner.confirmed!=3*count)return -61;
    __atomic_store_n(&locked,0u,__ATOMIC_RELEASE);
    return 0;
}

static bool activeLease(const Rsc &owner,const Image &db) {
    return owner.stage==Rsc::Ready && owner.lease.exclusive && owner.lease.known &&
           owner.lease.tcs<=1 && owner.drvId==0x20400 && !owner.error &&
           owner.confirmed==9 && !owner.healthy(owner.cookie) && verifyCmdDb(db.data,db.bytes);
}

// SC8280XP iris_opp_table and interconnect/qcom/sc8280xp.c. MX, MC0,
// SH0 and ACV are already held by the GPU owner. Unlike SM8550, MM1 is
// a bandwidth resource here. CN1 includes the Venus configuration slave.
int voteVideoRails(const Rsc &owner,const Image &db) {
    if(!activeLease(owner,db) || owner.lease.mx!=mxCount-1)return -1;
    QcomRpmhResource mmcx{};
    uint32_t corner=0;
    if(qcom_cmd_db_find(db.data,db.bytes,"mmcx.lvl",&mmcx) ||
       qcom_rpmh_level_index(&mmcx,UINT32_MAX,&corner) || !corner ||
       mmcx.levels[corner]<256 || mmcx.levels[corner]>512)return -2;
    RscBatch request{};
    const char *names[]={"mmcx.lvl","CN1","MM1"};
    for(unsigned i=0;i<3;++i) {
        gpb_cmd_db_entry v{};
        if(gpb_cmd_db_find(db.data,db.bytes,names[i],&v) || v.slave!=(i?5u:3u) ||
           (v.address>>16)!=v.slave || (v.address&3) || (i && v.aux_bytes!=8) ||
           (!i && v.address!=mmcx.address))return -10-int(i);
        constexpr uint32_t reserved[]={MC0,SH0,ACV,SN0,SN4,CE0,CN0,gfxAddress,cxAddress,mxAddress};
        for(auto address:reserved)if(address==v.address)return -20-int(i);
        for(unsigned j=0;j<i;++j)if(request.address[j]==v.address)return -30-int(i);
        request.address[i]=v.address;
        // Match the boot-time shared HLOS envelope. Do not lower display votes.
        request.value[i]=i?0x6fffffffu:corner;
    }
    return applyVotes(owner,&request,1);
}

int voteCoverRails(const Rsc &owner,const Image &db) {
    if(!activeLease(owner,db))return -1;
    constexpr struct {const char *name; uint32_t mv;} rails[]={
        {"ldod10",912},{"ldoc8",1800},{"ldod2",3072},
        {"ldob1",912},{"ldod8",912},{"ldoc1",1800},{"ldod7",3072}
    };
    uint32_t base[7]{};
    for(unsigned i=0;i<7;++i) {
        gpb_cmd_db_entry v{};
        if(gpb_cmd_db_find(db.data,db.bytes,rails[i].name,&v) || v.slave!=4 ||
           !v.address || v.address>UINT32_MAX-8 || (v.address&3))return -10-int(i);
        // Check all three VRM words against the other DRV2 clients.
        constexpr uint32_t reserved[]={MC0,SH0,ACV,SN0,SN4,CE0,CN0,
                                       gfxAddress,cxAddress,mxAddress};
        for(auto address:reserved)
            if(address>=v.address && address<=v.address+8)return -30-int(i);
        for(unsigned j=0;j<i;++j)
            if(base[j]<=v.address+8 && v.address<=base[j]+8)return -20-int(i);
        base[i]=v.address;
    }
    RscBatch requests[7]{};
    for(unsigned i=0;i<7;++i)
        requests[i]={{base[i],base[i]+8,base[i]+4},{rails[i].mv,7,1}};
    return applyVotes(owner,requests,7);
}
}
#endif
