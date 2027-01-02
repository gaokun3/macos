// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded native submissions, with IOSurface access restricted to the calling task.
#include "Submit.h"
#include "Timeline.h"
#include "kernel.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <IOSurface/IOSurface.h>
#include <os/log.h>
#include <unordered_map>
#include <vector>
#include <mach/mach_time.h>

#if defined(GKTM_SUBMIT) && defined(GKTM_EVENTS)
#define GKTM_SCHEDULER 1
#include "Scheduler.h"
#include "../native/GaokunPresentProof.h"
uint64_t gktmUpdate();
void gktmObserveDisplay();
#endif

namespace {
using namespace gktm;
struct Buffer {
    uint64_t handle=0, va=0, size=0;
    mach_vm_address_t cpu=0;
    uint32_t token=0;
    IOSurfaceRef surface=nullptr;
    bool imported=false;
    uint64_t retireAfter=0;
};
std::mutex lock;
std::unordered_map<uint64_t,Buffer> buffers;
std::map<uint64_t,uint64_t> vaIndex;
Profile client;
GpuPage status{};
Timelines timelines{status};
#ifndef GKTM_HOST
io_connect_t connection=0;
// Standalone low-level probes retain a blocking path.
#ifndef GKTM_SCHEDULER
struct BatchTimes {
    uint64_t since=0, send=0, wait=0, peak=0, n=0, over=0, imported=0;
    void add(uint64_t begin,uint64_t sent,uint64_t end,unsigned imports) {
        if(end<sent || sent<begin)return;
        if(!since)since=begin;
        send+=sent-begin;
        const auto elapsed=end-sent;
        wait+=elapsed;
        if(elapsed>peak)peak=elapsed;
        over+=elapsed>8333333;
        imported+=imports;
        if(++n==256){
            os_log(OS_LOG_DEFAULT,"GKTM batch n=256 wallUs=%{public}llu submitUs=%{public}llu waitUs=%{public}llu maxWaitUs=%{public}llu over=%{public}llu surfaces=%{public}llu",
                (end-since)/1000,send/1000,wait/1000,peak/1000,over,imported);
            *this={};
        }
    }
};
#endif
kern_return_t rpc(uint32_t op,const void* in,size_t n,void* out,size_t m) {
    size_t result=m;
    auto rc=IOConnectCallStructMethod(connection,op,in,n,out,out?&result:nullptr);
    if (!rc && result!=m) rc=kIOReturnBadMessageID;
    if (rc) {
        std::fprintf(stderr,"NativeAdreno %u returned %x\n",op,rc);
#ifdef GKTM_DESKTOP
        os_log_error(OS_LOG_DEFAULT,"GKTM native method %{public}u returned %{public}x",op,rc);
#endif
    }
    return rc;
}
#endif

bool dispose(const Buffer &b) {
#ifdef GKTM_HOST
    if(!b.imported)std::free(reinterpret_cast<void *>(b.cpu));
#else
    if (b.cpu && IOConnectUnmapMemory64(connection,b.token,mach_task_self(),b.cpu)) return false;
    if (b.token) {
        NativeAdrenoAbiBoCpuUnmap u{b.handle,b.token,0};
        if (rpc(NativeAdrenoMethodBoCpuUnmap,&u,sizeof u,nullptr,0)) return false;
    }
    NativeAdrenoAbiBoFree f{b.handle};
    if (rpc(NativeAdrenoMethodBoFree,&f,sizeof f,nullptr,0)) return false;
#endif
    if(b.surface)CFRelease(b.surface);
    client.release(b.va,b.size);
    return true;
}

#ifdef GKTM_SCHEDULER
struct Native {
    uint64_t sequence=0,submitted=0,overlaps=0,granted=0,requests=0;
    uint64_t sent=0,waited=0,done=0;
    bool compositor=false,canRequest=true;
    IOReturn submit(Packet &p,unsigned ahead) {
        const auto begin=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if(p.method==NativeAdrenoMethodSubmitManifestFlex) {
            // Scheduler order, not caller order. An event can delay a queue.
            auto seq=++sequence;
            std::memcpy(p.payload+offsetof(NativeAdrenoAbiSubmitManifestFlexHdr,manifest_seq),&seq,sizeof seq);
        }
        NativeAdrenoAbiSubmitReply reply{};
        std::atomic_thread_fence(std::memory_order_seq_cst);
        auto result=rpc(p.method,p.payload,p.bytes,&reply,sizeof reply);
        if(result || !reply.fence)return result?result:kIOReturnError;
        p.fence=reply.fence;
        if(compositor && canRequest && p.frame && gkproof::Writes::current(p.update,gktmUpdate(),
                                              clock_gettime_nsec_np(CLOCK_UPTIME_RAW))) {
            const gkproof::Request proof{p.fence,p.frame};
            uint32_t answer=0;
            ++requests;
            auto status=rpc(gkproof::method,&proof,sizeof proof,&answer,sizeof answer);
            if(status)canRequest=false; // unmatched kernels must not log once per frame
            p.granted=!status && answer==gkproof::granted;
            granted+=p.granted;
        }
        sent+=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-begin;
        ++submitted;
        overlaps+=ahead!=0;
        if(submitted%256==0)
            os_log(OS_LOG_DEFAULT,"GKTM pipeline n=%{public}llu ahead=%{public}llu query=%{public}llu grant=%{public}llu submitUs=%{public}llu",
                submitted,overlaps,requests,granted,sent/1000);
        return KERN_SUCCESS;
    }
    bool waitFence(const Packet &p) {
        NativeAdrenoAbiWaitFence wait{p.fence,500000000};
        auto begin=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto result=rpc(NativeAdrenoMethodWaitFence,&wait,sizeof wait,nullptr,0);
        if(result) {
            os_log_error(OS_LOG_DEFAULT,"GKTM fence %{public}llu failed %{public}x value=%{public}llu surfaces=%{public}u",
                         p.fence,result,p.job.value,p.imports);
            return false;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        waited+=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-begin;
        if(++done%256==0)
            os_log(OS_LOG_DEFAULT,"GKTM retired n=%{public}llu waitUs=%{public}llu",done,waited/1000);
        return true;
    }
    std::vector<uint64_t> deferred;
    bool collect(uint64_t oldest) {
        if(deferred.empty())return true;
        size_t keep=0;
        for(size_t k=0;k<deferred.size();++k) {
            const uint64_t h=deferred[k];
            auto i=buffers.find(h);
            if(i==buffers.end())continue;
            if(!i->second.retireAfter || i->second.retireAfter>=oldest) {
                deferred[keep++]=h;
                continue;
            }
            if(!dispose(i->second)) {
                for(size_t j=k;j<deferred.size();++j)deferred[keep++]=deferred[j];
                deferred.resize(keep);
                return false;
            }
            vaIndex.erase(i->second.va);
            buffers.erase(i);
        }
        deferred.resize(keep);
        return true;
    }
};
Native native;
Scheduler<Native> scheduler(lock,timelines,native);
#endif

// Only accept an IOSurface the process can look up or pages the Metal
// caller owns. Imported addresses are never eligible as command buffers.
kern_return_t importMemory(const GpuBoCreate &req,GpuBoCreated &out) {
    Buffer b;
    uintptr_t base=0;
    uint64_t bytes=req.bytes;
    if(req.flags || !req.object)return kIOReturnBadArgument;
    if(req.source==GpuBoSurface) {
        if(bytes || req.object>UINT32_MAX)return kIOReturnBadArgument;
        b.surface=IOSurfaceLookup(static_cast<IOSurfaceID>(req.object));
        if(!b.surface)return kIOReturnNotPermitted;
        base=reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(b.surface));
        bytes=IOSurfaceGetAllocSize(b.surface);
    } else if(req.source==GpuBoPages) {
        base=req.object;
    } else return kIOReturnUnsupported;
    b.imported=true;
    auto reject=[&](kern_return_t rc) {
        if(b.surface)CFRelease(b.surface);
        if(b.va)client.release(b.va,b.size);
        return rc;
    };
    if(!base || (base&4095) || !bytes || bytes>client.info.max_bo_bytes ||
        base>UINT64_MAX-4095 || bytes>UINT64_MAX-base-4095)return reject(kIOReturnBadArgument);
    b.size=(bytes+4095)&~uint64_t(4095);
    b.va=client.reserve(b.size);
    if(!b.va)return reject(kIOReturnNoSpace);
#ifdef GKTM_HOST
    b.handle=b.va;
#else
    NativeAdrenoAbiBoImport imp{base,b.size};
    NativeAdrenoAbiBoAllocReply made{};
    auto rc=rpc(NativeAdrenoMethodBoImport,&imp,sizeof imp,&made,sizeof made);
    if(rc || !made.handle)return reject(rc?rc:kIOReturnError);
    b.handle=made.handle;
    NativeAdrenoAbiBoMap map{b.handle,b.va,3,0,2,0};
    NativeAdrenoAbiBoMapReply mapped{};
    rc=rpc(NativeAdrenoMethodBoMap,&map,sizeof map,&mapped,sizeof mapped);
    if(rc || mapped.iova!=b.va){
        if(!dispose(b)){__atomic_store_n(&status.lost,1u,__ATOMIC_RELEASE);timelines.wake.notify_all();}
        return rc?rc:kIOReturnIOError;
    }
#endif
    buffers.emplace(b.handle,b);
    vaIndex.emplace(b.va,b.handle);
    out={b.handle,b.va,0,bytes};
    return KERN_SUCCESS;
}

kern_return_t create(const GpuBoCreate &req,GpuBoCreated &out) {
    if(req.source!=GpuBoNew)return importMemory(req,out);
    if (req.object ||
        req.flags & ~(GpuBoNoCpu | GpuBoGpuReadOnly | GpuBoCached | GpuBoUnbacked) ||
        ((req.flags & GpuBoCached) && !client.coherent)) return kIOReturnUnsupported;
    Buffer b;
    b.va=client.reserve(req.bytes);
    if (!b.va) return kIOReturnNoSpace;
    b.size=(req.bytes+16383)&~uint64_t(16383);
#ifdef GKTM_HOST
    b.handle=b.va;
    b.cpu=reinterpret_cast<uintptr_t>(std::aligned_alloc(16384,b.size));
    if (!b.cpu) {client.release(b.va,b.size);return kIOReturnNoMemory;}
    std::memset(reinterpret_cast<void*>(b.cpu),0,b.size);
#else
    NativeAdrenoAbiBoAlloc a{b.size,14,0};
    NativeAdrenoAbiBoAllocReply allocated{};
    if (rpc(NativeAdrenoMethodBoAlloc,&a,sizeof a,&allocated,sizeof allocated) || !allocated.handle) {client.release(b.va,b.size);return kIOReturnNoMemory;}
    b.handle=allocated.handle;
    auto fail=[&](){ if(!dispose(b)){__atomic_store_n(&status.lost,1u,__ATOMIC_RELEASE);timelines.wake.notify_all();} return kIOReturnIOError; };
    NativeAdrenoAbiBoMap m{b.handle,b.va,(req.flags & GpuBoGpuReadOnly)?1u:3u,
                            client.coherent?1u:0u,client.coherent?3u:2u,0};
    NativeAdrenoAbiBoMapReply mapped{};
    if (rpc(NativeAdrenoMethodBoMap,&m,sizeof m,&mapped,sizeof mapped) || mapped.iova!=b.va) return fail();
    if (!(req.flags & GpuBoNoCpu)) {
        NativeAdrenoAbiBoCpuMap map{b.handle};
        NativeAdrenoAbiBoCpuMapReply lease{};
        if (rpc(NativeAdrenoMethodBoCpuMap,&map,sizeof map,&lease,sizeof lease)) return fail();
        b.token=lease.token;
        mach_vm_size_t bytes=0;
        if (!b.token || lease.bytes!=b.size ||
            IOConnectMapMemory64(connection,b.token,mach_task_self(),&b.cpu,&bytes,kIOMapAnywhere) ||
            !b.cpu || bytes!=b.size) return fail();
    }
#endif
    buffers.emplace(b.handle,b);
    vaIndex.emplace(b.va,b.handle);
    out={b.handle,b.va,(req.flags & GpuBoNoCpu)?0:b.cpu,b.size};
    return KERN_SUCCESS;
}
}

