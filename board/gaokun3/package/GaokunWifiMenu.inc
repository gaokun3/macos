// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-sheng b33607ab68f2 ShengEthernet.cpp and WifiNet.cpp.
// Copyright (c) 2026 UniXNU contributors. See ../LICENSE-sheng.
// The same 26C5035r infrastructure interface serves two mutually exclusive
// owners. Only mode 5 routes the bounded inline request to the Tab S8 stack.
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/systm.h>
#include <sys/kern_event.h>
#include <sys/kauth.h>
#include <kern/clock.h>
#include "GaokunWifiMenu.h"

static_assert(sizeof(IOEthernetInterface)==SHENG_ETHERNET_INTERFACE_SIZE);
extern "C" int gkPostWifiEvent(struct kev_msg *) __asm__("_kev_post_msg");
namespace gkwlan {
static Cache cache;
static PreReadyPower preReadyPower;
static unsigned busy,attached,opens,uc,ioctlCount,scans,results,refused,last,heardCount;
static void bump(unsigned &x){__atomic_fetch_add(&x,1U,__ATOMIC_RELAXED);}
static unsigned load(unsigned &x){return __atomic_load_n(&x,__ATOMIC_RELAXED);}
static uint64_t nowNs(){
    uint64_t n=0;
    absolutetime_to_nanoseconds(mach_continuous_time(),&n);
    return n;
}
// Do not hold a lock around an IOKit call, user copy, allocation or event.
// Only the radio thread writes link state. Publish that separately so an
// ioctl racing teardown cannot keep the link visible.
static unsigned linkState;
static bool enter(){return !__atomic_exchange_n(&busy,1U,__ATOMIC_ACQUIRE);}
static void leave(){__atomic_store_n(&busy,0U,__ATOMIC_RELEASE);}
static int request(Request &q,bool set,bool privileged,Reply &out,unsigned &size) {
    // Network identities are available only to the privileged system caller.
    if(!privileged && (set || q.type==Ssid || q.type==Bssid || q.type==Next || q.type==Current)) {
        bump(refused);__atomic_store_n(&last,unsigned(q.type)&65535U,__ATOMIC_RELAXED);
        return EPERM;
    }
    const auto ns=nowNs();
    if(!enter())return EBUSY;
    const unsigned state=__atomic_load_n(&linkState,__ATOMIC_ACQUIRE);
    cache.up=state==2;cache.scanned=state>=1;cache.failed=state==3;
    int rc=cache.request(q,set,ns,out,size);
    leave();
    if(rc && !(rc==EIO && q.type==Next)){
        bump(refused);__atomic_store_n(&last,unsigned(q.type)&65535U,__ATOMIC_RELAXED);
    }
    if(!rc && set)bump(scans);
    if(!rc && q.type==Next)bump(results);
    return rc;
}
static void post(uint32_t code,void *data=nullptr,unsigned bytes=0) {
    char name[16]="en0";
    kev_msg msg{};
    msg.vendor_code=KEV_VENDOR_APPLE;msg.kev_class=6;msg.kev_subclass=1;msg.event_code=code;
    msg.dv[0].data_length=sizeof(name);msg.dv[0].data_ptr=name;
    msg.dv[1].data_length=bytes;msg.dv[1].data_ptr=data;
    gkPostWifiEvent(&msg);
}
}
extern "C" void gaokun_wifi_menu_heard(const uint8_t *mac,const char *name,unsigned len,unsigned freq,
    int signal,unsigned interval,unsigned caps,const uint8_t *ie,unsigned bytes) {
    using namespace gkwlan;
    const auto ns=nowNs();
    if(!enter())return;
    if(cache.heard(mac,name,len,freq,signal,interval,caps,ie,bytes,ns))
        __atomic_store_n(&heardCount,cache.count,__ATOMIC_RELAXED);
    leave();
}
extern "C" bool gaokun_wifi_menu_state(unsigned state,const uint8_t *mac,const char *ssid,unsigned len) {
    using namespace gkwlan;
    if(state==1 || state==2) {
        if(!enter())return false;
        if(mac && ssid && len)cache.select(mac,ssid,len);
        leave();
    }
    unsigned old=__atomic_exchange_n(&linkState,state,__ATOMIC_ACQ_REL);
    if(state==old || !load(attached))return true;
    if(state==1){post(10);return true;}
    if(state==2 || old==2) {
        uint32_t bss[7]={0,0,0,0,0,0,state==2?3U:2U};
        uint32_t link[8]={unsigned(state!=2)};
        post(2);post(3,bss,sizeof(bss));post(4,link,sizeof(link));
    }
    return true;
}
extern "C" int gaokun_wifi_consume_preready_power(void) {
    return gkwlan::preReadyPower.consume();
}
extern "C" void gaokun_wifi_menu_stats(char *row) {
    using namespace gkwlan;
    snprintf(row,96,"W6U if=%u l=%u n=%u open=%u uc=%u io=%u scan=%u out=%u no=%u last=%u",
             load(attached),load(linkState),load(heardCount),load(opens)&65535U,load(uc)&65535U,
             load(ioctlCount)&65535U,load(scans)&65535U,load(results)&65535U,load(refused)&65535U,load(last));
}

