// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP internal MP only. Based on GaokunUsbXhci.cpp probeSmmuInfo,
// gaokun3-dev/linux arm-smmu.h, dwc3/{host.c,core.h}, xhci{,-mem}.c,
// and the local Piano-derived one-command diagnostic. Never program an
// SMMU register or use a firmware DMA buffer. No USB requests or input data.
#include "GaokunUsb.h"
#include "ArmSmmu4KTableMemory.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
#include <machine/machine_routines.h>
extern "C" {
void gaokun_usb_checkpoint(void);
unsigned int pmap_cache_attributes(ppnum_t);
extern uint64_t vm_first_phys;
extern uint64_t vm_last_phys;
extern unsigned long gPhysBase, real_phys_size;
extern vm_offset_t arm_vm_kernelcache_phys_start, arm_vm_kernelcache_phys_end;
boolean_t pmap_valid_page(ppnum_t);
vm_map_address_t phystokv_range(uint64_t,vm_size_t *);
uint64_t kvtophys(vm_offset_t);
}

namespace gkusb {
static bool coverFlag(const char *name) {
    unsigned requested=gaokun_cover_mode()==1?1u:0u;
    (void)PE_parse_boot_argn(name,&requested,sizeof(requested));
    return requested==1u;
}
bool checkRequested() { return coverFlag("gaokun-usb-check"); }
bool contextCheckRequested() { return coverFlag("gaokun-usb-cb"); }
bool nestedCheckRequested() { return coverFlag("gaokun-usb-s2"); }
bool domainAuditRequested() {
    unsigned requested=0;
    return PE_parse_boot_argn("gaokun-usb-audit",&requested,sizeof(requested)) && requested==1;
}
bool poolAuditRequested() {
    unsigned requested=0;
    return PE_parse_boot_argn("gaokun-usb-pool",&requested,sizeof(requested)) && requested==1;
}
bool pageProofRequested() {
    unsigned requested=0;
    return PE_parse_boot_argn("gaokun-usb-proof",&requested,sizeof(requested)) && requested==1;
}
static bool cb100BypassRequested() { return coverFlag("gaokun-usb-cb100"); }

namespace {
constexpr unsigned apps=0x15000000,aperture=0x100000;
constexpr unsigned gsts=0xc118,hwparams0=0xc140,mfindex=0x1000;
constexpr unsigned busErrors=(1u<<4)|(1u<<5); // address valid, CSR timeout
constexpr unsigned bypass=1,translate=0,fault=2;
// arm-smmu.h: CBAR.TYPE == S1_TRANS_S2_BYPASS and SCTLR.M == 0.
// qcom_smmu_cfg_probe uses this combination to emulate bypass. Do not
// reproduce the Linux probe writes. Only a successful DMA test can
// qualify this path for the Apple host.
constexpr bool cbBypass(unsigned cbar,unsigned sctlr,unsigned fsr) {
    return ((cbar>>16)&3)==1 && !(sctlr&1) && !(fsr&cbFaultBits);
}
static_assert(cbBypass(1u<<16,1u<<7,0x400) && !cbBypass(0,0,0));
static_assert(!cbBypass(1u<<16,1,0) && !cbBypass(1u<<16,0,1u<<30));
static_assert(!cbBypass(2u<<16,0,0) && !cbBypass(3u<<16,0,0));

// Arm IHI 0062D.c, pp. 2-49, 10-246..248. CBAR.TYPE=3 provides
// a link, not an assurance that either stage is enabled or disabled.
// #7194 has VMID16EN=0. Compare tags locally, never log their values.
constexpr unsigned contextType(unsigned attr) {return (attr>>16)&3;}
constexpr unsigned nextContext(unsigned attr) {return (attr>>8)&255;}
constexpr bool disabled(unsigned ctl,unsigned fsr) {
    return !(ctl&1) && !(fsr&cbFaultBits);
}
constexpr bool nestedPair(unsigned first,unsigned second) {
    return first!=UINT32_MAX && contextType(first)==3 && contextType(second)==0 &&
           !((first^second)&255);
}
static_assert(nextContext(0x30a04)==10 && nestedPair(0x30a04,4));
static_assert(!nestedPair(0x30a04,5) && !nestedPair(0x30a04,0x10004));
static_assert(!disabled(1,0) && !disabled(0,1u<<30) && !disabled(UINT32_MAX,UINT32_MAX));

// No write method. Every mapping of the APPS SMMU is read-only.
struct Route {
    Window global;
    Window &bank;
    Window &second;
    Route(Window &context,Window &stage2):bank(context),second(stage2){}
    unsigned control=0,id0=0,id1=0,id2=0;
    unsigned matches=0,kind=3,cb=0,slot=0,smr=0,s2cr=0;
    unsigned cbarOff=0,cbar=0,sctlr=0;
    unsigned secondOff=0,secondAttr=0,secondCtl=0,secondFsr=0;
    unsigned firstFormat=0,secondFormat=0;
    bool stage1Active=false;

    int inspectNested(unsigned stride,unsigned banks) {
        const unsigned index=nextContext(cbar);
        // Reject invalid, self-referential and reserved (SC8280XP
        // CP_NON_PIXEL) links before touching another bank. Only read
        // GR1 descriptors for this pair and SCTLR/FSR in that one bank.
        const bool valid=index<banks && index!=cb && index!=15 &&
            !(control&(1u<<31)) && (id0&(1u<<28)) && !global.read(0x48);
        gaokun_usb_log("MPS2LINK index=%u valid=%u vmid16=%u",index,unsigned(valid),control>>31);
        gaokun_usb_checkpoint();
        if(!valid)return -234;
        secondOff=stride+4*index;
        secondAttr=global.read(secondOff);
        firstFormat=global.read(cbarOff+0x800);
        secondFormat=global.read(secondOff+0x800);
        const bool readable=secondAttr!=UINT32_MAX && firstFormat!=UINT32_MAX && secondFormat!=UINT32_MAX;
        const bool pair=readable && nestedPair(cbar,secondAttr);
        gaokun_usb_log("MPS2ATTR valid=%u type=%u sameTag=%u va64=%u s2va64=%u",
            unsigned(readable),contextType(secondAttr),unsigned(readable && !((cbar^secondAttr)&255)),
            firstFormat&1,secondFormat&1);
        gaokun_usb_checkpoint();
        if(!pair || global.read(cbarOff)!=cbar || global.read(secondOff)!=secondAttr)return -235;
        if(!second.open(apps+aperture/2+index*stride,0x5c,true))return -236;
        secondCtl=second.read(0);
        const unsigned fsr=secondFsr=second.read(0x58);
        // Do not accept an all-zero read-as-zero window as proof of
        // passthrough. Only the 36-bit, VA64 path is qualified for MP.
        const bool observable=secondCtl!=UINT32_MAX && fsr!=UINT32_MAX && (secondCtl||fsr);
        gaokun_usb_log("MPS2 valid=%u enabled=%u stallMode=%u stalled=%u fsr=%x fault=%u",
            unsigned(observable),secondCtl&1,(secondCtl>>7)&1,(fsr>>30)&1,fsr,unsigned((fsr&cbFaultBits)!=0));
        gaokun_usb_checkpoint();
        if(!observable)return -236;
        if(!disabled(secondCtl,fsr))return -237;
        if(!(firstFormat&1) || !(secondFormat&1))return -238;
        return 0;
    }