namespace kernel {
bool connect(io_service_t accelerator) {
    NativeAdrenoAbiParams p{};
    NativeAdrenoAbiDeviceInfo d{};
#ifdef GKTM_HOST
    (void)accelerator;
    p={2,34,36,0x49,256ULL<<20};
    d={gktm::chip,4u<<20,0,gktm::trap,0x20000000,0xe0000000,16,6,1,4,1,0};
#else
    if (!accelerator || connection || IOServiceOpen(accelerator,mach_task_self(),0x4147,&connection)) return false;
    if (rpc(NativeAdrenoMethodQuery,nullptr,0,&p,sizeof p) ||
        rpc(NativeAdrenoMethodGetDeviceInfo,nullptr,0,&d,sizeof d)) return false;
#endif
    if (!client.init(p,d)) return false;
#if defined(GKTM_SCHEDULER) && defined(GKTM_DESKTOP)
    native.compositor=!std::strcmp(getprogname(),"WindowServer");
    if(native.compositor)gktmObserveDisplay();
#endif
    client.info.page=reinterpret_cast<uintptr_t>(&status);
    return true;
}
const GpuInfo &info(){return client.info;}
const GpuPage *page(){return &status;}

kern_return_t call(GpuMethod method,const void *in,size_t n,void *out,size_t m,bool partial) {
    std::unique_lock guard(lock);
    if ((n && !in) || (m && !out) || n>GpuMaxInput || status.lost) return kIOReturnBadArgument;
    if (method==GpuMethodBoCreate && n==sizeof(GpuBoCreate) && m==sizeof(GpuBoCreated))
        return create(*static_cast<const GpuBoCreate*>(in),*static_cast<GpuBoCreated*>(out));
    if (method==GpuMethodQueueCreate && !n && m==sizeof(GpuQueueCreated)) {
        uint32_t slot=0;
        const auto handle=timelines.make(true,0,slot);
        if (!handle)return kIOReturnNoResources;
        *static_cast<GpuQueueCreated*>(out)={handle,slot,slot+1};
        return KERN_SUCCESS;
    }
    if (method==GpuMethodEventCreate && n==sizeof(GpuEventCreate) && m==sizeof(GpuEventCreated)) {
        GpuEventCreate event{};
        std::memcpy(&event,in,n);
        if(event.zero || (event.port && event.initial))return kIOReturnBadArgument;
#ifndef GKTM_EVENTS
        if(event.port)return kIOReturnUnsupported;
#endif
        uint32_t slot=0;
        const auto handle=timelines.make(false,event.initial,slot);
        if(!handle)return kIOReturnNoResources;
#ifdef GKTM_EVENTS
        if(event.port) {
            if(!gktmOpenEvent(handle,event.port)){timelines.close(handle);return kIOReturnUnsupported;}
            timelines.entries[slot/2].shared=true;
            timelines.publish(slot,gktmEventValue(handle));
        }
#endif
        *static_cast<GpuEventCreated*>(out)={handle,slot,0};
        return KERN_SUCCESS;
    }
    // Back lazy objects eagerly. Keep is valid while we own the pinned pages.
    if (method==GpuMethodBoState && n==sizeof(GpuBoState) && m==n) {
        GpuBoState request{};
        std::memcpy(&request,in,n);
        auto it=buffers.find(request.handle);
        if(request.zero || it==buffers.end() || it->second.retireAfter || it->second.imported)return kIOReturnBadArgument;
        if(request.state!=GpuBoKeep)return kIOReturnUnsupported;
        std::memcpy(out,&request,m);
        return KERN_SUCCESS;
    }
    if (method==GpuMethodWait && !m)return timelines.wait(guard,in,n);
    if (method==GpuMethodEventSignal && n==sizeof(GpuPoint) && !m) {
        GpuPoint point{};
        std::memcpy(&point,in,n);
        return timelines.signal(point)?KERN_SUCCESS:kIOReturnBadArgument;
    }
    if (method==GpuMethodClose && n==sizeof(GpuHandle) && !m) {
        auto h=static_cast<const GpuHandle*>(in)->handle;
#ifdef GKTM_SCHEDULER
        if(scheduler.close(h))return KERN_SUCCESS;
#else
        if(timelines.close(h))return KERN_SUCCESS;
#endif
        auto it=buffers.find(h);
        if (it==buffers.end() || it->second.retireAfter) return kIOReturnBadArgument;
#ifdef GKTM_SCHEDULER
        // IBs can refer indirectly to any BO on this connection.
        if(scheduler.busy()){
            it->second.retireAfter=scheduler.newest();
            native.deferred.push_back(h);
            return KERN_SUCCESS;
        }
#endif
        if (!dispose(it->second)) {{__atomic_store_n(&status.lost,1u,__ATOMIC_RELEASE);timelines.wake.notify_all();}return kIOReturnIOError;}
        vaIndex.erase(it->second.va);
        buffers.erase(it);
        return KERN_SUCCESS;
    }
    if (method==GpuMethodSubmit && n>=sizeof(GpuSubmit) && m==sizeof(GpuSubmitted)) {
#ifdef GKTM_SCHEDULER
        if(!scheduler.room(guard))return kIOReturnNoResources;
#endif
        GpuSubmit header{};
        std::memcpy(&header,in,sizeof header);
        if (!timelines.isQueue(header.queue))return kIOReturnBadArgument;
        const auto queueId=header.queue;
        [[maybe_unused]] const auto slot=timelines.find(queueId);
        if(header.ibs>NativeAdrenoAbiMaxBuffers || (partial && (!header.ibs || header.signals)) ||
           n!=sizeof header+(size_t(header.ibs)+header.surfaces+header.waits+header.signals)*16)
            return kIOReturnBadArgument;
        const bool flex=useFlex(header);
        auto *raw=static_cast<const uint8_t*>(in);
        size_t ibEnd=sizeof header+header.ibs*sizeof(GpuIb);
        GpuPoint points[GpuMaxInput/sizeof(GpuPoint)]{};
        std::memcpy(points,raw+ibEnd+header.surfaces*sizeof(GpuSurfaceUse),
                    (header.waits+header.signals)*sizeof(GpuPoint));
#ifdef GKTM_SCHEDULER
        if(!header.ibs) {
            if(header.surfaces)return kIOReturnUnsupported;
            return scheduler.enqueue(guard,header,points,0,nullptr,0,0,
                                     *static_cast<GpuSubmitted*>(out),false);
        }
        // A non-final chunk must finish before the backend can expose
        // a refusal for a later chunk. Never wait here for a future signal
        // that needs this same submitting thread to make progress.
        if(partial && (!scheduler.canDrain(queueId) ||
           (header.waits && timelines.ready(points,header.waits,false)!=Timelines::Ready)))
            return kIOReturnNotReady;
        gkproof::Writes panel{};
        bool sharedWrite=false;
        const auto update=native.compositor?gktmUpdate():0;
#else
        if(timelines.ready(points,header.waits,false)!=Timelines::Ready)return kIOReturnNotReady;
        for(unsigned i=header.waits;i<header.waits+header.signals;i++)
            if(timelines.find(points[i].handle)<0 || timelines.isQueue(points[i].handle))return kIOReturnBadArgument;
        auto finish=[&] {
            for(unsigned i=header.waits;i<header.waits+header.signals;i++)timelines.signal(points[i]);
            auto completed=timelines.value(slot)+1;
            timelines.publish(slot,completed);
            static_cast<GpuSubmitted*>(out)->value=completed;
            return completed;
        };
        if(!header.ibs) {
            if(header.surfaces)return kIOReturnUnsupported;
            finish();return KERN_SUCCESS;
        }
#endif
        uint8_t privateIB[GpuMaxInput]{};
        const GpuSubmit reduced{queueId,header.ibs,0,0,0};
        std::memcpy(privateIB,&reduced,sizeof reduced);
        std::memcpy(privateIB+sizeof reduced,raw+sizeof header,ibEnd-sizeof reduced);
        NativeAdrenoAbiSubmit commands{};
        if (!translateIndexed(privateIB,ibEnd,queueId,buffers,vaIndex,commands)) return kIOReturnBadArgument;
        alignas(8) uint8_t manifest[NativeAdrenoAbiMaxManifestFlexWireBytes]{};
        auto *at=manifest;
        NativeAdrenoAbiSubmitManifestFlexHdr meta{};
        meta.buffer_count=commands.buffer_count;meta.access_count=header.surfaces;
        meta.manifest_flags=NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagHasCpuTags;
        static uint64_t seq=0;
        meta.manifest_seq=++seq;
        std::memcpy(at,&meta,sizeof meta);at+=sizeof meta;
        auto len=commands.buffer_count*sizeof(NativeAdrenoAbiSubmitBuffer);
        std::memcpy(at,commands.buffers,len);at+=len;
        for(unsigned i=0;i<header.surfaces;i++) {
            GpuSurfaceUse surface{};
            std::memcpy(&surface,raw+ibEnd+i*sizeof surface,sizeof surface);
            auto it=buffers.find(surface.bo);
            NativeAdrenoAbiSubmitAccess access{};
            if(it==buffers.end() || it->second.retireAfter || !it->second.imported ||
               !accessFor(surface,it->second.size,access))return kIOReturnBadArgument;
#ifdef GKTM_SCHEDULER
            const auto &b=it->second;
            if(b.surface && (surface.access&GpuSurfaceWrite)){
                sharedWrite=true;
                const bool exact=gkproof::exact(IOSurfaceGetPixelFormat(b.surface),IOSurfaceGetWidth(b.surface),
                    IOSurfaceGetHeight(b.surface),IOSurfaceGetBytesPerRow(b.surface),b.va,IOSurfaceGetAllocSize(b.surface));
                panel.note(exact?b.va:0,update);
            }
#endif
            if(flex){
                std::memcpy(at,&access,sizeof access);
                at+=sizeof access;
            }
        }
        for (unsigned i=0;i<commands.buffer_count;++i){
            const auto &ib=commands.buffers[i];
            const auto &bo=buffers.at(ib.handle);
            if(bo.retireAfter || bo.imported)return kIOReturnBadArgument;
            auto *words=reinterpret_cast<const uint32_t *>(bo.cpu+(ib.iova-bo.va));
            if(!validStream(words,ib.bytes/4)){
                std::fprintf(stderr,"Unsupported or malformed A6XX command stream\n");
                return kIOReturnBadArgument;
            }
        }
#ifndef GKTM_DESKTOP
        std::printf("Validated %u IB(s) for private queue\n",commands.buffer_count);
#endif
#ifdef GKTM_HOST
        // The host has no GPU. Do not generate a fake fence or a successful job.
        std::puts("PASS record-only, no submission or fence");
        std::fflush(stdout);
        std::_Exit(0);
#elif defined(GKTM_SCHEDULER)
        // Every packet carries the original, unsplit import list.
        if(flex) {
            meta.manifest_flags|=NativeAdrenoManifestFlagComplete;
            std::memcpy(manifest,&meta,sizeof meta);
        }
        return scheduler.enqueue(guard,header,points,
            flex?NativeAdrenoMethodSubmitManifestFlex:NativeAdrenoMethodSubmit,
            flex?static_cast<const void*>(manifest):static_cast<const void*>(&commands),
            flex?size_t(at-manifest):sizeof commands,
            partial || !flex || header.waits || header.signals ? 0 : panel.target(),*static_cast<GpuSubmitted*>(out),
            partial || (native.compositor && sharedWrite),update);
#elif defined(GKTM_SUBMIT)
        NativeAdrenoAbiSubmitReply reply{};
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const auto begin=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto rc=flex ?
            rpc(NativeAdrenoMethodSubmitManifestFlex,manifest,size_t(at-manifest),&reply,sizeof reply) :
            rpc(NativeAdrenoMethodSubmit,&commands,sizeof commands,&reply,sizeof reply);
        if (rc || !reply.fence) {
            std::fprintf(stderr,"Submission refused\n");
            return rc ? rc : kIOReturnError;
        }
        NativeAdrenoAbiWaitFence wait{reply.fence,500000000};
        const auto sent=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto waitResult=rpc(NativeAdrenoMethodWaitFence,&wait,sizeof wait,nullptr,0);
        if (waitResult) {
            // No explicit BO teardown on an ambiguous completion. Kernel owns client cleanup.
            std::fprintf(stderr,"Fence failed, stopping submissions\n");
#ifdef GKTM_DESKTOP
            unsigned ops[128]={},dwords=0;
            for(unsigned i=0;i<commands.buffer_count;i++) {
                const auto &ib=commands.buffers[i];
                const auto &b=buffers.at(ib.handle);
                const auto *p=reinterpret_cast<const uint32_t*>(b.cpu+ib.iova-b.va);
                dwords+=ib.bytes/4;
                for(size_t pos=0;pos<ib.bytes/4;) {
                    const uint32_t w=p[pos++];
                    if((w>>28)==7)++ops[(w>>16)&127];
                    pos+=w&((w>>28)==7?0x3fff:127);
                }
            }
            os_log_error(OS_LOG_DEFAULT,"GKTM IB totals words=%{public}u draw=%{public}u compute=%{public}u blit=%{public}u nested=%{public}u events=%{public}u",
                         dwords,ops[0x38]+ops[0x22]+ops[0x28]+ops[0x29]+ops[0x2a],
                         ops[0x33]+ops[0x41],ops[0x2c],ops[0x3f]+ops[0x57],ops[0x46]);
            os_log_error(OS_LOG_DEFAULT,"GKTM fence %{public}llu failed %{public}x, seq=%{public}llu ibs=%{public}u surfaces=%{public}u waits=%{public}u signals=%{public}u",
                         reply.fence,waitResult,seq,unsigned(header.ibs),unsigned(header.surfaces),unsigned(header.waits),unsigned(header.signals));
            // Surface the device loss to Metal. No more submissions, no fake fence,
            // and no release of memory that can still be in use by the GPU.
            __atomic_store_n(&status.lost,1u,__ATOMIC_RELEASE);
            timelines.wake.notify_all();
            return waitResult;
#else
            std::_Exit(22);
#endif
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        static BatchTimes timings;
        timings.add(begin,sent,clock_gettime_nsec_np(CLOCK_UPTIME_RAW),header.surfaces);
        auto completed=finish();
#ifndef GKTM_DESKTOP
        std::printf("GPU completed fence=%llu, Turnip queue value=%llu\n",reply.fence,completed);
#else
        static bool seen=false;
        if (!seen && header.surfaces) {
            seen=true;
            os_log(OS_LOG_DEFAULT,"GKTM first surface submission completed");
        }
#endif
        return KERN_SUCCESS;
#else
        return kIOReturnUnsupported;
#endif
    }
    std::fprintf(stderr,"Unsupported TurnipMetal method %u (%zu/%zu)\n",unsigned(method),n,m);
    return kIOReturnUnsupported;
}

bool shutdown() {
    std::unique_lock guard(lock);
#ifdef GKTM_SCHEDULER
    if(scheduler.busy())return false;
#endif
    if (timelines.busy() || status.lost) return false;
    for (const auto &b:buffers) if(!dispose(b.second)) return false;
    buffers.clear();
    vaIndex.clear();
#ifdef GKTM_SCHEDULER
    native.deferred.clear();
#endif
#ifndef GKTM_HOST
    if (IOServiceClose(connection)) return false;
    connection=0;
#endif
    return true;
}
}
