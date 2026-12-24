// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP mdss0 IDs: gaokun3-linux fc0dc32e1664 sc8280xp.dtsi.
// GR0/GR1/CB fields: arm-smmu.h and GaokunMpCheck::Route (#7094..7607).
// Strictly read-only: no writes, no fault clears, no raw TTBR/PA logging.
#pragma once
#include "GaokunDpuProbe.h"

namespace gaokun::mdss {
constexpr unsigned kGroups=212, kBanks=127, kId=0x1000, kMask=0x402;
constexpr unsigned kAppsBase=0x15000000u, kCbSpaceOff=0x80000u, kCbStride=0x1000u;
constexpr unsigned kReservedCpnpCb=15u;
constexpr unsigned sid(unsigned i) {return kId | ((i&1)<<1) | ((i&2)<<9);}
static_assert(sid(0)==0x1000 && sid(1)==0x1002 && sid(2)==0x1400 && sid(3)==0x1402);
struct Report {
    unsigned hit=0, dup=0, translation=0, bypass=0, fault=0;
    unsigned first=0, second=0, shared=0, banks=0;
    unsigned directCb=0xffu, directType=0xffu, nestedCb=0xffu;
    // Masks are indexed by sid(i). CBAR describes routing, not SCTLR.M,
    // ownership or a usable mapping. No identities or addresses are logged.
    void format(const char *state,char *out,size_t cap) const {
        snprintf(out,cap,"DPU5 end=%s hit=%x dup=%x tr=%x bp=%x ft=%x s1=%x s2=%x share=%x banks=%u",
                 state,hit,dup,translation,bypass,fault,first,second,shared,banks);
    }
};

struct BankReport {
    bool valid=false, nested=false, ttbr0Nz=false, stable=false;
    unsigned cb=0xffu, next=0xffu;
    unsigned va64=0, s2Va64=0;
    unsigned s1M=0, s1Stall=0, s1Tcr=0, s1Tcr2=0, s1Fsr=0;
    unsigned s2M=0, s2Stall=0, s2Fsr=0;
    // Read-only context bank metadata only; never logs TTBR/PA/IOVA values.
    void format(const char *state,char *out,size_t cap) const {
        snprintf(out,cap,
            "DPU5B end=%s cb=%u s2=%u va=%u/%u s1m=%u st=%u tcr=%x/%x fsr=%x tt0=%u s2m=%u/%x",
            state,cb,next,va64,s2Va64,s1M,s1Stall,s1Tcr,s1Tcr2,s1Fsr,unsigned(ttbr0Nz),s2M,s2Fsr);
    }
};

struct Snapshot {
    uint32_t smr[kGroups], s2cr[kGroups], attr[kBanks], cba2r[kBanks];
    template<class Bus> const char *capture(Bus &bus,Report &out) {
        out={};
        if (!bus.map(kAppsBase,0x2000)) return "map";
        const auto cr=bus.read(0);
        if ((cr&9) || bus.read(0x20)!=0x7c017ed4 || bus.read(0x24)!=0x6000007f ||
            bus.read(0x28)!=0x5111) return "layout";
        if (bus.read(0x48)) return "fault";
        for (unsigned i=0;i<kGroups;++i) {
            smr[i]=bus.read(0x800+4*i);
            if (smr[i]==UINT32_MAX) return "smr";
            if (!(smr[i]>>31)) continue;
            const auto r=s2cr[i]=bus.read(0xc00+4*i);
            if (((r>>16)&3)==3 || (!((r>>16)&3) && (r&255)>=kBanks)) return "route";
        }
        for (unsigned i=0;i<kBanks;++i)
            if ((attr[i]=bus.read(0x1000+4*i))==UINT32_MAX) return "attr";
        // Reject changes including a newly overlapping SMR, not just changes
        // to the first matching entry. Never publish a partial classification.
        for (unsigned i=0;i<kGroups;++i)
            if (bus.read(0x800+4*i)!=smr[i] ||
                ((smr[i]>>31) && bus.read(0xc00+4*i)!=s2cr[i])) return "drift";
        for (unsigned i=0;i<kBanks;++i)
            if (bus.read(0x1000+4*i)!=attr[i]) return "drift";
        if (bus.read(0)!=cr || bus.read(0x48)) return "drift";
        return classify(out);
    }

