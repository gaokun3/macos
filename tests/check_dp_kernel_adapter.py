"""Compile the kernel include as a single TU with fake IOKit. No hardware access."""
from pathlib import Path
import os, re, tempfile, subprocess, shutil
root = Path(__file__).resolve().parents[1]
native = root / "board/gaokun3/native"
src = (native / "GaokunDpKernel.inc").read_text(encoding="utf8")
src = src.replace('extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);', """
using addr64_t=uint64_t; using IOByteCount=uint64_t; using IOOptionBits=unsigned;
constexpr int kIOMemoryMapperNone=8,kIOMemoryHostPhysicallyContiguous=16,kernel_task=0,kIODirectionInOut=1,kIOMemoryPhysicallyContiguous=2,kIOReturnSuccess=0;
static void flush_dcache64(addr64_t,unsigned,int){}
static unsigned allocLimit=0,allocCount=0,allocLast=0;
static uint64_t allocPhysical=0x90000000u;
struct IOBufferMemoryDescriptor {
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(int,unsigned,unsigned n,uint64_t mask){
        static IOBufferMemoryDescriptor obj;
        ++allocCount;allocLast=n;
        return mask==0xffffc000ULL && n<=allocLimit ? &obj : nullptr;
    }
    static IOBufferMemoryDescriptor *withOptions(unsigned,unsigned,unsigned){return nullptr;}
    void complete(){} void release(){} int prepare(){return -1;}
    uint64_t getPhysicalSegment(int,IOByteCount *bytes,int=0){
        if(bytes)*bytes=allocLast;
        return allocPhysical;
    }
    void *getBytesNoCopy(){alignas(16) static uint8_t area[64];return area+8;}
};
""")
src = re.sub(r'^#include <.*?>|^\s*__asm__ volatile.*?;', '', src, flags=re.M)
src = src.replace("auto *p = self->resolve(addr);",
    "if(addr>=0xae01000u && addr<0xae90000u) ++dpuAccess; auto *p = self->resolve(addr);".replace("; auto", ";\n        auto"))
# Reuse the AUX register model. For unplug cases only, inject successful
# training and SEND_VIDEO so the worker reaches its live waiting state.
from test_gaokun_dp_aux import EMBEDDED_CPP
model = EMBEDDED_CPP.split("static void testProbeSkipsAndPreflight")[0]
model = model.replace("if (isDpAddr(a)) return aux.read32(a);", """
        if (a == kDpDpuCtl2Base + kCtlFlush) return 0;
        if (a == kDpDpuIntf0Base + 0x0acu) return ++regs[a];
        if (isDpAddr(a)) return aux.read32(a);""")
src = src.replace("namespace {", model + "\nstatic MockProbeDevice dev;\nnamespace {",1)
# Decode DP1 addresses using a separate expectation table. Never silently
# redirect a DP0/PHY0/GPIO164 access during a C1 transaction.
c1_model = r"""
static unsigned c1Seen;
static uint32_t c1Address(uint32_t a){
  if(a>=0xae98000u && a<0xae99800u){ c1Seen|=1; return a-0x8000; }
  if(a>=0x8903000u && a<0x8907000u){ c1Seen|=2; return a-0x18000; }
  if(a>=0xf12f000u && a<0xf12f008u){ c1Seen|=4; return a+0x75000; }
  if(a>=0xaf00000u && a<0xaf20000u){
    switch(a-0xaf00000u){
      case 0x20a0:c1Seen|=8;return 0xaf0206c;
      case 0x22d0:return 0xaf02238;
      case 0x22d4:return 0xaf0223c;
      case 0x605c:case 0x3000:case 0xa000:case 0x2000:
      case 0x20bc:case kDispccRegMdssAhbCmd:case kDispccRegMdssAhbCfg:return a;
    }
  }
  if(a>=0x100000u && a<0x2f0000u){
    switch(a-0x100000u){
      case 0x10004:case 0x10054:case 0x10058:case 0x1005c:c1Seen|=16;return a-0x1000;
      case 0x8c010:return 0x18c02c;
      case 0x5000c:return 0x150000;
      case 0xb9020:return 0x14a008;
    }
  }
  std::fprintf(stderr,"unexpected C1 register 0x%x\n",a);
  assert(false);return a;
}
static MmioBus c1Bus(){
  return {&dev, [](void *c,uint32_t a){return probeMockRead(c,c1Address(a));},
          [](void *c,uint32_t a,uint32_t v){probeMockWrite(c,c1Address(a),v);},
          probeMockDelay,&kDpPortC1};
}
"""
src = src.replace("static MockProbeDevice dev;", "static MockProbeDevice dev;"+c1_model,1)
src = src.replace("auto bus = kbus.asBus();","auto bus = scenario ? (index==1 ? c1Bus() : probeMockBus(dev)) : kbus.asBus();")
src = src.replace("trainer.run(res.dpcd, lres)", "scenario>=2 ? (lres.trainedLanes=4,lres.trainedRateKbps=lcfg.desiredRateKbps,GaokunDp::DpLinkError::Ok) : trainer.run(res.dpcd, lres)")
# R5 split pixel-clock start from stream.program and enabled PIXEL0 before any
# P0 access. For the synthetic success scenarios bypass both hardware pieces;
# scenario 1 otherwise keeps the real failure path (no TPG/stream).
src = src.replace("const bool pixOk = stream.startPixelClock(mode, lres.trainedRateKbps, &sres);",
                  "const bool pixOk = scenario>=2 ? true : stream.startPixelClock(mode, lres.trainedRateKbps, &sres);")
