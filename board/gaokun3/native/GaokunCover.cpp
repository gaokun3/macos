// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal MP only. Bind the
// two 12d1:10b8 HID interfaces before generic matching, without altering
// system vtables, USB-C roles or the firmware APPS SMMU route.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <machine/machine_routines.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <IOKit/usb/IOUSBHostDevice.h>
#include "OriginalUsbXhciABI.h"
#include "GaokunUsb.h"
#include "GaokunBootArgs.h"
#include "GaokunThreadPrio.h"
#include "GaokunPowerPolicy.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
IOReturn armcpu_spi_attach(uint32_t,bool,void (*)(void *),void *,uint32_t *,uint64_t *);
IOReturn armcpu_spi_mask(uint32_t,bool);
void gaokun_cover_classes(void) __asm__("__GLOBAL__sub_I_GaokunCover.cpp");
bool gaokun_cover_bind(void);
uint64_t armcpu_spi_count(uint32_t);
void gaokun_usb_checkpoint(void);
unsigned int pmap_cache_attributes(ppnum_t);
extern uint64_t vm_first_phys;
}
extern "C" unsigned gaokun_cover_mode(void) {
    unsigned mode=0;
    return PE_parse_boot_argn("gaokun-cover",&mode,sizeof(mode)) && (mode==1 || mode==2)?mode:0;
}
namespace {
constexpr unsigned irq=165;
constexpr unsigned mpBase=0xa400000;
// MP routes IM0 alone to SPI 165. The Apple action owns IP acknowledge.
// A secondary is never an alias for the primary, even with one registration.
constexpr unsigned secondaryMask(unsigned reg,unsigned en) { return reg & en & 6u; }
constexpr bool pending(uint32_t iman) { return iman!=UINT32_MAX && (iman&3u)==3u; }
static_assert(secondaryMask(1,7)==0 && secondaryMask(7,1)==0);
static_assert(secondaryMask(7,7)==6 && secondaryMask(6,3)==2 && secondaryMask(5,7)==4);
static_assert(pending(3) && !pending(1) && !pending(2) && !pending(UINT32_MAX));
int phase,reason;
// Only the MP worker configures these, before publishing the host.
unsigned coverMode,wcRequested,lowRequested,faultRequested;
unsigned allocations,wcVerified,lowVerified,failed,wrongCache,rxBuffer;
unsigned callerNC,callerRejected;
// Only count register *writes* in the Apple accessors. These are not
// readbacks or proof that the hardware consumed a descriptor.
unsigned runWrites,cmdBells,slotBells,ringWrites,highRings,u3Resumes,resumingPort,lastDbVal,dbMask;
// Existing Apple accessor writes only. For each root port count connection
// change acknowledgements, resets and EP0 doorbells (including hub children).
struct PortWrites { unsigned ack, reset, ep0; };
PortWrites portWrites[3]; // MP port 3, C0 port 1, C1 port 1
unsigned originalPolicy,selectedPolicy,maskedAC64;
unsigned pageSeen,pageWC,pageOther,pageHigh,pageUnknown;
uintptr_t hostPage;
unsigned option(const char *name,unsigned initial) {
    unsigned v=initial;
    PE_parse_boot_argn(name,&v,sizeof(v));
    return v==1;
}
unsigned counter(const unsigned &v){return __atomic_load_n(&v,__ATOMIC_ACQUIRE);}
void inc(unsigned &v){__atomic_fetch_add(&v,1u,__ATOMIC_RELAXED);}
void dmaStats(char *s,size_t size) {
    snprintf(s,size,"MPDMA wc=%u low=%u n=%u wcOK=%u lowOK=%u fail=%u attr=%u rx=%u",
             wcRequested,lowRequested,counter(allocations),counter(wcVerified),
             counter(lowVerified),counter(failed),counter(wrongCache),counter(rxBuffer));
}
void ioStats(char *s,size_t size) {
    snprintf(s,size,"MPIO rings=%x runWr=%u u3=%u db0=%u dbN=%u dbm=%x",
             counter(ringWrites),counter(runWrites),counter(u3Resumes),
             counter(cmdBells),counter(slotBells),counter(dbMask));
}
// SC8280XP DWC3 + AppleUSBXHCI quirk (verified in R35 GaokunUsbXhci.cpp:1083-1111):
// AppleUSB20XHCIPort leaves USB2 ports in PLS=3 (U3 suspended, 0x0e000663) when
// ringing Device Slot Doorbells, causing EP0 GET_DESCRIPTOR 5s timeout and
// Stop Endpoint command-ring deadlock. Perform xHCI 4.15.2.1 host-initiated
// Resume(15) -> 20ms -> U0(0) without touching RW1CS PED(1)/PR(4)/RW1C(23:17).
static void resumePortSetIfU3(uintptr_t hp, unsigned nUsb2, unsigned *guard, bool countMp, bool canSleep) {
    if(!hp) return;
    if(guard && __atomic_exchange_n(guard,1u,__ATOMIC_ACQ_REL)) return;
    volatile uint32_t *mm=reinterpret_cast<volatile uint32_t *>(hp);
    if(mm[gkusb::cmd/4]&1u) {
        for(unsigned port=1; port<=nUsb2; ++port) {
            volatile uint32_t *psc=reinterpret_cast<volatile uint32_t *>(hp+gkusb::portsc(port));
            const uint32_t ps=*psc;
            __asm__ volatile("dsb ld" ::: "memory");
            const bool resumed=gkusb::resumeUsb2IfU3(ps,[psc](uint32_t value) {
                *psc=value;
                __asm__ volatile("dsb sy":::"memory");
            },[canSleep](unsigned ms) {
                if(canSleep) IOSleep(ms);
                else IODelay(1000*ms);
            });
            if(countMp && resumed) inc(u3Resumes);
        }
    }
    if(guard) __atomic_store_n(guard,0u,__ATOMIC_RELEASE);
}
void resumeUsb2PortsIfU3(bool canSleep) {
    const auto hp=__atomic_load_n(&hostPage,__ATOMIC_ACQUIRE);
    if(!hp)return;
    if(__atomic_exchange_n(&resumingPort,1u,__ATOMIC_ACQ_REL))return;
    volatile uint32_t *hcs=reinterpret_cast<volatile uint32_t *>(hp+4);
    if(*hcs==0x06000340u) {
        for(unsigned port=1;port<=4;++port) {
            volatile uint32_t *psc=reinterpret_cast<volatile uint32_t *>(hp+gkusb::portsc(port));
            const uint32_t ps=*psc;
            __asm__ volatile("dsb ld" ::: "memory");
            const uint32_t spd=(ps>>10)&0xfu;
            if(spd>=1u && spd<=3u && (ps&0x1e3u)==0x63u) {
                const uint32_t keep=ps&0x0e00c200u;
                *psc=keep|(1u<<16)|(15u<<5); // LWS=1, PLS=15 (Resume)
                __asm__ volatile("dsb sy" ::: "memory");
                if(canSleep)IOSleep(20);
                else IODelay(20000);
                *psc=keep|(1u<<16)|(0u<<5);  // LWS=1, PLS=0 (U0)
                __asm__ volatile("dsb sy" ::: "memory");
                if(canSleep)IOSleep(2);
                else IODelay(2000);
                inc(u3Resumes);
            }
        }
    }
    __atomic_store_n(&resumingPort,0u,__ATOMIC_RELEASE);
}
// Join the PM tree once. Descendant transitions belong to IOPM.
// In particular, never call setPowerState from the IRQ watcher.
static void attachCoverNubPower(IOService *nub) {
    static IOPMPowerState states[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    IOService *platform = IOService::getPlatform();
    if (!nub || !platform) return;
    nub->PMinit();
    platform->joinPMtree(nub);
    if (nub->registerPowerDriver(nub, states, 2) == kIOReturnSuccess) {
        nub->makeUsable();
        nub->changePowerStateTo(1);
        nub->changePowerStateToPriv(1);
    }
}
void pageStats(char *s,size_t size) {
    const auto hp=__atomic_load_n(&hostPage,__ATOMIC_ACQUIRE);
    unsigned ep3w4=0,nt0=0,nt1=0,nt3=0,erIdx[3]={};
    auto validPa=[](uint64_t pa){ return pa>=0x80000000ULL && pa<0x800000000ULL && !(pa&15u); };
    if(hp && ml_get_interrupts_enabled()) {
        volatile uint32_t *mm=reinterpret_cast<volatile uint32_t *>(hp);
        if(mm[1]==0x06000340u) {
            for(unsigned r=0;r<3;++r) {
                uint32_t ro=0x1020u+r*32u;
                uint64_t erst=uint64_t(mm[(ro+0x10)/4])|(uint64_t(mm[(ro+0x14)/4])<<32);
                uint64_t erdp=(uint64_t(mm[(ro+0x18)/4])|(uint64_t(mm[(ro+0x1c)/4])<<32))&~0xfull;
                if(validPa(erst) && validPa(erdp)) {
                    const uint64_t *et=reinterpret_cast<const uint64_t *>(ml_static_ptovirt(erst));
                    uint64_t eb=et[0]; uint32_t esz=uint32_t(et[1]&0xffffu);
                    if(validPa(eb) && esz>=16u && esz<=4096u && erdp>=eb && erdp<eb+uint64_t(esz)*16ULL)
                        erIdx[r]=unsigned((erdp-eb)>>4);
                }
            }
            uint64_t dcbaa=uint64_t(mm[0x50/4])|(uint64_t(mm[0x54/4])<<32);
            if(validPa(dcbaa)) {
                const uint64_t *dc=reinterpret_cast<const uint64_t *>(ml_static_ptovirt(dcbaa));
                uint64_t s1=dc[1];
                if(validPa(s1)) {
                    const uint32_t *ctx=reinterpret_cast<const uint32_t *>(ml_static_ptovirt(s1));
                    ep3w4=ctx[3*16+4];
                    uint64_t dq64=(uint64_t(ctx[3*16+3])<<32)|(uint64_t(ctx[3*16+2])&~0xfull);
                    if(validPa(dq64)) {
                        const uint32_t *trb=reinterpret_cast<const uint32_t *>(ml_static_ptovirt(dq64));
                        uint64_t target=uint64_t(trb[0])|(uint64_t(trb[1])<<32);
                        uint64_t npa=(((trb[3]>>10)&0x3fu)==6u && validPa(target))?target:dq64;
                        const uint32_t *nt=reinterpret_cast<const uint32_t *>(ml_static_ptovirt(npa));
                        nt0=nt[0]; nt1=nt[1]; nt3=nt[3];
                    }
                }
            }
        }
    }
    snprintf(s,size,"MPEP w4=%x bp=%x:%x t3=%x er=%u/%u/%u",
        ep3w4,nt1,nt0,nt3,erIdx[0],erIdx[1],erIdx[2]);
}
// HCS1, HCC1, DBOFF and RTSOFF are checked before handoff. Pin the
// driver's own mapping on a matching capability read, not the survey alias.
// All observed offsets are within the first 16 KiB of the MP aperture.
void observeCapability(uintptr_t at,uint32_t value) {
    const unsigned off=at&PAGE_MASK;
    if((off==4 && value==0x06000340) || (off==16 && value==gkusb::mp.hcc) ||
       (off==20 && value==gkusb::db) || (off==24 && value==0x1000)) {
        uintptr_t empty=0;
        __atomic_compare_exchange_n(&hostPage,&empty,at-off,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
    }
}
unsigned hostOffset(uintptr_t at) {
    const auto base=__atomic_load_n(&hostPage,__ATOMIC_ACQUIRE);
    return base && at-base<PAGE_SIZE?unsigned(at-base):UINT32_MAX;
}
// Bits 0/1 are CRCR/DCBAAP, 2..4 are ERSTBA0..2. No DMA addresses
// or descriptor contents ever enter the journal.
void observeRing(unsigned off,uint64_t value,bool direct) {
    unsigned mask=off==gkusb::crcr?1u:off==gkusb::dcbaa?2u:0;
    for(unsigned i=0;i<3;++i) {
        if(off==gkusb::erstba+32*i)mask=4u<<i;
        // ERDP is the event ring itself. ERSTBA points at its segment table.
        if(off==gkusb::erdp+32*i)mask=32u<<i;
    }
    const uint64_t address=value&~(mask>=32?15ull:63ull);
    if(!mask || !address)return;
    if(mask<32) {
        __atomic_fetch_or(&ringWrites,mask,__ATOMIC_RELAXED);
        if(value>>32)__atomic_fetch_or(&highRings,mask,__ATOMIC_RELAXED);
    }
    // First page observed per register, not an audit of every transfer.
    // Never follow a DMA pointer. Only inspect CPU pmap metadata when
    // the Apple controller is using physical addresses (no IOMapper).
    if((counter(pageSeen)&mask) || (__atomic_fetch_or(&pageSeen,mask,__ATOMIC_RELAXED)&mask))return;
    if(address>>32)__atomic_fetch_or(&pageHigh,mask,__ATOMIC_RELAXED);
    if(!direct || (address>>36)) {
        __atomic_fetch_or(&pageUnknown,mask,__ATOMIC_RELAXED);
        return;
    }
    const unsigned wimg=pmap_cache_attributes(ppnum_t(atop(address)))&VM_WIMG_MASK;
    auto &bucket=wimg==VM_WIMG_WCOMB?pageWC:pageOther;
    __atomic_fetch_or(&bucket,mask,__ATOMIC_RELAXED);
}
bool validDma(IOBufferMemoryDescriptor *buf,uint64_t capacity) {
    bool valid=buf->getLength()==capacity;
    uint64_t base=0;
    for(uint64_t offset=0;valid && offset<capacity;) {
        IOByteCount span=0;
        const uint64_t pa=buf->getPhysicalSegment(offset,&span,kIOMemoryMapperNone);
        if(!offset)base=pa;
        const uint64_t step=capacity-offset<PAGE_SIZE?capacity-offset:PAGE_SIZE;
        if(!pa || (pa&PAGE_MASK) || span<step ||
           (lowRequested && (pa!=base+offset || pa>UINT32_MAX-(step-1)))) {
            valid=false;
            break;
        }
        if(wcRequested && (pmap_cache_attributes(ppnum_t(atop(pa)))&VM_WIMG_MASK)!=VM_WIMG_WCOMB) {
            inc(wrongCache);
            valid=false;
        }
        offset+=step;
    }
    return valid;
}
void stage(int p,int rc=0) {
    __atomic_store_n(&reason,rc,__ATOMIC_RELEASE);
    __atomic_store_n(&phase,p,__ATOMIC_RELEASE);
    gaokun_usb_log("cover stage=%d rc=%d",p,rc);
    gaokun_usb_checkpoint();
}
bool checkHost() {
    gkusb::Controller hw;
    unsigned mask=0;
    if(!hw.gcc.open(0x100000,0xac000)||!hw.clocked(gkusb::mp,mask)||
       !hw.core.open(mpBase,0xd000)||!hw.clocked(gkusb::mp,mask))return false;
    auto &c=hw.core;
    if(c.read(0xc120)!=0x33313130 || (c.read(0xc110)&0x3800)!=0x1000 ||
       c.read(0)!=0x01100020 || c.read(4)!=0x06000340 || c.read(16)!=gkusb::mp.hcc ||
       c.read(20)!=gkusb::db || c.read(24)!=0x1000 ||
       (c.read((gkusb::mp.hcc>>16)*4)&0x010100ff)!=0x01000001 ||
       (c.read(gkusb::cmd)&15) || (c.read(gkusb::sts)&(1|gkusb::fatal))!=1 ||
       (c.readPair(gkusb::crcr)&~1ull) || c.readPair(gkusb::dcbaa))return false;
    for(unsigned i=0;i<3;i++) {
        const unsigned off=i*32;
        if((c.read(gkusb::iman+off)&3)||(c.read(gkusb::erstsz+off)&65535)||
           c.readPair(gkusb::erstba+off)||(c.readPair(gkusb::erdp+off)&~15ull))return false;
    }
    return true;
}
}

class GaokunCoverNub;
namespace {
GaokunCoverNub *gActiveCoverNubs[3]{};
}
// SC8280XP MP: three xHCI interrupters (#6129 HCS1=0x06000340),
// one level SPI. Never broadcast or invoke an action under the lock.
class GaokunCoverNub final:public IOService {
    OSDeclareDefaultStructors(GaokunCoverNub)
    static constexpr unsigned vectors=3;
    struct Slot {
        IOInterruptAction action;
        OSObject *target;
        void *ref;
        unsigned inside;
    };
    Slot slots[vectors]{};
    IOSimpleLock *lock=nullptr;
    const gkusb::Port *port=&gkusb::mp;
    uintptr_t hostVa=0;
    unsigned u3Guard=0;
    gkusb::Controller view;
    // R35 GaokunUsbXhci.cpp:505-511. Only the global fault pair. This
    // separate CPU mapping is read-only; never acknowledge or retarget faults.
    gkusb::Window faults;
    // Retain only the matched, read-only context window. When the No-Op
    // qualifies CB6, check for a later fault during Apple activation too.
    gkusb::Window mpContext,mpStage2;
    bool faultMapped=false;
    bool watchContext=false;
    // Only the slot table and these two masks require the lock. Publish
    // one coherent value for the watcher and lockless journal snapshots.
    unsigned registered=0,enabled=0,route=0;
    unsigned arrivals=0,unhandled=0,dispatched=0,secondary=0;
    unsigned spurious=0,fallback=0,inAction=0,startPort=UINT32_MAX;
    uint32_t doorbellSeq=0,wakeSeq=0,wakeArmed=0,wakePending=0;
    // Append-only, one writer. If panic interrupts the writer, take the
    // previous complete sample without waiting, logging or accessing MMIO.
    struct Activation {
        uint32_t ms,command,status,crcr,iman,port,fsr,syndrome;
        uint32_t contextFault,contextEnabled,microframe,busStatus;
        uint32_t secondFault,secondEnabled;
    };
    Activation initial[11]{};
    unsigned published=0;
    void observeActivation() {
        const unsigned i=get(published);
        if(i>=sizeof(initial)/sizeof(initial[0]))return;
        const auto &c=view.core;
        if(c.read(0xc120)!=0x33313130 || (c.read(0xc110)&0x3800)!=0x1000)return;
        Activation &a=initial[i];
        a.command=c.read(gkusb::cmd);
        a.status=c.read(gkusb::sts);
        a.crcr=c.read(gkusb::crcr)&15;
        a.iman=c.read(gkusb::iman);
        a.port=c.read(gkusb::portsc(3));
        if(faultMapped) {
            a.fsr=faults.read(0x48);
            a.syndrome=faults.read(0x54);
        }
        if(watchContext) {
            a.contextFault=mpContext.read(0x58);
            a.contextEnabled=mpContext.read(0)&1;
            if(mpStage2.mapping) {
                a.secondFault=mpStage2.read(0x58);
                a.secondEnabled=mpStage2.read(0)&1;
            }
            a.microframe=c.read(0x1000)&0x3fff;
            a.busStatus=c.read(0xc118);
        }
        uint64_t now,freq;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        a.ms=freq>=1000?uint32_t(now/(freq/1000)):0;
        __atomic_store_n(&published,i+1,__ATOMIC_RELEASE);
    }
    uint8_t running=0;
    bool ssReady=false;
    static bool valid(int src){return src>=0 && unsigned(src)<vectors;}
    static unsigned get(const unsigned &v){return __atomic_load_n(&v,__ATOMIC_ACQUIRE);}
    static void bump(unsigned &v){__atomic_fetch_add(&v,1u,__ATOMIC_RELAXED);}
    bool live() const {return __atomic_load_n(&running,__ATOMIC_ACQUIRE);}
    void publishLocked(){__atomic_store_n(&route,registered|(enabled<<8),__ATOMIC_RELEASE);}
    unsigned active() const {
        const unsigned r=get(route);
        return r & (r>>8) & 7u;
    }
    // GICD write + DSB is outside the metadata lock. If an enable races
    // a disable on another CPU, apply the latest published state last.
    IOReturn syncPrimary() {
        bool on=live() && (active()&1u);
        for(;;) {
            const auto rc=armcpu_spi_mask(port->irq,!on);
            const bool wanted=live() && (active()&1u);
            if(rc!=kIOReturnSuccess || on==wanted)return rc;
            on=wanted;
        }
    }
    // One producer per source: GIC for 0 and the watcher for 1/2.
    // Protect the action's lifetime against unregister, never the callback.
    bool deliver(unsigned src,bool empty=false) {
        auto prev=IOSimpleLockLockDisableInterrupt(lock);
        Slot &slot=slots[src];
        if(!live() || !(enabled&(1u<<src)) || !slot.action) {
            IOSimpleLockUnlockEnableInterrupt(lock,prev);
            return false;
        }
        ++slot.inside;
        const Slot cb=slot;
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
        if(empty)bump(fallback);
        __atomic_fetch_or(&inAction,1u<<src,__ATOMIC_RELEASE);
        boolean_t irqPrev=src?ml_set_interrupts_enabled(FALSE):FALSE;
        cb.action(cb.target,cb.ref,this,int(src));
        if(src)ml_set_interrupts_enabled(irqPrev);
        __atomic_fetch_and(&inAction,~(1u<<src),__ATOMIC_RELEASE);
        if(src)bump(secondary);
        bump(dispatched);
        prev=IOSimpleLockLockDisableInterrupt(lock);
        --slot.inside;
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
        return true;
    }
    static void handle(void *p) {
        auto *self=static_cast<GaokunCoverNub *>(p);
        bump(self->arrivals);
        // Unconditionally bump wakeSeq + SEQ_CST before checking wakeArmed to close
        // the Dekker lost-wakeup race when IM0 fires between seenWake and wakeArmed=1.
        self->noteWake(false);
        if(self->live() && (self->active()&1u)) {
            // IP can clear before sampling. Never gate the real action on
            // this diagnostic read, or on activity of a different source.
            const bool empty=!pending(self->view.core.read(gkusb::iman));
            if(empty)bump(self->spurious);
            if(self->deliver(0,empty))return;
        }
        // A late level interrupt with no owner must be masked before EOI.
        bump(self->unhandled);
        (void)self->syncPrimary();
    }
    void noteWake(bool fromDoorbell) {
        if(fromDoorbell) __atomic_fetch_add(&doorbellSeq,1u,__ATOMIC_RELEASE);
        __atomic_fetch_add(&wakeSeq,1u,__ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(__atomic_load_n(&wakeArmed,__ATOMIC_ACQUIRE)) {
            if(!__atomic_exchange_n(&wakePending,1u,__ATOMIC_ACQ_REL))
                thread_wakeup(event_t(&wakePending));
        }
    }
    bool sleepInterruptible(unsigned ms,uint32_t seenWake) {
        __atomic_store_n(&wakePending,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&wakeArmed,1u,__ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if(!live() || __atomic_load_n(&wakeSeq,__ATOMIC_ACQUIRE)!=seenWake ||
           __atomic_load_n(&wakePending,__ATOMIC_ACQUIRE)!=0u) {
            __atomic_store_n(&wakeArmed,0u,__ATOMIC_RELEASE);
            return true;
        }
        if(assert_wait_timeout(event_t(&wakePending),THREAD_UNINT,ms,kMillisecondScale)==THREAD_WAITING) {
            if(!live() || __atomic_load_n(&wakeSeq,__ATOMIC_ACQUIRE)!=seenWake ||
               __atomic_load_n(&wakePending,__ATOMIC_ACQUIRE)!=0u) {
                clear_wait(current_thread(),THREAD_AWAKENED);
                __atomic_store_n(&wakeArmed,0u,__ATOMIC_RELEASE);
                return true;
            }
            const wait_result_t wr=thread_block(THREAD_CONTINUE_NULL);
            __atomic_store_n(&wakeArmed,0u,__ATOMIC_RELEASE);
            return wr==THREAD_AWAKENED;
        }
        __atomic_store_n(&wakeArmed,0u,__ATOMIC_RELEASE);
        return false;
    }
    static void scanSecondaries(void *p,wait_result_t) {
        auto *self=static_cast<GaokunCoverNub *>(p);
        thread_set_thread_name(current_thread(),"gaokun-mp-events");
        unsigned scans=0, idlePolls=0, burstKicks=0, u3Ms=0;
        bool wasEmpty=false;
        uint32_t lastDoorbell=__atomic_load_n(&self->doorbellSeq,__ATOMIC_ACQUIRE);
        uint64_t nextOrientation=0, nextErrors=0, freq=0;
        unsigned lastLinks=UINT32_MAX, attempted=0;
        if(self->ssReady) __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        const bool isMp=(self->port==&gkusb::mp);
        while(self->live()) {
            if(self->ssReady && ml_get_interrupts_enabled()) {
                uint64_t now;
                __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
                if(now>=nextOrientation) {
                    nextOrientation=now+freq/4;
                    unsigned mask=0;
                    if(self->view.clocked(*self->port,mask) && self->live()) {
                        auto &core=self->view.core;
                        const auto a=core.read(gkusb::portsc(1)), b=core.read(gkusb::portsc(2));
                        if(a!=UINT32_MAX && b!=UINT32_MAX) {
                            // Raw xHCI PORTSC speed IDs, only valid for enabled links.
                            const unsigned hs=(a&3u)==3u?(a>>10)&15u:0u;
                            const unsigned ss=(b&3u)==3u?(b>>10)&15u:0u;
                            const unsigned links=(a&3u)|((b&3u)<<2)|(hs<<4)|(ss<<8)|(((b>>5)&15u)<<12);
                            // PORTLI[15:0] counts link errors even between PLS transitions.
                            if(links!=lastLinks || (ss && now>=nextErrors)) {
                                nextErrors=now+5*freq;
                                lastLinks=links;
                                IOLog("GK3USBC-LINK %s p1=%x speed1=%u p2=%x speed2=%u pls2=%u li2=%x\n",
                                      self->port->name,a&3u,hs,b&3u,ss,(b>>5)&15u,core.read(0x438));
                            }
                            gkusb::serviceExternalUsbC(self->port==&gkusb::c1?1u:0u,core,attempted);
                        }
                    }
                }
            }
            if(!(self->active()&6u)) {
                // IOWorkLoop::threadMain wait protocol. Enabling the first
                // secondary and quiescing both wake the parked watcher.
                const auto prev=IOSimpleLockLockDisableInterrupt(self->lock);
                const bool park=self->live() && !secondaryMask(self->registered,self->enabled);
                const bool waiting=park && (self->ssReady ?
                    assert_wait_timeout(&self->route,THREAD_UNINT,250,kMillisecondScale) :
                    assert_wait(&self->route,THREAD_UNINT))==THREAD_WAITING;
                IOSimpleLockUnlockEnableInterrupt(self->lock,prev);
                if(waiting)thread_block(THREAD_CONTINUE_NULL);
                continue;
            }
            // No polling MMIO or action with interrupts disabled. Never
            // read IM0 here or deliver a second pass on behalf of the SPI.
            if(!ml_get_interrupts_enabled())break;
            unsigned clocks=0;
            if(!self->view.clocked(*self->port,clocks))break;
            // The last #7010 sample was 1198 ms old. Extend the existing
            // power-of-two samples to scans 512/1024 for CB6. No new wakeups.
            if(isMp && scans<(self->watchContext?1024u:256u)) {
                ++scans;
                if(!(scans&(scans-1)))self->observeActivation();
            }
            const uint32_t seenWake=__atomic_load_n(&self->wakeSeq,__ATOMIC_ACQUIRE);
            const uint32_t curDoorbell=__atomic_load_n(&self->doorbellSeq,__ATOMIC_ACQUIRE);
            if(curDoorbell!=lastDoorbell) {
                lastDoorbell=curDoorbell;
                idlePolls=0;
            }
            bool kicked=false;
            for(unsigned src=1;src<vectors;++src) {
                if(!self->live() || !(self->active()&(1u<<src)))continue;
                if(pending(self->view.core.read(gkusb::iman+32*src))) {
                    self->deliver(src);
                    kicked=true;
                }
            }
            if(kicked) {
                idlePolls=0;
                wasEmpty=false;
                if((++burstKicks & 63u)==0u) { IOSleep(1); ++u3Ms; }
                else IODelay(25);
            } else {
                const uint32_t pmMask=gaokun_pm_p0_mask();
                bool portsEmpty=false;
                if(!isMp && idlePolls>=gaokun::power_p0::kUsbFastPolls &&
                   (pmMask & gaokun::power_p0::kPmUsbEmptyGate)) {
                    const uint32_t p1=self->view.core.read(gkusb::portsc(1));
                    const uint32_t p2=self->view.core.read(gkusb::portsc(2));
                    portsEmpty=gaokun::power_p0::usbPortsEmpty(p1,p2);
                }
                if(portsEmpty) {
                    wasEmpty=true;
                    burstKicks=0;
                    u3Ms=0;
                    if(self->sleepInterruptible(gaokun::power_p0::kUsbEmptySleepMs,seenWake)) {
                        idlePolls=0;
                        wasEmpty=false;
                    }
                } else {
                    if(wasEmpty) {
                        wasEmpty=false;
                        idlePolls=0;
                    }
                    const unsigned stepMs=gaokun::power_p0::usbIdleSleepMs(
                        idlePolls,gaokun_pm_p0_usb_idle_ms(),
                        (pmMask & gaokun::power_p0::kPmUsbIdleBackoff)!=0u);
                    if(idlePolls<1000u) ++idlePolls;
                    if(stepMs==0u) {
                        IODelay(25);
                    } else if(stepMs==1u) {
                        // Active swipe window (~48ms): 1ms cadence keeps 125Hz touchpad frames low-jitter.
                        IOSleep(1);
                        ++u3Ms;
                    } else {
                        burstKicks=0;
                        if(!(pmMask & gaokun::power_p0::kPmUsbNoBlindU3)) {
                            if(u3Ms>=250u) {
                                u3Ms=0;
                                if(isMp) resumeUsb2PortsIfU3(true);
                                else resumePortSetIfU3(__atomic_load_n(&self->hostVa,__ATOMIC_ACQUIRE),1u,&self->u3Guard,false,true);
                            }
                        } else {
                            u3Ms=0;
                        }
                        (void)self->sleepInterruptible(stepMs,seenWake);
                        u3Ms+=stepMs;
                    }
                }
            }
        }
        thread_terminate(current_thread());
    }
    IOReturn update(int src,bool on,bool remove) {
        if(!valid(src)||!lock)return kIOReturnNoInterrupt;
        const unsigned bit=1u<<src;
        auto prev=IOSimpleLockLockDisableInterrupt(lock);
        Slot &s=slots[src];
        if(!s.action || (on && !live())) {
            IOSimpleLockUnlockEnableInterrupt(lock,prev);
            return kIOReturnNoInterrupt;
        }
        const bool wake=src!=0 && on && !secondaryMask(registered,enabled);
        if(on)enabled|=bit;
        else enabled&=~bit;
        const bool busy=remove && s.inside;
        if(remove && !busy){s={};registered&=~bit;}
        publishLocked();
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
        if(wake)thread_wakeup_one(&route);
        const auto rc=src==0?syncPrimary():kIOReturnSuccess;
        return busy?kIOReturnBusy:rc;
    }
public:
    void setPort(const gkusb::Port *p,bool ready=false) { if(p) port=p; ssReady=ready; }
    const char *portName() const {return port->name;}
    void setHostVa(uintptr_t va) { __atomic_store_n(&hostVa,va,__ATOMIC_RELEASE); }
    bool superSpeedReady() const { return ssReady; }
    unsigned portIndex() const { return port==&gkusb::c0?1u:2u; }
    unsigned *u3GuardPtr() { return &u3Guard; }
    void noteDoorbell() { noteWake(true); }
    void notifyPolicyChange() { noteWake(false); }
    int qualify(bool host) {
        const int rc=gkusb::qualifyMP(host,mpContext,mpStage2);
        watchContext=host && !rc && mpContext.mapping;
        return rc;
    }
    bool openView() {
        if(!view.gcc.open(0x100000,0xac000,true) || !view.core.open(port->base,0xd000,true))return false;
        if(faultRequested)faultMapped=faults.open(0x15000000,0x58,true);
        return true;
    }
    bool prepare() {
        lock=IOSimpleLockAlloc();
        if(!lock)return false;
        // ArmCpu stores the context for the platform lifetime.
        retain();
        uint32_t bits=0;uint64_t router=0;
        if(armcpu_spi_attach(port->irq,false,handle,this,&bits,&router) ||
           (port==&gkusb::mp ? (bits&6u) : (bits&4u)))return false;
        if(port!=&gkusb::mp) (void)armcpu_spi_mask(port->irq,true);
        __atomic_store_n(&running,1u,__ATOMIC_RELEASE);
        thread_t thread=nullptr;
        if(kernel_thread_start(scanSecondaries,this,&thread)!=KERN_SUCCESS){quiesce();return false;}
        thread_deallocate(thread);
        const unsigned nubIdx=(port==&gkusb::mp)?0u:(port==&gkusb::c0?1u:2u);
        __atomic_store_n(&gActiveCoverNubs[nubIdx],this,__ATOMIC_RELEASE);
        return true;
    }
    void quiesce() {
        if(!lock)return;
        auto prev=IOSimpleLockLockDisableInterrupt(lock);
        __atomic_store_n(&running,0u,__ATOMIC_RELEASE);
        enabled=0;
        publishLocked();
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
        (void)syncPrimary();
        thread_wakeup_one(&route);
        noteWake(false);
    }
    IOReturn getInterruptType(int src,int *type) override {
        if(!valid(src)||!type)return kIOReturnNoInterrupt;
        *type=kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int src,OSObject *owner,IOInterruptAction action,void *ref) override {
        if(!lock || !valid(src) || !owner || !action)return kIOReturnNoInterrupt;
        auto prev=IOSimpleLockLockDisableInterrupt(lock);
        const bool used=slots[src].action!=nullptr;
        if(!used){slots[src]={action,owner,ref,0};registered|=1u<<src;publishLocked();}
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
        return used?kIOReturnExclusiveAccess:kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int src) override {return update(src,true,false);}
    IOReturn disableInterrupt(int src) override {return update(src,false,false);}
    IOReturn unregisterInterrupt(int src) override {return update(src,false,true);}
    void captureStartPort() {
        unsigned clocks=0;
        if(ml_get_interrupts_enabled() && view.clocked(gkusb::mp,clocks))
            __atomic_store_n(&startPort,view.core.read(gkusb::portsc(3)),__ATOMIC_RELEASE);
    }
    // Session / bring-up threads only. No register reads in panicStats.
    void runtime(char (*rows)[96]) const {
        unsigned clocks=0;
        const bool ok=ml_get_interrupts_enabled() && view.clocked(gkusb::mp,clocks) &&
            view.core.read(0xc120)==0x33313130 && (view.core.read(0xc110)&0x3800)==0x1000;
        if(ok) {
            const auto &c=view.core;
            const uint32_t command=c.read(gkusb::cmd), status=c.read(gkusb::sts);
            const uint64_t ring=c.readPair(gkusb::crcr);
            const uint32_t im=c.read(gkusb::iman), ps=c.read(gkusb::portsc(3));
            // Keep CRCR control/CRR bits, never persist command DMA addresses.
            // Pointer bits can be read-as-zero on xHCI implementations.
            snprintf(rows[0],96,"MPREG mode=%u cmd=%x sts=%x crcr=%x ptr=%u iman=%x port=%x",
                coverMode,command,status,unsigned(ring&15),unsigned((ring>>6)!=0),im,ps);
        } else snprintf(rows[0],96,"MPREG mode=%u clocks=%x skipped=1",coverMode,clocks);
        if(ok && faultMapped) {
            const uint32_t fsr=faults.read(0x48),syn=faults.read(0x54);
            snprintf(rows[1],96,"MPFAULT ro=1 valid=%u gfsr=%x synr1=%x clocks=%x",
                unsigned(fsr!=UINT32_MAX && syn!=UINT32_MAX),fsr,syn,clocks);
        } else snprintf(rows[1],96,"MPFAULT ro=%u valid=0 enabled=%u clocks=%x",
                        unsigned(faultMapped),faultRequested,clocks);
        dmaStats(rows[2],96);
    }
    void checkpoint() const {
        char rows[3][96]={};
        runtime(rows);
        for(auto &row:rows)gaokun_usb_log("%s",row);
        gaokun_usb_checkpoint();
    }
    void sample(char (*rows)[96],int step) const {
        const unsigned r=get(route);
        snprintf(rows[0],96,"COVER stage=%d rc=0 irq=%u reg=%u en=%u hits=%u startPort=%x",step,
                 get(arrivals),r&7u,(r>>8)&7u,get(dispatched),get(startPort));
        snprintf(rows[1],96,"COVER sec=%u spurious=%u fallback=%u unhandled=%u nc=%u reject=%u",
                 get(secondary),get(spurious),get(fallback),get(unhandled),
                 counter(callerNC),counter(callerRejected));
    }
    void panicStats(char *s,size_t size) const {
        const unsigned r=get(route);
        char dma[112]={},io[112]={},pages[96]={};
        if(coverMode==1) {
            dmaStats(dma,sizeof dma);
            ioStats(io,sizeof io);
            pageStats(pages,sizeof pages);
        }
        const int used=snprintf(s,size,
            "GK3CoverIRQ irq=%u reg=%u en=%u inside=%u hits=%u sec=%u unhandled=%u\n%s%s%s%s%s%s",
            get(arrivals),r&7u,(r>>8)&7u,get(inAction),get(dispatched),get(secondary),get(unhandled),
            dma,*dma?"\n":"",io,*io?"\n":"",pages,*pages?"\n":"");
        const unsigned n=get(published);
        if(!n || used<=0 || size_t(used)>=size)return;
        const auto &a=initial[n-1];
        const auto room=size-size_t(used);
        const int off=snprintf(s+used,room,
            "MPBOOT n=%u ms=%u cmd=%x sts=%x crcr=%x iman=%x port=%x valid=%u gfsr=%x synr1=%x\n",
            n,a.ms,a.command,a.status,a.crcr,a.iman,a.port,
            unsigned(faultMapped && a.fsr!=UINT32_MAX && a.syndrome!=UINT32_MAX),a.fsr,a.syndrome);
        if(watchContext && off>0 && size_t(off)<room) {
            const int cbLen=snprintf(s+used+off,room-size_t(off),
                "MPCBLIVE enabled=%u fsr=%x fault=%u stalled=%u mf=%u gsts=%x\n",
                a.contextEnabled,a.contextFault,unsigned((a.contextFault&gkusb::cbFaultBits)!=0),
                (a.contextFault>>30)&1,a.microframe,a.busStatus);
            if(mpStage2.mapping && cbLen>0 && size_t(cbLen)<room-size_t(off))
                snprintf(s+used+off+cbLen,room-size_t(off)-size_t(cbLen),
                    "MPS2LIVE enabled=%u fsr=%x fault=%u stalled=%u\n",
                    a.secondEnabled,a.secondFault,unsigned((a.secondFault&gkusb::cbFaultBits)!=0),
                    (a.secondFault>>30)&1);
        }
    }
};
OSDefineMetaClassAndStructors(GaokunCoverNub,IOService)
static GaokunCoverNub *liveNub;

// The nub stays pinned after attachment. No lock or MMIO during panic.
extern "C" void gaokun_cover_panic(char *s,size_t size) {
    if(auto *n=__atomic_load_n(&liveNub,__ATOMIC_ACQUIRE))n->panicStats(s,size);
    else if(size)s[0]=0;
}

// The interface-2 interrupt IN buffer is owned by the HID reader, so it
// never passes through the controller's createIOBuffer override. Dedicate
// a CPU page to it when changing attributes. Expose only 64 bytes to USB.
// rx: 0 not attempted, 1 policy verified, 2 failed, 3 default allocation.
extern "C" IOBufferMemoryDescriptor *gaokun_cover_rx_buffer(void) {
    IOBufferMemoryDescriptor *buf=nullptr;
    const bool policy=wcRequested || lowRequested;
    if(policy) {
        const uint64_t mask=lowRequested?uint64_t(UINT32_MAX):UINT64_MAX;
        IOOptionBits opts=kIODirectionIn;
        if(wcRequested)opts|=kIOMapWriteCombineCache;
        buf=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,opts,PAGE_SIZE,mask&~uint64_t(PAGE_MASK));
        if(buf) {
            buf->setLength(64);
            if(!validDma(buf,64))OSSafeReleaseNULL(buf);
        }
    } else buf=IOBufferMemoryDescriptor::withCapacity(64,kIODirectionIn);
    __atomic_store_n(&rxBuffer,buf?(policy?1u:3u):2u,__ATOMIC_RELEASE);
    return buf;
}

// PipaUsbHost.cpp uses kNonCoherent for client-supplied WB buffers.
// Keep Apple's freshly-created AppleUSBHostControllerDMACommand subclass
// and callback. Use XNU's declared base members, not a cast to a sibling
// subclass or a fixed offset. A mapped or prepared command is not ours to
// change. This does not provide any device address translation.
namespace {
struct CoverTransfer : IODMACommand {
    static bool configure(IODMACommand &command) {
        auto &flags=command.*&CoverTransfer::fMappingOptions;
        if((command.*&CoverTransfer::fActive) || (command.*&CoverTransfer::fMapper) ||
           (command.*&CoverTransfer::fMemory))return false;
        if(flags==kNonCoherent)return true;
        if(flags!=kMapped)return false;
        flags=kNonCoherent;
        return true;
    }
};

uint32_t hubPropU32(IOService *svc,const char *key) {
    if(!svc)return 0;
    OSObject *obj=svc->copyProperty(key);
    uint32_t v=0;
    if(auto *num=OSDynamicCast(OSNumber,obj))v=num->unsigned32BitValue();
    OSSafeReleaseNULL(obj);
    return v;
}

constexpr bool hubPortSuspended(bool ss,uint16_t s,uint16_t change) {
    return !change && (ss ? (s&0x3ffu)==0x263u : (s&0x11fu)==0x107u);
}
constexpr bool hubPortActive(bool ss,uint16_t s) {
    return ss ? (s&0x3ffu)==0x203u : (s&0x11fu)==0x103u;
}
constexpr bool hubPortGone(bool ss,uint16_t s) {
    if(!(s&1u) || !(s&2u) || (s&0x18u))return true;
    if(ss) {
        if(!(s&0x200u))return true;
        const unsigned pls=(s>>5)&0xfu;
        return pls>=4u && pls<=6u;
    }
    return !(s&0x100u);
}
constexpr bool hubPortIsChild(uint32_t root,uint32_t loc,uint32_t p,bool ss) {
    return (root>>24)>=1u && (root>>24)<=2u && p>=1u && p<=15u &&
           (root&0xffffffu)==(ss ? 0x200000u : 0x100000u) && loc==(root|(p<<16));
}
enum class HubWakeResult : uint8_t { Passthrough, Resumed, Gone, NotReady };

uint32_t hubWakeReports=0;

// A root port in U0 does not imply a downstream hub port is awake.
// Synchronously resume a suspended downstream hub port right before the
// initial 8/18-byte GET_DESCRIPTOR so USB 2.0 (~25 ms) and USB 3.0 (~2 ms)
// resume signaling finishes before the transfer is issued.
HubWakeResult gaokunHubResumeWake(IOService *port) {
    if(!port || port->isInactive())return HubWakeResult::Passthrough;
    auto *driver=port->getProvider();
    if(!driver || driver->isInactive())return HubWakeResult::Passthrough;
    auto *hub=OSDynamicCast(IOUSBHostDevice,driver->getProvider());
    if(!hub || hub->isInactive() || hubPropU32(hub,"bDeviceClass")!=9u ||
       hubPropU32(hub,"kUSBCurrentConfiguration")!=1u)return HubWakeResult::Passthrough;
    struct Hold {
        IOService *node;
        explicit Hold(IOService *s):node(s){node->retain();}
        ~Hold(){node->release();}
    } keepPort(port), keepDriver(driver), keepHub(hub);
    const uint32_t proto=hubPropU32(hub,"bDeviceProtocol");
    const uint32_t usb=hubPropU32(hub,"bcdUSB");
    if(!((usb>=0x200u && usb<0x300u && proto<=2u) ||
         (usb>=0x300u && usb<0x400u && proto==3u)))return HubWakeResult::Passthrough;
    const bool ss=(proto==3u);
    OSObject *obj=port->copyProperty("usb-port-number");
    uint32_t p=0;
    if(auto *data=OSDynamicCast(OSData,obj)) {
        if(data->getLength()==sizeof(p) && data->getBytesNoCopy())
            memcpy(&p,data->getBytesNoCopy(),sizeof(p));
    }
    OSSafeReleaseNULL(obj);
    if(!hubPortIsChild(hubPropU32(hub,"locationID"),hubPropU32(port,"locationID"),p,ss))
        return HubWakeResult::Passthrough;
    const uint16_t index=static_cast<uint16_t>(p);
    StandardUSB::DeviceRequest get{0xa3,0,0,index,4};
    uint8_t bytes[4]={};
    uint32_t n=0;
    auto rc=hub->deviceRequest(hub,get,bytes,n,100);
    const uint16_t before=uint16_t(bytes[0]|(uint16_t(bytes[1])<<8));
    const uint16_t change=uint16_t(bytes[2]|(uint16_t(bytes[3])<<8));
    if(rc!=kIOReturnSuccess || n!=4u)return HubWakeResult::Passthrough;
    auto attached=[&]() {
        return !port->isInactive() && !driver->isInactive() && !hub->isInactive() &&
               port->getProvider()==driver && driver->getProvider()==hub;
    };
    HubWakeResult result=HubWakeResult::Passthrough;
    const bool suspended=hubPortSuspended(ss,before,change);
    uint16_t after=before;
    if(hubPortGone(ss,before)) {
        result=HubWakeResult::Gone;
    } else if(suspended) {
        if(!attached()) {
            result=HubWakeResult::Gone;
        } else {
            // USB 3 SET_FEATURE(PORT_LINK_STATE, U0), USB 2 CLEAR_FEATURE(PORT_SUSPEND).
            StandardUSB::DeviceRequest resume{0x23,uint8_t(ss?3:1),uint16_t(ss?5:2),index,0};
            n=0;
            rc=hub->deviceRequest(hub,resume,static_cast<void *>(nullptr),n,100);
            result=HubWakeResult::NotReady;
            if(rc==kIOReturnSuccess) {
                IOSleep(ss ? 2 : 25);
                // Keep the fast path. Only a port still in U3 needs the full
                // Linux USB_RESUME_TIMEOUT (40 ms) before the last sample.
                const unsigned polls=ss?5u:4u;
                for(unsigned i=0;i<polls;++i) {
                    if(!attached()) {
                        result=HubWakeResult::Gone;
                        break;
                    }
                    n=0;
                    rc=hub->deviceRequest(hub,get,bytes,n,100);
                    if(rc!=kIOReturnSuccess || n!=4u) {
                        result=HubWakeResult::NotReady;
                        break;
                    }
                    after=uint16_t(bytes[0]|(uint16_t(bytes[1])<<8));
                    const uint16_t changed=uint16_t(bytes[2]|(uint16_t(bytes[3])<<8));
                    if(!attached() || (changed&1u)) {
                        result=HubWakeResult::Gone;
                        break;
                    }
                    if(hubPortActive(ss,after)) {
                        result=HubWakeResult::Resumed;
                        break;
                    }
                    if(hubPortGone(ss,after)) {
                        result=HubWakeResult::Gone;
                        break;
                    }
                    if(i+1u<polls) {
                        IOSleep((ss && i==3u)?26:4);
                    } else if(ss && hubPortSuspended(true,after,uint16_t(changed&~0x20u))) {
                        // Some hubs report U3 again between SET_FEATURE and
                        // GET_STATUS. One final U0 request, then let the original
                        // control transfer run without another hub round-trip.
                        n=0;
                        rc=hub->deviceRequest(hub,resume,static_cast<void *>(nullptr),n,100);
                        if(!attached())result=HubWakeResult::Gone;
                        else if(rc==kIOReturnSuccess)result=HubWakeResult::Passthrough;
                    }
                }
            }
        }
    }
    if(__atomic_fetch_add(&hubWakeReports,1u,__ATOMIC_RELAXED)<48u)
        IOLog("GK3USBC-HUB ss=%u p=%u before=%x chg=%x wake=%u after=%x res=%u rc=%x\n",
              unsigned(ss),p,unsigned(before),unsigned(change),unsigned(suspended),
              unsigned(after),unsigned(result),unsigned(rc));
    return result;
}
}

class GaokunHubDevice final : public IOUSBHostDevice {
    OSDeclareDefaultStructors(GaokunHubDevice)
public:
    static IOUSBHostDevice *create(AppleUSBXHCI *controller,uint8_t speed,uint16_t address) {
        auto *device=OSTypeAlloc(GaokunHubDevice);
        if(device && !device->initWithController(reinterpret_cast<AppleUSBHostController *>(controller),speed,address))
            OSSafeReleaseNULL(device);
        return device;
    }
    // Forward via -fapple-kext vtable dispatch so the unexported base
    // IOUSBDevice::messageClients slot needs no hardcoded address.
    IOReturn messageClients(UInt32 type,void *argument,vm_size_t argSize) override {
        return IOUSBHostDevice::messageClients(type,argument,argSize);
    }
    IOReturn deviceRequest(IOService *client,StandardUSB::DeviceRequest &request,void *buffer,
                           uint32_t &transferred,uint32_t timeout) override {
        if(client==this && buffer && request.bmRequestType==0x80 &&
           request.bRequest==6 && request.wValue==0x100 && !request.wIndex &&
           (request.wLength==8 || request.wLength==18) && !isInactive() &&
           !getProperty("idVendor")) {
            const auto wake=gaokunHubResumeWake(getProvider());
            if(wake==HubWakeResult::Gone) {
                transferred=0;
                return kIOReturnNoDevice;
            }
            if(wake==HubWakeResult::NotReady) {
                transferred=0;
                return kIOReturnNotReady;
            }
        }
        return IOUSBHostDevice::deviceRequest(client,request,buffer,transferred,timeout);
    }
};
OSDefineMetaClassAndStructors(GaokunHubDevice,IOUSBHostDevice)

class GaokunCoverHost final : public AppleUSBXHCI {
    OSDeclareDefaultStructors(GaokunCoverHost)
public:
    bool isMp=true;
    uintptr_t myHostPage=0;
    unsigned controlSamples=0;
    unsigned ssWakeRequests=0;
    GaokunCoverNub *nubRef=nullptr;
    // Called exactly once between init() and attach(). The internal
    // AppleUSBHostDMABufferMemoryDescriptor allocations bypass slot 335.
    // cover_abi.py checks the producer, the consumers and the allocation
    // target in the final 26C5035r fileset. Do not change client options.
    bool configureRings() {
        static_assert(kIOMapWriteCombineCache==0x400 && kIODirectionInOut==3);
        const uintptr_t base=reinterpret_cast<uintptr_t>(this);
        if(reinterpret_cast<uintptr_t>(&mpRingOptions)-base!=0x5ac ||
           reinterpret_cast<uintptr_t>(&mpTag)-base!=0x5b4 ||
           reinterpret_cast<uintptr_t>(&mpMapper)-base!=0x310 ||
           mpTag!=0x55534258u)return false;
        originalPolicy=mpRingOptions;
        if(originalPolicy!=0x3 && originalPolicy!=0x703)return false;
        const unsigned requested=wcRequested?
            (originalPolicy&~kIOMapCacheMask)|kIOMapWriteCombineCache:originalPolicy;
        if(wcRequested)mpRingOptions=requested;
        selectedPolicy=mpRingOptions;
        return selectedPolicy==requested;
    }
    // Slot 335. The typed alias preserves the AppleUSBHostController PAC
    // discriminator in sheng's flat 26C5035r declaration (cover_abi.py).
    IOBufferMemoryDescriptor *XHCI_CREATE_IO_BUFFER(IOOptionBits opts,mach_vm_size_t capacity) override {
        inc(allocations);
        if(!capacity || capacity>UINT64_MAX-PAGE_MASK){inc(failed);return nullptr;}
        if(wcRequested)opts=(opts&~kIOMapCacheMask)|kIOMapWriteCombineCache;
        IOBufferMemoryDescriptor *buf=nullptr;
        if(lowRequested) {
            // R35's low-DMA option, using this kernel's 16 KiB page size.
            // Non-pageable IOBufferMemoryDescriptor is auto-prepared by XNU.
            const uint64_t bytes=(capacity+PAGE_MASK)&~uint64_t(PAGE_MASK);
            if(bytes>UINT32_MAX || (opts&(kIOMemoryPageable|kIOMemoryPurgeable))) {
                inc(failed);
                return nullptr;
            }
            buf=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                opts|kIODirectionInOut|kIOMemoryPhysicallyContiguous|kIOMemoryHostPhysicallyContiguous,
                bytes,uint64_t(UINT32_MAX)&~uint64_t(PAGE_MASK));
            if(buf)buf->setLength(capacity);
        } else {
            buf=AppleUSBXHCI::XHCI_CREATE_IO_BUFFER(opts,capacity);
        }
        if(!buf){inc(failed);return nullptr;}
        if(!wcRequested && !lowRequested)return buf;
        if(!validDma(buf,capacity)){buf->release();inc(failed);return nullptr;}
        if(wcRequested)inc(wcVerified);
        if(lowRequested)inc(lowVerified);
        return buf;
    }
    bool hasRootHub() {
        OSIterator *children=getChildIterator(gIOServicePlane);
        if(!children)return false;
        bool found=false;
        while(auto *port=OSDynamicCast(IOService,children->getNextObject())) {
            OSIterator *devices=port->getChildIterator(gIOServicePlane);
            if(!devices)continue;
            while(auto *device=OSDynamicCast(IOService,devices->getNextObject())) {
                if(hubPropU32(device,"bDeviceClass")==9u) { found=true; break; }
            }
            devices->release();
            if(found)break;
        }
        children->release();
        return found;
    }
    // Slot 299. Wrap downstream hub devices (Low=0 through SuperPlus=4) so
    // suspended hub ports are resumed synchronously before initial GET_DESCRIPTOR.
    IOUSBHostDevice *XHCI_CREATE_USB_DEVICE(uint32_t speed,uint16_t address,uint32_t flags) override {
        if(!isMp && !flags && speed<=4u && hasRootHub()) {
            if(auto *device=GaokunHubDevice::create(this,uint8_t(speed),address))
                return device;
        }
        return AppleUSBXHCI::XHCI_CREATE_USB_DEVICE(speed,address,flags);
    }
    // Slot 336. Internal command/event rings never use this allocator.
    IODMACommand *XHCI_GET_DMA_COMMAND(UInt32 options,UInt32 alignment) override {
        auto *command=AppleUSBXHCI::XHCI_GET_DMA_COMMAND(options,alignment);
        if(!command)return nullptr;
        if(mpMapper || !CoverTransfer::configure(*command)) {
            inc(callerRejected);
            command->release(); // 26C5035r returnDMACommand is a release
            return nullptr;
        }
        inc(callerNC);
        return command;
    }
    uint32_t XHCI_DESIRED_POWER() override {return 3;}
    // 26C5035r slots 418/420. Keep Apple's ml_io_* calls (including
    // their timeout accounting) and apply R35's device access ordering.
    uint32_t regRead32(uint64_t base,uint32_t offset) override {
        const auto value=AppleUSBXHCI::regRead32(base,offset);
        __asm__ volatile("dsb ld" ::: "memory");
        if(!isMp && !__atomic_load_n(&myHostPage,__ATOMIC_ACQUIRE)) {
            // Apple may read CAPLENGTH as a byte. Also accept validated
            // capability offsets with a split base, like the MP host.
            const auto at=uintptr_t(base+offset), off=at&PAGE_MASK;
            if((off==0 && (value&0xffu)==0x20u) || (off==16 && value==gkusb::c0.hcc) ||
               (off==20 && value==gkusb::db) || (off==24 && value==0x1000)) {
                uintptr_t empty=0;
                if(__atomic_compare_exchange_n(&myHostPage,&empty,at-off,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED) && nubRef)
                    nubRef->setHostVa(at-off);
            }
        }
        if(isMp) {
            observeCapability(base+offset,value);
            if(lowRequested && offset==16 && hostOffset(base+offset)==16 && value==gkusb::mp.hcc) {
                __atomic_store_n(&maskedAC64,1u,__ATOMIC_RELEASE);
                return value&~1u;
            }
        }
        return value;
    }
    void regWrite32(uint64_t base,uint32_t offset,uint32_t value) override {
        const auto hp=isMp?__atomic_load_n(&hostPage,__ATOMIC_ACQUIRE):__atomic_load_n(&myHostPage,__ATOMIC_ACQUIRE);
        const auto off=(hp && uintptr_t(base+offset)>=hp && uintptr_t(base+offset)<hp+0x8000u)?unsigned(uintptr_t(base+offset)-hp):UINT32_MAX;
        const bool slot=off>gkusb::db && off<=gkusb::db+4*64 && !(off&3u) && value!=0;
        const bool ss=!isMp && hp && nubRef && nubRef->superSpeedReady();
        // Pass all host PORTPMSC writes through, including suspend and reset.
        if(slot) {
            if(nubRef) nubRef->noteDoorbell();
            if(isMp) resumeUsb2PortsIfU3(false);
            else resumePortSetIfU3(hp,1u,nubRef?nubRef->u3GuardPtr():nullptr,false,false);
        }
        // DB0 carries Address Device as well as other commands. Remove
        // inherited timeouts before addressing, without waking an idle
        // device for an unrelated command. Never touch PORTSC on DB0.
        const bool ep0=slot && (value&0xffu)==1u;
        unsigned sample=0;
        uint32_t snap=0,pmsc=0,li=0;
        if(ss && (off==gkusb::db || slot)) {
            auto *mm=reinterpret_cast<volatile uint32_t *>(hp);
            auto *p2=mm+gkusb::portsc(2)/4;
            if((mm[gkusb::cmd/4]&3u)==1 && !(mm[gkusb::sts/4]&(1u|gkusb::fatal))) {
                snap=p2[0];
                if(gkusb::ssEnabled(snap)) {
                    if(off==gkusb::db || ep0) {
                        pmsc=p2[1];
                        const auto clean=gkusb::ssTimeoutsOff(pmsc);
                        if(clean!=pmsc && gkusb::ssControlActive(snap) && p2[0]==snap &&
                           (mm[gkusb::cmd/4]&3u)==1 && !(mm[gkusb::sts/4]&(1u|gkusb::fatal))) {
                            p2[1]=clean;
                            __asm__ volatile("dsb sy":::"memory");
                        }
                        if(ep0 && counter(controlSamples)<12u) {
                            li=p2[2];
                            sample=__atomic_add_fetch(&controlSamples,1u,__ATOMIC_RELAXED);
                        }
                    }
                    if(slot && gkusb::resumeSuperSpeedIfU3(snap,[p2](uint32_t bits) {
                        *p2=bits;
                        __asm__ volatile("dsb sy":::"memory");
                    })) {
                        inc(ssWakeRequests);
                        // The MMIO write only requests U0. Bound the wait here
                        // (no sleeps in register callbacks); xHCI owns recovery.
                        for(unsigned i=0;i<50u;++i) {
                            const uint32_t st=p2[0];
                            if(!gkusb::ssEnabled(st) || !(st&0x1e0u))break;
                            IODelay(2);
                        }
                    }
                }
            }
        }
        // Publish WC writes before notifying the controller. This orders
        // stores only. It does not clean cacheable DMA buffers.
        __asm__ volatile("dmb oshst" ::: "memory");
        AppleUSBXHCI::regWrite32(base,offset,value);
        __asm__ volatile("dsb sy" ::: "memory");
        if(sample && sample<=12u) {
            auto *p=reinterpret_cast<volatile uint32_t *>(hp+gkusb::portsc(2));
            const auto after=p[0], afterLi=p[2];
            IOLog("GK3USBC-EP0 %s n=%u ps=%x/%x pm=%x li=%x/%x wake=%u\n",
                  nubRef->portName(),sample,snap,after,pmsc,li,afterLi,counter(ssWakeRequests));
        }
        if(isMp || nubRef) {
            auto &w=portWrites[isMp?0u:nubRef->portIndex()];
            if(off==gkusb::portsc(isMp?3u:1u)) {
                if(value&(1u<<17))inc(w.ack);
                if(value&(1u<<4))inc(w.reset);
            }
            if(off>gkusb::db && off<=gkusb::db+4*64 && !(off&3) && (value&255u)==1u)inc(w.ep0);
        }
        if(isMp) {
            if(off==gkusb::cmd && (value&1))inc(runWrites);
            if(off==gkusb::db)inc(cmdBells);
            if(off>gkusb::db && off<=gkusb::db+4*64 && !(off&3)){inc(slotBells);__atomic_store_n(&lastDbVal,value,__ATOMIC_RELAXED);__atomic_fetch_or(&dbMask,1u<<(value&31u),__ATOMIC_RELAXED);}
        }
    }
    uint64_t XHCI_READ64(void *base,uint32_t offset) override {
        auto *p=reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base)+offset);
        const uint32_t low=p[0];
        __asm__ volatile("dsb ld" ::: "memory");
        const uint32_t high=p[1];
        __asm__ volatile("dsb ld" ::: "memory");
        return (uint64_t(high)<<32)|low;
    }
    void XHCI_WRITE64(void *base,uint32_t offset,uint64_t value) override {
        auto *p=reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base)+offset);
        const unsigned off=isMp?hostOffset(reinterpret_cast<uintptr_t>(p)):UINT32_MAX;
        // Match R35 GaokunUsbXhci.cpp:1137-1143: DWC3 write-64-hi-lo-quirk (high 32 bits first).
        __asm__ volatile("dmb oshst" ::: "memory");
        p[1]=uint32_t(value>>32);
        __asm__ volatile("dsb sy" ::: "memory");
        p[0]=uint32_t(value);
        __asm__ volatile("dsb sy" ::: "memory");
        if(isMp) observeRing(off,value,mpMapper==0);
    }
};
OSDefineMetaClassAndStructors(GaokunCoverHost,AppleUSBXHCI)

