// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure policy checks. These assertions make no claim about hardware votes.
#include "GaokunDcvs.h"
#include <cassert>

int main() {
    using namespace gaokun::dcvs;
    Policy p{};
    unsigned level = floorLevel;
    uint64_t now = 0;
    auto step = [&](bool demand, unsigned busy, int temp, unsigned mask=255,
                    bool valid=true) {
        now += 100000;
        Decision d = p.step(level,now,demand,busy,mask,temp,valid);
        assert(d.level==1 || d.level==4 || d.level==5 || d.level==6);
        level=d.level;
        return level;
    };
    assert(step(false,99,390)==1);
    assert(step(true,90,390)==1);
    assert(step(true,90,390)==4);
    assert(step(true,90,390)==5);
    assert(step(true,90,390)==6);
    assert(step(true,60,390)==6);
    assert(step(true,90,warm)==4);
    assert(step(true,90,hot)==1);
    assert(step(true,90,cool+1)==1);
    assert(step(true,90,cool)==1);
    assert(step(true,90,cool)==4);
    for (unsigned i=0;i<3;i++) assert(step(false,0,380)==4);
    assert(step(false,0,380)==1);
    assert(step(true,90,390)==1);
    assert(step(true,90,390)==4);
    assert(step(true,90,390,254)==1);
    assert(step(true,90,390)==1);
    assert(step(true,90,390)==4);
    assert(step(true,90,390,255,false)==1);
    assert(step(true,90,0)==1);
    assert(step(true,101,390)==1);
}