src = src.replace("""const auto serr = tpgOk
                        ? stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres)""",
                  """const auto serr = scenario>=2 ? GaokunDp::DpStreamError::Ok : tpgOk
                        ? stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres)""")
src = src.replace("return sLiveBus ? KernelDpBus::sRead32(sLiveBus, addr) : GaokunDp::kMmioReadInvalid;",
                  "return scenario==8 ? probeMockBus(dev).read32(probeMockBus(dev).ctx, addr) : (sLiveBus ? KernelDpBus::sRead32(sLiveBus, addr) : GaokunDp::kMmioReadInvalid);")
src = src.replace("if (sLiveBus) KernelDpBus::sWrite32(sLiveBus, addr, val);",
                  "if (scenario==8) probeMockBus(dev).write32(probeMockBus(dev).ctx, addr, val); else if (sLiveBus) KernelDpBus::sWrite32(sLiveBus, addr, val);")
src = src.replace("serr = stream.program", "serr = (scenario==4 || scenario==7 || scenario==8) ? GaokunDp::DpStreamError::Ok : stream.program")
# The host has no XNU sysctl_req. Exercise dpRequest directly.
src = src[:src.index("static int sysctlDpRun ")] + src[src.index("static int sysctlDpSwitch "):]
# The Apple IOMobileFramebufferLegacy provider lives in the display archive;
# the adapter test only links the kernel worker, so provide inert hooks here.
src += """
static bool gMockDesktopConnect = false, gMockStopOk = true, gMockFinishOk = true;
static GaokunDp::DpDesktop *gMockDesktopPtr = nullptr;
namespace GaokunDp {
DesktopHooks nativeDesktopHooks(void *,bool (*ready)(void *,void *)) {
    DesktopHooks h{};
    h.stage = [](void *, const DpModeList &, const DpTimingElement *, uint8_t, const char *, const DpEdidReadResult *) { return true; };
    h.publish = [](void *, bool) { return true; };
    h.notify = [](void *, bool) {};
    h.ready = ready;
    return h;
}
bool nativeDesktopConnect(DpDesktop &d,const NativeDesktopInput &in) {
    if (!gMockDesktopConnect) return false;
    gMockDesktopPtr = &d;
    return d.connect(*in.edid, in.index, in.front, in.back, in.ctx, in.sync, in.allowSingleSlot, in.control);
}
bool nativeDesktopFrame(uint32_t,uint64_t,uint64_t,DesktopActivity *) { return true; }
bool nativeDesktopStopFetch() { return gMockStopOk && gMockDesktopPtr && gMockDesktopPtr->stopFetch(); }
bool nativeDesktopFinishDisconnect() { return gMockFinishOk && gMockDesktopPtr && gMockDesktopPtr->finishDisconnect(); }
}
"""
shim = r"""
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <cassert>
#include <cerrno>
#include "GaokunUsbStoreCore.h"
static GaokunUsbStoreCore::ExternalPortTable owners{};
static constexpr unsigned kGaokunExtUsbCover=2;
static bool gaokun_ext_usb_try_claim(unsigned i,unsigned who){
 return owners.tryClaim(i,static_cast<GaokunUsbStoreCore::ExternalPortOwner>(who));
}
static bool gaokun_ext_usb_release(unsigned i,unsigned who){
 return owners.release(i,static_cast<GaokunUsbStoreCore::ExternalPortOwner>(who));
}
static unsigned gaokun_ext_usb_owner(unsigned i){return unsigned(owners.owner(i));}
using wait_result_t=int;
using thread_t=void *;
static int attempts, maps, dpuAccess;
static bool mapped;
static unsigned zeroRegs[1024*1024];
static bool refused;
static unsigned mode=3, storageArg=0, bootProfile=0;
static bool PE_parse_boot_argn(const char* key,unsigned* p,size_t){
 if(!strcmp(key,"gaokun-usb-store")){
   if(!storageArg) return false; // absent on an internal boot
   *p=storageArg;
 } else if(!strcmp(key,"gk-dp-probe")) *p=bootProfile ? bootProfile : mode;
 else return false;
 return true;
}
static int kernel_thread_start(void(*)(void*,int),void*,void**){++attempts;return refused;}
#define KERN_SUCCESS 0
#define thread_deallocate(x) ((void)0)
#define thread_terminate(x) ((void)0)
#define thread_set_thread_name(x,y) ((void)0)
static int scenario, polls;
static void sleepHook(unsigned);
#define IOSleep(x) sleepHook(x)
#define IODelay(x) ((void)0)
#define IOLog printf
#define SYSCTL_HANDLER_ARGS (void *oidp,void *arg1,int arg2,void *req)
#define SYSCTL_OUT(r,b,n) (memcpy(r,b,n),0)
#define SYSCTL_PROC(...)
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p)=nullptr; } } while (0)
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=t;}
static uint64_t mach_absolute_time(void){static uint64_t t=1000000;t+=1000;return t;}
static uint64_t mach_continuous_time(void){return mach_absolute_time();}
enum {kIOMapAnywhere=1,kIOMapInhibitCache=2,kIOMapWriteCombineCache=4};
static int mapReleases = 0;
struct IOMemoryMap {
 uintptr_t getVirtualAddress(){return uintptr_t(zeroRegs);}
 unsigned getLength(){return sizeof(zeroRegs);}
 void release(){++mapReleases;}
};
struct IODeviceMemory {
 static IODeviceMemory *withRange(unsigned,unsigned){static IODeviceMemory mem;++maps;return mapped?&mem:nullptr;}
 IOMemoryMap *map(int){static IOMemoryMap m;return &m;}
 void release(){}
};
"""
# Compile the same wrapper used by the integration tree, mocking only its
# hardware implementation. Both inherited and cold success return through it.
phy = (native/"GaokunCoverPhy.cpp").read_text(encoding="utf8")
# Some register constants are used only by the real qmpReinitOrientation,
# which is replaced by a mock below. Limit the annotation to that fixture.
phy_constants = phy[phy.index("constexpr unsigned kSwReset="):phy.index("bool qwrite(")]
phy_constants = phy_constants.replace("constexpr unsigned", "[[maybe_unused]] constexpr unsigned")
wrapper = phy[phy.index("int prepareExternalUsbC(unsigned"):phy.index("// Each external nub owns")]
src += """
#define GK3_MAIN 1
#include "GaokunUsbLink.h"
using namespace gkusb;
static unsigned pcs[4096]={}, switches=0, sensed=3;
static bool restartOk=true;
struct Window {
 int rc=0; int calls=0; unsigned *data=pcs;
 unsigned read(unsigned off)const{return data[off/4];}
 bool open(unsigned,unsigned,bool){return true;}
};
constexpr unsigned cmd=4,sts=8,fatal=4,kGccSpan=0,kGccBcrPhy[]={0x300,0x308},kGccBcrCom[]={0x304,0x30c};
constexpr unsigned portsc(unsigned n){return 0x100+16*n;}
bool usbHost(const Window&){return true;}
bool qmpMap(Window&,unsigned,bool){return true;}
bool qwrite(Window&w,unsigned a,unsigned b){w.data[a/4]=b;return true;}
bool ecOrientation(unsigned,unsigned&v){v=sensed;return true;}
bool qmpReinitOrientation(Window&,unsigned,Window&w,unsigned state,unsigned*){
 ++switches;w.data[4]=2|(state>>1);return restartOk;
}
static int prepareExternalUsbCImpl(unsigned,Window &w,char*,size_t){++w.calls;return w.rc;}
""" + phy_constants + phy[phy.index("bool qset("):phy.index("bool ecOrientation(")] + phy[phy.index("bool freeSsLane("):phy.index("bool usbHost(")] + wrapper
cases = r"""
static int liveMode = 0;
static void sleepHook(unsigned ms){
 if(scenario==25 && ms==250){assert(dpRequest(0)==0);return;}
 if(scenario==7 && gDpPorts[0].lane==kLaneVideo){
   if(ms!=250) return;
   ++polls;
   if(liveMode==1 && polls==1) { assert(dpRequest(0)==0); } // live cancel while HPD high
   else if(liveMode==2 && polls==1) { // fast same-orientation unplug+replug between polls
     gaokun_dp_ec_update(0,0,0,0,0,0);
     gaokun_dp_ec_update(0,0,2,4,1,0);
   } else if(liveMode==3) { // brief 2-tick HPD glitch tolerated, then cancel on tick 4
     if(polls==1 || polls==2) gaokun_dp_ec_update(0,0,2,4,0,0);
     else if(polls==3) gaokun_dp_ec_update(0,0,2,4,1,0);
     else if(polls==4) assert(dpRequest(0)==0);
   }
   return;
 }
 if(scenario==8 && gDpPorts[0].lane==kLaneVideo){
   if(gDpPhase==9 && ms==1 && ++polls==1){
     if(bootProfile){
       // Simulate Cover's one publication attempt after the DP worker
       // reached the desktop. The wrapper must leave SS hardware alone.
       assert(gaokun_ext_usb_owner(0)==(storageArg ? kDpWholePortOwner : 0u));
       assert(gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover)==!storageArg);
       assert(!gaokun_ext_usb_try_claim(0,1));
       Window usb;
       assert(prepareExternalUsbC(0,usb,nullptr,0)==-6 && !usb.calls);
       assert(gDpPorts[0].lane==kLaneVideo);
     }
     assert(dpRequest(0)==0);
   }
   return;
 }
 if(ms!=250 || gDpPorts[0].lane!=kLaneVideo) return;
 assert(++polls<=6);
 char buf[4096]={};
 sysctlDpProbe(nullptr,nullptr,0,buf);
 assert(strstr(buf,"m2_video=started"));
 gaokun_dp_ec_update(0,0,2,4,0,0);
 if(polls==1){
   Window usb;
   assert(prepareExternalUsbC(0,usb,nullptr,0)==-6 && usb.calls==0);
 }
}
int main(int argc,char**){
 mapped=argc>1;
 scenario=mapped ? argc-2 : 0;
 if (scenario>=26 && scenario<=29) {
   assert(nativeCapacity()==0 && !nativeReady());
   if (scenario==26) {
     allocLimit=kNativeBytes;
     gaokun_dp_reserve_scanout();
     assert(nativeReady() && nativeCapacity()==kNativeBytes && gNativeState==2);
     gaokun_dp_reserve_scanout();
     assert(nativeAllocate(true)==0 && allocCount==1);
   } else if (scenario==27) {
     allocLimit=(kFhdBytes+16383u)&~16383u;
     gaokun_dp_reserve_scanout();
     assert(!nativeCapacity() && gNativeError==ENOMEM && allocCount==1);
     assert(nativeAllocate(true)==0 && allocCount==3 && allocLast==allocLimit);
     assert(gFullError==ENOMEM && gNativeError==0 && gNativeState==3);
     assert(!nativeReady() && nativeCapacity()==kFhdBytes);
     assert(nativeAllocate()==EBUSY && nativeAllocate(true)==0 && allocCount==3);
     assert(dpRequest(17)==EINVAL && dpRequest(12)==EINVAL);
   } else if (scenario==28) {
     allocLimit=kNativeBytes;
     for(uint64_t bad:{0xc6200000ULL,0xc81fc000ULL,0x100000000ULL,0x80000001ULL,0xffc00000ULL}){
        allocPhysical=bad;
        assert(nativeAllocate(true)==EINVAL && !nativeCapacity() && !gNativeMem);
     }
   } else {
     assert(nativeAllocate(true)==ENOMEM && !nativeCapacity() && allocCount==2);
     allocLimit=kNativeBytes;
     assert(nativeAllocate(true)==0 && nativeReady() && allocCount==3);
   }
   assert(!dpuAccess && !gDpThreadStarted);
   puts("early allocation/true-color fallback PASS");
   return 0;
 }
 fillKnownAux(dev);
 auto event=[](unsigned mux=2,unsigned cc=0,unsigned hpd=1){
    gaokun_dp_ec_update(0,cc,mux,4,hpd,0);
    if(scenario!=6 && mode && !dpMode(gDpLatest)){
       gDpCommand=(gDpLatest&~kDpRouteMask)|mode;
       dpSchedule();
    }
 };
 char buf[4096]={};
 auto report=[&](){sysctlDpProbe(nullptr,nullptr,0,buf);return buf;};
 assert(strstr(report(),"idle"));
 if(scenario==21 || scenario==22 || scenario==24 || scenario==25){
   const unsigned cc=scenario==22?1u:0u, pin=cc?9u:3u;
   assert(gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover));
   assert(dpBeginUsb(0));dpEndUsbPrepare(0,0);
   auto sample=[&](){gaokun_dp_ec_update(1,cc,2,pin,1,0);};
   sample(); sample(); assert(dpIndexNow()==1 && !attempts);
   if(scenario==24) assert(dpRequest(1)==0); // explicit AUX wins during debounce

   gaokun_dp_ec_update(0,0,1,0,0,0);
   sample(); assert(attempts==1 && dpMode(gDpLatest)==1 && dpUsbCommitted(0));
   const auto token=gDpLatest;
   gaokun_dp_ec_update(0,cc,2,pin,1,0);
   assert(token==gDpLatest);
   KernelDpBus map{};map.port=&kDpPortC1;assert(map.openAll());
   assert(map.resolve(0xae98000) && map.resolve(0xae99000) && map.resolve(0x8903000));
   assert(!map.resolve(0xae90000) && !map.resolve(0x88eb000));map.closeAll();
   dpProbeThread(nullptr,0);
   if(scenario==25){
     assert(!gDpThreadStarted && dpMode(gDpLatest)==0 && attempts==1);
     printf("C1 cancelled AUX never advances PASS\n");return 0;
   }
   assert(c1Seen==31 && gDpAuxPassed==token);
   if(scenario==24){
     assert(!gDpThreadStarted && dpMode(gDpLatest)==1 && attempts==1);
     assert(dpRequest(10)==0 && attempts==2);
     printf("explicit C1 AUX remains manual PASS\n");return 0;
   }
   assert(gDpThreadStarted && dpMode(gDpLatest)==10 && attempts==2);
   assert(strstr(report(),"edid=ok") && strstr(buf,"ok_restored"));
   assert(dpUsbCommitted(0) && gaokun_ext_usb_owner(0)==kGaokunExtUsbCover);
   assert(dpRequest(10)==EBUSY && attempts==2);
   gaokun_dp_ec_update(1,0,0,0,0,0);
   dpProbeThread(nullptr,0);
   assert(!gDpThreadStarted && dpIndexNow()==1 && dpUsbCommitted(0));
   for(int i=0;i<3;++i)gaokun_dp_ec_update(0,cc,2,pin,1,0);
   assert(dpIndexNow()==0 && dpMode(gDpLatest)==10 && gDpLatest!=token);
   assert(dpRequest(10)==EINVAL);
   printf("C1 orientation %u AUX EDID, C0 isolation, reselect PASS\n",cc);
   return 0;
 }
 if(scenario==23){
   assert(gaokun_ext_usb_try_claim(1,kGaokunExtUsbCover));
   assert(dpBeginUsb(1)); dpEndUsbPrepare(0,1);
   for(int i=0;i<3;++i)gaokun_dp_ec_update(1,1,2,9,1,0);
   assert(!attempts && dpMode(gDpLatest)==1 && dpUsbCommitted(1));
   Window w; unsigned regs[1024]={};w.data=regs;
   regs[cmd/4]=1;regs[portsc(1)/4]=0x200;regs[portsc(2)/4]=0x2a0;
   pcs[0]=1; pcs[4]=2; pcs[0x1444/4]=3;
   unsigned last=1;
   auto tick=[&](unsigned p){dpWatchUsb(&w,dpUsbIdle,dpUsbTransition,last,p);};
   tick(0);tick(0);assert(dpUsbCommitted(1) && !gDpParks);
   tick(1);tick(1);assert(gDpPorts[1].parked && !gDpPorts[0].parked && attempts==1);
   gaokun_dp_ec_update(1,0,0,0,0,0);dpProbeThread(nullptr,0);
   tick(1);tick(1);assert(dpUsbCommitted(1) && !gDpPorts[1].parked);
   gDp1Presented=1;
   for(int i=0;i<3;++i)gaokun_dp_ec_update(1,0,2,3,1,0);
   assert(dpMode(gDpLatest)==10 && dpIndexNow()==1);
   puts("C1 late attach: per-port park, detach, resume and rearm PASS");
   return 0;
 }
 if(scenario==20){
   auto stable=[](){for(int i=0;i<3;++i) gaokun_dp_ec_update(0,0,2,3,1,0);};
   assert(dpBeginUsb()); stable();
   assert(!gDpBootRoute && !gDpSwitchEnabled && !attempts);
   dpEndUsbPrepare(0); stable();
   assert(!gDpBootRoute && !gDpSwitchEnabled && !attempts);
   assert(gaokun_ext_usb_try_claim(0,1)); stable();
   assert(!gDpBootRoute && !gDpSwitchEnabled && !attempts);
   assert(gaokun_ext_usb_release(0,1));
   assert(gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover));
   assert(gaokun_dp_usb_aborted(0,1));
   gDpPorts[0].lane=kLaneFault; stable();
   assert(!gDpBootRoute && !gDpSwitchEnabled && !attempts);
   puts("late QHD ignores preparing, unowned, storage-owned and fault lanes PASS");
   return 0;
 }
 if(scenario>=17 && scenario<=19){
   // R40 field case: USB3 has already won the lane when the QHD
   // cable is first inserted. No sysctl request primes the watcher.
   storageArg=scenario-17;
   assert(gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover));
   gaokun_dp_ec_update(0,0,1,0,0,0);
   assert(dpBeginUsb()); dpEndUsbPrepare(0);
   auto sample=[](){gaokun_dp_ec_update(0,0,2,3,1,0);};
   sample(); sample();
   assert(dpUsbCommitted() && !gDpSwitchEnabled && !dpMode(gDpLatest));
   sample();
   if(storageArg){
     assert(!gDpSwitchEnabled && !dpMode(gDpLatest) && !gDpBootRoute);
     assert(dpUsbCommitted() && !attempts);
     printf("USB storage %u does not auto-park PASS\n",storageArg);
     return 0;
   }
   assert(dpMode(gDpLatest)==10 && gDpSwitchEnabled && gDpBootRoute==gDpLatest);
   assert(dpUsbCommitted() && !attempts && !gDpThreadStarted);
   unsigned last=1;
   Window core; unsigned regs[1024]={};core.data=regs;
   regs[cmd/4]=1;pcs[0]=1;pcs[4]=2;pcs[0x1444/4]=3;
   auto tick=[&](){dpWatchUsb(&core,dpUsbIdle,dpUsbTransition,last);};
   regs[portsc(1)/4]=0x200;
   for(unsigned ps:{0x203u,0x2c0u,0x2e0u,0x210u,0xffffffffu}){
     regs[portsc(2)/4]=ps;tick();tick();sample();
     assert(dpUsbCommitted() && !gDpPorts[0].parked && !attempts && !gDpParks);
   }
   regs[portsc(2)/4]=0x2a0;
   regs[portsc(1)/4]=0x203;
   tick();tick();assert(dpUsbCommitted() && !attempts);
   regs[portsc(1)/4]=0x200;
   tick();assert(dpUsbCommitted() && !attempts);
   tick();sample();tick();
   assert(gDpPorts[0].parked && gDpParks==1 && gDpThreadStarted && attempts==1);
   assert(dpMode(gDpLatest)==10 && gDpPorts[0].lane==kLaneIdle);
   assert(!pcs[0x1444/4] && pcs[0x1400/4]==1);
   // Detach before the worker runs. Drop the stale request, resume USB.
   gaokun_dp_ec_update(0,0,0,0,0,0);dpProbeThread(nullptr,0);
   tick();tick();
   assert(dpUsbCommitted() && !gDpPorts[0].parked && !gDpThreadStarted && gDpResumes==1);
   sample();sample();sample();tick();
   assert(dpRequest(0)==0);sample();tick();tick();
   assert(dpUsbCommitted() && !gDpPorts[0].parked && gDpParks==1 && attempts==1);
   puts("late QHD auto-arm waits for both USB companions, resumes and cancels PASS");
   return 0;
 }
 if(scenario==16){
   // Exercise the actual R40 EC path. A manual decision during debounce
   // must take priority over the third stable sample for this attachment.
   auto cable=[](unsigned cc,unsigned pin,unsigned hpd=1){
     gaokun_dp_ec_update(0,cc,2,pin,hpd,0);
   };
   for(int i=0;i<3;++i) cable(2,3);
   for(int i=0;i<3;++i) cable(0,4);
   for(int i=0;i<3;++i) cable(0,3,0);
   assert(!attempts && !gDpBootRoute);
   cable(0,3); cable(0,3);
   assert(dpRequest(0)==0);
   cable(0,3); cable(0,3);
   assert(!attempts && !dpMode(gDpLatest) && !gDpBootRoute);
   gaokun_dp_ec_update(0,0,0,0,0,0);
   cable(0,3); cable(0,3);
   assert(dpRequest(1)==0 && attempts==1);
   dpProbeThread(nullptr,0);
   assert(gDpAuxPassed==gDpLatest && !gDpThreadStarted);
   cable(0,3); cable(0,3);
   assert(dpMode(gDpLatest)==1 && attempts==1 && !gDpBootRoute);
   gaokun_dp_ec_update(0,0,0,0,0,0);
   cable(1,9); cable(1,9); cable(1,9);
   assert(dpMode(gDpLatest)==10 && attempts==2 && gDpBootRoute==gDpLatest);
   puts("EC debounce respects cancel, manual AUX and physical replug PASS");
   return 0;
 }
 if(scenario==9){
   gaokun_dp_ec_update(0,0,2,3,0,0);
   assert(!attempts && !gDpBootRoute);
   gaokun_dp_ec_update(0,0,2,3,1,0);
   gaokun_dp_ec_update(0,0,2,3,1,1);
   assert(!attempts && !gDpBootRoute);
   gaokun_dp_ec_update(0,0,1,0,0,0);
   for(int i=0;i<2;++i) gaokun_dp_ec_update(0,0,2,3,1,0);
   assert(!attempts && !gDpBootRoute);
   gaokun_dp_ec_update(0,0,2,3,1,0);
   assert(attempts==1 && dpMode(gDpLatest)==10 && gDpBootRoute==gDpLatest);
   gaokun_dp_ec_update(0,0,2,3,1,1);
   assert(attempts==1);
   // Manual cancel on same route does not re-arm.
   assert(dpRequest(0)==0);
   __atomic_store_n(&gDpThreadStarted,0u,__ATOMIC_RELEASE);
   gaokun_dp_ec_update(0,0,2,3,1,0);
   assert(!dpMode(gDpLatest) && attempts==1);
   // Physical unplug + 3 stable replug samples on a new route auto-arms mode 10 again.
   gaokun_dp_ec_update(0,0,0,0,0,0);
   gaokun_dp_ec_update(0,0,2,3,1,0);
   assert(!dpMode(gDpLatest) && attempts==1);
   gaokun_dp_ec_update(0,0,2,3,1,0);
   assert(!dpMode(gDpLatest) && attempts==1);
   gaokun_dp_ec_update(0,0,2,3,1,0);
   assert(dpMode(gDpLatest)==10 && attempts==2 && gDpBootRoute==gDpLatest);
   puts("boot arm, IRQ, cancel and hotplug re-arm PASS");
   return 0;
 }
 if(scenario==6){
   assert(dpRequest(1)==ENXIO);
   event();event();assert(!attempts && !maps && !gDpSwitchEnabled);
   assert(dpRequest(2)==EINVAL);
   assert(dpRequest(8)==EINVAL && dpRequest(9)==EINVAL);
   assert(dpRequest(1)==0 && attempts==1);
   assert(dpRequest(1)==EBUSY);
   dpProbeThread(nullptr,0);
   assert(gDpAuxPassed==gDpLatest && gDpAuxPassed);
   assert(dpRequest(2)==0 && attempts==2);
   assert(dpRequest(0)==0);
   dpProbeThread(nullptr,0);assert(!gDpThreadStarted && !polls);
   event(0,2,0);event();assert(!dpMode(gDpLatest) && attempts==2);
   assert(dpRequest(2)==EINVAL);
   assert(dpRequest(8)==EINVAL && dpRequest(9)==EINVAL);
   // mode 3 (DPU path) is requestable when boot arg >=3 without a reboot.
   event();
   assert(!gDpThreadStarted && gDpPorts[0].lane==kLaneIdle);
   assert(dpRequest(3)==0 && gDpThreadStarted);
   assert(dpRequest(0)==0);
   puts("manual gate PASS");return 0;
 }
 if(scenario==7){
   mode=2;
   // 1) Live cancel via dpRequest(0) while HPD stays high exits immediately.
   liveMode=1; polls=0; event(); dpProbeThread(nullptr,0);
   assert(polls==1 && gDpPorts[0].lane==kLaneIdle && strstr(report(),"m2_video=ended") && strstr(buf,"clean=1"));
   // 2) Fast same-orientation unplug+replug between two 250ms polls exits immediately.
   liveMode=2; polls=0; event(0,2,0); event(); dpProbeThread(nullptr,0);
   assert(polls==1 && gDpPorts[0].lane==kLaneIdle && strstr(report(),"m2_video=ended") && strstr(buf,"clean=1"));
   // 3) Brief 2-tick HPD-low glitch with same mux/cc/pin is tolerated until cancel on tick 4.
   liveMode=3; polls=0; event(0,2,0); event(); dpProbeThread(nullptr,0);
   assert(polls==4 && gDpPorts[0].lane==kLaneIdle && strstr(report(),"m2_video=ended") && strstr(buf,"clean=1"));
   puts("cancel+replug PASS"); return 0;
 }
 if(scenario>=10 && scenario<=15){
   // Exercise the same desktop worker under both early profiles, without
   // requiring a physical QHD allocation in the host model.
   bootProfile=3+(scenario-10)%2;
   storageArg=(scenario-10)/2;
   scenario=8;
 }
 if(scenario==8){
   mode=4;
   dev.regs[kDpDpuIntf1Base+kIntfTimingEngineEn]=1;
   dev.regs[kDpDpuIntf2Base+kIntfTimingEngineEn]=1;
   dev.regs[kDpDpuCtl0Base+kCtlIntfActive]=6;
   dev.regs[kDpDpuCtl0Base+kCtlDscActive]=3;
   dev.regs[kDpDpuCtl0Base+kCtlFetchPipeActive]=0x30000;
   gMockDesktopConnect=true;
   // 1) Normal desktop disconnect: both stop+finish succeed -> clean=1, lane=idle, frontMap released (+1 over MMIO windows).
   gMockStopOk=true; gMockFinishOk=true; polls=0; int rel0=mapReleases;
   event(); dpProbeThread(nullptr,0);
   assert(gDpPorts[0].lane==kLaneIdle && strstr(report(),"clean=1") && mapReleases==rel0+int(kKernelDpWindowCount)+1);
   if(bootProfile){
     assert(polls && gaokun_ext_usb_owner(0)==(storageArg ? 0u : kGaokunExtUsbCover));
     if(storageArg) assert(gaokun_ext_usb_try_claim(0,1));
     printf("desktop C0 profile=%u storage=%u PASS\n",bootProfile,storageArg);
     return 0;
   }
   // 2) FinishDisconnect fails -> clean=0, lane=fault, frontMap retained (only MMIO windows released).
   gMockStopOk=true; gMockFinishOk=false; polls=0;
   gDpPorts[0].lane=kLaneIdle; event(0,2,0); event();
   int rel1=mapReleases; dpProbeThread(nullptr,0);
   assert(gDpPorts[0].lane==kLaneFault && strstr(report(),"clean=0") && mapReleases==rel1+int(kKernelDpWindowCount));
   if (gMockDesktopPtr) gMockDesktopPtr->finishDisconnect();
   // 3) StopFetch fails -> clean=0, lane=fault, frontMap retained (only MMIO windows released).
   gMockStopOk=false; gMockFinishOk=true; polls=0;
   gaokun_ext_usb_release(0u, kDpWholePortOwner);
   gDpPorts[0].lane=kLaneIdle; event(0,2,0); event();
   int rel2=mapReleases; dpProbeThread(nullptr,0);
   assert(gDpPorts[0].lane==kLaneFault && strstr(report(),"clean=0") && mapReleases==rel2+int(kKernelDpWindowCount));
   puts("desktop disconnect fault PASS"); return 0;
 }
 mode=0;event();mode=3;
 event(3);event(1);event(2,0,0);event(2,2);
 assert(dpBeginUsb());event();
 assert(!attempts && strstr(report(),"usb3_owned"));
 dpEndUsbPrepare(-6);refused=true;event();
 assert(attempts==1 && !gDpThreadStarted);
 refused=false;event();event();assert(attempts==2);
 event(2,0,0);dpProbeThread(nullptr,0);assert(!maps && !gDpThreadStarted);
 event();event(2,0,0);event();dpProbeThread(nullptr,0);
 assert(!maps && gDpThreadStarted);
 event(2,1);dpProbeThread(nullptr,0);assert(!maps && gDpThreadStarted);
 event(1);assert(dpBeginUsb());dpProbeThread(nullptr,0);
 assert(!maps && !gDpThreadStarted);
 dpEndUsbPrepare(-6);
 assert(gaokun_ext_usb_try_claim(0,1));
 event();assert(!gDpThreadStarted); // storage blocks even scheduling
 assert(gaokun_ext_usb_release(0,1));
 event();assert(gDpThreadStarted);
 assert(gaokun_ext_usb_try_claim(0,1)); // storage wins during debounce
 dpProbeThread(nullptr,0);assert(!maps && !gDpThreadStarted);
 assert(gaokun_ext_usb_release(0,1));
 event(1); // storage release and a fresh physical connection
 Window usb;
 assert(prepareExternalUsbC(1,usb,nullptr,0)==0 && gDpPorts[0].lane==kLaneIdle);
 assert(gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover));
 assert(prepareExternalUsbC(0,usb,nullptr,0)==0 && dpUsbCommitted());
 assert(!gaokun_dp_usb_aborted(0,0) && !gaokun_dp_usb_aborted(1,1));
 assert(gaokun_dp_usb_aborted(0,1) && !gaokun_dp_usb_aborted(0,1));
 assert(gaokun_ext_usb_release(0,kGaokunExtUsbCover));
 if(scenario==3) assert(gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover));
 if(scenario) mode=scenario>=4 ? 3 : 2;
 if(scenario>=4){
   dev.regs[kDpDpuIntf1Base+kIntfTimingEngineEn]=1;
   dev.regs[kDpDpuIntf2Base+kIntfTimingEngineEn]=1;
   dev.regs[kDpDpuCtl0Base+kCtlIntfActive]=6;
   dev.regs[kDpDpuCtl0Base+kCtlDscActive]=3;
   dev.regs[kDpDpuCtl0Base+kCtlFetchPipeActive]=0x30000;
 }
 event();dpProbeThread(nullptr,0);
 if(scenario) {
   puts(report());
   assert(strstr(buf,(scenario==1||scenario==5)?"m2_video=failed":"m2_video=ended"));
   assert(strstr(buf,"m1_release=ok"));
   {
      assert(!(dev.aux.auxCtrl & kDpAuxCtrlEnable));
      assert(!(dev.regs[kQmp0Base+0x1440u]&1u));
   }
   // waitDisconnect tolerates up to five 250 ms HPD-low ticks and exits on
   // the sixth (1.5 s debounce) before teardown.
   assert(polls==((scenario>=2 && scenario<=4) ? 6 : 0));
   assert(strstr(buf,"detail=released"));
   if(scenario>=4){
      assert(strstr(buf,"m2b_dpu=linear:1") && strstr(buf,"prep:ok"));
      assert(dev.regs[kDpDpuCtl2Base+kCtlIntfActive]==0);
      assert(dev.regs[kDpDpuIntf0Base+kIntfTimingEngineEn]==0);
      assert(dev.regs[kDpDpuCtl0Base+kCtlIntfActive]==6);
   }
 } else if(mapped) {
   assert(maps==int(kKernelDpWindowCount) && strstr(report(),"xo_clock_off"));
   assert(dpuAccess==0 && !strstr(report(),"m2_link="));
 } else assert(maps==1 && strstr(report(),"iokit_map_failed"));
 assert(gDpPorts[0].lane==kLaneIdle);
 const auto pinned=gDpPublished;
 assert(pinned<3 && dpPin(gDpReports[pinned]));
 char frozen[4096]={};strcpy(frozen,gDpReports[pinned].text);
 dpPublish("status=next1");dpPublish("status=next2");dpPublish("status=next3");
 assert(!strcmp(frozen,gDpReports[pinned].text));
 __atomic_store_n(&gDpReports[pinned].lock,0u,__ATOMIC_RELEASE);
 assert(!strcmp(report(),"status=next3"));
 if(scenario==2 || scenario==4){
   assert(!gDpThreadStarted); // replug is passive until a fresh request
   event();assert(gDpThreadStarted);
   const auto previous=gDpCompleted;
   polls=0;
   dpProbeThread(nullptr,0);
   assert(polls==6 && !gDpThreadStarted && gDpCompleted!=previous);
   assert(strstr(report(),"m2_video=ended") && strstr(buf,"clean=1"));
 } else if(scenario==3){
   assert(!gDpThreadStarted && gaokun_ext_usb_owner(0)==kGaokunExtUsbCover);
   assert(dpBeginUsb());dpEndUsbPrepare(0);
   event();assert(dpUsbCommitted() && !gDpThreadStarted);
   unsigned last=1;
   Window core; unsigned regs[1024]={};core.data=regs;
   regs[cmd/4]=1; pcs[0]=1;pcs[4]=2;pcs[0x1444/4]=3;
   auto tick=[&](){dpWatchUsb(&core,dpUsbIdle,dpUsbTransition,last);};
   regs[portsc(2)/4]=0x2a0;
   tick();tick();assert(dpUsbCommitted() && !gDpSwitchEnabled);
   // Enable handoff through the real manual AUX request, just like the sysctl.
   assert(dpRequest(1)==0 && gDpSwitchEnabled);
   for(unsigned ps:{0x203u,0x200u,0x210u,0xffffffffu}){
      regs[portsc(2)/4]=ps;tick();tick();assert(dpUsbCommitted());
   }
   regs[portsc(2)/4]=0x2a0;regs[portsc(1)/4]=0x203;
   tick();tick();assert(dpUsbCommitted());
   regs[portsc(1)/4]=0x200;
   event(3);tick();tick();assert(dpUsbCommitted());
   event();tick();assert(dpUsbCommitted());tick();
   assert(gDpPorts[0].parked && gDpThreadStarted && !pcs[0x1444/4] && pcs[0x1400/4]==1);
   polls=0;
   dpProbeThread(nullptr,0);
   assert(polls==6 && !gDpThreadStarted && gDpPorts[0].lane==kLaneIdle);
   event(1,1);tick();tick();
   assert(switches==1 && last==3 && dpUsbCommitted() && !gDpPorts[0].parked);
   pcs[0x1444/4]=3;pcs[0x1400/4]=0;
   event();tick();tick();assert(gDpPorts[0].parked && gDpThreadStarted);
   event(0,3,0);dpProbeThread(nullptr,0);
   tick();tick();assert(switches==2 && dpUsbCommitted() && !gDpPorts[0].parked);
   pcs[0x1444/4]=3;pcs[0x1400/4]=0;
   event();tick();tick();assert(gDpPorts[0].parked && gDpThreadStarted);
   event(1,1);dpProbeThread(nullptr,0);
   restartOk=false;tick();tick();tick();tick();
   assert(switches==3 && gDpPorts[0].lane==kLaneFault);
   sysctlDpSwitch(nullptr,nullptr,0,buf);
   assert(strstr(buf,"lane=fault") && strstr(buf,"parks=3 resumes=2 errors=1"));

 } else {
   event();assert(!gDpThreadStarted); // no retry loop
 }
 if(gDpPorts[0].lane==kLaneIdle){
   event(1); Window usb;usb.rc=-12;
   assert(prepareExternalUsbC(0,usb,nullptr,0)==-12 && gDpPorts[0].lane==kLaneFault);
   event();assert(!gDpThreadStarted);
 }
 KernelDpBus b{};b.virtBase[0]=0x1000;assert(!b.resolve(0xfffffffcu));
 assert(nativeAllocate()==ENOMEM && !nativeReady());
 assert(dpRequest(12)==EINVAL);
 puts("kernel shim PASS");
}
"""
with tempfile.TemporaryDirectory() as t:
    path=Path(t)
    (path/'adapter.cpp').write_text(shim+src+cases,encoding='utf8')
    cxx = os.environ.get("CXX") or shutil.which("g++") or shutil.which("clang++")
    if not cxx and os.name == "nt" and Path(r"D:\mingw64\bin\g++.exe").is_file():
        cxx = r"D:\mingw64\bin\g++.exe"
    if not cxx:
        raise SystemExit("no C++17 compiler found (set CXX)")
    # Match the bring-up harness for the shared GaokunUsbStoreCore.h fixture.
    version = subprocess.run([cxx, "--version"], capture_output=True, text=True, check=True)
    flags = [] if "clang" in (version.stdout + version.stderr).lower() else ["-Wno-class-memaccess"]
    subprocess.run([cxx, *flags, "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-fstack-usage", "-I", str(native),
                    "adapter.cpp", "-o", "adapter.exe"], cwd=t, check=True)
    subprocess.run([str(path/'adapter.exe')],cwd=t,check=True)
    subprocess.run([str(path/"adapter.exe"),"zero-clocks"],cwd=t,check=True)
    for scenario in range(1,30):
        subprocess.run([str(path/"adapter.exe")]+["mock"]*(scenario+1),cwd=t,check=True,timeout=10)
    for f in path.glob('*.su'):
        for line in f.read_text().splitlines():
            if "dpProbeThread" in line: print(line)
