#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test the real VT host and Gen1 driver against QcomIris's stub guest/kernel."""
import argparse
import subprocess as sp
import sys
from pathlib import Path
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/"tools/_lib"))
from iris_decode import kit, edit
import iris
import iris_decode
import iris_vt


def firmware_client(avc=False):
    """Keep the pinned guest and simulated IOKit. Replace only Gen2 device traffic."""
    s = kit("tests/vthost_host.cpp")
    s = s.replace('#include "QcomIrisHfi.h"', '#include "GaokunIrisLive.h"\n#include "iris_hfi_gen1_defines.h"')
    s = s.replace("static uint32_t gNextIova = 0x20000000u;", "static uint32_t gNextIova = 0x26000000u;")
    # Retain the test's H.264 and HEVC headers, heap-backed surface
    # handling, asynchronous worker, transport and teardown checks.
    s = (s[:s.index("static void fwDeliver(")] +
         s[s.index("static const uint8_t kH264Sps"):s.index("static void fwProcessPending")] +
         '#include "iris_vt_mock.inc"\n'+s[s.index("/* ---- Simulated guest"):])
    s = edit(s, "static IOLock gDeviceLock;", "#define gDeviceLock (*QcomIrisDeviceLock())")
    s = edit(s, "static struct qcom_iris_core gCore;", "#define gCore (*QcomIrisDeviceCore())")
    s = (s[:s.index("/* ---- Direct iris-encoder")] +
         s[s.index("/* ---- Full VtHost decode"):s.index("/* ---- Full VtHost encode")] +
         s[s.index("int main(void)"):])
    begin = s.index("/* Inspect firmware session invariants")
    s = s[:s.index('        if (codec == cc("av01")) {',begin)]+s[s.index("        IOLockUnlock(&gDeviceLock);",begin):]
    s = s.replace("    testDirectIrisEncoder();", "")
    s = edit(s, '        int v = 0;\n        memcpy(ptr, &v, 4);',
                '        int v = testFault==2 || testFault==3;\n        memcpy(ptr, &v, 4);')
    s = edit(s, '            if (h.type == cc("Dbuf") && (h.flags & FlagHostRequest)) {', '''
            if (h.type == cc("Dfub")) {
                Param ids;
                CHECK(param(bytes,size,cc(",uu+"),ids) && ids.size && !(ids.size%16));
                returnedSurfaces+=ids.size/16;
            }
            if (h.type == cc("Dbuf") && (h.flags & FlagHostRequest)) {''')
    s = edit(s, '    g.waitCondition([&] { return g.demtCount >= 1; });', '''
    if (testFault) {
        g.waitCondition([&] {return g.demtCount + g.demtDropCount > 0;});
        waitForFailedSession();
        CHECK(g.demtCount==(testFault==3) && g.demtDropCount==(testFault!=3));
        CHECK(returnedSurfaces+g.demtCount==g.dbufCount);
        g.sendSimple(cc("-dec"),uuid);
        return;
    }
    g.waitCondition([&] { return g.demtCount >= 1; });''')
    # Match Gen1's 128-byte NV12 stride for direct-mode fault injection.
    s = edit(s, 'const uint32_t stride = ((w * bpp) + 255u) & ~255u;',
                'const uint32_t stride = bpp==1 ? (w+127u)&~127u : (w*2+255u)&~255u;')
    # Use the upstream VP9 descriptors and raw frame fixtures. Resize
    # from 1080p like AVC/HEVC. Gen1 has no Gen2 NOSHOW injection.
    vp9 = s[s.index("    /* 2b. VP9 Decode"):s.index("    /* 2c. H.264 Decode")]
    vp9 = vp9.replace("1280, 720", "1920, 1080").replace("vp9Inter, true", "vp9Inter, false")
    vp9 = vp9.replace(" + NOSHOW recycle", "").replace(", NOSHOW recycle", "")
    i = s.index("    g.host = vt_host_client_open")
    s = (s[:s.index("    CHECK(g.host != nullptr);",i)]+"    CHECK(g.host!=nullptr);\n" +
         s[s.index("    /* 2c. H.264 Decode"):s.index("    /* 3a. H.264 Encode")] + "    if (!offerVp9) continue;\n" + vp9 + """
    vt_host_client_close(g.host);
    if (testFault) {
        CHECK(gIovaMap.empty() && gFwSessions.empty());
        destroyAllSurfaces();
        puts("PASS injected DMA sync failure, stream retirement and guest surface return");
        return 0;
    }
    const unsigned formats=offerVp9 ? 5 : offerHevc ? 3 : 1;
    CHECK(reconfigured==formats && resizedPools==formats);
    waitForRelease(formats);
    CHECK(gIovaMap.empty() && gFwSessions.empty());
    CHECK(vt_host_errors==0);
    puts("PASS simulated device, Gen1 session, IrisMedia, VT host, IOSurface events and cleanup");
}
""")
    s = s.replace("hvcC, HFI_PROP_TIER preserved", "hvcC").replace("static bool gNextLargeEnc = false;", "")
    s = edit(s, '            if (h.type == cc("Epba")) {', '''            if (h.type == cc("Dpba") && reconfigured.load()>resizedPools.load()) {
                self->poolWidth=1280;
                self->poolHeight=720;
                ++resizedPools;
            }
            if (h.type == cc("Epba")) {''')
    begin = s.index("    /* 2c. H.264 Decode")
    end = s.index("    vt_host_client_close(g.host);",begin)
    s = (s[:begin] + "    for (changeSize=0;changeSize<=1;++changeSize) {\n" +
         s[begin:end] + "    }\n" + s[end:])
    s = edit(s, '    sendDfrm(2, frame2);',
             '    resizeNext=changeSize;\n    sendDfrm(2, frame2);')
    s = edit(s, '    /* 2d. HEVC Decode', '    if (testFault) break;\n    if (!offerHevc) continue;\n    /* 2d. HEVC Decode')
    s = edit(s, 'int main(void) {', '''int main(int argc,char **argv) {
    using namespace gaokun::video::runtime;
    gk_test_vt_lifecycle();
    offerHevc=argc==1 || !strcmp(argv[1],"default");
    offerVp9=argc==1;
    if (argc>1 && argv[1][0]>='1' && argv[1][0]<='4') testFault=argv[1][0]-'0';
    record(13,0,12);
    if (offerHevc) {record(14,0,12);record(15,0,12);}
    if (offerHevc) CHECK(!publishAtBoot(offerVp9));
    else CHECK(!publish());''')
    s = edit(s, "#include <atomic>", "#include <atomic>\n#include <thread>\n#include <chrono>")
    if avc:
        s='#include "GaokunRtWire.h"\n'+s
        s=encoder_guest(s,kit("tests/vthost_host.cpp"))
    return edit(s, "    CHECK(vt_host_available());", "    testCloseAndCapabilities();\n    CHECK(vt_host_available());")


