// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunCoverDrain.h"
#include <algorithm>
#include <cassert>
#include <cstdio>

// Interleave will/didTerminate, two reads, delayed setup and an LED worker.
// The open must survive until every borrower returns, in either callback order.
int main() {
    unsigned cases=0;
    int events[]={0,1,2,3,4,5,6,7};
    do {
        GaokunCoverDrain d;
        assert(d.begin(true) && d.begin(true) && d.begin() && d.begin());
        assert(!d.end()); // start
        unsigned pending=4, submitting=2, aborts=0, closes=0;
        bool stop=false, did=false, sent[2]={};
        bool valid=true;
        for(int event:events) {
            if(event==0) {
                stop=true;
                aborts+=d.stop();
                assert(!d.begin() && !d.begin(true) && !d.stop());
            } else if(event==1) {
                if(!stop){valid=false; break;}
                did=true;
                closes+=d.finish();
            } else if(event<4) {
                sent[event-2]=true;
                --submitting;
                aborts+=d.submitted();
            } else {
                if(event<6 && !sent[event-4]){valid=false; break;}
                --pending;
                closes+=d.end();
            }
            assert(aborts==unsigned(stop && !submitting));
            assert(closes==unsigned(did && !pending));
        }
        if(!valid)continue;
        assert(closes==1 && aborts==1 && !d.finish() && !d.stop());
        ++cases;
    } while(std::next_permutation(events,events+8));
    assert(cases==5040);

    // Synchronous callback during submission, then a failed re-arm.
    GaokunCoverDrain d;
    assert(d.begin(true) && d.begin(true));
    assert(!d.stop() && !d.finish());
    assert(!d.end()); // one completion before its submitter returns
    assert(!d.submitted() && !d.end());
    assert(d.submitted());
    assert(d.end() && !d.finish()); // start exits last

    // Stagger IF0 and IF2 replacement. Old cleanup must not clear new slots.
    GaokunCoverOwners<int> owners;
    int old0=0,old2=2,new0=10,new2=12;
    owners.publish(&old0,true);
    owners.publish(&old2,false);
    owners.publish(&new2,false);
    assert(!owners.remove(&old2,false) && owners.primary==&new2);
    assert(owners.auxiliary==&old0);
    owners.publish(&new0,true);
    assert(!owners.remove(&old0,true) && owners.auxiliary==&new0);
    assert(owners.remove(&new2,false) && !owners.primary);
    assert(owners.remove(&new0,true) && !owners.auxiliary);

    GaokunCoverDrain failed;
    assert(failed.stop() && !failed.finish() && failed.end());
    assert(!failed.begin() && !failed.finish());
    std::printf("PASS cover teardown (%u orderings)\n",cases);
}
