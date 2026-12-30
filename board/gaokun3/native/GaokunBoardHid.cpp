// SPDX-License-Identifier: BSD-2-Clause-Patent
// 26C5035r. See cover_abi.py and Kernel.framework IOKit/usb.
// The physical cover binds at the USB interface, before the generic HID
// probe. Feature reports for the virtual trackpad are answered locally.
#include "OriginalHidDeviceABI.h"
#include "GaokunUsb.h"
#include "GaokunCoverDrain.h"
#include "GaokunCoverWake.h"
#include <IOKit/pwr_mgt/RootDomain.h>
#include "GaokunCoverDescriptor.inc"
#include "GaokunTrackpad.h"
#include "GaokunThreadPrio.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <mach/kmod.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSOrderedSet.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

struct __attribute__((packed)) Request {
    uint8_t type,request;
    uint16_t value,index,length;
};
static_assert(sizeof(Request)==8);
extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void initBoardHid() __asm__("__GLOBAL__sub_I_GaokunBoardHid.cpp");
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void native_buttons_set_sink(void (*)(void *,uint32_t),void *);
bool gaokun_button_hid();
bool gaokun_input_init();
bool gaokun_cover_bind();
IOBufferMemoryDescriptor *gaokun_cover_rx_buffer(void);
void gaokun_hid_stats(char *,size_t);
void gaokun_cover_drain_stats(char *,size_t);
void gaokun_cover_wake_sample(char *,size_t);
unsigned gaokun_cover_epoch(void);
unsigned gaokun_cover_returned(void);
bool gaokun_cover_claim(unsigned);
void gaokun_cover_release(void);
// IOUSBHostDevice.h: terminate and re-enumerate, off the port workloop.
IOReturn resetCoverDevice(IOService *) __asm__("__ZN15IOUSBHostDevice5resetEv");
void gaokun_cover_input_stats(char *,size_t);
void gaokun_trackpad_stats(char *,size_t);
void gaokun_input_activity(void);
#if GK3_MAIN
void gaokun_pen_report(const uint8_t *,unsigned);
void gaokun_pen_disconnected(void);
#endif
typedef void (*UsbCompAction)(void *,void *,IOReturn,uint32_t);
struct UsbCompletion {
    void *owner;
    UsbCompAction action;
    void *parameter;
};
// Exact nonvirtual calls. Verified against 26C62 symbols via cover_abi.py.
IOReturn control(IOService *,Request &,void *,uint32_t &,uint32_t)
    __asm__("__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEPvRjj");
OSObject *copyInPipe(IOService *,uint8_t) __asm__("__ZN18IOUSBHostInterface8copyPipeEh");
IOBufferMemoryDescriptor *createIfBuf(IOService *,IOOptionBits,mach_vm_size_t)
    __asm__("__ZN18IOUSBHostInterface14createIOBufferEjy");
IOReturn setIfIdle(IOService *,uint32_t) __asm__("__ZN18IOUSBHostInterface13setIdlePolicyEj");
IOReturn setPipeIdle(OSObject *,uint32_t) __asm__("__ZN13IOUSBHostPipe13setIdlePolicyEj");
IOReturn receiveAsync(OSObject *,IOMemoryDescriptor *,uint32_t,UsbCompletion *,uint32_t)
    __asm__("__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjP19IOUSBHostCompletionj");
IOReturn cancelIn(OSObject *,uint32_t,IOReturn,IOService *)
    __asm__("__ZN13IOUSBHostPipe5abortEjiP9IOService");
}
namespace {
// Same bit layout as NativeHidInput report 2 on R35.
constexpr uint8_t consumer[]={
    0x05,0x0c,0x09,0x01,0xa1,0x01,0x85,2,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,
    0x15,0,0x25,1,0x75,1,0x95,4,0x81,2,0x75,4,0x95,1,0x81,3,0xc0};
unsigned bound,keys,pads,errors,blocked,regs,buttonEvents,ready;
unsigned seen,configured,padFrames,scrolls,buttonEdges,setupFaults,pipeError;
unsigned rxPkts,rx0Pkts,lastRxLen,epIf2,epIf0,ep2Mask,devStsInfo,rd0Len,rd2Len;
unsigned trackpadProduct,mtGets,mtSets,mtFailed,mtDown,mtUp,mtPeak,mtClicks;
// Protect publication and the last reference to each open interface.
// One short critical section for both IF0 and IF2, never held across I/O.
IOSimpleLock *coverLock=nullptr;
struct CoverGuard {
    IOInterruptState state=IOSimpleLockLockDisableInterrupt(coverLock);
    ~CoverGuard(){IOSimpleLockUnlockEnableInterrupt(coverLock,state);}
};
uint8_t gInputModeId=0x0a,gSwitchId=0x0b,gConsumerId=0;
unsigned ledWrites=0,coverOpens,coverTerms,coverCloses,coverStops;
unsigned wakeTicket,wakeQueries,wakeTimeouts,wakeResets,wakeResult,wakeCode,wakeBytes;
static_assert(WN8030_KEYBOARD_REPORT==9 && WN8030_POINTER_REPORT==8 &&
              WN8030_TOUCHPAD_FINGERS==3 && WN8030_TOUCHPAD_REPORT==21);
void bump(unsigned &v){__atomic_add_fetch(&v,1u,__ATOMIC_RELAXED);}
unsigned get(unsigned &v){return __atomic_load_n(&v,__ATOMIC_RELAXED);}
bool prop(IOService *s,const char *key,unsigned n) {
    auto *obj=s?s->copyProperty(key):nullptr;
    auto *num=OSDynamicCast(OSNumber,obj);
    bool ok=num && num->unsigned32BitValue()==n;
    OSSafeReleaseNULL(obj);
    return ok;
}
bool fullWake() {
    return prop(IOService::getPMRootDomain(),"System Capabilities",15);
}
bool isCover(IOService *p) {
    if(!p || !p->metaCast("IOUSBHostInterface") || !prop(p,"bInterfaceClass",3) ||
       !(prop(p,"bInterfaceNumber",0)||prop(p,"bInterfaceNumber",2)))return false;
    auto *d=p->getProvider();
    while(d && !d->metaCast("IOUSBHostDevice"))d=d->getProvider();
    if(!prop(d,"idVendor",0x12d1)||!prop(d,"idProduct",0x10b8))return false;
    for(auto *i=d;i;i=i->getProvider())if(i->metaCast("GaokunCoverHost"))return true;
    return false;
}

// Copy the prelinked USB trackpad rule only for our new child. The Huawei
// switch is mechanical. Advertising a force sensor suppresses real clicks.
bool registerTrackpad(OSDictionary *stock) {
    auto *defaults=OSDynamicCast(OSDictionary,stock->getObject("DefaultMultitouchProperties"));
    if(!defaults)return false;
    auto *caps=OSDictionary::withDictionary(defaults);
    auto *rule=OSDictionary::withDictionary(stock);
    auto *parent=IOService::serviceMatching("GaokunTrackpad");
    auto *score=OSNumber::withNumber(100000,32);
    auto *rules=OSArray::withCapacity(1);
    const bool ok=caps && rule && parent && score && rules &&
        caps->setObject("ForceSupported",kOSBooleanFalse) &&
        caps->setObject("ActuationSupported",kOSBooleanFalse) &&
        rule->setObject("DefaultMultitouchProperties",caps) &&
        rule->setObject("IOParentMatch",parent) &&
        rule->setObject("IOProbeScore",score) && rules->setObject(rule) &&
        gIOCatalogue->addDrivers(rules,false);
    OSSafeReleaseNULL(rules);
    OSSafeReleaseNULL(score);
    OSSafeReleaseNULL(parent);
    OSSafeReleaseNULL(rule);
    OSSafeReleaseNULL(caps);
    return ok;
}

unsigned prepareTrackpad() {
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleMultitouchDriver");
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleTopCaseHIDEventDriver");
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleTopCaseDriverV2");
    auto *query=OSDictionary::withCapacity(1);
    auto *cls=OSString::withCString("AppleMultitouchTrackpadHIDEventDriver");
    SInt32 generation=0;
    auto *candidates=query && cls && query->setObject("IOClass",cls)
        ? gIOCatalogue->findDrivers(query,&generation) : nullptr;
    OSSafeReleaseNULL(cls);
    OSSafeReleaseNULL(query);
    if(!candidates)return 0;
    // Prefer the USB TopCase profile. Some collections have only HID Bridge.
    OSDictionary *usb=nullptr,*bridge=nullptr;
    for(unsigned i=0;i<candidates->getCount();++i) {
        auto *rule=OSDynamicCast(OSDictionary,candidates->getObject(i));
        if(!rule || rule->getObject("IOParentMatch"))continue;
        auto *vendor=OSDynamicCast(OSNumber,rule->getObject("VendorID"));
        auto *ids=OSDynamicCast(OSArray,rule->getObject("ProductIDArray"));
        auto *transport=OSDynamicCast(OSString,rule->getObject("Transport"));
        if(!vendor || vendor->unsigned32BitValue()!=0x05ac || !ids || ids->getCount()!=1 ||
           (transport && !transport->isEqualTo("USB")))continue;
        auto *product=OSDynamicCast(OSNumber,ids->getObject(0));
        if(!product)continue;
        if(product->unsigned32BitValue()==0x0265)usb=rule;
        if(product->unsigned32BitValue()==2)bridge=rule;
    }
    unsigned id=0;
    if(usb && registerTrackpad(usb))id=0x0265;
    else if(bridge && registerTrackpad(bridge))id=2;
    candidates->release();
    return id;
}
}

