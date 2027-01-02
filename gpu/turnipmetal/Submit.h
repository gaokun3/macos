// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Profile.h"
#include <cstring>

namespace gktm {
template<class Map> bool translate(const void *data, size_t size, uint64_t queue,
                                   const Map &owned, NativeAdrenoAbiSubmit &submission) {
    if (!data || size < sizeof(GpuSubmit) || size > GpuMaxInput) return false;
    GpuSubmit h{};
    std::memcpy(&h,data,sizeof h);
    if (!h.ibs || h.ibs > NativeAdrenoAbiMaxBuffers || h.queue != queue ||
        h.surfaces || h.waits || h.signals || size != sizeof h + h.ibs*sizeof(GpuIb)) return false;
    submission={};
    for (unsigned i=0;i<h.ibs;++i) {
        GpuIb ib{};
        std::memcpy(&ib, static_cast<const char*>(data)+sizeof h+i*sizeof ib, sizeof ib);
        if (ib.flags || !ib.dwords || (ib.iova & 3) || ib.dwords > 0xffffu) return false;
        const auto bytes=uint64_t(ib.dwords)*4;
        bool found=false;
        for (const auto &entry:owned) {
            const auto &b=entry.second;
            if (ib.iova < b.va || ib.iova-b.va >= b.size) continue;
            if (!b.cpu || !b.handle || bytes > b.size-(ib.iova-b.va)) return false;
            submission.buffers[i]={b.handle,ib.iova,bytes};
            found=true;
            break;
        }
        if (!found) return false;
    }
    submission.buffer_count=h.ibs;
    // Native queue zero is opened with this client. No shared/imported memory.
    return true;
}
}