def encoder_guest(client, upstream):
    """Replay the real QcomIris guest writer over the Gen1 mock rings."""
    start=upstream.index("static void testVtEncode(")
    body=upstream[start:upstream.index("    /* Check firmware got aligned stride",start)]
    body=body.replace("gNextLargeEnc = false;","")
    for codec in ("avc","hevc"):
        old="com.unixnu.videoencoder.iris."+codec
        new="com.apple.videotoolbox.videoencoder.ave."+codec
        body=edit(body,f'"{old}"), {len(old)}',f'"{new}"), {len(new)}')
    body=edit(body,'"HEVC_Main10_AutoLevel"','"HEVC_Main_AutoLevel"')
    body=body.replace("uint32_t finishFourcc)","uint32_t finishFourcc, bool full)")
    body+=upstream[upstream.index("    /* Create initial NV12 source surface",start):upstream.index("    /* Frame 1: IDR",start)].replace(
        'isHevc ? cc("420f")', 'full ? cc("420f")').replace('cc(",prp")','cc(",fpr")')
    body=edit(body,'prp.string("ForceKeyFrame")',
              'prp.string(full?"ForceKeyFrame":"EncoderForceKeyframe")')
    # Request the actual reference-buffer protocol on half of the
    # sessions. Plain sessions must not acquire any RT-only payloads.
    body=edit(body,'auto sendEsetStr = [&](const char *k, const char *v) {',
              'auto sendEsetStr = [&](const char *k, const char *v, int want=0) {')
    offset=body.index('auto sendEsetStr')
    end=body.index('auto sendEsetBool',offset)
    body=body[:offset]+edit(body[offset:end],'err == 0);','err == want);')+body[end:]
    body=edit(body,'    /* esta */',"""
    if (isHevc) {
        sendEsetStr("ProfileLevel","HEVC_Main444_AutoLevel",-12902);
        sendEsetStr("ProfileLevel","HEVC_Main10_AutoLevel",-12902);
    }
    if (full) {
        Plist pk,pv;
        const int nk=pk.string("DPBRequirements");
        const int key=pv.string("NumberOfFrames"),val=pv.integer(4);
        int opts=pv.dict(&key,&val,1);
        uint8_t text[512];
        const auto req=g.nextReq++;
        Writer wr(text,sizeof text);
        wr.header(cc("eset"),FlagRequest,uuid,req);
        wr.plist(cc(",key"),pk,nk);
        wr.plist(cc(",val"),pv,opts);
        CHECK(!vt_host_message(g.host,text,wr.size(),nullptr,0));
        auto rep=g.waitReply(cc("eset"),req);
        int32_t error=-1;
        CHECK(paramS32(rep.raw.data(),uint32_t(rep.raw.size()),cc(",err"),error) && !error);
    }
    /* esta */""")
    body=edit(body,'        if (forceKey) {',"""        if (full) {
            Plist p;
            const int fk[]={p.string("FrameNumber"),p.string("ReferenceType")};
            const int fv[]={p.integer(fid-1),p.integer(1)};
            const int entry=p.dict(fk,fv,2);
            const int refs=p.array(&entry,1);
            const int key=p.string("DPBReferenceFrames");
            const int ks[]={p.string("AttachDPB"),p.string("UserFrameType"),p.string("SetDPB")};
            const int vs[]={p.boolean(true),p.integer(forceKey?3:1),p.dict(&key,&refs,1)};
            int dict=p.dict(ks,vs,fid==2?3:2);
            uint8_t array[1024];
            uint32_t length=p.write(dict,array,sizeof array);
            CHECK(length);
            appendRawPara(msg,cc(",fpr"),cc("=pls"),array,length);
        } else if (forceKey) {""")
    body+="""
    if (testFault==7) {
        sendEfrm(1,500,true);
        g.waitCondition([&]{return g.eemtCount>=1;});
        sendEfrm(2,500,false);
        // Neither Eemt is acknowledged. Keep the guest alive until the
        // worker has released the media session. Close must not repeat END.
        for (int j=0;j<500 && __atomic_load_n(&gk_avc_stats[GkAvcClosed],__ATOMIC_ACQUIRE)==0;++j)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        CHECK(__atomic_load_n(&gk_avc_stats[GkAvcClosed],__ATOMIC_ACQUIRE)==1);
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.empty() && gIovaMap.empty() && !gk_avc_stats[GkAvcSlots]);
        IOLockUnlock(&gDeviceLock);
        return;
    } else if (testFault==6) {
        for (int fid=1;fid<=90;fid++) sendEfrm(fid,500,false);
        g.waitCondition([&]{return g.eemtCount>=90;});
        CHECK(!g.lastEemtErr && g.efdsCount==1 && g.eemtCount==90);
    } else if (testFault==5) {
        sendEfrm(1,500,false);
        g.waitCondition([&]{ return g.eemtCount>=1; });
        CHECK(g.lastEemtErr==-12911 && testFailure && g.lastEemtSbuf.empty());
        sendEfrmExpect(2,500,false,-12911);
        IOLockLock(&gDeviceLock);
        CHECK(gFwSessions.size()==1 && gFwSessions.begin()->second.freeOutputs.size()==5);
        IOLockUnlock(&gDeviceLock);
    } else {
    for (int fid=1;fid<=3;fid++) {
        if (fid==2) {
            sendEsetInt("MaxKeyFrameIntervalDuration",1);
            sendEsetInt("MaxKeyFrameInterval",180);
        }
        sendEfrm(fid,500,fid==3);
        g.waitCondition([&]{ return g.eemtCount >= (unsigned)fid; });
        CHECK(!g.lastEemtErr && g.efdsCount==1);
        CHECK(containsBytes(g.lastEemtSbuf,reinterpret_cast<const uint8_t *>("DecodedPictureBuffer"),20)==full);
        CHECK(containsBytes(g.lastEemtSbuf,reinterpret_cast<const uint8_t *>("SWRCMetaData"),12)==full);
        const uint8_t pad[]={0,0,4,0,uint8_t(isHevc?0x4c:0x0c)};
        CHECK(containsBytes(g.lastEemtSbuf,pad,sizeof pad)==full);
        CHECK(containsBytes(g.lastEemtSbuf,reinterpret_cast<const uint8_t *>("NotSync"),7)==(fid==2));
    }
    IOLockLock(&gDeviceLock);
    CHECK(gFwSessions.size()==1);
    const auto &fw=gFwSessions.begin()->second;
    CHECK(fw.encoder && fw.sawGop==60 && fw.sawBitrate==(isHevc ? 12000000u : 8000000u));
    CHECK(fw.signalColorInfoCount==1 && fw.sawSignalColorInfo==unsigned(full));
    CHECK(fw.syncFrameRequests==1 && fw.encodedFrames==3);
    IOLockUnlock(&gDeviceLock);
    }
"""
    finish=upstream[upstream.index("    /* Drain with efin",start):upstream.index("int main(void)",start)]
    body+=finish.replace("&& err == 0);","&& err == (testFault==5 ? -12911 : 0));",1)
    client=edit(client,'if (needReply) {','if (needReply && !(testFault==7 && h.type==cc("Eemt"))) {')
    client=client.replace("int main(int argc",body+"int main(int argc")
    client=client.replace("if (it->second.requirePort) return kIOReturnNotPermitted;",
                          "if (it->second.requirePort) return id==500 ? kIOReturnBadArgument : kIOReturnNotPermitted;")
    return edit(client,"    CHECK(g.host!=nullptr);","""
    CHECK(g.host!=nullptr);
    if (argc>1 && !strcmp(argv[1],"no-reply")) {
        testFault=7;
        testVtEncode(g,cc("hvc1"),2560,400,cc("efin"),true);
        vt_host_client_close(g.host);
        CHECK(vt_host_error_stage==83 && vt_host_errors==1 && gk_avc_stats[GkAvcErrors]==1);
        CHECK(gk_avc_stats[GkAvcClosed]==1 && gFwSessions.empty() && gIovaMap.empty());
        CHECK(!gk_avc_stats[GkAvcSlots] && g.eemtCount==2);
        puts("PASS lost Eemt reply releases encoder, DMA and ARP before guest close");
        return 0;
    }
    if (argc>1 && !strcmp(argv[1],"encode-pressure")) {
        testFault=6;
        testVtEncode(g,cc("hvc1"),512,256,cc("efin"),false);
        vt_host_client_close(g.host);
        CHECK(!vt_host_errors && gk_avc_stats[GkEncThrottled]>0 && gk_avc_stats[GkEncHevc]==90);
        CHECK(gFwSessions.empty() && gIovaMap.empty() && !gk_avc_stats[GkAvcSlots]);
        puts("PASS HEVC burst, delayed efrm replies, ring wrap, idle cleanup");
        return 0;
    }
    if (argc>1 && !strcmp(argv[1],"encode-sync-fail")) {
        testFault=5;
        testVtEncode(g,cc("avc1"),1280,720,cc("efin"),false);
        vt_host_client_close(g.host);
        CHECK(vt_host_errors==1 && vt_host_error_stage==88 && gk_avc_stats[GkAvcErrors]==1);
        CHECK(gFwSessions.empty() && gIovaMap.empty() && !gk_avc_stats[GkAvcSlots]);
        puts("PASS AVC CAPTURE sync failure, error callback, no requeue, teardown");
        return 0;
    }
    if (argc>1 && !strcmp(argv[1],"encode")) {
        testVtEncode(g,cc("avc1"),1280,720,cc("efin"),false);
        testVtEncode(g,cc("avc1"),512,256,cc("ecfr"),true);
        testVtEncode(g,cc("hvc1"),1920,1080,cc("efin"),false);
        testVtEncode(g,cc("hvc1"),2560,400,cc("ecfr"),true);
        CHECK(gk_avc_stats[GkEncH264]==6 && gk_avc_stats[GkEncHevc]==6);
        vt_host_client_close(g.host);
        CHECK(gk_avc_stats[GkAvcSubmitted]==12 && gk_avc_stats[GkAvcCoded]==12 && !gk_avc_stats[GkAvcSlots]);
        CHECK(gk_avc_stats[GkAvcOptions]==8 && gk_avc_stats[GkAvcForced]==4 && gk_avc_stats[GkAvcSync]==4);
        CHECK(!vt_host_errors && gFwSessions.empty() && gIovaMap.empty());
        CHECK(gk_avc_stats[GkRtRequirements]==2 && gk_avc_stats[GkRtAttach]==6);
        CHECK(gk_avc_stats[GkRtOutput]==6 && gk_avc_stats[GkRtSet]==2 && gk_avc_stats[GkRtProfileRefused]==4);
        {
            CHECK(gk_avc_stats[GkRtQuality]==1);
            static_assert(gkrt::wideStrip(3840,544) && gkrt::wideStrip(2560,400));
            static_assert(!gkrt::wideStrip(1920,1080) && !gkrt::wideStrip(3840,2160));
            auto dpb=new gkrt::Timeline{};
            gkrt::Frame f{};
            f.mark=true;
            dpb->completed(f,true,0,30);
            f.clear();
            dpb->completed(f,false,1,30);
            dpb->completed(f,false,2,30);
            auto &d=dpb->current;
            CHECK(d.count==3 && d.entries[1].frameNumber==1 && d.entries[1].referenceType==2);
            f.nRefs=1; f.ref[0]=1;
            CHECK(dpb->refresh(f));
            f.ref[0]=3;
            CHECK(!dpb->refresh(f));
            f.mark=true; f.replaces=1;
            dpb->completed(f,false,3,30);
            CHECK(d.count==3 && d.entries[1].frameNumber==3 && d.entries[2].frameNumber==2);
            f.clear(); f.hasRefs=true;
            f.refs.count=1; f.refs.entries[0].frameNumber=3;
            dpb->completed(f,false,4,30);
            CHECK(d.count==2 && d.entries[1].frameNumber==3);
            f.clear(); f.nonRef=true;
            dpb->completed(f,false,5,30);
            f.nRefs=1; f.ref[0]=5;
            CHECK(dpb->refresh(f));
            dpb->completed(f,true,6,30);
            CHECK(d.count==1 && d.frameNumberFromIdr==0);
            // Six slots. At POC 6 VCP retains 0,2,3,4,5 and discards
            // 1, so blind FIFO eviction would return the wrong history.
            d.maxEntries=6;
            for (int j=0;j<6;++j) {
                f.clear(); f.ordered=true; f.order=uint32_t(j);
                dpb->completed(f,!j,j,30);
            }
            gkrt::Plist p;
            int steps[]={p.integer(0),p.integer(0),p.integer(0),p.integer(0),p.integer(1)};
            int dk[]={p.string("NumNegativePics"),p.string("DeltaPOCS0Minus1")};
            int dv[]={p.integer(5),p.array(steps,5)};
            int rk=p.string("RPSData"),rv=p.dict(dk,dv,2);
            int fk[]={p.string("POCLsb"),p.string("RPSInfo")};
            int fv[]={p.integer(6),p.dict(&rk,&rv,1)};
            uint8_t wire[1024];
            auto len=p.write(p.dict(fk,fv,2),wire,sizeof wire);
            f.clear();
            CHECK(len && f.parse(wire,len) && f.count==5);
            dpb->completed(f,false,6,30);
            CHECK(d.count==6 && d.entries[5].order==0 && d.entries[4].order==2);
            delete dpb;
        }
        puts("PASS RTVC reference metadata, ordinary sessions without padding, unsupported profiles rejected");
        puts("PASS end-to-end simulated VT AVC/HEVC, both ranges, force keyframe, opaque port and clean close");
        return 0;
    }""")


