// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP internal MP only. Based on GaokunUsbXhci.cpp probeSmmuInfo,
// gaokun3-dev/linux arm-smmu.h, dwc3/{host.c,core.h}, xhci{,-mem}.c,
// and the local Piano-derived one-command diagnostic. Never program an
// SMMU register or use a firmware pointer. No USB requests or input data.
#include "GaokunUsb.h"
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
}

namespace gkusb {
bool checkRequested() {
    unsigned requested=0;
    return PE_parse_boot_argn("gaokun-usb-check",&requested,sizeof(requested)) && requested==1;
}
bool contextCheckRequested() {
    unsigned requested=0;
    return PE_parse_boot_argn("gaokun-usb-cb",&requested,sizeof(requested)) && requested==1;
}
bool nestedCheckRequested() {
    unsigned requested=0;
    return PE_parse_boot_argn("gaokun-usb-s2",&requested,sizeof(requested)) && requested==1;
}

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
    unsigned secondOff=0,secondAttr=0,secondCtl=0;
    unsigned firstFormat=0,secondFormat=0;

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
        const unsigned fsr=second.read(0x58);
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
            // Only inspect the matched bank. Never read TTBR, FAR, page
            // tables or unrelated banks, never acknowledge a fault.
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
static_assert(events+16*eventCount<=dcbaaOff && dcbaaOff+65*8<=arrayOff &&
              arrayOff+16<=tableOff && tableOff+16<=pad0 && pad1+4096==page);
struct ProbePage {
    IOBufferMemoryDescriptor *mem=nullptr;
    volatile uint32_t *p=nullptr;
    uint64_t bus=0;
    bool pinned=false;
    ~ProbePage(){if(mem && !pinned)mem->release();}
    void put(unsigned off,uint64_t value) {
        p[off/4]=uint32_t(value);
        p[off/4+1]=uint32_t(value>>32);
    }
    bool allocate() {
        if(PAGE_SIZE!=page)return false;
        const IOOptionBits options=IOOptionBits(kIODirectionInOut)|kIOMemoryMapperNone|
            kIOMemoryHostPhysicallyContiguous|kIOMapWriteCombineCache;
        // Wired non-pageable IOBMDs are auto-prepared. No map of reserved RAM.
        mem=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,options,page,0xfffffc000ULL);
        if(!mem || mem->getLength()!=page)return false;
        IOByteCount length=0;
        bus=mem->getPhysicalSegment(0,&length,kIOMemoryMapperNone);
        p=static_cast<volatile uint32_t *>(mem->getBytesNoCopy());
        if(!p || length<page || bus<vm_first_phys || bus>((1ull<<36)-page) ||
           ((bus|uintptr_t(p))&(page-1)) ||
           (pmap_cache_attributes(ppnum_t(atop(bus)))&VM_WIMG_MASK)!=VM_WIMG_WCOMB)return false;
        for(unsigned i=0;i<page/4;++i)p[i]=0;
        put(dcbaaOff,bus+arrayOff);
        put(arrayOff,bus+pad0);
        put(arrayOff+8,bus+pad1);
        put(tableOff,bus+events);
        p[tableOff/4+2]=eventCount;
        put(link,bus+cmdRing);
        p[link/4+3]=(6u<<10)|3; // Link, Toggle Cycle and Cycle
        __asm__ volatile("dsb sy":::"memory");
        return true;
    }
};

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
        write(off+4,uint32_t(value>>32));
        write(off,uint32_t(value));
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
    int run() {
        const uint64_t base=arena.bus;
        arena.pinned=true;
        write(config,1);
        pair(dcbaa,base+dcbaaOff);
        pair(crcr,(base+cmdRing)|1ull);
        write(erstsz,1);
        pair(erdp,base+events);
        pair(erstba,base+tableOff);
        if(core.readPair(dcbaa)!=base+dcbaaOff || core.readPair(erstba)!=base+tableOff ||
            (core.readPair(erdp)&~15ull)!=base+events || (core.read(erstsz)&65535)!=1 ||
            (core.read(config)&255)!=1 || (core.read(iman)&2))return -222;
        write(cmd,1);
        if(!wait(sts,1|fatal,0))return -223;
        arena.p[cmdRing/4+3]=(23u<<10)|1; // No Op Command, cycle 1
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
        arena.pinned=false;
        return true;
    }
};
}

int qualifyMP(bool runCommand,Window &context,Window &stage2) {
    if(!ml_get_interrupts_enabled())return -218;
    Controller clocks;
    Trial test;
    Route route(context,stage2);
    unsigned mask=0;
    if(!clocks.gcc.open(0x100000,0xac000) || !clocks.clocked(mp,mask) ||
       !test.core.open(mp.base,0xd000,!runCommand) || !test.idle())return -218;
    const unsigned width=test.core.read(hwparams0)>>24,initial=test.core.read(gsts);
    gaokun_usb_log("MPAUDIT active=%u lowBase=%u aw=%u gsts=%x sid=%x",
        unsigned(runCommand),unsigned(vm_first_phys<(1ull<<32)),width,initial,mp.sid);
    gaokun_usb_checkpoint();
    const int path=route.inspect();
    if(path || !runCommand)return path;
    if(width<36 || width>64 || (initial&busErrors) ||
       test.core.read(8)!=0x140000f1 || test.core.read(0x28)!=1)return -219;
    if(!test.arena.allocate())return -220;
    gaokun_usb_log("MPPROBE page=1 wc=1 high=%u",unsigned(test.arena.bus>>32!=0));
    gaokun_usb_checkpoint();
    if(!clocks.clocked(mp,mask) || !test.idle() || !route.stable() ||
       (test.core.read((mp.hcc>>16)*4)&0x010100ff)!=0x01000001)return -221;
    const auto start=usec();
    const unsigned first=test.core.read(mfindex)&0x3fff;
    int rc=test.run();
    const unsigned status=test.core.read(sts),gs=test.core.read(gsts);
    const unsigned ticks=((test.core.read(mfindex)&0x3fff)-first)&0x3fff;
    const unsigned ring=test.core.read(crcr)&15;
    const auto elapsed=usec()-start;
    const bool stopped=test.stop();
    const unsigned fsr=route.global.read(0x48);
    const bool stableAfter=route.stable();
    if(!stopped)rc=-227; // Keep the page wired on an uncertain halt.
    else if((status&(fatal|1)) || (gs&busErrors) || fsr || !stableAfter) {
        if(!rc)rc=-228;
    }
    gaokun_usb_log("MPTEST db=%u events=%u type=%u code=%u match=%u us=%llu mf=%u",
        unsigned(test.sent),test.consumed,test.type,test.code,unsigned(test.matched),
        (unsigned long long)elapsed,ticks);
    gaokun_usb_log("MPSTOP stopped=%u pinned=%u sts=%x crcr=%x gsts=%x gfsr=%x",
        unsigned(stopped),unsigned(test.arena.pinned),status,ring,gs,fsr);
    route.reportContext(stableAfter);
    if(!rc && !route.stable())return -233;
    return rc;
}
}
