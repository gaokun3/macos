// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PcieSmmu.h"
#include "Apfs.h"
#include <cassert>
#include <initializer_list>
#include <cstdio>
#include <cstdlib>

using namespace GkPcie;
alignas(16384) static uint64_t desc[TableSize / 8];
static constexpr uint64_t base = 0x120004000;
static uint64_t dma[Pages];
static void walk(Profile p) {
    assert(make(desc, base, dma, p));
    // Verify the entire table. The other streams and all other leaves must fault.
    for (unsigned i = 0; i < 2048; ++i)
        assert(desc[i] == (i == (p.sid >> 8) ? (base + 0x4000 + 9) : 0));
    for (unsigned i = 0; i < 2048; ++i) {
        unsigned slot = (p.sid & 255) * 8;
        uint64_t v = 0;
        if (i == slot)
            v = base + 0x800b;
        if (i == slot + 1)
            v = p.disableStall ? 0x80000d6 : 0xd6;
        assert(desc[0x4000 / 8 + i] == v);
    }
    assert(desc[Context / 8] == 0x0001e201c0003520ULL);
    assert(desc[Context / 8 + 1] == base + 0xb000);
    for (unsigned i = 0; i < 512; ++i) {
        assert(desc[L1 / 8 + i] == (i == 2 ? base + 0xc003 : 0));
        assert(desc[L2 / 8 + i] == (i == 128 ? base + 0xd003 : 0));
        uint64_t flags = i == 0 || i == 3 ? 0x0060000000000fc3ULL : 0x0060000000000f43ULL;
        assert(desc[L3 / 8 + i] == (i < Pages ? dma[i] | flags : 0));
    }
    assert(desc[Cmd / 8] == 4 && desc[Cmd / 8 + 1] == 31 && desc[Cmd / 8 + 2] == 0x46 &&
           desc[Cmd / 8 + 4] == 0x30 && desc[Cmd / 8 + 6] == 0x46);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    for (unsigned i = 0; i < Pages; ++i)
        dma[i] = 0x10ef54000ULL + 0x2000 * i;
    static_assert(config(d30(true)) == 0x10213 && d30(true).sid == (4104 / 8) << 8);
    walk(d30(true));
    walk(d30(false));
    walk(Virt);
    assert(!make(desc, base + 4096, dma, Virt));
    assert(!make(desc, base, dma, {1u << 16, 16, false}));
    for (auto bad :
         {uint64_t(0), uint64_t(0x1000000000ULL), uint64_t(base + 0xf000), dma[0], dma[1] + 1}) {
        dma[12] = bad;
        assert(!make(desc, base, dma, Virt));
    }
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    uint32_t page[1024];
    assert(fread(page, 1, 4096, f) == 4096);
    fclose(f);
    assert(GkApfs::valid(page, 106496));
    assert(!GkApfs::valid(page, 106495));
    for (unsigned i = 0; i < 1024; ++i) {
        page[i] ^= 1;
        assert(!GkApfs::valid(page, 106496));
        page[i] ^= 1;
    }
    puts("PASS 3 SMMUv3 layouts, 7 invalid DMA inputs, APFS bounds and 1024 corrupt words");
}