    bool stable() const {
        if(global.read(0)!=control || global.read(0x48))return false;
        if(matches && (global.read(0x800+4*slot)!=smr || global.read(0xc00+4*slot)!=s2cr))return false;
        if(kind==bypass)return true;
        if(kind!=translate || !cbarOff || global.read(cbarOff)!=cbar || bank.read(0)!=sctlr)return false;
        const unsigned fsr=bank.read(0x58);
        if(stage1Active)return (sctlr&1) && !(fsr&cbFaultBits);
        if(!secondOff)return cbBypass(cbar,sctlr,fsr);
        return disabled(sctlr,fsr) && second.mapping && nestedPair(cbar,secondAttr) &&
            global.read(secondOff)==secondAttr && global.read(cbarOff+0x800)==firstFormat &&
            global.read(secondOff+0x800)==secondFormat && second.read(0)==secondCtl &&
            disabled(secondCtl,second.read(0x58));
    }
    int inspect() {
        const bool inspectCB=contextCheckRequested();
        if(!global.open(apps,inspectCB?0x2000:0x1000,true))return -210;
        control=global.read(0);
        id0=global.read(0x20);
        id1=global.read(0x24);
        id2=global.read(0x28);
        const unsigned gfsr=global.read(0x48);
        gaokun_usb_log("MPID cr0=%x id0=%x id1=%x id2=%x gfsr=%x",control,id0,id1,id2,gfsr);
        gaokun_usb_checkpoint();
        // Only a v2 stream matching layout with the advertised 1 MiB
        // register geometry is understood. EXIDS support and enable are
        // different bits. The latter selects where the valid bit lives.
        const bool extended=control&(1u<<3);
        const unsigned bits=extended?16u:((id0>>9)&15u);
        const unsigned groups=id0&255, banks=id1&255;
        const unsigned stride=(id1>>31)?65536u:4096u;
        const unsigned pages=1u<<(((id1>>28)&7u)+1);
        if(control==UINT32_MAX || (control&1) || id0==UINT32_MAX ||
           id1==UINT32_MAX || id2==UINT32_MAX || !(id0&(1u<<27)) ||
           !groups || !banks || banks>pages || 2*pages*stride!=aperture ||
           (extended && !(id0&(1u<<8))) || bits<12)return -211;
        const unsigned sidMask=(1u<<bits)-1;
        kind=(control&(1u<<10))?fault:bypass;
        for(unsigned i=0;i<groups;++i) {
            const unsigned m=global.read(0x800+4*i);
            if(m==UINT32_MAX)return -212;
            if(!extended && !(m>>31))continue;
            if((m^mp.sid)&sidMask&~(m>>16))continue;
            const unsigned r=global.read(0xc00+4*i);
            if(r==UINT32_MAX)return -212;
            if(extended && !(r&(1u<<10)))continue;
            ++matches;
            slot=i;smr=m;s2cr=r;
            kind=(r>>16)&3;
            cb=r&255;
        }
        gaokun_usb_log("MPPATH sid=%x groups=%u hits=%u slot=%u type=%u cb=%u ext=%u",
                       mp.sid,groups,matches,slot,kind,cb,unsigned(extended));
        gaokun_usb_checkpoint();
        if(matches>1 || kind>fault)return -213;
        if(kind==translate) {
            // A translation rule can also be Qualcomm's emulated bypass.
            // Discovery never reads roots or clears faults. The explicitly
            // isolated one-page check is separate from discovery.
            if(cb>=banks || !bank.open(apps+aperture/2+cb*stride,0x5c,true))return -214;
            sctlr=bank.read(0);
            const unsigned fsr=bank.read(0x58);
            gaokun_usb_log("MPCB cb=%u valid=%u enabled=%u stall=%u fsr=%x fault=%u",
                cb,unsigned(sctlr!=UINT32_MAX && fsr!=UINT32_MAX),sctlr&1,(sctlr>>7)&1,
                fsr,unsigned((fsr&cbFaultBits)!=0));
            if(!inspectCB)return -215;
            gaokun_usb_checkpoint(); // preserve the known checkpoint before a new EL2 read
            // Only extend the probe for the MP stream and bank observed
            // on #7094. Derive the address from ID1 and the live match.
            if(matches!=1 || slot!=8 || cb!=6 || id0!=0x7c017ed4u ||
               id1!=0x6000007fu || id2!=0x5111 || extended || stride!=4096)return -230;
            if((sctlr&1) || (fsr&cbFaultBits))return -231;
            cbarOff=stride+4*cb;
            cbar=global.read(cbarOff);
            const bool eligible=cbBypass(cbar,sctlr,fsr);
            gaokun_usb_log("MPCBA cb=%u valid=%u type=%u stallMode=%u stalled=%u eligible=%u",
                cb,unsigned(cbar!=UINT32_MAX),(cbar>>16)&3,(sctlr>>7)&1,(fsr>>30)&1,unsigned(eligible));
            gaokun_usb_checkpoint();
            if(!eligible) {
                if(!nestedCheckRequested() || cbar==UINT32_MAX || contextType(cbar)!=3)return -232;
                if(int error=inspectNested(stride,banks))return error;
            }
        } else if(kind!=bypass)return -216;
        if(gfsr || !stable() || ((id2>>4)&15)<1 || ((id2>>4)&15)>6)return -217;
        return 0;
    }
    void reportContext(bool stableAfter) const {
        if(!cbarOff)return;
        const auto fsr=bank.read(0x58);
        gaokun_usb_log("MPCBPOST cb=%u stable=%u valid=%u fsr=%x fault=%u stalled=%u",cb,
            unsigned(stableAfter),unsigned(fsr!=UINT32_MAX),fsr,unsigned((fsr&cbFaultBits)!=0),
            (fsr>>30)&1);
        if(secondOff) {
            const unsigned s2fsr=second.read(0x58);
            gaokun_usb_log("MPS2POST stable=%u valid=%u fsr=%x fault=%u stalled=%u",
                unsigned(stableAfter),unsigned(s2fsr!=UINT32_MAX),s2fsr,
                unsigned((s2fsr&cbFaultBits)!=0),(s2fsr>>30)&1);
        }
    }
};

// One owned 16 KiB CPU page. MP HCSPARAMS2=0x140000f1 specifies two
// 4 KiB scratchpads. All segment starts are 64-byte aligned. No ring can
// cross a 64 KiB boundary. No device slot is enabled by a command.
constexpr unsigned page=16384,cmdRing=0,events=4096,dcbaaOff=5120;
constexpr unsigned arrayOff=6144,tableOff=6400,pad0=8192,pad1=12288;
constexpr unsigned eventCount=64,link=4096-16;
constexpr uint32_t noop=(23u<<10)|1;
static_assert(events+16*eventCount<=dcbaaOff && dcbaaOff+65*8<=arrayOff &&
              arrayOff+16<=tableOff && tableOff+16<=pad0 && pad1+4096==page);
static_assert(((cmdRing|events|tableOff|dcbaaOff|arrayOff)&63)==0);
constexpr bool validPage(uint64_t address) {
    return address && !(address&(page-1)) && address<=(1ull<<36)-page;
}
struct ProbePage {
    IOBufferMemoryDescriptor *mem=nullptr;
    volatile uint32_t *p=nullptr;
    uint64_t physical=0;
    bool pinned=false;
    bool coherent=false;
    ProbePage()=default;
    ProbePage(const ProbePage&)=delete;
    ProbePage &operator=(const ProbePage&)=delete;
    ~ProbePage(){if(mem && !pinned)mem->release();}
    void put(unsigned off,uint64_t value) {
        p[off/4]=uint32_t(value);
        p[off/4+1]=uint32_t(value>>32);
    }
    uint64_t get(unsigned off)const {
        const auto lo=p[off/4];
        return lo|(uint64_t(p[off/4+1])<<32);
    }
    bool owned()const {
        if(!mem || !p || !validPage(physical) || physical<vm_first_phys ||
           (uintptr_t(p)&(page-1)) || mem->getLength()!=page || mem->getBytesNoCopy()!=p)return false;
        IOByteCount length=0;
        const unsigned wimg=pmap_cache_attributes(ppnum_t(atop(physical)))&VM_WIMG_MASK;
        return mem->getPhysicalSegment(0,&length,kIOMemoryMapperNone)==physical && length==page &&
            (coherent ? (wimg!=VM_WIMG_IO) : (wimg==VM_WIMG_WCOMB));
    }
    bool allocate(bool wbCoherent=false) {
        if(mem || PAGE_SIZE!=page)return false;
        coherent=wbCoherent;
        IOOptionBits options=IOOptionBits(kIODirectionInOut)|kIOMemoryMapperNone|
            kIOMemoryHostPhysicallyContiguous;
        if(!wbCoherent)options|=kIOMapWriteCombineCache;
        // Wired non-pageable IOBMDs are auto-prepared. No map of reserved RAM.
        mem=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,page,0xfffffc000ULL);
        if(!mem || mem->getLength()!=page)return false;
        IOByteCount length=0;
        physical=mem->getPhysicalSegment(0,&length,kIOMemoryMapperNone);
        p=static_cast<volatile uint32_t *>(mem->getBytesNoCopy());
        if(length!=page || !owned())return false;
        for(unsigned i=0;i<page/4;++i)p[i]=0;
        return true;
    }
    // All embedded pointers, including the Link TRB, are device addresses.
    // As in Linux xhci-mem.c, none are derived from the descriptor's PA.
    bool rings(uint64_t iova) {
        if(pinned || !owned() || !validPage(iova))return false;
        put(dcbaaOff,iova+arrayOff);
        put(arrayOff,iova+pad0);
        put(arrayOff+8,iova+pad1);
        put(tableOff,iova+events);
        p[tableOff/4+2]=eventCount;
        put(link,iova+cmdRing);
        p[link/4+3]=(6u<<10)|3; // Link, Toggle Cycle and Cycle
        __asm__ volatile("dsb sy":::"memory");
        return layout(iova);
    }
    bool immutable(uint64_t iova)const {
        return validPage(iova) && get(dcbaaOff)==iova+arrayOff &&
            get(arrayOff)==iova+pad0 && get(arrayOff+8)==iova+pad1 &&
            get(tableOff)==iova+events && get(tableOff+8)==eventCount &&
            get(link)==iova+cmdRing && get(link+8)==(uint64_t((6u<<10)|3)<<32);
    }
    // No device slot can be enabled during a No-Op. Only the event
    // segment and two scratchpads are allowed to change.
    bool intact(uint64_t iova,bool submitted)const {
        if(!owned() || !immutable(iova) || get(cmdRing) ||
           get(cmdRing+8)!=(submitted?uint64_t(noop)<<32:0))return false;
        for(unsigned off=16;off<link;off+=8)if(get(off))return false;
        for(unsigned off=dcbaaOff+8;off<pad0;off+=8) {
            if(off==arrayOff || off==arrayOff+8 || off==tableOff || off==tableOff+8)continue;
            if(get(off))return false;
        }
        return true;
    }
    bool layout(uint64_t iova)const {
        if(!intact(iova,false))return false;
        for(unsigned off=events;off<dcbaaOff;off+=8)if(get(off))return false;
        return true;
    }
};

// The #7290 route is still live in firmware. Do not label a disabled
// context as free: a CBAR link can refer to it without a direct S2CR.
// Keep the global descriptor snapshot off the kernel stack. The USB
// worker runs exactly once. No addresses or VM identifiers are logged.
struct DomainView {
    static constexpr unsigned slots=212,banks=127;
    unsigned smr[slots],s2cr[slots],attr[banks];
    unsigned direct[banks],linked[banks];
    // These are independent questions. Only the MP selector must be exact.
    // Other clients on the *old* bank prevent changing it in place, but
    // cannot grant or deny read-only inspection of a different bank.
    static constexpr bool exactSid(unsigned m,unsigned sid) {
        return m==(0x80000000u|sid);
    }
    static constexpr bool candidateIndex(unsigned i,unsigned refs,unsigned links) {
        return i>=16 && i<126 && !refs && !links;
    }
    // #7499: CB121..123 were enabled despite having no incoming references.
    // Also exclude the higher firmware banks, reserved CB15 and all low CBs.
    // Read stage-1 candidates before zero descriptors. A populated stage-2,
    // fault or nested descriptor is not a stage-1 candidate.
    static constexpr unsigned poolClass(unsigned i,unsigned refs,unsigned links,unsigned cbar) {
        if(i>=121 || !candidateIndex(i,refs,links))return 0;
        if(contextType(cbar)==1)return 1;
        return cbar==0?2:0;
    }
    bool unchanged(const Route &r) const {
        if(r.global.read(0)!=r.control || r.global.read(0x48) ||
           r.bank.read(0)!=r.sctlr || r.second.read(0)!=r.secondCtl ||
           (r.bank.read(0x58)&cbFaultBits) || (r.second.read(0x58)&cbFaultBits) ||
           r.global.read(r.cbarOff+0x800)!=r.firstFormat ||
            r.global.read(r.secondOff+0x800)!=r.secondFormat ||
            r.global.read(r.cbarOff)!=r.cbar || r.global.read(r.secondOff)!=r.secondAttr)return false;
        for(unsigned i=0;i<slots;++i)
            if(r.global.read(0x800+4*i)!=smr[i] ||
               ((smr[i]>>31) && r.global.read(0xc00+4*i)!=s2cr[i]))return false;
        for(unsigned i=0;i<banks;++i)
            if(r.global.read(0x1000+4*i)!=attr[i])return false;
        return r.global.read(0)==r.control && !r.global.read(0x48);
    }
    int inspectPool(const Route &r) const {
        // #7607 rejected all 105 before inspecting any SCTLR. Separate
        // actual references from descriptor policy using only the saved
        // snapshot. IHI 0062D.c 2.6.2: CBAR is not initialized on reset.
        // Its contents cannot be used as a hardware ownership bitmap.
        unsigned classes[3]={},refs=0,types[4]={};
        for(unsigned i=16;i<121;++i) {
            const unsigned group=poolClass(i,direct[i],linked[i],attr[i]);
            ++classes[group];
            if(direct[i] || linked[i])++refs;
            else ++types[contextType(attr[i])];
        }
        gaokun_usb_log("MPPOOL s1=%u zero=%u excluded=%u first=16 last=120",classes[1],classes[2],classes[0]);
        gaokun_usb_log("MPCLASS refs=%u t0=%u t1=%u t2=%u t3=%u",
            refs,types[0],types[1],types[2],types[3]);
        gaokun_usb_checkpoint();
        if(!classes[1] && !classes[2])return -251;
        unsigned checked=0,busy=0,ambiguous=0,faulted=0,selected=0;
        // Ascending search as in Linux __arm_smmu_alloc_bitmap. Only
        // inspect; we do not have Linux's reset or allocator ownership.
        // No per-bank flash writes. Checkpoint each nonempty 16-CB band
        // to bound the last attempted interval if EL2 rejects a read.
        for(unsigned pass=1;pass<=2 && !selected;++pass) {
            unsigned band=UINT32_MAX;
            for(unsigned i=16;i<121;++i) {
                if(poolClass(i,direct[i],linked[i],attr[i])!=pass)continue;
                if(i/16!=band) {
                    if(!unchanged(r))return -242;
                    band=i/16;
                    gaokun_usb_log("MPBAND phase=%u base=%u checked=%u",pass,band*16,checked);
                    gaokun_usb_checkpoint();
                }
                if(r.global.read(0x1000+4*i)!=attr[i] || r.global.read(0x48))return -242;
                Window cb;
                if(!cb.open(apps+aperture/2+i*4096,0x5c,true))return -246;
                const unsigned ctl=cb.read(0);
                ++checked;
                if(ctl==UINT32_MAX)return -246;
                if(ctl&1) {++busy;continue;}
                const unsigned fsr=cb.read(0x58),fmt=r.global.read(0x1800+4*i);
                if(fsr==UINT32_MAX || fmt==UINT32_MAX)return -246;
                if(fsr&cbFaultBits) {++faulted;continue;}
                // GR1 can be readable even when the CB page reads as zero.
                if(!(ctl || fsr)) {++ambiguous;continue;}
                if(!unchanged(r) || ctl!=cb.read(0) || fsr!=cb.read(0x58) ||
                   fmt!=r.global.read(0x1800+4*i))return -242;
                selected=i;
                gaokun_usb_log("MPLOOK cb=%u rank=1 refs=%u links=%u",i,direct[i],linked[i]);
                gaokun_usb_log("MPBANK cb=%u valid=1 type=%u enabled=0 fault=0 claimed=0 va64=%u",
                    i,contextType(attr[i]),fmt&1);
                break;
            }
        }
        if(!unchanged(r))return -242;
        gaokun_usb_log("MPRESULT checked=%u busy=%u ambiguous=%u faulted=%u selected=%u claimed=0",
            checked,busy,ambiguous,faulted,selected);
        return selected?0:-252;
    }
    int capture(const Route &r) {
        // Only the observed legacy 15-bit SMR geometry and clean nested
        // CB6 -> CB126 route. Never inspect TTBRs, fault addresses or
        // contents of any firmware mapping.
        if(!r.secondOff || !r.second.mapping || r.matches!=1 || r.slot!=8 || r.cb!=6 ||
           nextContext(r.cbar)!=126 || r.id0!=0x7c017ed4u || r.id1!=0x6000007fu ||
           r.id2!=0x5111 || (r.control!=0x210406 && r.control!=0x2e0406) || !(r.secondCtl&1) ||
           !(r.firstFormat&1) || !(r.secondFormat&1) ||
           r.global.read(0x48) || (r.bank.read(0x58)&cbFaultBits) ||
           (r.second.read(0x58)&cbFaultBits))return -240;
        gaokun_usb_log("MPDOMAIN begin=1 slots=%u banks=%u live=0",slots,banks);
        gaokun_usb_checkpoint();
        unsigned active=0,peerC0=0,peerC1=0,other=0,mpMatches=0;
        for(unsigned i=0;i<slots;++i) {
            const unsigned m=smr[i]=r.global.read(0x800+4*i);
            if(m==UINT32_MAX)return -241;
            if(!(m>>31))continue;
            ++active;
            if(!((m^mp.sid)&0x7fffu&~(m>>16)))++mpMatches;
            const unsigned sc=s2cr[i]=r.global.read(0xc00+4*i);
            const unsigned type=(sc>>16)&3,bank=sc&255;
            if(type==3 || (type==translate && bank>=banks))return -241;
            if(type!=translate)continue;
            ++direct[bank];
            if(bank!=r.cb || i==r.slot)continue;
            // sc8280xp.dtsi: USB0 and USB1 are distinct from USB2 MP.
            // Count only exact, valid selectors. Never infer peers by count.
            if(exactSid(m,c0.sid))++peerC0;
            else if(exactSid(m,c1.sid))++peerC1;
            else ++other;
        }
        if(smr[r.slot]!=r.smr || s2cr[r.slot]!=r.s2cr)return -242;
        const bool exact=exactSid(r.smr,mp.sid);
        gaokun_usb_log("MPSTREAM active=%u exact=%u mask=%x cb6refs=%u cb126refs=%u",
            active,unsigned(exact),(r.smr>>16)&0x7fff,direct[6],direct[126]);
        gaokun_usb_log("MPPEER matches=%u c0=%u c1=%u other=%u shared=%u",
            mpMatches,peerC0,peerC1,other,unsigned(direct[6]>1));
        gaokun_usb_checkpoint();
        // GR1.CBAR only. Include even dormant links when excluding targets.
        for(unsigned i=0;i<banks;++i) {
            const unsigned v=attr[i]=r.global.read(0x1000+4*i);
            if(v==UINT32_MAX)return -243;
            if(contextType(v)==3) {
                const unsigned dest=nextContext(v);
                if(dest>=banks || dest==i)return -243;
                ++linked[dest];
            }
        }
        if(attr[6]!=r.cbar || attr[126]!=r.secondAttr || !unchanged(r))return -242;
        // Only count unreferenced banks above reserved CB15, excluding
        // the last bank. These observations confer no ownership.
        unsigned unreferenced=0,highest=banks;
        for(unsigned i=16;i<126;++i)if(candidateIndex(i,direct[i],linked[i])) {
            ++unreferenced;
            highest=i;
        }
        gaokun_usb_log("MPREF cb6links=%u cb126links=%u unref=%u highest=%u",
            linked[6],linked[126],unreferenced,highest);
        gaokun_usb_checkpoint();
        if(!exact || mpMatches!=1 || r.kind!=translate ||
           direct[6]!=1+peerC0+peerC1+other || linked[6])return -244;
        if(!unreferenced)return -245;
        if(poolAuditRequested()) {
            if(direct[6]!=3 || peerC0!=1 || peerC1!=1 || other || linked[126]!=7 ||
               direct[126]!=0)return -253;
            return inspectPool(r);
        }
        // Bound new reads to the three highest non-referenced candidates.
        // Do not access enabled or nested banks further. A zero window
        // may be RAZ/WI, never count it as a successful observation.
        unsigned examined=0;
        for(unsigned i=highest;i>=16 && examined<3;--i) {
            if(!candidateIndex(i,direct[i],linked[i]) || contextType(attr[i])==3)continue;
            if(!unchanged(r))return -242;
            ++examined;
            gaokun_usb_log("MPLOOK cb=%u rank=%u refs=%u links=%u",i,examined,direct[i],linked[i]);
            gaokun_usb_checkpoint();
            Window candidate;
            if(!candidate.open(apps+aperture/2+i*4096,0x5c,true))return -246;
            const unsigned ctl=candidate.read(0);
            if(ctl==UINT32_MAX)return -246;
            if(ctl&1) {
                gaokun_usb_log("MPSKIP cb=%u enabled=1",i);
                continue;
            }
            const unsigned fsr=candidate.read(0x58);
            const unsigned fmt=r.global.read(0x1800+4*i);
            if(fsr==UINT32_MAX || fmt==UINT32_MAX)return -246;
            const bool valid=ctl || fsr || attr[i] || fmt;
            if(!unchanged(r) || ctl!=candidate.read(0) || fsr!=candidate.read(0x58) ||
               fmt!=r.global.read(0x1800+4*i))return -242;
            gaokun_usb_log("MPBANK cb=%u valid=%u type=%u enabled=0 fault=%u claimed=0 va64=%u",
                i,unsigned(valid),contextType(attr[i]),unsigned((fsr&cbFaultBits)!=0),fmt&1);
            if(valid && disabled(ctl,fsr))return 0;
        }
        return -246;
    }
};
static_assert(DomainView::exactSid(0x80000800u,mp.sid));
static_assert(!DomainView::exactSid(0x80200800u,mp.sid));
static_assert(DomainView::candidateIndex(123,0,0) && !DomainView::candidateIndex(123,1,0));
static_assert(!DomainView::candidateIndex(123,0,1) && !DomainView::candidateIndex(126,0,0));
static_assert(DomainView::poolClass(16,0,0,0x10000)==1 && DomainView::poolClass(120,0,0,0)==2);
static_assert(!DomainView::poolClass(15,0,0,0) && !DomainView::poolClass(121,0,0,0x10000));
static_assert(!DomainView::poolClass(16,0,0,0x30000) && !DomainView::poolClass(16,0,0,1));
static_assert(!DomainView::poolClass(16,0,1,0) && !DomainView::poolClass(16,1,0,0x10000));

// Inactive, XNU-owned tables only. Never give this graph to the live
// firmware route. The SMMU, xHCI and IRQ state are not programmed here.
int auditPage() {
    ProbePage arena,backing;
    // This private, inactive IOVA space starts at the first aligned
    // nonzero CPU page. Never use this address on a firmware domain.
    constexpr uint64_t iova=page;
    if(!arena.allocate() || !backing.allocate() || arena.physical==backing.physical ||
       arena.p==backing.p || arena.physical==iova || !arena.rings(iova))return -247;
    constexpr unsigned granule=4096,capacity=page/granule;
    static_assert(capacity==4 && cmdRing==0 && events==granule);
    // Restrict the device address range to one 16K allocation. Command
    // TRBs are read-only. The event page and scratchpads permit writeback.
    // All four leaves are non-executable and Normal-NC.
    const ArmSmmu4KRange ranges[]={
        {iova,arena.physical,granule,ArmSmmu4KRead,0,3},
        {iova+granule,arena.physical+granule,page-granule,ArmSmmu4KRead|ArmSmmu4KWrite,0,3}
    };
    auto *words=static_cast<uint64_t *>(backing.mem->getBytesNoCopy());
    const ArmSmmu4KConfig config={36,36,backing.physical,capacity};
    ArmSmmu4KResult built{};
    const auto build=ArmSmmu4KBuild(&config,ranges,2,words,capacity,&built);
    __asm__ volatile("dsb sy":::"memory");
    if(build || built.table_pages!=3 || built.leaf_pages!=capacity ||
       built.start_level!=1 || built.root_physical!=backing.physical)return -248;
    ArmSmmu4KTableMemory tables{};
    tables.count=1;
    tables.pools[0]={words,backing.physical,capacity};
    ArmSmmu4KTableIo io{};
    if(ArmSmmu4KBindTableMemory(&tables,&io))return -249;
    uint8_t seen[capacity]={};
    const ArmSmmu4KAuditRegion expected={ranges,2,capacity,capacity*512,seen,sizeof seen};
    ArmSmmu4KTableAuditResult result{};
    const auto audit=ArmSmmu4KAuditTables(&io,&config,&built,&expected,backing.physical,&result);
    if(!arena.owned() || !backing.owned() || !arena.layout(iova))return -250;
    gaokun_usb_log("MPPT rc=%u complete=%u tables=%u leaves=%u reads=%u high=%u active=0 distinct=1",
        unsigned(audit),result.complete,unsigned(result.table_pages),unsigned(result.leaf_pages),
        unsigned(result.descriptor_reads),unsigned(arena.physical>>32!=0));
    if(audit || !result.complete || result.table_pages!=3 || result.leaf_pages!=capacity ||
       result.descriptor_reads!=3*512)return -250;
    // Verify the unused part of the table allocation is still empty.
    for(unsigned i=3*512;i<capacity*512;++i)if(words[i])return -250;
    return 0;
}

#include "GaokunMpProof.inc"

uint64_t usec() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000;
}

