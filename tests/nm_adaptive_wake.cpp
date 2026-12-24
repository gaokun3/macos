// SPDX-License-Identifier: BSD-2-Clause-Patent
// The generated include is the same hook compiled into the M7 bundle.
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

static std::atomic<uint64_t> gNmCaUpdateBeganNs{1000000000};
static uint32_t panel;
static uint32_t nm_v2_ca_panel_hz(uint64_t) { return panel; }
static double next(bool gkLiveRate,uint64_t nowNs,double grid,unsigned hz=60) {
    const double refresh=1.0/double(hz);
#include "ca_wake.inc"
}

int main() {
    const auto close=[](double a,double b){return std::abs(a-b)<1e-9;};
    for(unsigned hz : {60u,120u,60u}) {
        panel=hz;
        const auto due=1.0+1.0/hz-0.0005;
        assert(close(next(true,1000000000,2),due));
        assert(next(true,1000000000,1.001)==1.001);
        assert(next(true,1000000000,0)==0);
        assert(next(true,2000000001,3)==3);
        assert(close(next(true,1100000000,2),1.1));
        if(hz==120) {
            assert(next(false,1000000000,2)==2);
            assert(close(next(true,1008000000,2),1.0+1.25/120+0.001));
        } else {
            for(uint64_t t=1000000000;t<1050000000;t+=10000)
                assert(next(true,t,2)==next(false,t,2));
        }
    }
    for(unsigned bad : {0u,30u,59u,241u,UINT32_MAX}) {
        panel=bad;
        assert(close(next(true,1000000000,2),1.0+1.0/60-0.0005));
    }
    gNmCaUpdateBeganNs=0;
    assert(next(true,1000000000,2)==2);
    puts("PASS NativeMetal #95 actual live-rate hook: 60/120/60, M6 fallback, empty/stale clock");
}
