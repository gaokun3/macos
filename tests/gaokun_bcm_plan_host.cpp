// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunBcmPlan.h"
#include <cassert>
#include <cstdio>
#include <utility>
#include <initializer_list>
using namespace gaokun::bcm;
int main() {
    Word sent[]={{0x50000,0x6fffffff},{0x50004,0x6fffffff},{0x500ac,0x60000008},
                 {0x50010,0x2fffffff},{0x5001c,0x6fffffff},{0x50054,0x6fffffff}};
    Plan plan{};
    assert(mirror(sent,plan) && matches(sent,plan));
    constexpr unsigned target[]={0x50000,0x50004,0x50010,0x5001c,0x50054,0x500ac};
    for (unsigned i=0;i<6;++i) {
        assert(plan.wake[i].address==target[i]);
        assert(plan.wake[i].message==(i==2 ? 0x10008u : 0x10108u));
        for (auto field : {&Word::address,&Word::value}) {
            for (unsigned b=0;b<32;++b) {
                sent[i].*field ^= 1u<<b;
                Plan rejected{};
                assert(!mirror(sent,rejected) && !rejected.sleep[0].message);
                sent[i].*field ^= 1u<<b;
            }
        }
        for (auto field : {&Command::message,&Command::address,&Command::value}) {
            for (unsigned b=0;b<32;++b) {
                Plan corrupt=plan;
                corrupt.sleep[i].*field ^= 1u<<b;
                assert(!matches(sent,corrupt));
                corrupt=plan;
                corrupt.wake[i].*field ^= 1u<<b;
                assert(!matches(sent,corrupt));
            }
        }
        for (unsigned j=i+1;j<6;++j) {
            Plan swapped=plan;
            std::swap(swapped.sleep[i],swapped.sleep[j]);
            std::swap(swapped.wake[i],swapped.wake[j]);
            assert(!matches(sent,swapped));
        }
    }
    std::puts("PASS six acknowledged BCM votes, 1536 bit flips and 15 order changes");
}
