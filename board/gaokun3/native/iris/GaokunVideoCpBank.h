// SPDX-License-Identifier: GPL-2.0-only
// Pinned Linux qcom_cpnp_program and iris_enc_arp_to_cp_nonpixel.
// The regular decoder and ADSP keep their original ArmSmmu4K policy.
#pragma once
#include "GaokunVideoDma.h"
#include "GaokunEncoderSlots.h"
#include "ArmSmmu4KAudit.h"
#include "ArmSmmu4KStreams.h"
#include "IrisCpPins.h"
#include "GaokunVideoCpReport.h"

extern "C" {
extern decltype(ArmSmmu4KProgramDisabledContext) GkCpProgramDisabledContext;
extern decltype(ArmSmmu4KDisableOwnedContext) GkCpDisableOwnedContext;
extern decltype(ArmSmmu4KObserveOwnedContext) GkCpObserveOwnedContext;
extern decltype(ArmSmmu4KCheckFaultedStreams) GkCpCheckFaultedStreams;
extern decltype(ArmSmmu4KAttachStreams) GkCpAttachStreams;
extern decltype(ArmSmmu4KFaultStreams) GkCpFaultStreams;
extern decltype(ArmSmmu4KObserveStreams) GkCpObserveStreams;
extern decltype(ArmSmmu4KAuditDeclaredContext) GkCpAuditDeclaredContext;
extern decltype(ArmSmmu4KObserveAuditedContext) GkCpObserveAuditedContext;
}

namespace gaokun::video::cp {
constexpr unsigned bank=GK_CPNP_CB_IDX, context=kAperture/2+bank*kPage, attr=kPage+4*bank;
constexpr unsigned base=GK_CPNP_IOVA_START, bytes=13*16384, pool=16384, polls=100000;
// ARM_SMMU_CB_FSR_FORMAT [10:9] is the selected translation format.
// CB15 reads 0x400 with VA64, including after disable + TLB sync.
// Reject errors, unknown bits and failed reads. Do not mask the global FSR.
constexpr bool contextClean(uint32_t fsr) {return !(fsr & ~GK_CPNP_FSR_FORMAT);}
static_assert(!(kContextFaults & GK_CPNP_FSR_FORMAT));
static_assert(bank==kArpBank && bank==15 && GK_CPNP_CBAR==0x1a20b);
static_assert(GK_CPNP_SMMU_BASE==kAppsSmmuBasePa && kSmmuSidArp==GK_CPNP_SID &&
              kSmmuSidMask==GK_CPNP_SID_MASK && base+bytes<=GK_CPNP_IOVA_END);
// DomainIo uses this restriction only on the diagnostic build, and
// only after both slots have passed a fresh survey under the media lease.
inline bool allows(const ArmSmmu4KStream (&s)[2],const uint32_t (&old)[2],
                   unsigned reserved,size_t off,uint32_t val) {
    if (reserved!=2 || (off&3) || s[0].slot==s[1].slot) return false;
    for (unsigned i=0;i<2;++i)
        if (s[i].slot>=kSmmuGroups || s[i].sid!=(kSmmuSidArp|i*kSmmuSidMask) ||
            (old[i] && old[i]!=kFault)) return false;
    if (off==attr) return val==GK_CPNP_CBAR || val==kFault;
    if (off==attr+0x800) return val<=1;
    for (unsigned i=0;i<2;++i) {
        if (off==0x800+4*s[i].slot) return !val || val==(0x80000000u|s[i].sid);
        if (off==0xc00+4*s[i].slot) return val==old[i] || val==kFault || val==bank;
    }
    if (off<context) return false;
    switch (off-context) {
        case 0: case 0x10: case 0x30: case 0x38: case 0x3c: return true;
        case 0x58: case 0x7f0: return val==UINT32_MAX;
        case 0x610: return val==bank;
        default: return false;
    }
}
// Two exact SIDs are equivalent to the single Linux 0x2a04/0x400 SME.
// Never publish a wildcard or repurpose an enabled route.
struct Bank {
    const ArmSmmu4KIo &io;
    Report &r;
    ArmSmmu4KStream route[2]{};
    unsigned original[2]{},claimed=0,policy=0;
    ArmSmmu4KStreamState link{};
    ArmSmmu4KConfig lower{};
    ArmSmmu4KResult tables{};
    ArmSmmu4KContextConfig cfg{};
    ArmSmmu4KRange ranges[gk_enc_slots]{};
    unsigned slots=1;
    ArmSmmu4KContextImage initial{};
    uint64_t *cpu=nullptr;
    bool enabled=false, touched=false;