class GaokunWifiClient final : public IOUserClient {
    OSDeclareDefaultStructors(GaokunWifiClient)
    bool administrator=false;
public:
    bool initWithTask(task_t task,void *security,UInt32 type) override {
        if(!IOUserClient::initWithTask(task,security,type))return false;
        administrator=clientHasPrivilege(security,kIOClientPrivilegeAdministrator)==kIOReturnSuccess;
        return true;
    }
    IOReturn clientClose() override {terminate();return kIOReturnSuccess;}
    IOReturn externalMethod(uint32_t op,IOExternalMethodArguments *args,IOExternalMethodDispatch *,OSObject *,void *) override {
        using namespace gkwlan;
        if(!args)return kIOReturnBadArgument;
        if(op==1 || op==5 || op==7) {
            if(!args->structureOutput || args->structureOutputSize<1)return kIOReturnBadArgument;
            *static_cast<uint8_t *>(args->structureOutput)=op==1;
            args->structureOutputSize=1;return kIOReturnSuccess;
        }
        if(op!=0)return kIOReturnUnsupported;
        bump(uc);
        auto *buf=static_cast<uint8_t *>(IOMallocData(inputSize));
        if(!buf)return kIOReturnNoMemory;
        bool have=false;
        if(auto *in=args->structureInputDescriptor) {
            if(in->getLength()==inputSize && in->prepare()==kIOReturnSuccess) {
                have=in->readBytes(0,buf,inputSize)==inputSize;in->complete();
            }
        } else if(args->structureInput && args->structureInputSize==inputSize) {
            memcpy(buf,args->structureInput,inputSize);have=true;
        }
        auto *descriptor=args->structureOutputDescriptor;
        const size_t room=descriptor?args->structureOutputDescriptorSize:args->structureOutputSize;
        Request q{};bool set=false;
        IOReturn rc=have?decode(buf,inputSize,room,q,set):kIOReturnBadArgument;
        unsigned len=0;
        if(gAth) {
            auto handle=__atomic_load_n(&gWifiKernelRequest,__ATOMIC_ACQUIRE);
            if(!rc && set && !administrator)rc=kIOReturnNotPrivileged;
            if(!rc && !handle) {
                uint32_t sent=0;
                memcpy(&sent,buf+4,4);
                const unsigned inLen=q.len<sent?q.len:sent;
                uint8_t pwrIn[24]{};
                const unsigned copyLen=inLen<sizeof(pwrIn)?inLen:unsigned(sizeof(pwrIn));
                if(set && copyLen)memcpy(pwrIn,buf+dataAt,copyLen);
                bzero(buf,inputSize);
                rc=preReadyRequest(q,set,copyLen?pwrIn:nullptr,inLen,
                                   *reinterpret_cast<Reply *>(buf),len,&preReadyPower);
            } else if(!rc) {
                uint32_t sent;
                memcpy(&sent,buf+4,4);
                const unsigned cap=q.len;
                if(sent<cap)bzero(buf+dataAt+sent,cap-sent);
                rc=handle(set?setCode:getCode,&q,buf+dataAt,cap);
                if(!rc && !set) {
                    if(q.len>cap)rc=kIOReturnBadArgument;
                    else {len=q.len;memmove(buf,buf+dataAt,len);}
                }
                if(!rc && set && (q.type==Scan || q.type==Multi))bump(scans);
                if(!rc && !set && q.type==Next)bump(results);
            }
        } else {
            bzero(buf,inputSize);
            if(!rc)rc=request(q,set,administrator,*reinterpret_cast<Reply *>(buf),len);
        }
        if(!rc && !set) {
            if(!len){len=4;memcpy(buf,&q.value,4);}
            if(len>room)len=unsigned(room);
            if(!len)rc=kIOReturnBadArgument;
            else if(descriptor) {
                if(descriptor->getLength()<len || descriptor->prepare()!=kIOReturnSuccess)rc=kIOReturnVMError;
                else {
                    if(descriptor->writeBytes(0,buf,len)==len)args->structureOutputDescriptorSize=len;
                    else rc=kIOReturnVMError;
                    descriptor->complete();
                }
            } else if(args->structureOutput) {
                memcpy(args->structureOutput,buf,len);args->structureOutputSize=len;
            } else rc=kIOReturnBadArgument;
        } else {
            args->structureOutputDescriptorSize=0;
            args->structureOutputSize=0;
        }
        if(gAth){bzero(buf,inputSize);__asm__ volatile(""::"r"(buf):"memory");}
        IOFreeData(buf,inputSize);
        return rc;
    }
};
OSDefineMetaClassAndStructors(GaokunWifiClient,IOUserClient)

class GaokunWifiInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(GaokunWifiInterface)
public:
    const char *getNamePrefix() const override {return "en";}
    SInt32 performCommand(IONetworkController *ctl,unsigned long cmd,void *arg0,void *arg1) override {
        using namespace gkwlan;
        if(cmd!=setCode && cmd!=getCode)
            return IOEthernetInterface::performCommand(ctl,cmd,arg0,arg1);
        if(!arg1)return EINVAL;
        bump(ioctlCount);
        auto &q=*static_cast<Request *>(arg1);
        q.padding=0; // Never trust the caller's req_kernel bit.
        if(!q.data)q.len=0;
        if(gAth) {
            if(q.len>dataMax)return EINVAL;
            if(cmd==setCode && !kauth_cred_issuser(kauth_cred_get()))return EPERM;
            auto handle=__atomic_load_n(&gWifiRequest,__ATOMIC_ACQUIRE);
            if(handle)return handle(cmd,arg1);
            auto *reply=static_cast<Reply *>(IOMallocData(sizeof(Reply)));
            if(!reply)return ENOMEM;
            uint8_t pwrIn[24]{};
            unsigned inLen=0;
            int rc=0;
            if(cmd==setCode && q.type==Power) {
                if(!q.data || q.len<12U)rc=EINVAL;
                else {
                    inLen=q.len<sizeof(pwrIn)?q.len:unsigned(sizeof(pwrIn));
                    if(copyin(q.data,pwrIn,inLen))rc=EFAULT;
                }
            }
            unsigned len=0;
            if(!rc)rc=preReadyRequest(q,cmd==setCode,inLen?pwrIn:nullptr,inLen,
                                      *reply,len,&preReadyPower);
            if(!rc && len)rc=copyout(reply,q.data,len);
            IOFreeData(reply,sizeof(Reply));
            return rc;
        }
        auto *reply=static_cast<Reply *>(IOMallocData(sizeof(Reply)));
        if(!reply)return ENOMEM;
        unsigned len=0;
        int rc=request(q,cmd==setCode,kauth_cred_issuser(kauth_cred_get()),*reply,len);
        if(!rc && len)rc=copyout(reply,q.data,len);
        IOFreeData(reply,sizeof(Reply));
        return rc;
    }
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **handler) override {
        if(type)return IOEthernetInterface::newUserClient(task,security,type,handler);
        if(!handler)return kIOReturnBadArgument;
        auto *client=OSTypeAlloc(GaokunWifiClient);
        if(!client || !client->initWithTask(task,security,type) || !client->attach(this)){
            OSSafeReleaseNULL(client);return kIOReturnError;
        }
        if(!client->start(this)){client->detach(this);client->release();return kIOReturnError;}
        *handler=client;
        gkwlan::bump(gkwlan::opens);
        return kIOReturnSuccess;
    }
    IOReturn attachToDataLinkLayer(IOOptionBits flags,void *parameter) override {
        setInterfaceSubType(IFNET_SUBFAMILY_WIFI);
        auto rc=IOEthernetInterface::attachToDataLinkLayer(flags,parameter);
        if(rc==kIOReturnSuccess) {
            char name[16];snprintf(name,sizeof(name),"en%u",getUnitNumber());
            setProperty("IOInterfaceName",name);
            if(!getUnitNumber())__atomic_store_n(&gkwlan::attached,1U,__ATOMIC_RELEASE);
        }
        return rc;
    }
};
OSDefineMetaClassAndStructors(GaokunWifiInterface,IOEthernetInterface)