    // Strictly read-only inspection of MDSS's single unshared context bank
    // (and its nested stage-2 bank, if CBAR.TYPE==3). Matches GaokunMpCheck::Route
    // guardrails: requires stable exclusive route, never touches reserved CB15.
    template<class GrBus,class CbBus>
    const char *inspectBank(GrBus &gr,CbBus &cb1,CbBus &cb2,const Report &r,BankReport &out) {
        out={};
        if (r.hit!=15 || r.dup || r.translation!=15 || r.shared || r.banks!=1 ||
            r.directCb>=kBanks || r.directCb==kReservedCpnpCb) return "skip";
        const unsigned cb=r.directCb;
        const unsigned type=r.directType;
        if (type!=0 && type!=1 && type!=3) return "type";
        const uint32_t fmt1=gr.read(0x1800+4*cb);
        if (fmt1==UINT32_MAX || gr.read(0x48) || gr.read(0x1000+4*cb)!=attr[cb]) return "drift";
        out.cb=cb;
        out.va64=fmt1&1u;
        if (!cb1.map(kAppsBase+kCbSpaceOff+cb*kCbStride,0x100)) return "cb1map";
        const uint32_t sctlr1=cb1.read(0x000);
        const uint32_t tcr2_1=cb1.read(0x010);
        const uint32_t tt0lo=cb1.read(0x020);
        const uint32_t tt0hi=cb1.read(0x024);
        const uint32_t tcr1=cb1.read(0x030);
        const uint32_t fsr1=cb1.read(0x058);
        if (sctlr1==UINT32_MAX || fsr1==UINT32_MAX || (!sctlr1 && !fsr1)) return "cb1raz";
        out.s1M=sctlr1&1u;
        out.s1Stall=(sctlr1>>7)&1u;
        out.s1Tcr=tcr1;
        out.s1Tcr2=tcr2_1;
        out.s1Fsr=fsr1;
        out.ttbr0Nz=(tt0lo|tt0hi)!=0u;
        if (type==3) {
            const unsigned next=r.nestedCb;
            if (next>=kBanks || next==cb || next==kReservedCpnpCb) return "s2bad";
            const uint32_t fmt2=gr.read(0x1800+4*next);
            if (fmt2==UINT32_MAX || gr.read(0x1000+4*next)!=attr[next]) return "drift";
            out.nested=true;
            out.next=next;
            out.s2Va64=fmt2&1u;
            if (!cb2.map(kAppsBase+kCbSpaceOff+next*kCbStride,0x100)) return "cb2map";
            const uint32_t sctlr2=cb2.read(0x000);
            const uint32_t fsr2=cb2.read(0x058);
            if (sctlr2==UINT32_MAX || fsr2==UINT32_MAX || (!sctlr2 && !fsr2)) return "cb2raz";
            out.s2M=sctlr2&1u;
            out.s2Stall=(sctlr2>>7)&1u;
            out.s2Fsr=fsr2;
            if (cb2.read(0x000)!=sctlr2 || cb2.read(0x058)!=fsr2) return "drift";
        }
        if (cb1.read(0x000)!=sctlr1 || cb1.read(0x058)!=fsr1 ||
            gr.read(0x1000+4*cb)!=attr[cb] || gr.read(0x48)) return "drift";
        out.valid=true;
        out.stable=true;
        return "ready";
    }
private:
    const char *classify(Report &out) const {
        Report r{};
        unsigned seen[4]{};
        for (unsigned i=0;i<kGroups;++i) {
            const unsigned m=smr[i];
            if (!(m>>31)) continue;
            const unsigned mask=(m>>16)&0x7fff;
            unsigned bits=0;
            for (unsigned n=0;n<4;++n)
                if (!((sid(n)^m)&0x7fff&~mask)) bits|=1u<<n;
            if (!bits) continue;
            r.dup|=bits&r.hit;
            r.hit|=bits;
            if (mask&~kMask) r.shared|=bits;
            const auto kind=(s2cr[i]>>16)&3;
            if (kind==1) {r.bypass|=bits;continue;}
            if (kind==2) {r.fault|=bits;continue;}
            r.translation|=bits;
            const unsigned cb=s2cr[i]&255, type=(attr[cb]>>16)&3;
            if (type==2) r.fault|=bits; // S1 + S2 fault
            if (type!=0) r.first|=bits;
            if (type==0 || type==3) r.second|=bits;
            if (type==3) {
                const unsigned next=(attr[cb]>>8)&255;
                if (next>=kBanks || next==cb || ((attr[next]>>16)&3)!=0 ||
                    ((attr[cb]^attr[next])&255)) return "nested";
            }
            // Any incoming CBAR reference or additional, non-MDSS stream
            // on this bank vetoes exclusivity. Do not infer ownership even
            // from a zero share mask.
            for (unsigned j=0;j<kBanks;++j)
                if (((attr[j]>>16)&3)==3 && ((attr[j]>>8)&255)==cb) r.shared|=bits;
            for (unsigned j=0;j<kGroups;++j) {
                if (!(smr[j]>>31) || (s2cr[j]&0x300ff)!=cb) continue;
                if ((((smr[j]>>16)&0x7fff)|(smr[j]^kId))&0x7fff&~kMask) r.shared|=bits;
            }
            unsigned n=0;
            while (n<r.banks && seen[n]!=cb) ++n;
            if (n==r.banks && r.banks<4) seen[r.banks++]=cb;
        }
        if (r.banks==1 && r.translation==15 && !r.shared) {
            r.directCb=seen[0];
            r.directType=(attr[r.directCb]>>16)&3;
            if (r.directType==3) r.nestedCb=(attr[r.directCb]>>8)&255;
        }
        out=r;
        return r.dup ? "ambiguous" : r.hit!=15 ? "partial" : r.fault ? "blocked" : "stable";
    }
};
} // namespace gaokun::mdss
