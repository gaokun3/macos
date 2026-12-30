// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunLinkSample.h"
#include <cassert>
#include <cstdio>
using namespace GaokunLink;
struct Trace {
    uint32_t words[4];
    unsigned n=0;
    uint32_t read(unsigned offset) {
        assert(n<4 && offset==(n%2 ? 0x72cu : 0x728u));
        return words[n++];
    }
};
int main() {
    for (unsigned i=0;i<128;++i) {
        const unsigned s=i&63, b=(i&64)?16:0;
        Trace port{{s,b,s,b}};
        assert(stable(port)==i && port.n==4);
        assert(online(i)==(i>=0x51 && i<=0x54));
        for (unsigned k=0;k<4;++k) {
            Trace bad{{s,b,s,b}};
            bad.words[k]=UINT32_MAX;
            assert(stable(bad)==Invalid);
            Trace changed{{s,b,s,b}};
            changed.words[k]^=(k%2 ? 16 : 1);
            assert(stable(changed)==Invalid);
        }
    }
    Trace training{{17,16,17,16|(1u<<29)}};
    assert(stable(training)==Invalid && !online(Invalid));
    std::puts("PASS link samples, transitions, training, invalid registers and offset guard");
}
