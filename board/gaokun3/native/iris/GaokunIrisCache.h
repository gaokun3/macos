// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOMemoryDescriptor.h>

// The non-coherent VPU and its clients can run on different cores.
// XNU's dcache_incoherent_io_flush64 switches to local set/way maintenance
// when remaining >= c_bulksize_op (8 MiB on this board). Keep the IOKit
// range operation so cache maintenance by address covers peer cores too.
// The caller owns a prepared descriptor until the entire range completes.
template<class Descriptor>
static inline bool gk_iris_cache_sync(Descriptor *memory, uint64_t length) {
    constexpr uint64_t chunk = 1u << 20;
    if (!memory || !length || length > memory->getLength()) return false;
    for (uint64_t offset=0; offset<length;) {
        const uint64_t bytes=length-offset < chunk ? length-offset : chunk;
        if (memory->performOperation(kIOMemoryIncoherentIOFlush,offset,bytes)!=kIOReturnSuccess)
            return false;
        offset+=bytes;
    }
    return true;
}
