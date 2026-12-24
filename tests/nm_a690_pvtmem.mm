// Built against the staged NativeMetal function by build_nm_a690_plugin.py.
#import <Foundation/Foundation.h>
#include <cassert>
#include <initializer_list>
#define nm_v2_oslog_err(...) ((void)0)
#include "pvtmem.inc"

int main() {
    @autoreleasepool {
        constexpr auto opt = "NATIVE_METAL_DISABLE_UBWC";
        unsetenv(opt);
        assert(!nm_v2_heap_batch_ubwc(0x06090000u));
        assert(nm_v2_heap_batch_ubwc(0x07040000u));
        for (const char *v : {"", "1", "00", "0"}) {
            setenv(opt, v, 1);
            assert(nm_v2_heap_batch_ubwc(0x06090000u) == (strcmp(v, "0") == 0));
        }
        unsetenv(opt);
        struct Case { uint32_t raw, perItem, mib; };
        constexpr Case cases[] = {{0, 0, 0}, {1, 512, 16}, {512, 512, 16},
                                  {513, 1024, 32}, {1025, 2048, 64}, {8192, 8192, 256}};
        for (auto c : cases) {
            uint32_t item = ~0u, stride = ~0u;
            uint64_t total = ~0ull;
            assert(nm_v2_compute_a690_pvtmem_layout(c.raw, &item, &stride, &total));
            assert(item == c.perItem && stride == 4096u * item);
            assert(total == (uint64_t(c.mib) << 20));
            assert(7ull * stride + 4096ull * item == total);
        }
        assert(!nm_v2_compute_a690_pvtmem_layout(8193, nullptr, nullptr, nullptr));
        assert(!nm_v2_compute_a690_pvtmem_layout(UINT32_MAX, nullptr, nullptr, nullptr));
    }
}