class GaokunTrackpad final:public IOHIDDevice {
    OSDeclareDefaultStructors(GaokunTrackpad)
    gkpad::Features features{};
    gkpad::Stream stream{};
    IOLock *inputLock=nullptr;
    unsigned generation=0,observed=0;

    bool send(const gkpad::Input &report) {
        auto *buf=IOBufferMemoryDescriptor::withBytes(report.bytes,report.length,kIODirectionNone);
        const bool ok=buf && handleReport(buf,kIOHIDReportTypeInput,0)==kIOReturnSuccess;
        OSSafeReleaseNULL(buf);
        if(!ok){bump(errors);return false;}
        bump(pads);
        unsigned fingers=0;
        for(unsigned pos=12;pos<report.length;pos+=9) {
            const unsigned phase=report.bytes[pos+3]>>5;
            if(phase==3)bump(mtDown);
            if(phase==7)bump(mtUp);
            else ++fingers;
        }
        if(fingers>get(mtPeak))__atomic_store_n(&mtPeak,fingers,__ATOMIC_RELAXED);
        if(report.bytes[1] && !stream.delivered.click)bump(mtClicks);
        return true;
    }

public:
    OSString *newTransportString() const override {return OSString::withCString("USB");}
    OSString *newProductString() const override {return OSString::withCString("Huawei Magnetic Keyboard Trackpad");}
    OSNumber *newVendorIDNumber() const override {return OSNumber::withNumber(0x05ac,32);}
    OSNumber *newProductIDNumber() const override {return OSNumber::withNumber(get(trackpadProduct),32);}
    OSNumber *newLocationIDNumber() const override {return OSNumber::withNumber(0x03300002,32);}
    OSNumber *newPrimaryUsagePageNumber() const override {return OSNumber::withNumber(1,32);}
    OSNumber *newPrimaryUsageNumber() const override {return OSNumber::withNumber(2,32);}
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
        *out=IOBufferMemoryDescriptor::withBytes(gkpad::descriptor,sizeof(gkpad::descriptor),kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;
    IOReturn getReport(IOMemoryDescriptor *report,IOHIDReportType type,IOOptionBits opts) override {
        if(type!=kIOHIDReportTypeFeature || !report)return kIOReturnUnsupported;
        bump(mtGets);
        uint8_t bytes[gkpad::Features::capacity];
        const unsigned length=features.read(uint8_t(opts),bytes);
        if(!length){bump(mtFailed);return kIOReturnUnsupported;}
        if(report->getLength()<length){bump(mtFailed);return kIOReturnNoSpace;}
        if(report->writeBytes(0,bytes,length)!=length){bump(mtFailed);return kIOReturnError;}
        if(auto *buf=OSDynamicCast(IOBufferMemoryDescriptor,report))buf->setLength(length);
        return kIOReturnSuccess;
    }
    IOReturn setReport(IOMemoryDescriptor *report,IOHIDReportType type,IOOptionBits opts) override {
        if(type!=kIOHIDReportTypeFeature || !report)return kIOReturnUnsupported;
        bump(mtSets);
        uint8_t bytes[2];
        if(report->getLength()!=sizeof bytes || report->readBytes(0,bytes,sizeof bytes)!=sizeof bytes ||
           !features.write(uint8_t(opts),bytes,sizeof bytes)) {
            bump(mtFailed);
            return kIOReturnUnsupported;
        }
        if(uint8_t(opts)!=1)__atomic_add_fetch(&generation,1u,__ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    void frame(const uint8_t *raw,uint64_t ms) {
        IOLockLock(inputLock);
        auto transmit=[this](const gkpad::Input &r){return send(r);};
        const unsigned mode=__atomic_load_n(&generation,__ATOMIC_ACQUIRE);
        if(mode!=observed) {
            if(stream.delivered.count() || stream.delivered.click)stream.emit({},ms,transmit);
            observed=mode;
        }
        if(__atomic_load_n(&features.enabled,__ATOMIC_ACQUIRE))stream.update(raw,ms,transmit);
        IOLockUnlock(inputLock);
    }
    static GaokunTrackpad *make(IOService *parent) {
        if(!get(trackpadProduct))return nullptr;
        auto *pad=OSTypeAlloc(GaokunTrackpad);
        if(!pad || !pad->init() || !(pad->inputLock=IOLockAlloc()) || !pad->attach(parent)) {
            OSSafeReleaseNULL(pad);
            return nullptr;
        }
        pad->setProperty("Built-In",false);
        pad->setProperty("HIDDefaultBehavior",true);
        pad->setProperty("MultipleInterfaceEnabled",false);
        if(!pad->start(parent)) {
            pad->detach(parent);
            pad->release();
            return nullptr;
        }
        return pad;
    }
    void free() override {
        if(inputLock)IOLockFree(inputLock);
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(GaokunTrackpad,IOHIDDevice)

class GaokunBoardHid final:public IOHIDDevice {
    OSDeclareDefaultStructors(GaokunBoardHid)
public:
    using IOHIDDevice::setReport;
    bool cover=false;
    void (*ledSink)(void *,uint8_t)=nullptr;
    bool keyboardOnly=false;
    OSString *newTransportString() const override {return OSString::withCString(cover?"USB":"Embedded");}
    OSString *newProductString() const override {return OSString::withCString(cover?"Huawei Magnetic Keyboard Cover":"Gaokun3 Buttons");}
    OSNumber *newVendorIDNumber() const override {return OSNumber::withNumber(0x12d1,32);}
    OSNumber *newProductIDNumber() const override {return OSNumber::withNumber(cover?0x10b8:0,32);}
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
        // The first two complete collections are keyboard and consumer keys.
        // The pinned descriptor's final collection is the fallback mouse.
        static_assert(sizeof(smartCoverDescriptor)==179);
        const unsigned coverLength=keyboardOnly?90:sizeof(smartCoverDescriptor);
        *out=IOBufferMemoryDescriptor::withBytes(cover?smartCoverDescriptor:consumer,
                   cover?coverLength:sizeof(consumer),kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    IOReturn getReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) override {
        if(cover)bump(blocked);
        return kIOReturnUnsupported;
    }
    IOReturn getReport(IOMemoryDescriptor *d,IOHIDReportType t,IOOptionBits o,UInt32,IOHIDCompletion *) override {
        return getReport(d,t,o);
    }
    IOReturn setReport(IOMemoryDescriptor *report,IOHIDReportType type,IOOptionBits options) override {
        if(!cover || !report || type!=kIOHIDReportTypeOutput)return kIOReturnUnsupported;
        uint8_t bytes[2]={0,0};
        const IOByteCount len=report->readBytes(0,bytes,sizeof bytes);
        uint8_t leds=0;
        if(len>=2 && bytes[0]==WN8030_KEYBOARD_ID) leds=bytes[1];
        else if(len==1 && (options&0xffu)==WN8030_KEYBOARD_ID) leds=bytes[0];
        else return kIOReturnUnsupported;
        auto sink=__atomic_load_n(&ledSink,__ATOMIC_ACQUIRE);
        if(sink) sink(this,uint8_t(leds&1u));
        return kIOReturnSuccess;
    }
    bool send(const uint8_t *b,unsigned n) {
        auto *buf=IOBufferMemoryDescriptor::withBytes(b,n,kIODirectionNone);
        bool ok=buf && handleReport(buf,kIOHIDReportTypeInput,0)==kIOReturnSuccess;
        OSSafeReleaseNULL(buf);
        if(!ok)bump(errors);
        return ok;
    }
    static void buttons(void *ctx,uint32_t mask) {
        const uint8_t r[]={2,uint8_t(mask&14)};
        if(static_cast<GaokunBoardHid *>(ctx)->send(r,sizeof(r)))bump(buttonEvents);
    }
    static GaokunBoardHid *make(IOService *parent,bool usb,bool separatePad=false) {
        auto *dev=OSTypeAlloc(GaokunBoardHid);
        if(!dev || !dev->init() || !dev->attach(parent)){OSSafeReleaseNULL(dev);return nullptr;}
        dev->cover=usb;
        dev->keyboardOnly=separatePad;
        if(!usb)dev->setProperty("Built-In",true);
        dev->setProperty("HIDDefaultBehavior",true);
        if(!dev->start(parent)){dev->detach(parent);dev->release();return nullptr;}
        return dev;
    }
};
OSDefineMetaClassAndStructors(GaokunBoardHid,IOHIDDevice)

class GaokunCoverIf;
static GaokunCoverOwners<GaokunCoverIf> owners;
class GaokunCoverIf final:public IOService {
    OSDeclareDefaultStructors(GaokunCoverIf)
    GaokunBoardHid *hid=nullptr;
    GaokunTrackpad *trackpad=nullptr;
    OSObject *pipe=nullptr;
    IOBufferMemoryDescriptor *rxBuf[2]={nullptr,nullptr};
    UsbCompletion rxComp[2]={};
    IOService *ifaceRef=nullptr;
    uint32_t ledWant=0,ledRunning=0,ledLast=0;
    // Velocity-adaptive EMA smoother (4-bit fixed point), tap-to-click, and fine scroll state
    int32_t smX[16]={}, smY[16]={};
    unsigned smMask=0;
    uint32_t lastPadMs=0;
    bool tapActive=false, tapMoved=false, tapPhys=false;
    uint32_t tapStartMs=0;
    unsigned tapMaxFingers=0, tapStartX=0, tapStartY=0;
    bool scrValid=false;
    int32_t scrPrevX=0, scrPrevY=0, scrAccX=0, scrAccY=0;
    unsigned stopping=0, boundAt=0;
    GaokunCoverDrain drain;
    void closeInterface() {
        ifaceRef->close(this);
        bump(coverCloses);
    }
    void finishUse() {
        bool close;
        { CoverGuard guard; close=drain.end(); }
        if(close)closeInterface();
    }
    void requestClose() {
        bool close;
        { CoverGuard guard; close=drain.finish(); }
        if(close)closeInterface();
    }
    bool beginUse(bool read=false) {
        CoverGuard guard;
        return drain.begin(read);
    }
    void releaseUse() {
        finishUse();
        release();
    }
    void publish() {
        CoverGuard guard;
        if(drain.stopping)return;
        boundAt=gaokun_cover_epoch();
        owners.publish(this,aux);
        __atomic_fetch_or(&bound,aux?1u:4u,__ATOMIC_RELEASE);
    }
    void unpublish() {
        if(owners.remove(this,aux)) {
            __atomic_fetch_and(&bound,aux?~1u:~4u,__ATOMIC_RELEASE);
        }
    }
    bool aux=false;
    bool keyReady=false;
    void keyboardState(bool value) {
        if(keyReady==value || !hid)return;
        if(hid->setProperty("GaokunKeyboardReady",value)) {
            keyReady=value;
            hid->messageClients(kIOMessageServicePropertyChange);
        }
    }
    bool setup(IOService *p,Request r,void *data=nullptr) {
        uint32_t n=0;
        return !p->isInactive() && !control(p,r,data,n,1000) && n==r.length;
    }
    wn8030_pointer pointer{};
    bool configure(IOService *p,unsigned i) {
        // Match the physical cover only. A rejected optional class request
        // must not make the keyboard unavailable or force GET_REPORT.
        auto step=[&](unsigned bit,Request r,void *data=nullptr) {
            if(p->isInactive() || get(stopping))return false;
            if(setup(p,r,data))__atomic_fetch_or(&configured,bit,__ATOMIC_RELEASE);
            else __atomic_fetch_or(&setupFaults,bit,__ATOMIC_RELEASE);
            return !p->isInactive() && !get(stopping);
        };
        if(auto *dev=p->getProvider()) {
            dev->setProperty("kUSBRemoteWakeOverride",false);
            dev->setProperty("kUSBHostDevicePropertyRemoteWakeOverride",false);
        }
        // Read HID Report Descriptor (GET_DESCRIPTOR 0x2200) like Windows/Linux/R35 IOUSBHostHIDDevice;
        // 12d1:10b8 firmware may gate Interrupt IN reporting until the report descriptor is fetched.
        if(auto *rdBuf=static_cast<uint8_t *>(IOMalloc(1024))) {
            bzero(rdBuf,1024);
            uint32_t rdN=0;
            Request rDesc={0x81,0x06,0x2200,uint16_t(i),uint16_t(i==2?679:256)};
            (void)control(p,rDesc,rdBuf,rdN,1000);
            if(i==0) __atomic_store_n(&rd0Len,rdN,__ATOMIC_RELEASE);
            else {
                __atomic_store_n(&rd2Len,rdN,__ATOMIC_RELEASE);
                uint32_t curPage=0,curId=0;
                for(uint32_t off=0;off<rdN;) {
                    uint8_t b0=rdBuf[off];
                    uint32_t sz=(b0&3u)==3u?4u:(b0&3u);
                    if(b0==0xfe){if(off+2>=rdN)break; off+=3u+rdBuf[off+1]; continue;}
                    if(off+1u+sz>rdN)break;
                    uint32_t val=0;
                    for(uint32_t k=0;k<sz;++k) val|=uint32_t(rdBuf[off+1u+k])<<(8u*k);
                    uint8_t tag=b0&0xfcu;
                    if(tag==0x04) curPage=val;
                    else if(tag==0x84) curId=val;
                    else if(tag==0x80) {
                        if(curPage==0x0cu && curId && curId!=2u && curId!=7u && !gConsumerId)
                            gConsumerId=uint8_t(curId);
                    } else if(tag==0x08) {
                        if(curPage==0x0du && val==0x52u && curId) gInputModeId=uint8_t(curId);
                        if(curPage==0x0du && val==0x57u && curId) gSwitchId=uint8_t(curId);
                    }
                    off+=1u+sz;
                }
            }
            IOFree(rdBuf,1024);
        }
        // Exact R35 ordering: only set IDLE=0 at start (like IOUSBHostHIDDevice);
        // run CLEAR_FEATURE + SET_PROTOCOL + InputMode=3 + Switch=3 in delayedWake AFTER EP1 IN is live!
        if(i==0) return step(2,{0x21,10,0,0,0});
        return step(8,{0x21,10,0,2,0});
    }
    void deliver(const uint8_t *b,unsigned n) {
        if(n==8 || (n==9 && b[0]==2)) {
            uint8_t r[WN8030_KEYBOARD_REPORT]={WN8030_KEYBOARD_ID};
            memcpy(r+1,b+n-8,8);
            if(hid->send(r,sizeof r)) {
                bump(keys);
                // A silent controller or an all-up startup packet must
                // never hide the only usable login keyboard.
                for(unsigned k=3;k<sizeof r;++k)
                    if(r[k]>=4 && r[k]<=0x65){keyboardState(true);break;}
            } else keyboardState(false);
            return;
        }
        // Same-board R35 GaokunUsbXhci.cpp:401-411. Some firmware
        // reports omit ID 7, or pack two successive 29-byte frames.
        if(n==30 && b[0]==7) { padFrame(b+1); return; }
        if(n==29 || n==58) {
            padFrame(b);
            if(n==58)padFrame(b+29);
            return;
        }
        // 12d1:10b8 sends 2-byte LE Consumer Control usages without Report ID (e.g. 0x006f/0x0070 brightness,
        // 0x00e2/0x00e9/0x00ea audio, 0x0000 release), matching its ID-less 8-byte keyboard & 29-byte touchpad format.
        if(n==2) {
            const uint16_t usage=uint16_t(b[0])|(uint16_t(b[1])<<8);
            if(usage<=0x02ffu) {
                uint8_t c[WN8030_CONSUMER_REPORT]={WN8030_CONSUMER_ID,b[0],b[1]};
                if(hid->send(c,sizeof c)) bump(keys);
            }
            return;
        }
        if(gConsumerId && b[0]==gConsumerId && n>=3 && n<=5) {
            const uint16_t usage=uint16_t(b[1])|(uint16_t(b[2])<<8);
            if(usage<=0x02ffu) {
                uint8_t c[WN8030_CONSUMER_REPORT]={WN8030_CONSUMER_ID,b[1],b[2]};
                if(hid->send(c,sizeof c)) bump(keys);
            }
            return;
        }
    }
    void padFrame(const uint8_t *b) {
        bump(padFrames);
        uint64_t ns=0;
        absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
        if(trackpad) {
            gaokun_input_activity();
            trackpad->frame(b,ns/1000000);
            return;
        }
        const uint32_t nowMs=uint32_t(ns/1000000);
        if(nowMs-lastPadMs>WN8030_POINTER_GAP_MS) { smMask=0; scrValid=false; scrAccX=scrAccY=0; }
        lastPadMs=nowMs;

        const bool physClick=(b[28]&1u)!=0;
        uint8_t pad[WN8030_TOUCHPAD_REPORT]={WN8030_TOUCHPAD_ID,uint8_t(b[28]&1)};
        unsigned count=0,ids=0;
        unsigned rawX0=0,rawY0=0;
        int32_t sumSX=0,sumSY=0;
        for(unsigned j=0;j<5;++j) {
            const uint8_t *f=b+j*5;
            if((f[0]&3)!=3)continue; // confidence and contact
            unsigned id=(f[0]>>2)&15;
            unsigned x=f[1]|unsigned(f[2])<<8, y=f[3]|unsigned(f[4])<<8;
            if(x>1480 || y>800 || (ids&(1u<<id)))continue;
            ids|=1u<<id;
            if(count==WN8030_TOUCHPAD_FINGERS) {count=0;break;}
            if(count==0) { rawX0=x; rawY0=y; }
            const int32_t tx=int32_t(x)<<4, ty=int32_t(y)<<4;
            if(!(smMask&(1u<<id))) {
                smX[id]=tx; smY[id]=ty;
                smMask|=(1u<<id);
            } else {
                const int32_t dx=tx-smX[id], dy=ty-smY[id];
                const int32_t adx=dx<0?-dx:dx, ady=dy<0?-dy:dy;
                const int32_t dist=adx+ady;
                if(dist>=96) {
                    smX[id]+=(dx*3)>>2; smY[id]+=(dy*3)>>2; // Fast swipe: 0.75 (zero lag)
                } else if(dist>=32) {
                    smX[id]+=dx>>1; smY[id]+=dy>>1;         // Medium: 0.50 (silky)
                } else if(dist>=6) {
                    smX[id]+=(dx*3)>>3; smY[id]+=(dy*3)>>3; // Precision: 0.375 (kills +-1 jitter)
                }
            }
            uint32_t ox=uint32_t((uint64_t(smX[id]<0?0:smX[id])*3667ULL+11840ULL)/23680ULL);
            uint32_t oy=uint32_t((uint64_t(smY[id]<0?0:smY[id])*1796ULL+6400ULL)/12800ULL);
            if(ox>3667u)ox=3667u;
            if(oy>1796u)oy=1796u;
            // Huawei 12d1:10b8 Y grows downward (0=top..800=bottom), whereas wn8030_pointer_report_at
            // negates Y (expecting Xiaomi WN8030 upward Y). Flip once so cursor & scroll match native macOS.
            oy=1796u-oy;
            sumSX+=int32_t(ox); sumSY+=int32_t(oy);
            uint8_t *to=pad+2+6*count++;
            to[0]=7; to[1]=uint8_t(id);
            put_le16(to+2,ox);
            put_le16(to+4,oy);
        }
        smMask&=ids;
        if(!count)memset(pad+2,0,sizeof(pad)-2);
        pad[sizeof(pad)-1]=uint8_t(count);

        // Tap-to-click state machine: 1-finger tap -> Left Click, 2-finger tap -> Right Click
        uint8_t tapBtn=0;
        if(count>0) {
            if(!tapActive) {
                tapActive=true; tapStartMs=nowMs; tapMaxFingers=count;
                tapStartX=rawX0; tapStartY=rawY0; tapMoved=false; tapPhys=physClick;
            } else {
                if(count>tapMaxFingers && (nowMs-tapStartMs)<90u) tapMaxFingers=count;
                if(physClick) tapPhys=true;
                int32_t mx=int32_t(rawX0)-int32_t(tapStartX);
                int32_t my=int32_t(rawY0)-int32_t(tapStartY);
                if(mx<-22 || mx>22 || my<-22 || my>22) tapMoved=true;
            }
        } else if(tapActive) {
            tapActive=false;
            uint32_t dur=nowMs-tapStartMs;
            if(!tapMoved && !tapPhys && dur>=12u && dur<=220u && (tapMaxFingers==1u || tapMaxFingers==2u))
                tapBtn=uint8_t(tapMaxFingers==2u?2u:1u);
        }

        // Finer 2-finger scroll (20 counts/step instead of 48, exact same direction as wn8030_pointer_report_at)
        int32_t fineSx=0, fineSy=0;
        if(count>=2u) {
            int32_t ax=sumSX/int32_t(count), ay=sumSY/int32_t(count);
            if(scrValid) {
                int32_t sdx=ax-scrPrevX, sdy=scrPrevY-ay;
                scrAccX+=sdx; scrAccY-=sdy;
                constexpr int32_t kUnit=20;
                fineSy=scrAccY/kUnit; if(fineSy>127)fineSy=127; if(fineSy<-127)fineSy=-127; scrAccY-=fineSy*kUnit;
                fineSx=scrAccX/kUnit; if(fineSx>127)fineSx=127; if(fineSx<-127)fineSx=-127; scrAccX-=fineSx*kUnit;
            }
            scrPrevX=ax; scrPrevY=ay; scrValid=true;
        } else {
            scrValid=false; scrAccX=scrAccY=0;
        }

        uint8_t out[WN8030_POINTER_REPORT]={};
        uint8_t previous=pointer.buttons;
        unsigned len=wn8030_pointer_report_at(&pointer,pad,nowMs,out);
        if(count>=2u) {
            // Replace coarse 48-count scroll with our 20-count fine scroll
            if(!len && (fineSx || fineSy)) {
                out[0]=WN8030_POINTER_ID; out[1]=pointer.buttons;
                len=WN8030_POINTER_REPORT;
            }
            if(len) {
                out[6]=uint8_t(int8_t(fineSy));
                out[7]=uint8_t(int8_t(fineSx));
                if(!out[2] && !out[3] && !out[4] && !out[5] && !out[6] && !out[7] && out[1]==previous) len=0;
            }
        }
        if(len && hid->send(out,len)) {
            bump(pads);
            if(out[6] || out[7])bump(scrolls);
            if(previous!=out[1])bump(buttonEdges);
        }
        if(tapBtn && !pointer.buttons) {
            uint8_t dn[WN8030_POINTER_REPORT]={WN8030_POINTER_ID,tapBtn};
            uint8_t up[WN8030_POINTER_REPORT]={WN8030_POINTER_ID,0};
            if(hid->send(dn,sizeof dn) && hid->send(up,sizeof up)) {
                bump(pads);
                bump(buttonEdges);
            }
        }
    }
    void allUp() {
        if(!hid)return;
        const uint8_t emptyKeys[WN8030_KEYBOARD_REPORT]={WN8030_KEYBOARD_ID};
        const uint8_t emptyConsumer[WN8030_CONSUMER_REPORT]={WN8030_CONSUMER_ID};
        const uint8_t emptyPointer[WN8030_POINTER_REPORT]={WN8030_POINTER_ID};
        hid->send(emptyKeys,sizeof emptyKeys);
        hid->send(emptyConsumer,sizeof emptyConsumer);
        if(trackpad) {
            const uint8_t released[29]={};
            padFrame(released);
        } else hid->send(emptyPointer,sizeof emptyPointer);
    }
    bool submitSlot(unsigned slot) {
        if(slot>=2u || !pipe || !rxBuf[slot] || !beginUse(true)) return false;
        rxComp[slot]={this, &GaokunCoverIf::onRxComplete, reinterpret_cast<void *>(uintptr_t(slot))};
        retain();
        IOReturn rc=receiveAsync(pipe,rxBuf[slot],64,&rxComp[slot],0);
        bool abort;
        { CoverGuard guard; abort=drain.submitted(); }
        if(abort)(void)cancelIn(pipe,0,kIOReturnAborted,nullptr);
        if(rc!=kIOReturnSuccess) {
            if(!aux) {
                __atomic_store_n(&pipeError,unsigned(rc),__ATOMIC_RELEASE);
                bump(errors);
            }
            releaseUse();
            return false;
        }
        return true;
    }
    static void onRxComplete(void *owner,void *param,IOReturn status,uint32_t n) {
        auto *self=static_cast<GaokunCoverIf *>(owner);
        if(!self) return;
        const unsigned slot=unsigned(reinterpret_cast<uintptr_t>(param))&1u;
        if(!get(self->stopping)) {
            if(status==kIOReturnSuccess && n && n<=64 && self->rxBuf[slot]) {
                __asm__ volatile("dmb oshld" ::: "memory");
                uint8_t pkt[64];
                memcpy(pkt,self->rxBuf[slot]->getBytesNoCopy(),n);
                bzero(self->rxBuf[slot]->getBytesNoCopy(),64);
                // Re-arm USB IN immediately BEFORE HID processing for zero frame gap!
                (void)self->submitSlot(slot);
                if(self->aux) {
                    bump(rx0Pkts);
#if GK3_MAIN
                    gaokun_pen_report(pkt,n);
#endif
                } else {
                    bump(rxPkts);
                    __atomic_store_n(&lastRxLen,n,__ATOMIC_RELEASE);
                    self->deliver(pkt,n);
                }
            } else if(!self->aux) {
                __atomic_store_n(&pipeError,unsigned(status?status:kIOReturnUnderrun),__ATOMIC_RELEASE);
                bump(errors);
                self->allUp();
                self->keyboardState(false);
                CoverGuard guard;
                if(owners.primary==self)__atomic_fetch_and(&bound,~4u,__ATOMIC_RELEASE);
            }
        }
        self->releaseUse();
    }
    // Borrow the interface for a single control transfer. Never wait for
    // termination while holding an interface open on behalf of this worker.
    static GaokunCoverIf *borrow(unsigned epoch,unsigned packets) {
        if(!fullWake() || epoch!=gaokun_cover_returned())return nullptr;
        CoverGuard guard;
        auto *c=owners.primary;
        if(!c || c->boundAt>=epoch || get(rxPkts)!=packets || !c->drain.begin())
            return nullptr;
        return c;
    }
    static IOService *receiver(IOService *p) {
        if(!p || p->isInactive() || !isCover(p) || !prop(p,"bInterfaceNumber",2))return nullptr;
        auto *d=p->getProvider();
        return d && d->metaCast("IOUSBHostDevice") && !d->isInactive() &&
            prop(d,"locationID",0x03300000) ? d : nullptr;
    }
    static unsigned checkWake(unsigned epoch,unsigned packets) {
        GaokunCoverWake check;
        for(unsigned attempt=0;attempt<2;++attempt) {
            auto *c=borrow(epoch,packets);
            if(!c)return 2;
            auto *p=c->ifaceRef;
            auto *d=receiver(p);
            if(!d) { c->finishUse(); return 3; }
            d->retain();
            Request status={0x80,0,0,0,2};
            uint8_t data[4]={};
            uint32_t n=0;
            bump(wakeQueries);
            IOReturn rc=control(p,status,data,n,1500);
            __atomic_store_n(&wakeBytes,n,__ATOMIC_RELEASE);
            __atomic_store_n(&wakeCode,unsigned(rc),__ATOMIC_RELEASE);
            const bool same=!get(c->stopping) && !d->isInactive() && !p->isInactive() &&
                p->getProvider()==d && get(rxPkts)==packets && fullWake();
            const auto action=check.observe(same,unsigned(rc),n);
            if(action==GaokunCoverWake::Retry || action==GaokunCoverWake::Reset)
                bump(wakeTimeouts);
            if(action!=GaokunCoverWake::Reset)d->release();
            c->finishUse();
            if(action==GaokunCoverWake::Retry) { IOSleep(2000); continue; }
            if(action!=GaokunCoverWake::Reset)return action==GaokunCoverWake::Healthy?4:5;

            // reset() may synchronously tear down both interfaces. Only the
            // exact device from the second query is retained across that call.
            auto *last=borrow(epoch,packets);
            const bool current=last && receiver(last->ifaceRef)==d;
            if(last)last->finishUse();
            unsigned result=6;
            if(current && !d->isInactive() && get(rxPkts)==packets && fullWake()) {
                bump(wakeResets);
                const IOReturn r=resetCoverDevice(d);
                __atomic_store_n(&wakeCode,unsigned(r),__ATOMIC_RELEASE);
                result=r?8:7;
            }
            d->release();
            return result;
        }
        return 5;
    }
    static void wakeWorker(void *ctx,wait_result_t) {
        thread_set_thread_name(current_thread(),"gaokun-cover-check");
        unsigned epoch=unsigned(reinterpret_cast<uintptr_t>(ctx));
        const unsigned packets=get(rxPkts);
        IOSleep(3000); // allow the port's own re-enumeration to win
        unsigned result=1;
        if(gaokun_cover_claim(epoch)) {
            result=checkWake(epoch,packets);
            gaokun_cover_release();
        }
        __atomic_store_n(&wakeResult,result,__ATOMIC_RELEASE);
        thread_terminate(current_thread());
    }
    static void delayedWake(void *ctx,wait_result_t) {
        auto *self=static_cast<GaokunCoverIf *>(ctx);
        thread_set_thread_name(current_thread(),"gaokun-cover-wake");
        IOSleep(1600);
        if(!get(self->stopping) && self->ifaceRef && !self->ifaceRef->isInactive()) {
            IOService *p=self->ifaceRef;
            uint8_t st0[4]={}, st1[4]={}, pro[4]={};
            uint32_t n=0;
            Request rGetSt={0x80,0x00,0x0000,0x0000,2};
            Request rClrRw={0x00,0x01,0x0001,0x0000,0};
            Request rSetPr={0x21,0x0b,0x0001,0x0002,0};
            Request rGetPr={0xa1,0x03,0x0000,0x0002,1};
            Request rIdle0={0x21,0x0a,0x0000,0x0000,0};
            Request rIdle2={0x21,0x0a,0x0000,0x0002,0};
            uint8_t mode[2]={gInputModeId,3}, sw[2]={gSwitchId,3};
            uint8_t ledInit[2]={0x02,uint8_t(__atomic_load_n(&self->ledLast,__ATOMIC_ACQUIRE)?0x02u:0x00u)};
            Request rMode={0x21,0x09,uint16_t(0x0300u|gInputModeId),0x0002,2};
            Request rSw  ={0x21,0x09,uint16_t(0x0300u|gSwitchId),0x0002,2};
            Request rLed ={0x21,0x09,0x0202,0x0002,2};
            n=0; (void)control(p,rGetSt,st0,n,1000);
            n=0; IOReturn rcClr=control(p,rClrRw,nullptr,n,1000);
            if(!rcClr) __atomic_fetch_or(&configured,1u,__ATOMIC_RELEASE);
            n=0; (void)control(p,rGetSt,st1,n,1000);
            n=0; IOReturn rcPr=control(p,rSetPr,nullptr,n,1000);
            if(!rcPr) __atomic_fetch_or(&configured,4u,__ATOMIC_RELEASE);
            n=0; (void)control(p,rGetPr,pro,n,1000);
            IOSleep(250);
            GaokunCoverIf *peer=nullptr;
            {
                CoverGuard guard;
                if(owners.primary==self && owners.auxiliary && owners.auxiliary->drain.begin())
                    peer=owners.auxiliary;
            }
            if(peer) {
                auto *p0=peer->ifaceRef;
                if(!p0->isInactive() && p0->getProvider()==p->getProvider()) {
                    n=0; (void)control(p0,rIdle0,nullptr,n,1000);
                }
                peer->finishUse();
            }
            n=0; (void)control(p,rIdle2,nullptr,n,1000);
            n=0; IOReturn rcM=control(p,rMode,mode,n,1000);
            if(!rcM) __atomic_fetch_or(&configured,16u,__ATOMIC_RELEASE);
            n=0; IOReturn rcS=control(p,rSw,sw,n,1000);
            if(!rcS) __atomic_fetch_or(&configured,32u,__ATOMIC_RELEASE);
            n=0; IOReturn rcLed=control(p,rLed,ledInit,n,1000);
            unsigned flags=1u|(rcClr?2u:0u)|(rcLed?4u:0u);
            unsigned info=(unsigned(st0[0])<<24)|(unsigned(st1[0])<<16)|(unsigned(pro[0])<<8)|flags;
            __atomic_store_n(&devStsInfo,info,__ATOMIC_RELEASE);
        }
        self->releaseUse();
        thread_terminate(current_thread());
    }
    static void ledWorker(void *ctx,wait_result_t) {
        auto *self=static_cast<GaokunCoverIf *>(ctx);
        thread_set_thread_name(current_thread(),"gaokun-cover-led");
        for(;;) {
            uint32_t w=__atomic_exchange_n(&self->ledWant,0u,__ATOMIC_ACQ_REL);
            if(!(w&2u)) {
                __atomic_store_n(&self->ledRunning,0u,__ATOMIC_RELEASE);
                if(!(__atomic_load_n(&self->ledWant,__ATOMIC_ACQUIRE)&2u)) break;
                if(__atomic_exchange_n(&self->ledRunning,1u,__ATOMIC_ACQ_REL)) break;
                continue;
            }
            IOService *p=__atomic_load_n(&self->ifaceRef,__ATOMIC_ACQUIRE);
            if(get(self->stopping) || !p || p->isInactive()) {
                __atomic_store_n(&self->ledRunning,0u,__ATOMIC_RELEASE);
                break;
            }
            uint8_t pkt[2]={0x02,uint8_t((w&1u)?0x02u:0x00u)};
            Request rLed={0x21,0x09,0x0202,0x0002,2};
            uint32_t n=0;
            if(!control(p,rLed,pkt,n,1000)) bump(ledWrites);
        }
        self->releaseUse();
        thread_terminate(current_thread());
    }
    static void onLedChange(void *ctx,uint8_t caps) {
        GaokunCoverIf *self;
        {
            CoverGuard guard;
            self=owners.primary;
            if(!self || self->hid!=ctx || !self->drain.begin())return;
        }
        const uint32_t on=caps?1u:0u;
        __atomic_store_n(&self->ledLast,on,__ATOMIC_RELEASE);
        __atomic_store_n(&self->ledWant,2u|on,__ATOMIC_RELEASE);
        if(!__atomic_exchange_n(&self->ledRunning,1u,__ATOMIC_ACQ_REL)) {
            thread_t t=nullptr;
            self->retain();
            // CapsLock LED housekeeping: BASEPRI_UTILITY (20 -> TH_BUCKET_SHARE_UT -> E-core).
            if(kernel_thread_start_priority(ledWorker,self,kGaokunPriUtility,&t)==KERN_SUCCESS) thread_deallocate(t);
            else {
                __atomic_store_n(&self->ledRunning,0u,__ATOMIC_RELEASE);
                self->releaseUse();
            }
        } else self->finishUse();
    }
    void stopReads() {
        bool abort;
        {
            CoverGuard guard;
            __atomic_store_n(&stopping,1u,__ATOMIC_RELEASE);
            unpublish();
            abort=drain.stop();
        }
        if(abort && pipe)(void)cancelIn(pipe,0,kIOReturnAborted,nullptr);
    }
public:
    // Called only by the desktop sampling thread, once per sample.
    static void checkReturn() {
        const unsigned epoch=gaokun_cover_returned();
        if(!epoch || epoch<=get(wakeTicket) || !coverLock || !fullWake())return;
        __atomic_store_n(&wakeTicket,epoch,__ATOMIC_RELEASE);
        __atomic_store_n(&wakeResult,0u,__ATOMIC_RELEASE);
        thread_t t=nullptr;
        if(kernel_thread_start(wakeWorker,reinterpret_cast<void *>(uintptr_t(epoch)),&t)==KERN_SUCCESS)
            thread_deallocate(t);
        else __atomic_store_n(&wakeResult,9u,__ATOMIC_RELEASE);
    }
    IOService *probe(IOService *p,SInt32 *score) override {
        if(!isCover(p))return nullptr;
        __atomic_fetch_or(&seen,prop(p,"bInterfaceNumber",2)?4u:1u,__ATOMIC_RELEASE);
        return IOService::probe(p,score);
    }
    bool start(IOService *p) override {
        if(!isCover(p)||!IOService::start(p)||!p->open(this))return false;
        ifaceRef=p;
        bump(coverOpens);
        unsigned i=prop(p,"bInterfaceNumber",2)?2:0;
        aux=i==0;
        (void)setIfIdle(p,0);
        if(configure(p,i)) {
            if(!i) {
                unsigned foundEp0=0;
                for(unsigned ep=0x81; !pipe && ep<=0x87; ++ep) {
                    pipe=copyInPipe(p,uint8_t(ep));
                    if(pipe) foundEp0=ep;
                }
                __atomic_store_n(&epIf0,foundEp0,__ATOMIC_RELEASE);
                publish();
                if(pipe) {
                    (void)setPipeIdle(pipe,0);
                    rxBuf[0]=createIfBuf(p,kIODirectionIn,64);
                    if(!rxBuf[0]) rxBuf[0]=IOBufferMemoryDescriptor::withCapacity(64,kIODirectionIn);
                    if(rxBuf[0]) (void)submitSlot(0);
                }
                finishUse();
                return true;
            }
            unsigned foundEp=0, emask=0;
            for(unsigned ep=0x81; ep<=0x8f; ++ep) {
                OSObject *cand=copyInPipe(p,uint8_t(ep));
                if(cand) {
                    emask|=(1u<<(ep&15u));
                    if(!pipe) { pipe=cand; foundEp=ep; }
                    else cand->release();
                }
            }
            __atomic_store_n(&epIf2,foundEp,__ATOMIC_RELEASE);
            __atomic_store_n(&ep2Mask,emask,__ATOMIC_RELEASE);
            if(pipe)trackpad=GaokunTrackpad::make(this);
            if(pipe && (hid=GaokunBoardHid::make(this,true,trackpad!=nullptr))) {
                (void)setPipeIdle(pipe,0);
                for(unsigned s=0;s<2u;++s) {
                    rxBuf[s]=createIfBuf(p,kIODirectionIn,64);
                    if(!rxBuf[s]) rxBuf[s]=gaokun_cover_rx_buffer();
                }
                publish();
                if(rxBuf[0] && submitSlot(0)) {
                    if(rxBuf[1]) (void)submitSlot(1);
                    __atomic_store_n(&hid->ledSink,&GaokunCoverIf::onLedChange,__ATOMIC_RELEASE);
                    if(beginUse()) {
                        thread_t waker=nullptr;
                        retain();
                        if(kernel_thread_start_priority(delayedWake,this,kGaokunPriUtility,&waker)==KERN_SUCCESS) thread_deallocate(waker);
                        else releaseUse();
                    }
                    finishUse();
                    return true;
                }
                hid->terminate();
            }
            if(trackpad)trackpad->terminate();
        }
        bump(errors);
        stopReads();
        requestClose();
        finishUse();
        return false;
    }
    bool willTerminate(IOService *p,IOOptionBits opts) override {
        stopReads();
        return IOService::willTerminate(p,opts);
    }
    bool didTerminate(IOService *p,IOOptionBits opts,bool *defer) override {
        // An open provider delays stop(). Closing it when the last I/O
        // returns lets IOService::close schedule stop during phase three.
        stopReads();
        bump(coverTerms);
        bool ok=IOService::didTerminate(p,opts,defer);
        if(!*defer)requestClose();
        return ok;
    }
    void stop(IOService *p) override {
        stopReads();
        requestClose();
#if GK3_MAIN
        if(aux) gaokun_pen_disconnected();
#endif
        if(!aux) {
            if(hid)__atomic_store_n(&hid->ledSink,nullptr,__ATOMIC_RELEASE);
            allUp();
            keyboardState(false);
            if(trackpad && !trackpad->isInactive()) trackpad->terminate();
            if(hid && !hid->isInactive()) hid->terminate();
        }
        bump(coverStops);
        IOService::stop(p);
    }
    void free() override {
        OSSafeReleaseNULL(hid);
        OSSafeReleaseNULL(trackpad);
        OSSafeReleaseNULL(rxBuf[0]);
        OSSafeReleaseNULL(rxBuf[1]);
        OSSafeReleaseNULL(pipe);
        IOService::free();
    }
};
OSDefineMetaClassAndStructors(GaokunCoverIf,IOService)

extern "C" bool gaokun_button_hid() {
    auto *dev=GaokunBoardHid::make(IOService::getPlatform(),false);
    if(dev)native_buttons_set_sink(&GaokunBoardHid::buttons,dev);
    return dev!=nullptr; // pinned for lifetime of the button poller
}
extern "C" bool gaokun_input_init() {
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    auto *key=OSSymbol::withCString("IOHIDDevice");
    auto *meta=key?OSMetaClass::getMetaClassWithName(key):nullptr;
    OSSafeReleaseNULL(key);
    if(!meta || meta->getClassSize()!=sizeof(IOHIDDevice))return false;
    void *token=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!token)return false;
    initBoardHid();
    if(OSMetaClass::postModLoad(token))return false;
    __atomic_store_n(&ready,1u,__ATOMIC_RELEASE);
    return true;
}
extern "C" bool gaokun_cover_bind() {
    if(!__atomic_load_n(&ready,__ATOMIC_ACQUIRE))return false;
    if(!coverLock)coverLock=IOSimpleLockAlloc();
    if(!coverLock)return false;
    __atomic_store_n(&trackpadProduct,prepareTrackpad(),__ATOMIC_RELEASE);
    auto *arr=OSArray::withCapacity(2);
    if(!arr)return false;
    auto addIf=[&](unsigned ifNum){
        auto *p=OSDictionary::withCapacity(7);
        auto str=[&](const char *key,const char *val){
            auto *v=OSString::withCString(val);
            bool ok=v && p->setObject(key,v);
            OSSafeReleaseNULL(v); return ok;
        };
        auto num=[&](const char *key,unsigned val){
            auto *v=OSNumber::withNumber(val,32);
            bool ok=v && p->setObject(key,v);
            OSSafeReleaseNULL(v); return ok;
        };
        bool ok=p && str("IOClass","GaokunCoverIf") && str("IOProviderClass","IOUSBHostInterface") &&
            num("idVendor",0x12d1) && num("idProduct",0x10b8) &&
            num("bConfigurationValue",1) && num("bInterfaceNumber",ifNum) &&
            num("IOProbeScore",1000000) && arr->setObject(p);
        OSSafeReleaseNULL(p);
        return ok;
    };
    bool ok=addIf(0) && addIf(2) && gIOCatalogue->addDrivers(arr,false);
    OSSafeReleaseNULL(arr);
    if(ok)bump(regs);
    return ok;
}
extern "C" void gaokun_hid_stats(char *s,size_t n) {
    snprintf(s,n,"HID reg=%u ifs=%u kb=%u pad=%u err=%u blocked=%u btn=%u",get(regs),get(bound),
             get(keys),get(pads),get(errors),get(blocked),get(buttonEvents));
}

extern "C" void gaokun_cover_wake_sample(char *s,size_t n) {
    GaokunCoverIf::checkReturn();
    snprintf(s,n,"COVR turn=%u q=%u timeout=%u reset=%u result=%u rc=%x len=%u",
        get(wakeTicket),get(wakeQueries),get(wakeTimeouts),get(wakeResets),get(wakeResult),get(wakeCode),get(wakeBytes));
}
extern "C" void gaokun_cover_drain_stats(char *s,size_t n) {
    snprintf(s,n,"COVL open=%u term=%u close=%u stop=%u",
        get(coverOpens),get(coverTerms),get(coverCloses),get(coverStops));
}
extern "C" void gaokun_cover_input_stats(char *s,size_t n) {
    snprintf(s,n,"PAD seen=%u cfg=%u rx=%u/%u epm=%x id=%x/%x st=%x pipe=%x",
        get(seen),get(configured),get(rxPkts),get(rx0Pkts),get(ep2Mask),unsigned(gInputModeId),unsigned(gSwitchId),get(devStsInfo),get(pipeError));
}

extern "C" void gaokun_trackpad_stats(char *s,size_t n) {
    snprintf(s,n,"MT pid=%x get=%u set=%u fail=%u down=%u up=%u peak=%u click=%u",
             get(trackpadProduct),get(mtGets),get(mtSets),get(mtFailed),
             get(mtDown),get(mtUp),get(mtPeak),get(mtClicks));
}
