// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunCoverWake.h"
#include <cassert>
#include <cstdio>

int main() {
    using Wake=GaokunCoverWake;
    struct Reply { bool current; unsigned rc,bytes; Wake::Action expect; };
    constexpr unsigned timeout=0xe0004051u, ioTimeout=0xe00002d6u;
    const Reply replies[]={
        {true,0,2,Wake::Healthy},{true,0,0,Wake::Skip},{true,0,1,Wake::Skip},
        {true,timeout,0,Wake::Retry},{true,timeout,1,Wake::Skip},
        {false,timeout,0,Wake::Skip},{false,0,2,Wake::Skip},
        {true,0xe00002ebu,0,Wake::Skip},{true,ioTimeout,0,Wake::Retry},
        {false,ioTimeout,0,Wake::Skip},{true,ioTimeout,1,Wake::Skip},
        {true,ioTimeout,2,Wake::Skip},{true,0xe00002c0u,0,Wake::Skip}
    };
    unsigned pairs=0,resets=0;
    for(auto a:replies)for(auto b:replies) {
        Wake check;
        assert(check.observe(a.current,a.rc,a.bytes)==a.expect);
        auto next=check.observe(b.current,b.rc,b.bytes);
        if(a.expect!=Wake::Retry)assert(next==Wake::Skip);
        else if(b.expect==Wake::Retry) { assert(next==Wake::Reset); ++resets; }
        else assert(next==b.expect);
        assert(check.observe(true,timeout,0)==Wake::Skip);
        ++pairs;
    }
    assert(resets==4);
    std::printf("PASS cover wake %u pairs, %u reset\n",pairs,resets);
}
