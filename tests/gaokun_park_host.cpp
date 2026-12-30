// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/native/GaokunPark.h"
#include "../board/gaokun3/display/GaokunDpuPulse.h"
#include <cassert>
#include <initializer_list>

int main() {
    for(unsigned seconds=0;seconds<256;++seconds)
        assert(GaokunPark::supports(seconds)==(seconds==20 || seconds==120));
    for(unsigned err=0;err<256;++err) {
        assert(GaokunPark::cancelForPM(err,false)==(err!=0));
        assert(GaokunPark::cancelForPM(err,true)==(err!=0 && err!=5));
    }
    for(bool granted : {false,true}) {
        GaokunPark parked{};
        parked.ready();
        for(unsigned t=0;t<5000000;t+=2000)
            assert(!parked.stop(t,GaokunPark::cancelForPM(5,true)));
        if(granted) {
            assert(!parked.stop(5000000,GaokunPark::cancelForPM(0,true)));
            assert(parked.claim() && parked.entered());
        } else {
            assert(parked.stop(8000000,GaokunPark::cancelForPM(5,true)));
            assert(!parked.claim());
        }
    }
    for(unsigned test=0;test<8;++test) {
        GaokunPark gate{};
        assert(gate.admit() && gate.claim() && !gate.begin(91));
        assert(gate.begin(1) && !gate.begin(90) && !gate.admit());
        gate.complete(2);
        assert(gate.begin(91) && !gate.claim());
        gate.ready();
        assert(gate.admit() && !gate.begin(1));
        assert(!gate.stop(7999999,false));
        if(test&1) {
            assert(gate.claim() && gate.entered() && !gate.admit());
            assert(!gate.stop(8000000,false));
            assert(!gate.stop(29999999,false));
            if(test&2)assert(gate.stop(30000000,false));
            else if(test&4)assert(gate.stop(4444,true));
            else {
                gate.complete(GaokunDpuPulse::Resumed);
                assert(!gate.begin(91) && !gate.begin(90));
                assert(gate.begin(1) && !gate.claim());
                continue;
            }
        } else assert(gate.stop((test&2)?1:8000000,test&2));
        assert(!gate.claim() && !gate.entered() && !gate.admit());
        gate.complete(GaokunDpuPulse::Cancelled);
        assert(!gate.begin(91) && gate.admit() && gate.claim());
    }
    GaokunPark repeat{};
    for(unsigned round=0;round<100;++round) {
        assert(!repeat.begin(91) && repeat.begin(1));
        repeat.complete(GaokunDpuPulse::Ready);
        assert(repeat.begin(91) && !repeat.entered());
        repeat.ready();
        assert(!repeat.entered() && repeat.claim() && repeat.entered());
        repeat.complete(GaokunDpuPulse::Resumed);
    }
    for(unsigned status=20;status<26;++status) {
        repeat.complete(status);
        assert(!repeat.begin(1) && !repeat.begin(91));
    }
    puts("PASS stopped-timing handoff, admission, cancellation, deadline and return");
}
