// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunSleepIo.h"
#include <cassert>
#include <cstdio>
#include <thread>

int main() {
    GaokunSleepIo io = {};
    for (unsigned i = 0; i < 3; ++i) io.accept();
    assert(io.get(io.outstanding)==3 && io.get(io.active[0])==0);
    io.begin(1);
    io.begin(2);
    io.begin(3);
    assert(io.get(io.outstanding)==3);
    for (const auto &n : io.active) assert(io.get(n)==1);
    io.finish(1,true);
    io.finish(2,false);
    assert(io.get(io.outstanding)==1 && io.get(io.active[2])==1);
    io.finish(3,true);
    assert(!io.get(io.outstanding) && io.get(io.failed)==1 && io.get(io.completed)==3);
    auto worker = [&io](unsigned op) {
        for (unsigned i=0; i<50000; ++i) {
            io.accept();
            io.begin(op);
            assert(io.get(io.outstanding)>0 && io.get(io.active[op-1])>0);
            io.finish(op,true);
        }
    };
    std::thread a(worker,1), b(worker,2), c(worker,3);
    a.join(); b.join(); c.join();
    for (const auto &n : io.active) assert(!io.get(n));
    assert(!io.get(io.outstanding) && io.get(io.completed)==150003 && io.get(io.failed)==1);
    puts("PASS sleep I/O accounting");
}