// Write access exists only on the dedicated MP aperture. One DB0 store,
// interrupt delivery disabled. All deadlines run with IRQs enabled.
struct Trial {
    Window core;
    ProbePage arena;
    unsigned consumed=0,type=0,code=0;
    bool sent=false,matched=false;
    void write(unsigned off,uint32_t value) {
        core.ptr[off/4]=value;
        __asm__ volatile("dsb sy":::"memory");
    }
    void pair(unsigned off,uint64_t value) {
        if(highFirst(off))write(off+4,uint32_t(value>>32));
        write(off,uint32_t(value));
        if(!highFirst(off))write(off+4,uint32_t(value>>32));
    }
    bool wait(unsigned off,unsigned mask,unsigned expected) const {
        const uint64_t until=usec()+100000;
        do {
            const auto v=core.read(off);
            if(v==UINT32_MAX)return false;
            if((v&mask)==expected)return true;
            IOSleep(1);
        } while(usec()<until);
        return false;
    }
    bool idle() const {
        if((core.read(cmd)&15) || (core.read(sts)&(1|fatal))!=1 ||
            (core.readPair(crcr)&~1ull) || core.readPair(dcbaa))return false;
        for(unsigned i=0;i<3;++i) {
            const unsigned d=32*i;
            if((core.read(iman+d)&3) || (core.read(erstsz+d)&65535) ||
               core.readPair(erstba+d) || (core.readPair(erdp+d)&~15ull))return false;
        }
        return true;
    }
    int run(uint64_t base,const Route &r,MpPageProof *proof) {
        if(!arena.layout(base) || !idle())return -255;
        if(proof) {
            if(int err=proof->verify(r,arena))return err;
        } else if(!r.stable())return -221;
        arena.pinned=true;
        write(config,1);
        pair(dcbaa,base+dcbaaOff);
        pair(crcr,(base+cmdRing)|1ull);
        write(erstsz,1);
        pair(erstba,base+tableOff);
        pair(erdp,base+events);
        if(core.readPair(dcbaa)!=base+dcbaaOff || core.readPair(erstba)!=base+tableOff ||
            (core.readPair(erdp)&~15ull)!=base+events || (core.read(erstsz)&65535)!=1 ||
            (core.read(config)&255)!=1 || (core.read(iman)&2))return -222;
        if(proof) {
            if(int err=proof->verify(r,arena))return err;
        }
        write(cmd,1);
        if(!wait(sts,1|fatal,0))return -223;
        if(proof) {
            if(int err=proof->verify(r,arena))return err;
        }
        arena.p[cmdRing/4+3]=noop;
        __asm__ volatile("dsb sy":::"memory");
        sent=true;
        const auto until=usec()+25000;
        write(db,0);
        while(usec()<until && consumed<eventCount) {
            if((core.read(sts)&(fatal|1)) || (core.read(gsts)&busErrors))return -224;
            auto *e=arena.p+events/4+4*consumed;
            const uint32_t ctrl=e[3];
            if(!(ctrl&1)) {IOSleep(1);continue;}
            __asm__ volatile("dmb oshld":::"memory");
            const uint64_t ptr=uint64_t(e[0])|(uint64_t(e[1])<<32);
            type=(ctrl>>10)&63;
            code=e[2]>>24;
            ++consumed;
            // Linux xhci_update_erst_dequeue: advance the event pointer
            // in device space, acknowledging EHB only after consuming it.
            pair(erdp,(base+events+16*(consumed%eventCount))|8ull);
            if(type==34)continue; // port status change, never a completion
            matched=type==33 && code==1 && ptr==base+cmdRing;
            return matched?0:-225;
        }
        return -226;
    }
    bool stop() {
        write(cmd,0);
        if(!wait(sts,1,1))return false;
        write(cmd,2);
        if(!wait(cmd,2,0) || !wait(sts,1|fatal,1) || !idle())return false;
        return true;
    }
};
}