namespace {
// R35 uses OSData on the provider and OSNumber on both so the host
// can supply initBusCurrent even without an IODT parent. No power writes.
bool budget(IOService *s,bool provider) {
    constexpr uint32_t port=1500,supply=15000;
    if(provider) {
        auto *current=OSData::withBytes(&port,sizeof(port));
        auto *power=OSData::withBytes(&supply,sizeof(supply));
        const bool ok=current && power &&
            s->setProperty("usb-port-current-wake-limit",current) &&
            s->setProperty("usb-port-current-sleep-limit",current) &&
            s->setProperty("usb-controller-wake-pwr-supply",power) &&
            s->setProperty("usb-controller-sleep-pwr-supply",power);
        OSSafeReleaseNULL(current);
        OSSafeReleaseNULL(power);
        if(!ok)return false;
    }
    return s->setProperty("kUSBWakePortCurrentLimit",port,32) &&
           s->setProperty("kUSBSleepPortCurrentLimit",port,32) &&
           s->setProperty("kUSBWakePowerSupply",supply,32) &&
           s->setProperty("kUSBSleepPowerSupply",supply,32) &&
           s->setProperty("kUSBRemoteWakeOverride",false) &&
           s->setProperty("kUSBHostDevicePropertyRemoteWakeOverride",false);
}


static bool extPortIdle(void *ctx) {
    auto *w=static_cast<gkusb::Window *>(ctx);
    const uint32_t c=w->read(gkusb::cmd), s=w->read(gkusb::sts);
    return c!=UINT32_MAX && s!=UINT32_MAX && !(c&3u) && (s&1u) && !(s&(1u<<11));
}

static void publishExternalUsbC() {
    if(!gkusb::mpCoherentActive() || !option("gaokun-usbc",1)) return;
    // On timeout leave the ports untouched. Storage may still be enumerating c1.
    for (unsigned i=0; i<3000 && gaokun_ext_usb_waiting(); ++i) IOSleep(10);
    if (gaokun_ext_usb_waiting()) return;
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOSCSIArchitectureModelFamily");
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOSCSIBlockCommandsDevice");
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBMassStorageDriver");
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudioFamily");
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleUSBAudio");

    gkusb::Controller clkView;
    if(!clkView.gcc.open(0x100000,0xac000,true)) return;

    const gkusb::Port *ports[2]={&gkusb::c0,&gkusb::c1};
    const char *names[2]={"usb0-c0","usb1-c1"};
    const bool superSpeed=option("gaokun-usbc-ss",1);
    const unsigned ssMask=gaokun::bootarg::externalSsMask();
    IOLog("GK3USBC-AB ss=%u mask=%u\n",unsigned(superSpeed),ssMask);
    unsigned extActive=0;
    char summary[320]={};
    size_t pos=0;

    for(unsigned idx=0;idx<2;++idx) {
        const gkusb::Port &pt=*ports[idx];
        if(!gaokun_ext_usb_try_claim(idx,kGaokunExtUsbCover)) {
            const uint32_t cur=gaokun_ext_usb_owner(idx);
            const char *why=cur==kGaokunExtUsbStore ? "usb-store" :
                            cur==kGaokunExtUsbQuarantined ? "quarantined" : "busy";
            pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=%s ",pt.name,why));
            continue;
        }
        bool claimed=true;
        auto releaseClaim=[&]() {
            if(claimed) {
                (void)gaokun_ext_usb_release(idx,kGaokunExtUsbCover);
                claimed=false;
            }
        };
        unsigned cmask=0;
        if(!clkView.clocked(pt,cmask)) {
            pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=off(%x) ",pt.name,cmask));
            releaseClaim();
            continue;
        }
        gkusb::Window rw;
        if(!rw.open(pt.base,0xd100,false)) {
            pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=map ",pt.name));
            releaseClaim();
            continue;
        }
        if(rw.read(0xc120)!=0x33313130u) {
            pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=id ",pt.name));
            releaseClaim();
            continue;
        }
        // Ensure DWC3 Host mode & HS resume quirk, halt if running, then HCRST to clear any UEFI rings.
        uint32_t gctl=rw.read(0xc110);
        if(((gctl>>12)&3u)!=1u) {
            rw.ptr[0xc110/4]=(gctl&~(3u<<12))|(1u<<12);
            __asm__ volatile("dsb sy":::"memory");
        }
        rw.ptr[0xc11c/4]=rw.read(0xc11c)|gkusb::hsResumeOpmode;
        __asm__ volatile("dsb sy":::"memory");
        uint32_t cmdv=rw.read(gkusb::cmd);
        if(cmdv&1u) {
            rw.ptr[gkusb::cmd/4]=cmdv&~1u;
            __asm__ volatile("dsb sy":::"memory");
            for(unsigned t=0;t<50u && !(rw.read(gkusb::sts)&1u);++t) IOSleep(1);
        }
        bool ssReady=false;
        int phyRc=1;
        char phyDiag[96]={};
        if(gkusb::useExternalSs(superSpeed,ssMask,idx) && extPortIdle(&rw) && clkView.clocked(pt,cmask)) {
            const int rc=gkusb::prepareExternalUsbC(idx,rw,phyDiag,sizeof(phyDiag));
            phyRc=rc;
            ssReady=rc==0;
            IOLog("GK3USBC-QMP %s rc=%d %s\n",names[idx],rc,phyDiag);
            if(rc==-12 || !clkView.clocked(pt,cmask) || !extPortIdle(&rw)) {
                pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=phy-stop(%d,%s) ",pt.name,rc,phyDiag));
                gaokun_ext_usb_quarantine(idx);
                continue;
            }
        }
        if(extPortIdle(&rw)) {
            rw.ptr[gkusb::cmd/4]=2u;
            __asm__ volatile("dsb sy":::"memory");
            for(unsigned t=0;t<100u && ((rw.read(gkusb::cmd)&2u) || (rw.read(gkusb::sts)&(1u<<11)));++t) IOSleep(1);
        }
        if(!extPortIdle(&rw)) {
            pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=busy(%x/%x) ",pt.name,rw.read(gkusb::cmd),rw.read(gkusb::sts)));
            releaseClaim();
            continue;
        }
        // DWC3.1 host quirks before starting xHCI:
        // 1. GRXTHRCFG (0xC10C): clear PKTCNTSEL (bit 26) to unlock full SuperSpeed bulk IN.
        // 2. GUCTL (0xC12C): enable SPRSCTRLTRANSEN (bit 17) + HSTINAUTORETRY (bit 14).
        // 3. GUCTL1 (0xC11C): disable HS/FSLS park mode (bits 16/15).
        // 4. GUSB2PHYCFG (0xC200): clear SUSPHY (bit 6) and ENBLSLPM (bit 8).
        const uint32_t preGrx=rw.read(0xc10c);
        const uint32_t preGuctl=rw.read(0xc12c);
        const uint32_t preU2=rw.read(0xc200);
        uint32_t postGrx=preGrx;
        if(ssReady && preGrx!=UINT32_MAX && (preGrx&(1u<<26))) {
            rw.ptr[0xc10c/4]=preGrx&~(1u<<26);
            __asm__ volatile("dsb sy":::"memory");
            postGrx=rw.read(0xc10c);
        }
        if(preGuctl!=UINT32_MAX) {
            rw.ptr[0xc12c/4]=preGuctl|(1u<<17)|(1u<<14);
            __asm__ volatile("dsb sy":::"memory");
        }
        const uint32_t preGuctl1=rw.read(0xc11c);
        if(preGuctl1!=UINT32_MAX) {
            rw.ptr[0xc11c/4]=preGuctl1|(1u<<16)|(1u<<15);
            __asm__ volatile("dsb sy":::"memory");
        }
        if(preU2!=UINT32_MAX) {
            rw.ptr[0xc200/4]=preU2&~((1u<<8)|(1u<<6));
            __asm__ volatile("dsb sy":::"memory");
        }
        const uint32_t postGuctl=rw.read(0xc12c);
        const uint32_t postU2=rw.read(0xc200);
        IOLog("GK3USBC-RX %s grx=%x->%x guctl=%x->%x u2=%x->%x g1=%x gfl=%x\n",
              names[idx],preGrx,postGrx,preGuctl,postGuctl,preU2,postU2,
              rw.read(0xc11c),rw.read(0xc630));
        const int rrc=gkusb::externalRoute(idx,extActive,true,extPortIdle,&rw);
        if(rrc!=0) {
            pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=smmu(%d) ",pt.name,rrc));
            releaseClaim();
            continue;
        }
        extActive|=(1u<<idx);

        auto *nub=OSTypeAlloc(GaokunCoverNub);
        auto *ranges=OSArray::withCapacity(1);
        auto *window=IODeviceMemory::withRange(pt.base,0x8000);
        const unsigned bus=idx+1u;
        auto *number=OSData::withBytes(&bus,sizeof(bus));
        bool ok=nub && ranges && window && number && nub->init() &&
            ranges->setObject(window) && nub->setProperty("bus-number",number);
        if(ok) {
            nub->setPort(&pt,ssReady);
            nub->setName(names[idx]);
            nub->setDeviceMemory(ranges);
            ok=budget(nub,true) && nub->attach(IOService::getPlatform());
        }
        const bool nubAttached=ok;
        if(ok && ssReady) attachCoverNubPower(nub);
        OSSafeReleaseNULL(window); OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(number);
        GaokunCoverHost *hc=nullptr;
        if(ok) {
            hc=OSTypeAlloc(GaokunCoverHost);
            ok=hc && hc->init();
            if(ok) {
                hc->isMp=false;
                hc->nubRef=nub;
                ok=hc->configureRings() && budget(hc,false) &&
                   hc->setProperty("UsbHostControllerUSB2LPMPolicy",false) &&
                   hc->setProperty("UsbHostControllerUSB3LPMPolicy",false) &&
                   hc->attach(nub);
            }
        }
        const bool hcAttached=ok;
        const char *failTag="hc";
        if(ok) {
            if(!nub->openView()) { ok=false; failTag="view"; }
            else if(!nub->prepare()) { ok=false; failTag="prep"; }
        }
        if(ok && !hc->start(nub)) { ok=false; failTag="start"; }
        if(ok) {
            if(ssReady) {
                hc->makeUsable();
                (void)hc->changePowerStateTo(3);
            }
            const uint32_t rtGrx=rw.read(0xc10c);
            IOLog("GK3USBC-HOST %s started irq=%u smmu=100 phy=%d grx=%x->%x(%x) %s\n",
                  names[idx],pt.irq,phyRc,preGrx,postGrx,rtGrx,phyDiag);
            pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=ok(irq=%u,phy=%d,grx=%x/%x%s%s) ",
                                 pt.name,pt.irq,phyRc,preGrx,rtGrx,*phyDiag?",":"",phyDiag));
        } else {
            if(nub) nub->quiesce();
            // Keep the DMA owner pinned until a halted controller and a
            // successful route release prove that the rings can be freed.
            if(!clkView.clocked(pt,cmask) ||
               gkusb::externalRoute(idx,extActive,false,extPortIdle,&rw)!=0) {
                gaokun_ext_usb_quarantine(idx);
                claimed=false;
            } else {
                extActive&=~(1u<<idx);
                if(hcAttached)hc->detach(nub);
                OSSafeReleaseNULL(hc);
                if(nubAttached)nub->detach(IOService::getPlatform());
                OSSafeReleaseNULL(nub);
                releaseClaim();
            }
            IOLog("GK3USBC-HOST %s start-failed(%s)\n",names[idx],failTag);
            pos+=size_t(snprintf(summary+pos,sizeof(summary)-pos,"%s=fail(%s) ",pt.name,failTag));
        }
    }
    if(auto *plat=IOService::getPlatform()) {
        if(auto *st=OSString::withCString(summary)) {
            plat->setProperty("GaokunUsbcStatus",st);
            st->release();
        }
    }
    IOLog("GK3USBC-HOST summary: %s\n",summary);
}

