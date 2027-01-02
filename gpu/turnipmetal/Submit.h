// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Profile.h"
#include "Batch.h"
#include <cstring>

namespace gktm {
static_assert(nativeIbs==NativeAdrenoAbiMaxBuffers);
static_assert(slots==(GpuMaxInput-sizeof(GpuSubmit))/sizeof(GpuIb));
// An ordinary NativeAdreno submit publishes and acquires the full VM.
// It carries no access hints and can never request asynchronous scanout.
inline bool useFlex(const GpuSubmit &h) {
    return h.ibs && h.surfaces && h.ibs<=NativeAdrenoAbiMaxManifestFlexBuffers &&
        h.surfaces<=NativeAdrenoAbiMaxManifestFlexAccesses &&
        h.ibs+h.surfaces<=NativeAdrenoAbiMaxManifestFlexEntries;
}

// Keep the frontend's per-recording read/write union. CPU page imports
// may be mapped read-only by NativeAdreno. Broadening a read to a write
// invalidates the entire plan, including an unrelated scanout texture.
inline bool accessFor(const GpuSurfaceUse &use,uint64_t size,NativeAdrenoAbiSubmitAccess &out) {
    if(!use.bo || use.zero || !use.access || (use.access&~3u) ||
       !size || (size&4095) || size/4096>NativeAdrenoAccessPageCountMask)return false;
    uint32_t bits=uint32_t(size/4096);
    if(use.access&GpuSurfaceRead)bits|=NativeAdrenoAccessFlagRead;
    if(use.access&GpuSurfaceWrite)bits|=NativeAdrenoAccessFlagWrite;
    out={use.bo,0,bits,0};
    return true;
}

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

template<class Map, class Index>
bool translateIndexed(const void *data, size_t size, uint64_t queue,
                      const Map &owned, const Index &byVa,
                      NativeAdrenoAbiSubmit &submission) {
    if (!data || size < sizeof(GpuSubmit) || size > GpuMaxInput) return false;
    GpuSubmit h{};
    std::memcpy(&h, data, sizeof h);
    if (!h.ibs || h.ibs > NativeAdrenoAbiMaxBuffers || h.queue != queue ||
        h.surfaces || h.waits || h.signals || size != sizeof h + h.ibs * sizeof(GpuIb)) return false;
    submission = {};
    for (unsigned i = 0; i < h.ibs; ++i) {
        GpuIb ib{};
        std::memcpy(&ib, static_cast<const char *>(data) + sizeof h + i * sizeof ib, sizeof ib);
        if (ib.flags || !ib.dwords || (ib.iova & 3) || ib.dwords > 0xffffu) return false;
        const auto bytes = uint64_t(ib.dwords) * 4;
        auto vit = byVa.upper_bound(ib.iova);
        if (vit == byVa.begin()) return false;
        --vit;
        auto it = owned.find(vit->second);
        if (it == owned.end()) return false;
        const auto &b = it->second;
        if (ib.iova < b.va || ib.iova - b.va >= b.size) return false;
        if (!b.cpu || !b.handle || bytes > b.size - (ib.iova - b.va)) return false;
        submission.buffers[i] = {b.handle, ib.iova, bytes};
    }
    submission.buffer_count = h.ibs;
    return true;
}
}

namespace gktm {
// Check top-level packet boundaries. CP_BARRIER (0x59) exists on A8xx only.
// A marker value inside a packet payload is not an opcode.
// Owned command buffers on A690 are mapped Write-Combined (uncached reads),
// so stage 1 KiB chunks via memcpy into L1 cache instead of scalar WC reads.
inline bool validStream(const uint32_t *words, size_t count) {
    if (!words || !count) return false;
    alignas(64) uint32_t chunk[256];
    size_t cstart = count, cend = 0;
    for (size_t i = 0; i < count;) {
        if (i < cstart || i >= cend) {
            cstart = i & ~size_t(15);
            size_t n = count - cstart;
            if (n > 256) n = 256;
            std::memcpy(chunk, words + cstart, n * sizeof(uint32_t));
            cend = cstart + n;
        }
        auto header = chunk[i - cstart];
        ++i;
        auto type = header >> 28;
        if (type != 4 && type != 7) return false;
        if (type == 7 && ((header >> 16) & 0x7fu) == 0x59) return false;
        size_t payload = header & (type == 7 ? 0x3fffu : 0x7fu);
        if (payload > count - i) return false;
        i += payload;
    }
    return true;
}
}
