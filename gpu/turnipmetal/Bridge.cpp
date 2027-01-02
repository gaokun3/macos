// SPDX-License-Identifier: BSD-2-Clause-Patent
// One process, one offscreen queue, owned memory only. No IOSurface imports,
// kernel patches, special entitlements or access to the compositor.
#include "Submit.h"
#include "kernel.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <mach/mach_time.h>

namespace {
using namespace gktm;
struct Buffer {
    uint64_t handle=0, va=0, size=0;
    mach_vm_address_t cpu=0;
    uint32_t token=0;
};
std::mutex lock;
std::unordered_map<uint64_t,Buffer> buffers;
Profile client;
GpuPage status{};
bool queue=false;
constexpr uint64_t queueId=UINT64_MAX;
#ifndef GKTM_HOST
io_connect_t connection=0;
kern_return_t rpc(uint32_t op,const void* in,size_t n,void* out,size_t m) {
    size_t result=m;
    auto rc=IOConnectCallStructMethod(connection,op,in,n,out,out?&result:nullptr);
    if (!rc && result!=m) rc=kIOReturnBadMessageID;
    if (rc) std::fprintf(stderr,"NativeAdreno %u returned %x\n",op,rc);
    return rc;
}
#endif

bool dispose(const Buffer &b) {
#ifdef GKTM_HOST
    std::free(reinterpret_cast<void *>(b.cpu));
#else
    if (b.cpu && IOConnectUnmapMemory64(connection,b.token,mach_task_self(),b.cpu)) return false;
    if (b.token) {
        NativeAdrenoAbiBoCpuUnmap u{b.handle,b.token,0};
        if (rpc(NativeAdrenoMethodBoCpuUnmap,&u,sizeof u,nullptr,0)) return false;
    }
    NativeAdrenoAbiBoFree f{b.handle};
    if (rpc(NativeAdrenoMethodBoFree,&f,sizeof f,nullptr,0)) return false;
#endif
    return true;
}

kern_return_t create(const GpuBoCreate &req,GpuBoCreated &out) {
    if (req.object || req.source!=GpuBoNew ||
        req.flags & ~(GpuBoNoCpu | GpuBoGpuReadOnly | GpuBoCached) ||
        ((req.flags & GpuBoCached) && !client.coherent)) return kIOReturnUnsupported;
    Buffer b;
    b.va=client.reserve(req.bytes);
    if (!b.va) return kIOReturnNoSpace;
    b.size=(req.bytes+16383)&~uint64_t(16383);
#ifdef GKTM_HOST
    b.handle=b.va;
    b.cpu=reinterpret_cast<uintptr_t>(std::aligned_alloc(16384,b.size));
    if (!b.cpu) return kIOReturnNoMemory;
    std::memset(reinterpret_cast<void*>(b.cpu),0,b.size);
#else
    NativeAdrenoAbiBoAlloc a{b.size,14,0};
    NativeAdrenoAbiBoAllocReply allocated{};
    if (rpc(NativeAdrenoMethodBoAlloc,&a,sizeof a,&allocated,sizeof allocated) || !allocated.handle)
        return kIOReturnNoMemory;
    b.handle=allocated.handle;
    auto fail=[&](){ if(!dispose(b))status.lost=1; return kIOReturnIOError; };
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
    client.info.page=reinterpret_cast<uintptr_t>(&status);
    return true;
}
const GpuInfo &info(){return client.info;}
const GpuPage *page(){return &status;}

kern_return_t call(GpuMethod method,const void *in,size_t n,void *out,size_t m) {
    std::lock_guard guard(lock);
    if ((n && !in) || (m && !out) || n>GpuMaxInput || status.lost) return kIOReturnBadArgument;
    if (method==GpuMethodBoCreate && n==sizeof(GpuBoCreate) && m==sizeof(GpuBoCreated))
        return create(*static_cast<const GpuBoCreate*>(in),*static_cast<GpuBoCreated*>(out));
    if (method==GpuMethodQueueCreate && !n && m==sizeof(GpuQueueCreated) && !queue) {
        queue=true;
        *static_cast<GpuQueueCreated*>(out)={queueId,0,1};
        return KERN_SUCCESS;
    }
    if (method==GpuMethodClose && n==sizeof(GpuHandle) && !m) {
        auto h=static_cast<const GpuHandle*>(in)->handle;
        if (queue && h==queueId) {queue=false;return KERN_SUCCESS;}
        auto it=buffers.find(h);
        if (it==buffers.end()) return kIOReturnBadArgument;
        if (!dispose(it->second)) {status.lost=1;return kIOReturnIOError;}
        buffers.erase(it);
        return KERN_SUCCESS;
    }
    if (method==GpuMethodSubmit && queue && m==sizeof(GpuSubmitted)) {
        NativeAdrenoAbiSubmit commands{};
        if (!translate(in,n,queueId,buffers,commands)) return kIOReturnBadArgument;
        std::printf("Validated %u IB(s) for private queue\n",commands.buffer_count);
#ifdef GKTM_HOST
        // The host has no GPU. Do not generate a fake fence or a successful job.
        std::puts("PASS record-only, no submission or fence");
        std::fflush(stdout);
        std::_Exit(0);
#elif defined(GKTM_SUBMIT)
        NativeAdrenoAbiSubmitReply reply{};
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (rpc(NativeAdrenoMethodSubmit,&commands,sizeof commands,&reply,sizeof reply) || !reply.fence) {
            std::fprintf(stderr,"Submission refused\n");
            std::_Exit(21);
        }
        NativeAdrenoAbiWaitFence wait{reply.fence,500000000};
        if (rpc(NativeAdrenoMethodWaitFence,&wait,sizeof wait,nullptr,0)) {
            // No explicit BO teardown on an ambiguous completion. Kernel owns client cleanup.
            std::fprintf(stderr,"Fence failed; terminating isolated process\n");
            std::_Exit(22);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        auto completed=__atomic_add_fetch(&status.slots[0],uint64_t(1),__ATOMIC_RELEASE);
        static_cast<GpuSubmitted*>(out)->value=completed;
        std::printf("GPU completed fence=%llu, Turnip queue value=%llu\n",reply.fence,completed);
        return KERN_SUCCESS;
#else
        return kIOReturnUnsupported;
#endif
    }
    std::fprintf(stderr,"Unsupported TurnipMetal method %u (%zu/%zu)\n",unsigned(method),n,m);
    return kIOReturnUnsupported;
}

bool shutdown() {
    if (queue || status.lost) return false;
    for (const auto &b:buffers) if(!dispose(b.second)) return false;
    buffers.clear();
#ifndef GKTM_HOST
    if (IOServiceClose(connection)) return false;
    connection=0;
#endif
    return true;
}
}