def run(work, *, tsan=False, avc=False):
    native = ROOT/"board/gaokun3/native"
    vt = iris_vt.stage(work,avc=avc)
    if avc:
        # Hold the simulated consumer until the first deferred frame,
        # independent of OS scheduling. Exercise the actual reply path.
        host=vt/"VtHost.cpp"
        head="bool feedFrame(Session *s) {"
        host.write_text(edit(host.read_text(),head,head+
             "\n    if (testFault==6 && s->frameHead<9) return false;"))
    # Test the production vpcC parser in its own translation unit.
    with (vt/"VtHost.cpp").open("a") as out:
        out.write("""
bool testVp9Description(const uint8_t *data,uint32_t bytes) {
    return decodableFormat({vtwire::cc("vp09"),1920,1080,data,bytes});
}
""")
    for name in ("kern/thread.h", "pexpert/pexpert.h", "libkern/c++/OSString.h", *(
            "IOKit/"+h+".h" for h in ("IOBufferMemoryDescriptor","IOKitKeys","IOLib","IOLocks",
                                        "IOMemoryDescriptor","IOService","IOUserClient"))):
        p = vt/"stub"/name
        p.parent.mkdir(exist_ok=True, parents=True)
        stub = kit("tests/vt-stub/"+name)
        if avc and name=="IOKit/IOLib.h":
            stub+='\n#define kIOReturnNotReady ((IOReturn)0xe00002d8u)\n'
        if name == "IOKit/IOLocks.h":
            if avc:
                stub=edit(stub,'static inline void IOLockLock(',
                          'static inline bool IOLockTryLock(IOLock *l) { vt_stub_lock_init(l); return pthread_mutex_trylock(&l->mu)==0; }\nstatic inline void IOLockLock(')
            stub = edit(stub, 'static inline int IOLockSleep(IOLock *l, void *, int) {',
                        'extern "C" void observeIrisSleep();\nstatic inline int IOLockSleep(IOLock *l, void *, int) {\n    observeIrisSleep();')
        if name == "IOKit/IOMemoryDescriptor.h":
            stub = edit(stub, "class IOMemoryDescriptor {", """
inline int testFault;
inline bool testSyncedPicture, testFailure;
inline unsigned returnedSurfaces;
class IOMemoryDescriptor {""")
            stub = edit(stub, "int performOperation(int, uint64_t, uint64_t bytes) { ++flushes; flushed += bytes; return 0; }",
                        """int performOperation(int, uint64_t offset, uint64_t bytes) {
        if (testFault && !testFailure) {
            const bool output = length >= 3*1024*1000 && offset==(1u<<20);
            const bool read = output && flushed>=length;
            if (((testFault==1 || testFault==5) && !offset && bytes<1024) ||
                (testFault==2 && read && !ownsBacking) ||
                (testFault==3 && output && !ownsBacking && !read && testSyncedPicture) ||
                (testFault==4 && read && ownsBacking)) {
                testFailure=true;
                return -1;
            }
            if (read) testSyncedPicture=true;
        }
        ++flushes; flushed+=bytes;
        return 0;
    }""")
            stub = edit(stub, "IOReturn prepare() { return kIOReturnSuccess; }",
                        "unsigned prepared=0; IOReturn prepare(unsigned=0) { ++prepared; return kIOReturnSuccess; }")
            stub = edit(stub, "IOReturn complete() { return kIOReturnSuccess; }",
                        "IOReturn complete(unsigned=0) { if (!prepared) abort(); --prepared; return kIOReturnSuccess; }")
        p.write_text(stub)
    for name in ("kern/clock.h", "mach/mach_time.h","kern/task.h"):
        p = vt/"stub"/name
        p.parent.mkdir(exist_ok=True, parents=True)
        p.write_text("#include <IOKit/IOLib.h>\n")
    (vt/"stub/GaokunPinnedDma.h").write_text("""
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#define IOMallocType(T) static_cast<T *>(calloc(1,sizeof(T)))
#define IOFreeType(ptr,T) free(ptr)
#define kIOMapWriteCombineCache 0x1000
#define kIOMemoryMapperNone 0x2000
#define thread_set_thread_name(t,n) ((void)0)
#ifndef PAGE_SIZE
#define PAGE_SIZE 16384
#endif
namespace gaokun {
struct PinnedDma {
    static bool verifyPages(IOBufferMemoryDescriptor *m,uint64_t n,unsigned,bool wc,unsigned &,unsigned &) {
        return m && m->prepared && m->getLength()>=n && wc;
    }
};
}
""")
    with (vt/"VtHost.cpp").open("a") as host:
        host.write('\n#include "iris_vt_lifecycle.inc"\n')
    (vt/"client.cpp").write_text('extern "C" void gk_test_vt_lifecycle();\n'+firmware_client(avc))
    iris.common(work)
    iris.gen1(work)
    vcc_c = iris.clocks(work)
    sources = iris_decode.stage(work)+[native/"GaokunVideoPackets.c", work/"IrisQueues.c",
                                        work/"IrisVpu.c", vcc_c, vt/"IrisSessionBase.c",
                                        native/"iris/GaokunIrisSession.cpp"]
    sanitizer = "thread" if tsan else "address,undefined"
    flags = ["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             "-Wno-unused-function", f"-fsanitize={sanitizer}", "-fno-sanitize-recover=all",
             "-DQCOM_IRIS_HEAP_TABLES=1", "-I", vt/"stub", "-I", vt, "-I", native/"iris",
             "-I", work, "-I", native, "-I", ROOT/"tests"]
    if avc:
        import iris_encode
        flags += ["-DGK3_IRIS_AVC=1", "-DGK3_IRIS_VT=1", "-DQCOM_IRIS_ENABLE_ENCODER=1"]
        sources += iris_encode.picture(work/"iris-avc",live=True)
        sources += [ROOT/"tests/iris_avc_stub.cpp"]
    objs = []
    for src in sources:
        obj = vt/(src.stem+".o")
        cc = ["clang","-std=gnu11"] if src.suffix==".c" else ["clang++","-std=gnu++20"]
        sp.run(["xcrun", *cc,*flags,"-c",src,"-o",obj],check=True)
        objs.append(obj)
    for name, files in (("session",[ROOT/"tests/iris_session_host.cpp"]),
                        ("runtime",[ROOT/"tests/iris_runtime_host.cpp"]),
                        ("host",[vt/"IrisMedia.cpp",vt/"VtHost.cpp",vt/"client.cpp",
                                 native/"iris/GaokunIrisRuntime.cpp"])):
        sp.run(["xcrun","clang++","-std=gnu++20",*flags,*files,*objs,"-pthread","-o",vt/name],check=True)
        if name=="runtime":
            sp.run([vt/name,"boot"],check=True,timeout=45)
            for case in ("flush","no-proof"):
                sp.run([vt/name,case],check=True,timeout=45)
            sp.run([vt/name,"thermal"],check=True,timeout=45)
            sp.run([vt/name,"rate-fault"],check=True,timeout=45)
            sp.run([vt/name,"pll-lock"],check=True,timeout=45)
        if name=="host":
            if avc:
                for case in ("encode","encode-sync-fail","encode-pressure","no-reply"):
                    sp.run([vt/name,case],check=True,timeout=45)
            for mode in ("avc-only","default","1","2","3","4"):
                sp.run([vt/name,mode],check=True,timeout=45)
        sp.run([vt/name],check=True,timeout=45)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tsan", action="store_true", help="run a separate ThreadSanitizer pass")
    parser.add_argument("--avc",action="store_true")
    opts = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=ROOT/".build") as tmp:
        run(Path(tmp), tsan=opts.tsan,avc=opts.avc)
