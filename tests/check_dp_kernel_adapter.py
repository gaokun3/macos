"""Compile the kernel include as a single TU with fake IOKit. No hardware access."""
from pathlib import Path
import re, tempfile, subprocess, shutil
root = Path(__file__).resolve().parents[1]
native = root / "board/gaokun3/native"
src = (native / "GaokunDpKernel.inc").read_text(encoding="utf8")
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
src = src.replace("auto bus = kbus.asBus();","auto bus = scenario ? probeMockBus(dev) : kbus.asBus();")
src = src.replace("trainer.run(res.dpcd, lres)", "scenario>=2 ? GaokunDp::DpLinkError::Ok : trainer.run(res.dpcd, lres)")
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
    return d.connect(*in.edid, in.index, in.front, in.back, in.ctx, in.sync, in.allowSingleSlot);
}
bool nativeDesktopFrame(uint32_t,uint64_t,uint64_t) { return true; }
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
static unsigned mode=3, swArg=0, storageArg=0;
static bool PE_parse_boot_argn(const char* key,unsigned* p,size_t){*p=!strcmp(key,"gaokun-usb-store")?storageArg:!strcmp(key,"gk-dp-switch")?swArg:mode;return true;}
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
constexpr unsigned cmd=4,sts=8,fatal=4,kGccSpan=0,kGccBcrPhy[]={0x300},kGccBcrCom[]={0x304};
constexpr unsigned portsc(unsigned n){return 0x100+16*n;}
bool usbHost(const Window&){return true;}
bool qmpMap(Window&,unsigned,bool){return true;}
bool qwrite(Window&w,unsigned a,unsigned b){w.data[a/4]=b;return true;}
bool ecOrientation(unsigned,unsigned&v){v=sensed;return true;}
bool qmpReinitOrientation(Window&,unsigned,Window&w,unsigned state,unsigned*){
 ++switches;w.data[4]=2|(state>>1);return restartOk;
}
static int prepareExternalUsbCImpl(unsigned,Window &w,char*,size_t){++w.calls;return w.rc;}
""" + phy[phy.index("constexpr unsigned kSwReset="):phy.index("bool qwrite(")] + phy[phy.index("bool qset("):phy.index("bool ecOrientation(")] + phy[phy.index("bool freeSsLane("):phy.index("bool usbHost(")] + wrapper
cases = r"""
static int liveMode = 0;
static void sleepHook(unsigned ms){
 if(scenario==7 && gDpLane==kLaneVideo){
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
 if(scenario>=16 && scenario<=18 && gDpLane==kLaneVideo) {
   if(ms!=250 || gDpPhase!=9) return;
   ++polls;
   if (scenario==16) {
     assert(gaokun_ext_usb_owner(0)==0);
     assert(gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover));
     assert(!gaokun_ext_usb_try_claim(0,1));
   } else if (scenario==17) {
     assert(gaokun_ext_usb_owner(0)==kDpWholePortOwner);
     assert(!gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover));
     assert(!gaokun_ext_usb_try_claim(0,1));
   } else {
     assert(gaokun_ext_usb_owner(0)==kGaokunExtUsbCover);
   }
   Window host;assert(prepareExternalUsbC(0,host,nullptr,0)==-6 && host.calls==0);
   assert(dpRequest(0)==0); return;
 }
 if(scenario==8 && gDpLane==kLaneVideo){
   if(gDpPhase==9 && ms==1 && ++polls==1) assert(dpRequest(0)==0);
   return;
 }
 if(ms!=250 || gDpLane!=kLaneVideo) return;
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
 fillKnownAux(dev);
 auto event=[](unsigned mux=2,unsigned cc=0,unsigned hpd=1){
    gaokun_dp_ec_update(0,cc,mux,4,hpd,0);
    if(scenario!=6 && mode && !dpMode(gDpLatest)){
       gDpCommand=(gDpLatest&~kDpRouteMask)|mode;
       dpSchedule();
    }
    if(swArg)gDpSwitchEnabled=1;
 };
 char buf[4096]={};
 auto report=[&](){sysctlDpProbe(nullptr,nullptr,0,buf);return buf;};
 assert(strstr(report(),"idle"));
 if(scenario>=10 && scenario<=14){
   mode=4;
   auto pinD=[](){gaokun_dp_ec_update(0,0,3,4,1,0);};
   gDpLane=kLaneUsb; pinD(); assert(!attempts && !gDpCommand);
   gDpLane=kLaneIdle;
   gaokun_dp_ec_update(0,0,3,5,1,0);assert(!attempts);
   // The Dell advertises the previous boot's D state with IRQ high,
   // switches to USB, then negotiates pin D on the same CC.
   gaokun_dp_ec_update(0,0,3,4,1,1);
   assert(!attempts && !maps);
   gaokun_dp_ec_update(0,0,1,0,0,0);
   pinD(); pinD(); assert(!attempts && !maps);
   pinD(); pinD();
   assert(attempts==1 && dpMode(gDpLatest)==1 && !gDpAuxPassed);
   if(scenario==11) assert(dpRequest(0)==0);
   if(scenario==12) {
      gaokun_dp_ec_update(0,2,0,0,0,0); pinD();
   }
   if(scenario==13) dev.aux.dpcd[1]=0x06;
   if(scenario==14) dev.aux.dpcd[0]=0;
   dpProbeThread(nullptr,0);
   if(scenario==10){
      assert(gDpThreadStarted && attempts==2 && dpMode(gDpLatest)==4);
      assert(gDpAuxPassed==gDpLatest && gDpLane==kLaneIdle);
      assert(strstr(report(),"clean=1"));
      assert(dpRequest(0)==0);
      dpProbeThread(nullptr,0);
   } else {
      assert(!gDpThreadStarted && attempts==1);
      assert(dpMode(gDpLatest)!=4 && !polls);
   }
   const int before=attempts;
   gaokun_dp_ec_update(0,2,0,0,0,0);pinD();pinD();pinD();
   assert(!gDpThreadStarted && !dpMode(gDpLatest) && attempts==before);
   puts("pin D boot guard PASS");return 0;
 }
 if(scenario>=16 && scenario<=18) {
   mode=4;storageArg=scenario==17 ? 1 : 0;
   for(int i=0;i<3;i++)gaokun_dp_ec_update(0,0,3,4,1,0);
   Window usb; assert(gDpThreadStarted && prepareExternalUsbC(0,usb,nullptr,0)==-6 && !usb.calls);
   dpProbeThread(nullptr,0);
   assert(gDpThreadStarted && gDpAuxPassed==gDpLatest && dpMode(gDpLatest)==4);
   if(scenario==18)assert(gaokun_ext_usb_try_claim(0,kGaokunExtUsbCover));
   assert(prepareExternalUsbC(0,usb,nullptr,0)==-6 && !usb.calls);
   // Reuse the live TPG mock. Both paths use the same lane and owner gates.
   gDpCommand=(gDpLatest&~kDpRouteMask)|2;
   dpProbeThread(nullptr,0);
   assert(polls==1 && gDpLane==kLaneIdle && !gDpThreadStarted);
   assert(gaokun_ext_usb_owner(0)==(scenario==17?0:kGaokunExtUsbCover));
   puts("DP boot USB2 handoff and storage exclusion PASS");return 0;
 }
 if(scenario==15) {
   mode=4;gaokun_dp_ec_update(0,0,3,4,1,0);
   assert(dpRequest(0)==0);
   for(int i=0;i<8;i++) gaokun_dp_ec_update(0,0,3,4,1,0);
   assert(!gDpThreadStarted && !attempts && !dpMode(gDpLatest));
   puts("cancel while negotiating PASS"); return 0;
 }
 if(scenario==9){
   mode=3;
   gaokun_dp_ec_update(0,0,3,4,1,0);
   assert(!attempts && !maps && dpRequest(4)==EINVAL);
   gDpLane=kLaneUsb;
   assert(dpRequest(1)==EBUSY && !attempts && !maps);
   gDpLane=kLaneIdle;
   gaokun_dp_ec_update(0,0,3,3,1,0);
   assert(dpRequest(1)==ENXIO && !attempts);
   gaokun_dp_ec_update(0,0,3,4,1,0);
   assert(dpRequest(1)==0 && attempts==1);
   dpProbeThread(nullptr,0);
   assert(gDpAuxPassed==gDpLatest && gDpAuxPassed && gDpLane==kLaneIdle);
   assert(dpRequest(3)==EINVAL && dpRequest(4)==0 && attempts==2);
   assert(dpRequest(0)==0);
   dpProbeThread(nullptr,0);
   assert(!gDpThreadStarted && !polls);
   gaokun_dp_ec_update(0,2,0,0,0,0);
   gaokun_dp_ec_update(0,0,3,4,1,0);
   assert(dpRequest(4)==EINVAL && attempts==2);
   assert(dpRequest(1)==0 && attempts==3);
   dpProbeThread(nullptr,0);
   dev.aux.dpcd[1]=0x06;
   assert(dpRequest(2)==0);
   dpProbeThread(nullptr,0);
   assert(strstr(report(),"m2_abort=insufficient_link") && strstr(buf,"clean=1"));
   assert(gDpLane==kLaneIdle && !gDpThreadStarted && !polls);
   puts("pin D manual gate + rollback PASS"); return 0;
 }
 if(scenario==6){
   assert(dpRequest(1)==ENXIO);
   event();event();assert(!attempts && !maps && !gDpSwitchEnabled);
   assert(dpRequest(2)==EINVAL);
   assert(dpRequest(1)==0 && attempts==1);
   assert(dpRequest(1)==EBUSY);
   dpProbeThread(nullptr,0);
   assert(gDpAuxPassed==gDpLatest && gDpAuxPassed);
   assert(dpRequest(2)==0 && attempts==2);
   assert(dpRequest(0)==0);
   dpProbeThread(nullptr,0);assert(!gDpThreadStarted && !polls);
   event(0,2,0);event();assert(!dpMode(gDpLatest) && attempts==2);
   assert(dpRequest(2)==EINVAL);
   // mode 3 (DPU path) is requestable when boot arg >=3 without a reboot.
   event();
   assert(!gDpThreadStarted && gDpLane==kLaneIdle);
   assert(dpRequest(3)==0 && gDpThreadStarted);
   assert(dpRequest(0)==0);
   puts("manual gate PASS");return 0;
 }
 if(scenario==7){
   mode=2;
   // 1) Live cancel via dpRequest(0) while HPD stays high exits immediately.
   liveMode=1; polls=0; event(); dpProbeThread(nullptr,0);
   assert(polls==1 && gDpLane==kLaneIdle && strstr(report(),"m2_video=ended") && strstr(buf,"clean=1"));
   // 2) Fast same-orientation unplug+replug between two 250ms polls exits immediately.
   liveMode=2; polls=0; event(0,2,0); event(); dpProbeThread(nullptr,0);
   assert(polls==1 && gDpLane==kLaneIdle && strstr(report(),"m2_video=ended") && strstr(buf,"clean=1"));
   // 3) Brief 2-tick HPD-low glitch with same mux/cc/pin is tolerated until cancel on tick 4.
   liveMode=3; polls=0; event(0,2,0); event(); dpProbeThread(nullptr,0);
   assert(polls==4 && gDpLane==kLaneIdle && strstr(report(),"m2_video=ended") && strstr(buf,"clean=1"));
   puts("cancel+replug PASS"); return 0;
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
   assert(gDpLane==kLaneIdle && strstr(report(),"clean=1") && mapReleases==rel0+int(kKernelDpWindowCount)+1);
   // 2) FinishDisconnect fails -> clean=0, lane=fault, frontMap retained (only MMIO windows released).
   gMockStopOk=true; gMockFinishOk=false; polls=0;
   gDpLane=kLaneIdle; event(0,2,0); event();
   int rel1=mapReleases; dpProbeThread(nullptr,0);
   assert(gDpLane==kLaneFault && strstr(report(),"clean=0") && mapReleases==rel1+int(kKernelDpWindowCount));
   if (gMockDesktopPtr) gMockDesktopPtr->finishDisconnect();
   // 3) StopFetch fails -> clean=0, lane=fault, frontMap retained (only MMIO windows released).
   gMockStopOk=false; gMockFinishOk=true; polls=0;
   gaokun_ext_usb_release(0u, kDpWholePortOwner);
   gDpLane=kLaneIdle; event(0,2,0); event();
   int rel2=mapReleases; dpProbeThread(nullptr,0);
   assert(gDpLane==kLaneFault && strstr(report(),"clean=0") && mapReleases==rel2+int(kKernelDpWindowCount));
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
 assert(prepareExternalUsbC(1,usb,nullptr,0)==0 && gDpLane==kLaneIdle);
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
 assert(gDpLane==kLaneIdle);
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
   swArg=1;event();assert(gDpSwitchEnabled);
   for(unsigned ps:{0x203u,0x200u,0x210u,0xffffffffu}){
      regs[portsc(2)/4]=ps;tick();tick();assert(dpUsbCommitted());
   }
   regs[portsc(2)/4]=0x2a0;regs[portsc(1)/4]=0x203;
   tick();tick();assert(dpUsbCommitted());
   regs[portsc(1)/4]=0x200;
   event(3);tick();tick();assert(dpUsbCommitted());
   event();tick();assert(dpUsbCommitted());tick();
   assert(gDpParked && gDpThreadStarted && !pcs[0x1444/4] && pcs[0x1400/4]==1);
   polls=0;
   dpProbeThread(nullptr,0);
   assert(polls==6 && !gDpThreadStarted && gDpLane==kLaneIdle);
   event(1,1);tick();tick();
   assert(switches==1 && last==3 && dpUsbCommitted() && !gDpParked);
   pcs[0x1444/4]=3;pcs[0x1400/4]=0;
   event();tick();tick();assert(gDpParked && gDpThreadStarted);
   event(0,3,0);dpProbeThread(nullptr,0);
   tick();tick();assert(switches==2 && dpUsbCommitted() && !gDpParked);
   pcs[0x1444/4]=3;pcs[0x1400/4]=0;
   event();tick();tick();assert(gDpParked && gDpThreadStarted);
   event(1,1);dpProbeThread(nullptr,0);
   restartOk=false;tick();tick();tick();tick();
   assert(switches==3 && gDpLane==kLaneFault);
   sysctlDpSwitch(nullptr,nullptr,0,buf);
   assert(strstr(buf,"lane=fault") && strstr(buf,"parks=3 resumes=2 errors=1"));

 } else {
   event();assert(!gDpThreadStarted); // no retry loop
 }
 if(gDpLane==kLaneIdle){
   event(1); Window usb;usb.rc=-12;
   assert(prepareExternalUsbC(0,usb,nullptr,0)==-12 && gDpLane==kLaneFault);
   event();assert(!gDpThreadStarted);
 }
 KernelDpBus b{};b.virtBase[0]=0x1000;assert(!b.resolve(0xfffffffcu));
 puts("kernel shim PASS");
}
"""
with tempfile.TemporaryDirectory() as t:
    path=Path(t)
    (path/'adapter.cpp').write_text(shim+src+cases,encoding='utf8')
    subprocess.run([shutil.which('g++') or r'D:\mingw64\bin\g++.exe','-std=c++17','-O2','-Wall','-Wextra','-Wno-unused-function','-fstack-usage','-I',str(native),'adapter.cpp','-o','adapter.exe'],cwd=t,check=True)
    subprocess.run([str(path/'adapter.exe')],cwd=t,check=True)
    subprocess.run([str(path/"adapter.exe"),"zero-clocks"],cwd=t,check=True)
    for scenario in range(1,19):
        subprocess.run([str(path/"adapter.exe")]+["mock"]*(scenario+1),cwd=t,check=True,timeout=10)
    for f in path.glob('*.su'):
        for line in f.read_text().splitlines():
            if "dpProbeThread" in line: print(line)