    uint32_t read(unsigned off) const {
        uint32_t v=0;
        return io.read32(io.cookie,off,&v) ? UINT32_MAX : v;
    }
    bool put(unsigned off,uint32_t v) const {
        return !io.write32(io.cookie,off,v) && !io.barrier(io.cookie) && read(off)==v;
    }
    bool restore64(unsigned off,uint64_t v) const {
        uint64_t got=0;
        return !io.write64(io.cookie,off,v) && !io.barrier(io.cookie) &&
               !io.read64(io.cookie,off,&got) && got==v;
    }
    bool stable(bool live) const {
        if (read(0)!=policy || !globalPolicy(policy) || read(0x48)) return false;
        for (unsigned i=0;i<kSmmuBanks;++i) {
            const auto v=read(kPage+i*4);
            if (v==UINT32_MAX || (((v>>16)&3u)==3u && ((v>>8)&255)==bank)) return false;
        }
        for (unsigned i=0;i<kSmmuGroups;++i) {
            const auto m=read(0x800+4*i);
            if (m==UINT32_MAX) return false;
            if (!(m>>31)) continue;
            const auto dest=read(0xc00+4*i);
            if (dest==UINT32_MAX || m!=read(0x800+4*i)) return false;
            if (live && (i==route[0].slot || i==route[1].slot)) {
                const auto &expected=route[i==route[1].slot];
                if (m!=(0x80000000u|expected.sid) || dest!=bank) return false;
                continue;
            }
            if ((!(dest&0x30000) && (dest&255)==bank) || smrMatchesSid(m,kSmmuSidArp) ||
                smrMatchesSid(m,kSmmuSidArp|kSmmuSidMask)) return false;
        }
        return read(0)==policy && !read(0x48);
    }
    // Unused context banks can retain both TTBRs (also see the unassigned
    // case of arm_smmu_write_context_bank in the pinned Linux). Do not
    // follow them. Require the bank to be disabled and disconnected,
    // and compare the entire saved image before AND after the trial.
    bool unchanged(const ArmSmmu4KContextImage &saved) const {
        uint64_t lo=0,hi=0;
        return read(attr)==kFault && !read(attr+0x800) && !(saved.sctlr&1) &&
               read(context)==saved.sctlr && contextClean(read(context+0x58)) && !(read(context+0x7f4)&1) &&
               read(context+0x10)==saved.tcr2 && read(context+0x30)==saved.tcr &&
               read(context+0x38)==saved.mair0 && read(context+0x3c)==saved.mair1 &&
               !io.read64(io.cookie,context+0x20,&lo) && !io.read64(io.cookie,context+0x28,&hi) &&
               saved.ttbr0==lo && saved.ttbr1==hi && read(context)==saved.sctlr;
    }
    bool survey() {
        r.step=1; r.code=101;
        policy=read(0);
        if (read(0x20)!=0x7c017ed4 || read(0x24)!=0x6000007f || read(0x28)!=0x5111 ||
            !stable(false) || read(attr)!=kFault) return false;
        r.code=102;
        r.attr2=read(attr+0x800);r.ctl=read(context);r.fsr=read(context+0x58);
        if (r.attr2 || (r.ctl&1) || !contextClean(r.fsr) || (read(context+0x7f4)&1)) return false;
        r.code=103;
        initial.sctlr=r.ctl;
        initial.tcr2=read(context+0x10); initial.tcr=read(context+0x30);
        initial.mair0=read(context+0x38); initial.mair1=read(context+0x3c);
        if (initial.tcr==UINT32_MAX || initial.tcr2==UINT32_MAX ||
            io.read64(io.cookie,context+0x20,&initial.ttbr0) ||
            io.read64(io.cookie,context+0x28,&initial.ttbr1)) return false;
        r.code=104;
        r.ttbr=(initial.ttbr0!=0) | (unsigned(initial.ttbr1!=0)<<1);
        if (initial.ttbr0==UINT64_MAX || initial.ttbr1==UINT64_MAX ||
            initial.mair0==UINT32_MAX || initial.mair1==UINT32_MAX ||
            !unchanged(initial)) return false;
        r.code=105;
        unsigned used=0;
        for (unsigned i=kSmmuGroups;i && used<2;--i) {
            const unsigned slot=i-1;
            if (read(0x800+4*slot)) continue;
            const auto old=read(0xc00+4*slot);
            if (old && old!=kFault) continue;
            original[used]=old;
            route[used]={slot,uint16_t(kSmmuSidArp | used*kSmmuSidMask)};
            ++used;
        }
        if (used!=2 || read(context)!=r.ctl || !stable(false)) return false;
        r.code=0;
        return true;
    }
    static int descriptor(void *cookie,uint64_t pa,uint64_t *out) {
        auto &b=*static_cast<Bank *>(cookie);
        if (!out || !b.cpu || (pa&7) || pa<b.lower.table_physical ||
            pa-b.lower.table_physical>=pool) return 1;
        *out=static_cast<volatile uint64_t *>(b.cpu)[(pa-b.lower.table_physical)/8];
        return 0;
    }
    bool audit(bool live) {
        unsigned char visited[pool/kPage]{};
        ArmSmmu4KAuditRegion region{ranges,slots,pool/kPage,pool/8,visited,sizeof(visited)};
        ArmSmmu4KAuditConfig graph{{this,descriptor},&region,nullptr};
        ArmSmmu4KAuditResult checked{};
        r.code=live ? GkCpObserveAuditedContext(&io,bank,&cfg,&graph,&checked) :
                      GkCpAuditDeclaredContext(&cfg,&graph,&checked);
        r.seen=unsigned(checked.lower.leaf_pages);
        return !r.code && checked.complete && r.seen==slots*bytes/kPage;
    }
    bool build(uint64_t *mem,uint64_t pt,uint64_t data,unsigned count=1) {
        static_assert(base==gk_enc_base && bytes==gk_enc_backing && bytes<gk_enc_stride);
        if (count!=1 && count!=gk_enc_slots) return false;
        const uint64_t total=uint64_t(count)*bytes;
        if (!mem || (uintptr_t(mem)&7) || !pt || !data || ((pt|data)&(pool-1)) ||
            pt>(1ull<<36)-pool || data>(1ull<<36)-total ||
            (pt<data+total && data<pt+pool)) return false;
        r.step=2;
        cpu=mem;
        slots=count;
        lower={36,36,pt,slots*bytes/kPage};
        for (unsigned j=0;j<slots;++j)
            ranges[j]={base+j*gk_enc_stride,data+j*bytes,bytes,ArmSmmu4KRead|ArmSmmu4KWrite,0,2};
        r.code=ArmSmmu4KBuild(&lower,ranges,slots,cpu,pool/kPage,&tables);
        r.leaves=unsigned(tables.leaf_pages);
        if (r.code || r.leaves!=slots*bytes/kPage || tables.table_pages!=3 || io.barrier(io.cookie))return false;
        cfg.lower=&lower;cfg.lower_tables=&tables;cfg.asid=bank;
        return audit(false);
    }
    // Caller holds the media lease for the entire quiescent map/unmap.
    // This path is intentionally separate from the running decoder worker.
    bool claim() {
        r.step=3;
        if (!stable(false) || !unchanged(initial)) return false;
        for (unsigned i=0;i<2;i++) {
            const auto off=route[i].slot*4;
            if (read(0x800+off) || read(0xc00+off)!=original[i]) return false;
            ++claimed;
            if (!put(0xc00+off,kFault)) return false;
        }
        ArmSmmu4KStreamResult sr{};
        r.code=GkCpCheckFaultedStreams(&io,route,2,bank,&sr);
        return !r.code;
    }
    bool start() {
        if (!claim()) return false;
        r.step=4;
        ArmSmmu4KProgramResult pr{};
        r.code=GkCpProgramDisabledContext(&io,bank,&cfg,polls,&pr);
        touched=pr.writes!=0;
        if (r.code) {
            if (touched && pr.must_retain_tables) r.held=true;
            return false;
        }
        enabled=true;
        r.step=5;
        if (!stable(false) || !audit(true)) return false;
        r.step=6;
        ArmSmmu4KStreamResult sr{};
        r.code=GkCpAttachStreams(&io,&link,route,2,bank,&cfg,&sr);
        if (r.code) return false;
        r.step=7;
        r.code=GkCpObserveStreams(&io,&link,&cfg,&sr);
        if (r.code || !stable(true) || !audit(true)) return false;
        r.attached=sr.streams_verified;
        return r.attached==2;
    }
    bool finish() {
        if (r.held || link.poisoned) return false;
        ArmSmmu4KStreamResult sr{};
        if (link.attached) {
            if (!stable(true) || GkCpObserveStreams(&io,&link,&cfg,&sr) ||
                GkCpFaultStreams(&io,&link,&sr)) return false;
        }
        // Restore the original invalid slots only after the kit read back
        // FAULT for both streams. Never erase a slot claimed elsewhere.
        while (claimed) {
            const unsigned n=claimed-1,off=route[n].slot*4;
            const auto m=read(0x800+off);
            if (read(0xc00+off)!=kFault ||
                (m && (m!=(0x80000000u|route[n].sid) || !put(0x800+off,0))) ||
                !put(0xc00+off,original[n])) return false;
            --claimed;
        }
        if (!stable(false)) return false;
        if (enabled) {
            ArmSmmu4KProgramResult off{};
            if (GkCpDisableOwnedContext(&io,bank,&cfg,polls,&off) ||
                off.must_retain_tables || !off.disabled_verified || !off.tlb_synchronized) return false;
            enabled=false;
        }
        if (touched) {
            // No live routes, M=0, completed TLBI. First remove references
            // to our tables, then restore the original register format.
            // As in Linux, TCR2/TCR must precede TTBR writes (ASID width).
            r.code=201;
            if (read(context) || read(attr)!=GK_CPNP_CBAR || read(attr+0x800)!=1 ||
                !contextClean(read(context+0x58)) || !restore64(context+0x20,0) || !restore64(context+0x28,0))
                return false;
            r.code=202;
            if (!put(attr+0x800,0) || !put(attr,kFault) ||
                !put(context+0x10,initial.tcr2) || !put(context+0x30,initial.tcr)) return false;
            r.code=203;
            if (!restore64(context+0x20,initial.ttbr0) || !restore64(context+0x28,initial.ttbr1) ||
                !put(context+0x38,initial.mair0) || !put(context+0x3c,initial.mair1) ||
                !put(context,initial.sctlr)) return false;
            touched=false;
            r.code=0;
        }
        return unchanged(initial) && stable(false);
    }
    bool check(uint64_t *mem,uint64_t pt,uint64_t data) {
        return survey() && execute(mem,pt,data);
    }
    bool execute(uint64_t *mem,uint64_t pt,uint64_t data) {
        if (!build(mem,pt,data)) return false;
        const bool ok=start();
        const auto failed=r.code;
        if (!finish()) {r.held=true;return false;}
        r.restored=true;
        if (ok) r.step=8;
        else r.code=failed;
        return ok;
    }
};
} // namespace gaokun::video::cp
