// SPDX-License-Identifier: BSD-2-Clause-Patent
// 26C5035r. See cover_abi.py and Kernel.framework IOKit/usb.
// The physical cover binds at the USB interface, before the generic HID
// probe. No GET_REPORT is ever forwarded, no other HID personality is edited.
#include "OriginalHidDeviceABI.h"
#include "GaokunCoverDescriptor.inc"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <mach/kmod.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSNumber.h>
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
void gaokun_cover_input_stats(char *,size_t);
// Exact nonvirtual calls. No private layout, virtual slot, or PAC guess.
IOReturn control(IOService *,Request &,void *,uint32_t &,uint32_t)
    __asm__("__ZN18IOUSBHostInterface13deviceRequestERN11StandardUSB13DeviceRequestEPvRjj");
OSObject *copyInPipe(IOService *,uint8_t) __asm__("__ZN18IOUSBHostInterface8copyPipeEh");
IOReturn receive(OSObject *,IOMemoryDescriptor *,uint32_t,uint32_t &,uint32_t)
    __asm__("__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjRjj");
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
bool isCover(IOService *p) {
    if(!p || !p->metaCast("IOUSBHostInterface") || !prop(p,"bInterfaceClass",3) ||
       !(prop(p,"bInterfaceNumber",0)||prop(p,"bInterfaceNumber",2)))return false;
    auto *d=p->getProvider();
    while(d && !d->metaCast("IOUSBHostDevice"))d=d->getProvider();
    if(!prop(d,"idVendor",0x12d1)||!prop(d,"idProduct",0x10b8))return false;
    for(auto *i=d;i;i=i->getProvider())if(i->metaCast("GaokunCoverHost"))return true;
    return false;
}
}
class GaokunBoardHid final:public IOHIDDevice {
    OSDeclareDefaultStructors(GaokunBoardHid)
public:
    bool cover=false;
    OSString *newTransportString() const override {return OSString::withCString(cover?"USB":"Embedded");}
    OSString *newProductString() const override {return OSString::withCString(cover?"Huawei Magnetic Keyboard Cover":"Gaokun3 Buttons");}
    OSNumber *newVendorIDNumber() const override {return OSNumber::withNumber(0x12d1,32);}
    OSNumber *newProductIDNumber() const override {return OSNumber::withNumber(cover?0x10b8:0,32);}
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
        *out=IOBufferMemoryDescriptor::withBytes(cover?smartCoverDescriptor:consumer,
                   cover?sizeof(smartCoverDescriptor):sizeof(consumer),kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    IOReturn getReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) override {
        if(cover)bump(blocked);
        return kIOReturnUnsupported;
    }
    IOReturn getReport(IOMemoryDescriptor *d,IOHIDReportType t,IOOptionBits o,UInt32,IOHIDCompletion *) override {
        return getReport(d,t,o);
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
    static GaokunBoardHid *make(IOService *parent,bool usb) {
        auto *dev=OSTypeAlloc(GaokunBoardHid);
        if(!dev || !dev->init() || !dev->attach(parent)){OSSafeReleaseNULL(dev);return nullptr;}
        dev->cover=usb;
        // Keep the cover a removable keyboard/mouse. Keyboard Power
        // (usage 0x66) has power-key semantics on macOS, unlike iPadOS.
        if(!usb)dev->setProperty("Built-In",true);
        dev->setProperty("HIDDefaultBehavior",true);
        if(!dev->start(parent)){dev->detach(parent);dev->release();return nullptr;}
        return dev;
    }
};
OSDefineMetaClassAndStructors(GaokunBoardHid,IOHIDDevice)

class GaokunCoverIf final:public IOService {
    OSDeclareDefaultStructors(GaokunCoverIf)
    GaokunBoardHid *hid=nullptr;
    OSObject *pipe=nullptr;
    unsigned stopping=0;
    bool opened=false;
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
        if(!step(1,{0,1,1,0,0}))return false;  // CLEAR_FEATURE DEVICE_REMOTE_WAKEUP
        if(i==0)return step(2,{0x21,10,0,0,0});
        // R35 12d1:10b8 interface 2: Report protocol, idle off, Precision
        // Touchpad Input Mode and Selective Reporting. Keep interrupt IN live.
        uint8_t mode[]={0x0a,3},sw[]={0x0b,3};
        return step(4,{0x21,11,1,2,0}) && step(8,{0x21,10,0,2,0}) &&
            step(16,{0x21,9,0x030a,2,2},mode) && step(32,{0x21,9,0x030b,2,2},sw);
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
        if(n==30 && b[0]==7)padFrame(b+1);
        else if(n==29 || n==58) {
            padFrame(b);
            if(n==58)padFrame(b+29);
        }
    }
    void padFrame(const uint8_t *b) {
        bump(padFrames);
        // Report 7: five 5-byte finger slots, scan time, count, click.
        // Adapt only the contact representation, not sheng's I2C transport.
        // R35 describes 1480x800 units over 112.5x55.1 mm. The selected
        // relative pointer descriptor uses 828 counts per inch. The codec
        // already reverses Y, so do not apply the iPadOS inversion here.
        uint8_t pad[WN8030_TOUCHPAD_REPORT]={WN8030_TOUCHPAD_ID,uint8_t(b[28]&1)};
        unsigned count=0,ids=0;
        for(unsigned j=0;j<5;++j) {
            const uint8_t *f=b+j*5;
            if((f[0]&3)!=3)continue; // confidence and contact
            unsigned id=(f[0]>>2)&15;
            unsigned x=f[1]|unsigned(f[2])<<8, y=f[3]|unsigned(f[4])<<8;
            if(x>1480 || y>800 || (ids&(1u<<id)))continue;
            ids|=1u<<id;
            if(count==WN8030_TOUCHPAD_FINGERS) {count=0;break;}
            uint8_t *to=pad+2+6*count++;
            to[0]=7; to[1]=uint8_t(id);
            put_le16(to+2,(x*3667u+740)/1480);
            put_le16(to+4,(y*1796u+400)/800);
        }
        if(!count)memset(pad+2,0,sizeof(pad)-2);
        pad[sizeof(pad)-1]=uint8_t(count);
        uint64_t ns=0;
        absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
        uint8_t out[WN8030_POINTER_REPORT]={};
        uint8_t previous=pointer.buttons;
        unsigned len=wn8030_pointer_report_at(&pointer,pad,uint32_t(ns/1000000),out);
        if(len && hid->send(out,len)) {
            bump(pads);
            if(out[6] || out[7])bump(scrolls);
            if(previous!=out[1])bump(buttonEdges);
        }
    }
    void allUp() {
        const uint8_t emptyKeys[WN8030_KEYBOARD_REPORT]={WN8030_KEYBOARD_ID};
        const uint8_t emptyPointer[WN8030_POINTER_REPORT]={WN8030_POINTER_ID};
        hid->send(emptyKeys,sizeof emptyKeys);
        hid->send(emptyPointer,sizeof emptyPointer);
    }
    static void reader(void *ctx,wait_result_t) {
        auto *self=static_cast<GaokunCoverIf *>(ctx);
        thread_set_thread_name(current_thread(),"gaokun-cover-in");
        auto *buf=gaokun_cover_rx_buffer();
        if(buf) {
            while(!get(self->stopping)) {
                uint32_t n=0;
                auto status=receive(self->pipe,buf,64,n,0);
                if(get(self->stopping))break;
                if(status || !n || n>64) {
                    __atomic_store_n(&pipeError,unsigned(status?status:kIOReturnUnderrun),__ATOMIC_RELEASE);
                    bump(errors);
                    self->allUp();
                    break;
                }
                __asm__ volatile("dmb oshld" ::: "memory");
                self->deliver(static_cast<const uint8_t *>(buf->getBytesNoCopy()),n);
                bzero(buf->getBytesNoCopy(),64);
            }
            bzero(buf->getBytesNoCopy(),64);
            buf->release();
        } else bump(errors);
        self->keyboardState(false);
        __atomic_fetch_and(&bound,~4u,__ATOMIC_RELEASE);
        self->release();
        thread_terminate(current_thread());
    }
    void stopReads() {
        if(!__atomic_exchange_n(&stopping,1u,__ATOMIC_ACQ_REL) && pipe)
            (void)cancelIn(pipe,0,kIOReturnAborted,nullptr);
    }
public:
    IOService *probe(IOService *p,SInt32 *score) override {
        if(!isCover(p))return nullptr;
        __atomic_fetch_or(&seen,prop(p,"bInterfaceNumber",2)?4u:1u,__ATOMIC_RELEASE);
        return IOService::probe(p,score);
    }
    bool start(IOService *p) override {
        if(!isCover(p)||!IOService::start(p)||!p->open(this))return false;
        opened=true;
        unsigned i=prop(p,"bInterfaceNumber",2)?2:0;
        aux=i==0;
        if(configure(p,i)) {
            if(!i) {__atomic_fetch_or(&bound,1u,__ATOMIC_RELEASE);return true;}
            pipe=copyInPipe(p,0x81);
            if(pipe && (hid=GaokunBoardHid::make(this,true))) {
                thread_t worker=nullptr;
                retain();
                __atomic_fetch_or(&bound,4u,__ATOMIC_RELEASE);
                if(kernel_thread_start(reader,this,&worker)==KERN_SUCCESS) {
                    thread_deallocate(worker);
                    return true;
                }
                __atomic_fetch_and(&bound,~4u,__ATOMIC_RELEASE);
                release();
                hid->terminate();
            }
        }
        bump(errors);
        p->close(this);
        opened=false;
        return false;
    }
    bool willTerminate(IOService *p,IOOptionBits opts) override {
        stopReads();
        return IOService::willTerminate(p,opts);
    }
    void stop(IOService *p) override {
        stopReads();
        if(aux)__atomic_fetch_and(&bound,~1u,__ATOMIC_RELEASE);
        if(opened){p->close(this);opened=false;}
        IOService::stop(p);
    }
    void free() override {
        OSSafeReleaseNULL(hid);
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
    auto *p=OSDictionary::withCapacity(7);
    auto *arr=OSArray::withCapacity(1);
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
    bool ok=p && arr && str("IOClass","GaokunCoverIf") && str("IOProviderClass","IOUSBHostInterface") &&
        num("idVendor",0x12d1) && num("idProduct",0x10b8) && num("bInterfaceClass",3) &&
        num("IOProbeScore",1000000) && arr->setObject(p) && gIOCatalogue->addDrivers(arr,false);
    OSSafeReleaseNULL(arr);OSSafeReleaseNULL(p);
    if(ok)bump(regs);
    return ok;
}
extern "C" void gaokun_hid_stats(char *s,size_t n) {
    snprintf(s,n,"HID reg=%u ifs=%u kb=%u pad=%u err=%u blocked=%u btn=%u",get(regs),get(bound),
             get(keys),get(pads),get(errors),get(blocked),get(buttonEvents));
}

extern "C" void gaokun_cover_input_stats(char *s,size_t n) {
    snprintf(s,n,"PAD seen=%u cfg=%u fail=%u raw=%u wheel=%u click=%u pipe=%x",
        get(seen),get(configured),get(setupFaults),get(padFrames),get(scrolls),get(buttonEdges),get(pipeError));
}
