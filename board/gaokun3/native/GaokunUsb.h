// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include "GaokunUsbLink.h"
#include <IOKit/IODeviceMemory.h>
extern "C" void gaokun_usb_log(const char *,...) __attribute__((format(printf,1,2)));
extern "C" void gaokun_usb_start(void);
extern "C" void gaokun_usb_sample(char *,size_t);

namespace gkusb {
// Verified on p12. These are GIC INTIDs, not Linux virtual IRQs.
struct Port {
    const char *name;
    unsigned base, clocks, irq, sid, ports, hcc;
};
constexpr Port mp{"mp",0x0a400000,0xab000,165,0x800,6,0x0120ffe5};
constexpr Port c0{"c0",0x0a600000,0xf000,835,0x820,2,0x0110ffc5};
constexpr Port c1{"c1",0x0a800000,0x10000,842,0x860,2,0x0110ffc5};
constexpr unsigned cmd=0x20,sts=0x24,crcr=0x38,dcbaa=0x50,config=0x58;
constexpr unsigned iman=0x1020,erstsz=0x1028,erstba=0x1030,erdp=0x1038;
constexpr unsigned db=0x2000, fatal=(1u<<2)|(1u<<10)|(1u<<11)|(1u<<12);
// sc8280xp Linux dwc3/host.c, xhci-mem.c:2362 and xhci.h:1770.
// The high-first quirk only applies to the interrupter segment table base.
constexpr bool highFirst(unsigned off) {
    return off==erstba || off==erstba+32 || off==erstba+64;
}
static_assert(!highFirst(crcr) && !highFirst(dcbaa) && !highFirst(erdp) &&
              !highFirst(erdp+32) && highFirst(erstba) && highFirst(erstba+64));
constexpr unsigned portsc(unsigned port){return 0x420+16*(port-1);}
static_assert(portsc(3)==0x440);
struct Window {
    IOMemoryMap *mapping=nullptr;
    volatile uint32_t *ptr=nullptr;
    unsigned length=0;
    Window()=default;
    Window(const Window&)=delete;
    Window &operator=(const Window&)=delete;
    ~Window(){OSSafeReleaseNULL(mapping);}
    bool open(unsigned address,unsigned bytes,bool readOnly=false) {
        if(mapping || !bytes || address%4 || bytes%4)return false;
        auto *memory=IODeviceMemory::withRange(address,bytes);
        if(!memory)return false;
        mapping=memory->map(kIOMapAnywhere|kIOMapInhibitCache|(readOnly?kIOMapReadOnly:0));
        memory->release();
        if(!mapping || !mapping->getVirtualAddress() || mapping->getLength()!=bytes ||
           mapping->getPhysicalAddress()!=address ||
           (mapping->getMapOptions()&kIOMapCacheMask)!=kIOMapInhibitCache ||
           (readOnly && !(mapping->getMapOptions()&kIOMapReadOnly)))return false;
        ptr=reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress());
        length=bytes;
        return true;
    }
    uint32_t read(unsigned off)const{
        if(!ptr || off%4 || off>=length)return UINT32_MAX;
        uint32_t v=ptr[off/4];
        __asm__ volatile("dsb ld":::"memory");
        return v;
    }
    uint64_t readPair(unsigned off)const{
        const uint32_t low=read(off);
        return low|(uint64_t(read(off+4))<<32);
    }
};
struct Snapshot {
    uint32_t command,status,port,interrupt,ringSize;
    uint64_t commandRing,contexts,eventTable,eventDequeue;
    bool free()const {
        // USBSTS.PCD is a port change, not a fault. CCS is meaningful
        // only after PP. A stopped controller may still belong to firmware.
        return !(command&0xf) && (status&1) && !(status&fatal) &&
            !(commandRing&~uint64_t(1)) && !contexts && !(interrupt&3) &&
            !(ringSize&0xffff) && !eventTable && !eventDequeue;
    }
};
struct Controller {
    Window gcc,core;
    bool clocked(const Port &port,unsigned &mask)const;
    bool snapshot(const Port &port,Snapshot &s);
};
// QMP USB3 combo-PHY bring-up for the two external Type-C controllers.  The
// EC callback is owned by GaokunEcBattery and never creates another I2C bus.
int prepareExternalUsbC(unsigned index,Window &core,char *diag=nullptr,size_t diagLen=0);
void serviceExternalUsbC(unsigned index,Window &core,unsigned &attempted);
}
// Cross-driver external USB-C port (index 0 = usb0-c0, index 1 = usb1-c1)
// atomic ownership table defined in GaokunNvme.cpp. Both GaokunUsbStore and
// GaokunCover::publishExternalUsbC() must claim a port via CAS before touching
// its clocks, xHCI MMIO, or APPS_SMMU S2CR slot.
enum GaokunExtUsbOwner : uint32_t {
    kGaokunExtUsbFree = 0,
    kGaokunExtUsbStore = 1,
    kGaokunExtUsbCover = 2,
    kGaokunExtUsbQuarantined = 3,
    kGaokunExtUsbDp = 4,
};
extern "C" bool gaokun_ext_usb_waiting(void);
extern "C" bool gaokun_ext_usb_try_claim(uint32_t idx, uint32_t desiredOwner);
extern "C" bool gaokun_ext_usb_release(uint32_t idx, uint32_t expectedOwner);
extern "C" void gaokun_ext_usb_quarantine(uint32_t idx);
extern "C" uint32_t gaokun_ext_usb_owner(uint32_t idx);
#if GK3_USB_HOST
namespace gkusb {
int prepareCoverHost();
bool coverHostReady();
bool checkRequested();
bool contextCheckRequested();
bool nestedCheckRequested();
bool domainAuditRequested();
bool poolAuditRequested();
bool pageProofRequested();
constexpr uint32_t cbFaultBits=0xc00001feu;
int qualifyMP(bool runCommand,Window &context,Window &stage2);
bool mpCoherentActive();
int externalRoute(unsigned index,unsigned active,bool claim,bool (*idle)(void *),void *hw);
}
extern "C" unsigned gaokun_cover_mode(void);
extern "C" void gaokun_cover_start(void);
extern "C" unsigned gaokun_cover_sample(char (*)[96]);
#endif
