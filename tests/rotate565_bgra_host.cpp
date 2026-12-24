// SPDX-License-Identifier: BSD-2-Clause-Patent
// Execute each LDS workgroup with the real generated load and store instructions.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
using Coord = uint32_t __attribute__((ext_vector_type(2)));
extern "C" void gk_stage(const uint32_t *, uint32_t *, const uint32_t *, Coord, Coord);
extern "C" void gk_store(const uint32_t *, uint32_t *, const uint32_t *, Coord, Coord);
int main() {
    for (unsigned pad : {0u, 64u}) {
        const unsigned pitch=2560+pad, out=800+pad;
        std::vector<uint32_t> src(1600*pitch), dst(2560*out,0xcafebabe);
        alignas(16) const uint32_t c[4]={800,1,pitch,out};
        for (unsigned i=0; i<src.size(); i++) src[i]=(i*0x9e3779b9u)^(i>>5);
        for (unsigned y=0; y<160; y++) for (unsigned x=0; x<100; x++)
            for (auto f : {gk_stage,gk_store}) for (unsigned i=0; i<128; i++)
                f(src.data(),dst.data(),c,{x,y},{i%16,i/16});
        for (unsigned y=0; y<2560; y++) {
            for (unsigned x=0; x<1600; x++) {
                uint32_t p=src[(1599-x)*pitch+y];
                unsigned expected=((p>>19)&31)*2048+((p>>10)&63)*32+((p>>3)&31);
                assert(uint16_t(dst[y*out+x/2]>>(16*(x&1)))==expected);
            }
            for (unsigned x=800; x<out; x++) assert(dst[y*out+x]==0xcafebabe);
        }
    }
    puts("PASS packed BGRA8, 4096000 pixels x 2, two AIR phases, including padding");
}