namespace { bool g_mpCoherentActive=false; }
bool mpCoherentActive() { return __atomic_load_n(&g_mpCoherentActive,__ATOMIC_ACQUIRE); }
int qualifyMP(bool runCommand,Window &context,Window &stage2) {
    __atomic_store_n(&g_mpCoherentActive,false,__ATOMIC_RELEASE);
    if(!ml_get_interrupts_enabled())return -218;
    const bool audit=domainAuditRequested();
    const bool prove=pageProofRequested();
    if((audit && runCommand) || (poolAuditRequested() && !audit) ||
       (prove && (runCommand || audit || !nestedCheckRequested() || !contextCheckRequested() ||
         !checkRequested() || gaokun_cover_mode()!=2)))return -209;
    Controller clocks;
    Trial test;
    Route route(context,stage2);
    unsigned mask=0;
    if(!clocks.gcc.open(0x100000,0xac000) || !clocks.clocked(mp,mask) ||
       !test.core.open(mp.base,0xd000,!runCommand && !prove) || !test.idle())return -218;
    const unsigned width=test.core.read(hwparams0)>>24,initial=test.core.read(gsts);
    gaokun_usb_log("MPAUDIT active=%u lowBase=%u aw=%u gsts=%x sid=%x",
        unsigned(runCommand),unsigned(vm_first_phys<(1ull<<32)),width,initial,mp.sid);
    if(prove)gaokun_usb_log("MPONE isolated=1 host=0 pages=1 limit=1");
    gaokun_usb_checkpoint();
    const int path=route.inspect();
    if(audit) {
        static DomainView snapshot{};
        const int refs=path==-237?snapshot.capture(route):-240;
        gaokun_usb_checkpoint();
        const int tables=auditPage();
        gaokun_usb_log("MPPLAN refs=%d tables=%d attached=0",refs,tables);
        gaokun_usb_checkpoint();
        // An audit result never authorizes a hardware handoff.
        return path?path:-240;
    }
    const bool useCb100=runCommand && !prove && !audit && cb100BypassRequested();
    Window globalRW, cb100RW;
    unsigned oldCbar100=0, oldCba2r100=0, oldS2cr8=0;
    bool switchedCb100=false;
    IOBufferMemoryDescriptor *idTableMem=nullptr;
    uint64_t idTablePhys=0;
    constexpr unsigned targetCb=100;
    auto read64Reg=[](const Window &w,unsigned off)->uint64_t {
        uint64_t v=*reinterpret_cast<const volatile uint64_t *>(w.ptr+off/4);
        __asm__ volatile("dsb ld":::"memory");
        return v;
    };
    auto rollbackCb100=[&]() {
        if(!switchedCb100)return;
        cb100RW.ptr[0]=0u;
        __asm__ volatile("dsb sy":::"memory");
        globalRW.ptr[(0xc00+4*route.slot)/4]=oldS2cr8;
        globalRW.ptr[(0x1000+4*targetCb)/4]=oldCbar100;
        globalRW.ptr[(0x1800+4*targetCb)/4]=oldCba2r100;
        __asm__ volatile("dsb sy":::"memory");
        if(idTableMem) { idTableMem->release(); idTableMem=nullptr; }
        switchedCb100=false;
    };
    if(prove) {
        // Never fall back from an unproven nested address to a direct PA.
        if(path!=-237 || !(route.secondCtl&1) || (route.secondFsr&cbFaultBits))return -259;
    } else if(useCb100 && path==-237) {
        if(route.matches!=1 || route.slot!=8 || route.cb!=6 ||
           !DomainView::exactSid(route.smr,mp.sid) ||
           route.id0!=0x7c017ed4u || route.id1!=0x6000007fu || route.id2!=0x5111 ||
           (route.control&(1u<<3)) || route.global.read(0x48))return -273;
        for(unsigned i=0;i<212;++i) {
            const unsigned m=route.global.read(0x800+4*i);
            if(m==UINT32_MAX)return -274;
            if(!(m>>31))continue;
            const unsigned sc=route.global.read(0xc00+4*i);
            if(sc==UINT32_MAX)return -274;
            if(((sc>>16)&3)==translate && (sc&255)==targetCb)return -274;
        }
        for(unsigned b=0;b<127;++b) {
            const unsigned a=route.global.read(0x1000+4*b);
            if(a==UINT32_MAX)return -274;
            if(contextType(a)==3 && nextContext(a)==targetCb)return -274;
        }
        oldCbar100=route.global.read(0x1000+4*targetCb);
        oldCba2r100=route.global.read(0x1800+4*targetCb);
        oldS2cr8=route.global.read(0xc00+4*route.slot);
        if(contextType(oldCbar100)!=2 || (oldCbar100&255u)!=0 || oldS2cr8!=6u) {
            gaokun_usb_log("MPCBSW badpre cbar=%x cba2r=%x s2cr=%x",oldCbar100,oldCba2r100,oldS2cr8);
            gaokun_usb_checkpoint();
            return -274;
        }
        if(!globalRW.open(apps,0x2000,false) ||
           !cb100RW.open(apps+aperture/2+targetCb*4096u,0x1000,false))return -274;
        const unsigned preSctlr=cb100RW.read(0), preFsr=cb100RW.read(0x58);
        gaokun_usb_log("MPCBSW pre cb=%u cbar=%x cba2r=%x sctlr=%x fsr=%x",
            targetCb,oldCbar100,oldCba2r100,preSctlr,preFsr);
        gaokun_usb_checkpoint();
        if((preSctlr&1) || (preFsr&cbFaultBits))return -274;
        // Attempt 1: R35 GaokunUsbXhci.cpp:587-624 exact Stage-1 Coherent WB-ISH identity map
        // (1 GiB L1 blocks 2..64 GiB, SH=ISH(3), AP=RW(1), AF=1, Attr0=0xFF Normal WB RA/WA)
        const IOOptionBits tOpts=IOOptionBits(kIODirectionInOut)|kIOMemoryPhysicallyContiguous;
        idTableMem=IOBufferMemoryDescriptor::withOptions(tOpts,4096,4096);
        if(idTableMem && idTableMem->prepare()==kIOReturnSuccess) {
            idTablePhys=idTableMem->getPhysicalSegment(0,nullptr,kIOMemoryMapperNone);
        }
        if(!idTableMem || !idTablePhys || (idTablePhys&4095u) || idTablePhys>=(1ull<<36)) {
            OSSafeReleaseNULL(idTableMem);
            return -275;
        }
        auto *l1=static_cast<uint64_t *>(idTableMem->getBytesNoCopy());
        for(unsigned i=0;i<512;++i) l1[i]=0;
        for(uint64_t i=2;i<64;++i) {
            l1[i]=(i<<30)|(1ull<<10)|(3ull<<8)|(1ull<<6)|1ull;
        }
        for(uintptr_t at=reinterpret_cast<uintptr_t>(l1); at<reinterpret_cast<uintptr_t>(l1)+4096; at+=64) {
            __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
        }
        __asm__ volatile("dsb sy":::"memory");
        const unsigned oas=(route.id2>>4)&0xfu;
        cb100RW.ptr[0]=0u;
        __asm__ volatile("dsb sy":::"memory");
        globalRW.ptr[(0x1800+4*targetCb)/4]=1u;       // CBA2R[100] = VA64
        globalRW.ptr[(0x1000+4*targetCb)/4]=0x1f300u; // CBAR[100] = S1_TRANS_S2_BYPASS
        __asm__ volatile("dsb sy":::"memory");
        cb100RW.ptr[0x10/4]=(7u<<15)|oas;             // TCR2: SEP=7, PASize=oas (36-bit)
        cb100RW.ptr[0x30/4]=28u|(1u<<8)|(1u<<10)|(3u<<12)|(1u<<23); // TCR: T0SZ=28, WBWA ISH walks, 4K, EPD1=1
        cb100RW.ptr[0x20/4]=uint32_t(idTablePhys);
        cb100RW.ptr[0x24/4]=uint32_t(idTablePhys>>32);
        cb100RW.ptr[0x28/4]=0u;
        cb100RW.ptr[0x2c/4]=0u;
        cb100RW.ptr[0x38/4]=0x000000ffu;              // MAIR0: Attr0 = 0xFF Normal WB RA/WA (coherent!)
        cb100RW.ptr[0x3c/4]=0u;
        __asm__ volatile("dsb sy":::"memory");
        cb100RW.ptr[0x610/4]=0u;                      // TLBIASID (ASID=0)
        cb100RW.ptr[0x7f0/4]=0u;                      // TLBSYNC
        __asm__ volatile("dsb sy":::"memory");
        for(unsigned t=0;t<1000u && (cb100RW.read(0x7f4)&1u);++t) IODelay(10);
        cb100RW.ptr[0x58/4]=UINT32_MAX;               // Clear FSR
        cb100RW.ptr[0]=0x1027u;                       // SCTLR: M|TRE|AFE|CFRE|ASIDPNE
        __asm__ volatile("dsb sy":::"memory");
        const unsigned rbCbar=globalRW.read(0x1000+4*targetCb);
        const unsigned rbCba2r=globalRW.read(0x1800+4*targetCb);
        const unsigned rbSctlr=cb100RW.read(0);
        const unsigned rbFsr=cb100RW.read(0x58);
        if(!(rbSctlr&1u) || (rbFsr&cbFaultBits)) {
            cb100RW.ptr[0]=0u;
            globalRW.ptr[(0x1000+4*targetCb)/4]=oldCbar100;
            globalRW.ptr[(0x1800+4*targetCb)/4]=oldCba2r100;
            __asm__ volatile("dsb sy":::"memory");
            OSSafeReleaseNULL(idTableMem);
            gaokun_usb_log("MPCBSW s1rej cbar=%x cba2r=%x sctlr=%x fsr=%x",rbCbar,rbCba2r,rbSctlr,rbFsr);
            gaokun_usb_checkpoint();
            return -275;
        }
        globalRW.ptr[(0xc00+4*route.slot)/4]=targetCb;
        __asm__ volatile("dsb sy":::"memory");
        const unsigned rbS2cr=globalRW.read(0xc00+4*route.slot);
        gaokun_usb_log("MPCBSW s1arm cb=%u pa=%llx oas=%u sctlr=%x mair=%x s2cr=%x gfsr=%x",
            targetCb,(unsigned long long)idTablePhys,oas,rbSctlr,cb100RW.read(0x38),rbS2cr,globalRW.read(0x48));
        gaokun_usb_checkpoint();
        if(rbS2cr!=targetCb || globalRW.read(0x48)) {
            globalRW.ptr[(0xc00+4*route.slot)/4]=oldS2cr8;
            cb100RW.ptr[0]=0u;
            globalRW.ptr[(0x1000+4*targetCb)/4]=oldCbar100;
            globalRW.ptr[(0x1800+4*targetCb)/4]=oldCba2r100;
            __asm__ volatile("dsb sy":::"memory");
            OSSafeReleaseNULL(idTableMem);
            return -276;
        }
        OSSafeReleaseNULL(route.bank.mapping);
        route.bank.ptr=nullptr; route.bank.length=0;
        OSSafeReleaseNULL(route.second.mapping);
        route.second.ptr=nullptr; route.second.length=0;
        if(!route.bank.open(apps+aperture/2+targetCb*4096u,0x5c,true)) {
            globalRW.ptr[(0xc00+4*route.slot)/4]=oldS2cr8;
            cb100RW.ptr[0]=0u;
            globalRW.ptr[(0x1000+4*targetCb)/4]=oldCbar100;
            globalRW.ptr[(0x1800+4*targetCb)/4]=oldCba2r100;
            __asm__ volatile("dsb sy":::"memory");
            OSSafeReleaseNULL(idTableMem);
            return -276;
        }
        route.cb=targetCb;
        route.s2cr=rbS2cr;
        route.cbarOff=0x1000+4*targetCb;
        route.cbar=rbCbar;
        route.sctlr=rbSctlr;
        route.secondOff=0;
        route.secondAttr=0;
        route.stage1Active=true;
        switchedCb100=true;
    } else if(path || !runCommand)return path;
    // Do not treat an unmatched default or a wildcard rule as a grant to MP.
    if(route.matches!=1 || route.slot!=8 || !DomainView::exactSid(route.smr,mp.sid) ||
       (route.control&(1u<<3)))return -254;
    if(width<36 || width>64 || (initial&busErrors) ||
       test.core.read(8)!=0x140000f1 || test.core.read(0x28)!=1)return -219;
    if(!test.arena.allocate(route.stage1Active))return -220;
    // The only candidate on CB126 is this descriptor's address. It is
    // unusable until all four translations independently match its PA.
    const uint64_t deviceBase=test.arena.physical;
    MpPageProof proof{};
    if(prove) {
        gaokun_usb_log("MPONE begin=1");
        gaokun_usb_checkpoint();
        const int rc=proof.verify(route,test.arena);
        proof.report(rc);
        gaokun_usb_checkpoint();
        if(rc)return rc;
    }
    if(!test.arena.rings(deviceBase))return -255;
    gaokun_usb_log("MPPROBE page=1 wc=%u coh=%u high=%u",unsigned(!route.stage1Active),unsigned(route.stage1Active),unsigned(deviceBase>>32!=0));
    gaokun_usb_checkpoint();
    if(!clocks.clocked(mp,mask) || !test.idle() || (!prove && !route.stable()) ||
       (test.core.read((mp.hcc>>16)*4)&0x010100ff)!=0x01000001)return -221;
    const auto start=usec();
    const unsigned first=test.core.read(mfindex)&0x3fff;
    int rc=test.run(deviceBase,route,prove?&proof:nullptr);
    const unsigned status=test.core.read(sts),gs=test.core.read(gsts);
    const unsigned ticks=((test.core.read(mfindex)&0x3fff)-first)&0x3fff;
    const unsigned ring=test.core.read(crcr)&15;
    const auto elapsed=usec()-start;
    const bool stopped=test.arena.pinned && test.stop();
    const unsigned fsr=route.global.read(0x48);
    const int post=prove && stopped?proof.verify(route,test.arena):0;
    const bool stableAtStop=prove?(stopped && !post):route.stable();
    const bool intact=stopped && test.arena.intact(deviceBase,test.sent);
    // Hold the page through both the memory check and the final route
    // observation. A change here must also be visible in MPSTOP.pinned.
    const int final=prove && stableAtStop?proof.verify(route,test.arena):0;
    const bool stableAfter=stableAtStop && (prove?!final:route.stable());
    const bool clean=stopped && intact && stableAfter && !fsr &&
        !(gs&busErrors) && !(status&fatal);
    if(clean)test.arena.pinned=false;
    if(!stopped && test.arena.pinned)rc=-227; // Keep the page wired on an uncertain halt.
    else if(stopped && !intact)rc=-256;
    else if(!rc && stableAtStop && !stableAfter)rc=-233;
    else if(!rc && (!clean || (status&1)))rc=-228;
    if(prove)proof.report(post?post:final?final:rc);
    gaokun_usb_log("MPTEST db=%u events=%u type=%u code=%u match=%u us=%llu mf=%u",
        unsigned(test.sent),test.consumed,test.type,test.code,unsigned(test.matched),
        (unsigned long long)elapsed,ticks);
    gaokun_usb_log("MPSTOP stopped=%u pinned=%u sts=%x crcr=%x gsts=%x gfsr=%x intact=%u",
        unsigned(stopped),unsigned(test.arena.pinned),status,ring,gs,fsr,unsigned(intact));
    route.reportContext(stableAfter);
    if(switchedCb100 && rc) {
        const unsigned a1Fsr=cb100RW.read(0x58), a1Syn=cb100RW.read(0x68);
        const uint64_t a1Far=read64Reg(cb100RW,0x60);
        gaokun_usb_log("MPCBSW s1fail rc=%d fsr=%x fsynr=%x far=%llx",
            rc,a1Fsr,a1Syn,(unsigned long long)a1Far);
        gaokun_usb_checkpoint();
        // Fallback Attempt 2: VA64 emulated bypass (CBA2R=1, CBAR=0x1f300, SCTLR=0) with WC ProbePage
        cb100RW.ptr[0]=0u;
        cb100RW.ptr[0x58/4]=UINT32_MAX;
        __asm__ volatile("dsb sy":::"memory");
        cb100RW.ptr[0x610/4]=0u;
        cb100RW.ptr[0x7f0/4]=0u;
        __asm__ volatile("dsb sy":::"memory");
        for(unsigned t=0;t<1000u && (cb100RW.read(0x7f4)&1u);++t) IODelay(10);
        globalRW.ptr[(0x1800+4*targetCb)/4]=1u;
        globalRW.ptr[(0x1000+4*targetCb)/4]=0x1f300u;
        __asm__ volatile("dsb sy":::"memory");
        OSSafeReleaseNULL(idTableMem);
        route.cbar=globalRW.read(0x1000+4*targetCb);
        route.sctlr=cb100RW.read(0);
        route.stage1Active=false;
        gaokun_usb_log("MPCBSW a2fb cbar=%x sctlr=%x fsr=%x",route.cbar,route.sctlr,cb100RW.read(0x58));
        gaokun_usb_checkpoint();
        if(stopped && cbBypass(route.cbar,route.sctlr,cb100RW.read(0x58))) {
            Trial fbTest{};
            if(fbTest.core.open(mp.base,0xd000) && fbTest.arena.allocate(false) &&
               fbTest.arena.rings(fbTest.arena.physical) && fbTest.idle()) {
                const uint64_t fbPa=fbTest.arena.physical;
                const auto fbStart=usec();
                const unsigned fbFirst=fbTest.core.read(mfindex)&0x3fff;
                int rc2=fbTest.run(fbPa,route,nullptr);
                const unsigned st2=fbTest.core.read(sts), gs2=fbTest.core.read(gsts);
                const unsigned tk2=((fbTest.core.read(mfindex)&0x3fff)-fbFirst)&0x3fff;
                const unsigned rg2=fbTest.core.read(crcr)&15;
                const auto el2=usec()-fbStart;
                const bool stop2=fbTest.arena.pinned && fbTest.stop();
                const unsigned fsr2=route.global.read(0x48);
                const bool stab2=route.stable();
                const bool int2=stop2 && fbTest.arena.intact(fbPa,fbTest.sent);
                const bool clean2=stop2 && int2 && stab2 && !fsr2 && !(gs2&busErrors) && !(st2&fatal);
                if(clean2)fbTest.arena.pinned=false;
                if(!stop2 && fbTest.arena.pinned)rc2=-227;
                else if(stop2 && !int2)rc2=-256;
                else if(!rc2 && (!clean2 || (st2&1)))rc2=-228;
                gaokun_usb_log("MPTEST2 db=%u events=%u type=%u code=%u match=%u us=%llu mf=%u",
                    unsigned(fbTest.sent),fbTest.consumed,fbTest.type,fbTest.code,unsigned(fbTest.matched),
                    (unsigned long long)el2,tk2);
                gaokun_usb_log("MPSTOP2 stopped=%u pinned=%u sts=%x crcr=%x gsts=%x gfsr=%x intact=%u",
                    unsigned(stop2),unsigned(fbTest.arena.pinned),st2,rg2,gs2,fsr2,unsigned(int2));
                route.reportContext(stab2);
                rc=rc2;
            }
        }
    }
    if(switchedCb100) {
        if(rc) {
            gaokun_usb_log("MPCBSW rollback rc=%d gfsr=%x cbfsr=%x",
                rc,globalRW.read(0x48),cb100RW.read(0x58));
            gaokun_usb_checkpoint();
            rollbackCb100();
        } else {
            // Keep idTableMem pinned for the lifetime of CB100 Stage-1 translation (if used)
            __atomic_store_n(&g_mpCoherentActive,route.stage1Active,__ATOMIC_RELEASE);
            gaokun_usb_log("MPCBSW pass=1 cb=100 s1=%u coh=%u handoff=1",unsigned(route.stage1Active),unsigned(route.stage1Active));
            gaokun_usb_checkpoint();
        }
    }
    return rc;
}

int externalRoute(unsigned index,unsigned active,bool claim,bool (*idle)(void *),void *hw) {
    if(index>1 || active>3 || bool(active&(1u<<index))==claim || !idle)return -301;
    Window s,b;
    if(!mpCoherentActive() || !s.open(apps,0x2000,false) ||
       !b.open(apps+aperture/2+100*4096,0x1000,true))return -300;
    const unsigned slot=6u+index, smrOff=0x800u+4u*slot, s2crOff=0xc00u+4u*slot;
    const unsigned expectSmr=index?0x80000860u:0x80000820u;
    const unsigned from=claim?6u:100u, to=claim?100u:6u;
    if(claim && (s.read(0x48) || !(b.read(0)&1u) || (b.read(0x58)&cbFaultBits)))return -302;
    if(!idle(hw) || s.read(smrOff)!=expectSmr || s.read(s2crOff)!=from)return -303;
    s.ptr[s2crOff/4]=to;
    __asm__ volatile("dsb sy":::"memory");
    if(s.read(s2crOff)!=to || (claim && s.read(0x48))) {
        s.ptr[s2crOff/4]=from;
        __asm__ volatile("dsb sy":::"memory");
        return -304;
    }
    return 0;
}
}