bool publish() {
    coverMode=gaokun_cover_mode();
    if(!coverMode)return false;
    const bool host=coverMode==1;
    wcRequested=host && option("gaokun-usb-wc",1);
    lowRequested=host && option("gaokun-usb-32bit",0);
    faultRequested=option("gaokun-usb-gfsr",host?1:0);
    gaokun_usb_log("cover mode=%u wc=%u low=%u faultRead=%u",coverMode,wcRequested,lowRequested,faultRequested);
    stage(1);
    const bool check=gkusb::checkRequested();
    // The ordinary XNU allocator cannot create a low DMA pool below
    // the managed aperture. Never truncate a high bus address.
    if(lowRequested && vm_first_phys>=0xff000000ULL) {
        stage(-1,-208);
        return false;
    }
    // #7607: an omitted guard must never let the full host use physical
    // ring pointers on the shared CB6 -> CB126 translation path.
    if((gkusb::pageProofRequested() &&
        (host || !gkusb::nestedCheckRequested() || gkusb::domainAuditRequested() ||
         gkusb::poolAuditRequested())) ||
       (host && (!check || !gkusb::nestedCheckRequested())) ||
       (gkusb::poolAuditRequested() && !gkusb::domainAuditRequested()) ||
       (gkusb::domainAuditRequested() && (host || !gkusb::nestedCheckRequested())) ||
       (gkusb::nestedCheckRequested() && !gkusb::contextCheckRequested()) ||
       (gkusb::contextCheckRequested() && !check) ||
       (check && (!faultRequested || lowRequested || (host && !wcRequested)))) {
        stage(-1,-209);
        return false;
    }
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBHostFamily");

    auto *query=IOService::serviceMatching("AppleUSBHostResources");
    auto *resources=query?IOService::waitForMatchingService(query,5000000000ULL):nullptr;
    OSSafeReleaseNULL(query);
    if (!resources) {stage(-1,-201);return false;}
    resources->release();
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    auto *sym=OSSymbol::withCString("AppleUSBXHCI");
    auto *parent=sym?OSMetaClass::getMetaClassWithName(sym):nullptr;
    OSSafeReleaseNULL(sym);
    if (!parent || parent->getClassSize()!=sizeof(AppleUSBXHCI)) {stage(-1,-202);return false;}
    auto *h=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!h) return false;
    gaokun_cover_classes();
    if (OSMetaClass::postModLoad(h)) return false;
    stage(2);
    if(host) {
        if(!gaokun_cover_bind())return false;
        (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBHub");
        (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBHostCompositeDevice");
        (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.IOUSBHostHIDDevice");
        (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleHIDKeyboard");
    }
    auto *nub=OSTypeAlloc(GaokunCoverNub);
    auto *ranges=OSArray::withCapacity(1);
    auto *window=IODeviceMemory::withRange(mpBase,0x8000);
    const unsigned bus=3;
    auto *number=OSData::withBytes(&bus,sizeof(bus));
    bool ready=nub && ranges && window && number && nub->init() &&
        ranges->setObject(window) && nub->setProperty("bus-number",number);
    if (ready) {
        nub->setName("usb2-mp");
        nub->setDeviceMemory(ranges);
        ready=budget(nub,true) && nub->attach(IOService::getPlatform());
    }
    OSSafeReleaseNULL(window); OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(number);
    if (!ready) {OSSafeReleaseNULL(nub);return false;}
    GaokunCoverHost *hc=nullptr;
    if(host) {
        hc=OSTypeAlloc(GaokunCoverHost);
        if(!hc || !hc->init()) {
            OSSafeReleaseNULL(hc);return false;
        }
        hc->nubRef=nub;
        // Defer hc->configureRings() until after qualify() so WB vs WC matches verified SMMU coherence.
        if(!budget(hc,false) ||
           !hc->setProperty("UsbHostControllerUSB2LPMPolicy",false) ||
           !hc->setProperty("UsbHostControllerUSB3LPMPolicy",false) ||
           !hc->attach(nub)) {
            hc->release();return false;
        }
    }
    stage(3);
    if(int rc=gkusb::prepareCoverHost()){stage(-3,rc);return false;}
    stage(4);
    // Recheck immediately before handing over. Keep the owner pinned
    // after starting the host even if the controller reports failure.
    if(!checkHost() || !nub->openView()) {stage(-4,-204);return false;}
    if(check) {
        // No attachment of interrupts, IM1/2 scanning or Apple start()
        // until the MP-only probe has stopped and relinquished every ring.
        const int rc=nub->qualify(host);
        gaokun_usb_log("MPGATE host=%u rc=%d",unsigned(host),rc);
        gaokun_usb_checkpoint();
        if((host || gkusb::pageProofRequested()) && (rc || !checkHost())) {
            stage(-5,rc?rc:-229);
            return false;
        }
    }
    if(!host) {
        // HCRST completed and no inherited DMA ring is active. Do not
        // attach SPI 165, start the poller or let Apple install DMA rings.
        nub->captureStartPort();
        __atomic_store_n(&liveNub,nub,__ATOMIC_RELEASE);
        gaokun_usb_log("cover isolated=1 stage=4 host=0");
        gaokun_usb_checkpoint();
        nub->checkpoint();
        return true;
    }
    if(gkusb::mpCoherentActive()) wcRequested=0;
    if(!hc->configureRings()) {stage(-4,-207);return false;}
    gaokun_usb_log("cover ring policy=%x->%x wc=%u coh=%u",originalPolicy,selectedPolicy,wcRequested,unsigned(gkusb::mpCoherentActive()));
    nub->checkpoint();
    if(!nub->prepare()) {stage(-4,-205);return false;}
    __atomic_store_n(&liveNub,nub,__ATOMIC_RELEASE);
    if(!hc->start(nub)) {nub->quiesce();stage(-4,-206);nub->checkpoint();return false;}
    nub->captureStartPort();
    stage(5);
    nub->checkpoint();
    publishExternalUsbC();
    return true;
}
void worker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-cover");
    if(!publish()) {
        int last=__atomic_load_n(&phase,__ATOMIC_ACQUIRE);
        if(last>=0)stage(-last,-1);
    }
    thread_terminate(current_thread());
}
}
bool gkusb::coverHostReady() {
    // Stage 5 follows both the one-shot DRV2 rail vote and hc->start().
    return __atomic_load_n(&phase,__ATOMIC_ACQUIRE)==5;
}

extern "C" void gaokun_cover_notify_pm_policy(void) {
    for(unsigned i=0;i<3u;++i) {
        if(auto *n=__atomic_load_n(&gActiveCoverNubs[i],__ATOMIC_ACQUIRE))
            n->notifyPolicyChange();
    }
}

extern "C" void gaokun_cover_start(void) {
    static unsigned once;
    if (!gaokun_cover_mode() ||
        __atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL)) return;
    // Slow cover attach/poll worker: BASEPRI_UTILITY (20 -> TH_BUCKET_SHARE_UT -> E-core).
    thread_t thread=nullptr;
    if (kernel_thread_start_priority(worker,nullptr,kGaokunPriUtility,&thread)==KERN_SUCCESS) thread_deallocate(thread);
    else stage(-1,-203);
}

extern "C" unsigned gaokun_cover_sample(char (*rows)[96]) {
    const int step=__atomic_load_n(&phase,__ATOMIC_ACQUIRE);
    auto *n=__atomic_load_n(&liveNub,__ATOMIC_ACQUIRE);
    if(n && (step==5 || (step==4 && coverMode==2))){
        n->sample(rows,step);
        n->runtime(rows+2);
        if(step==5) {
            ioStats(rows[5],96);
            pageStats(rows[6],96);
            const auto &m=portWrites[0], &a=portWrites[1], &b=portWrites[2];
            snprintf(rows[7],96,"USBWR mp=%x/%x/%x c0=%x/%x/%x c1=%x/%x/%x",
                counter(m.ack),counter(m.reset),counter(m.ep0),
                counter(a.ack),counter(a.reset),counter(a.ep0),
                counter(b.ack),counter(b.reset),counter(b.ep0));
            return 8;
        }
        return 5;
    }
    rows[1][0]=0;
    snprintf(rows[0],96,"COVER stage=%d rc=%d irq=%llu",step,__atomic_load_n(&reason,__ATOMIC_ACQUIRE),
            step>=4?(unsigned long long)armcpu_spi_count(irq):0ULL);
    return 5;
}
