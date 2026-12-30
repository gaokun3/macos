// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunWifiDrain.h"
#include "GaokunWifiBoot.h"
#include <cassert>
#include <thread>
#include <initializer_list>
using namespace GaokunWifiDrain;
Gate GaokunWifiDrain::gate{};
static auto &g=gate;
static bool forbidden() {assert(false);return false;}
static void tick(unsigned st=6,bool pending=false,bool online=true) {
    g.after(g.load(),online,[=](unsigned &s,bool &p,unsigned &flags) {
        flags=st ? 7 : 9;
        s=st; p=pending;
        return s==6 || s<=1;
    },forbidden);
}
static Stage status() {return g.stage(g.load());}
static void test_reopen() {
    using namespace gaokun_wifi_boot;
    Reopen r{};
    for (unsigned round=0;round<3;++round) {
        const unsigned base=round*10000;
        auto sample=[&](unsigned ms,bool off=false,bool idle=true,unsigned flags=7,
                        unsigned scans=10,bool pending=false){
            return r.step(base+ms,off,idle,flags,scans,pending);
        };
        assert(sample(0)==Discovery::None);
        assert(sample(50,true,false,7)==Discovery::None && !r.closed);
        assert(sample(100,true,false,9)==Discovery::None && r.closed);
        assert(sample(200,false,true,9)==Discovery::None);
        assert(sample(300,false,true,7,10,true)==Discovery::None);
        assert(sample(400)==Discovery::Ready);
        assert(sample(4399)==Discovery::None);
        if (!round) assert(sample(4400)==Discovery::Scan);
        if (round==1) assert(sample(4400,false,true,7,11)==Discovery::None);
        if (round==2) assert(sample(4400,false,false)==Discovery::None);
        assert(!r.closed && sample(4900)==Discovery::None && r.ready==round+1);
    }
}
struct FakeRadio {
    int fail=0, steps=0, calls=0, flushes=0;
    int preparations=0, resumes=0;
    bool prepared=false;
    int prepare() {
        assert(!enabled && !prepared);
        ++preparations;
        if (fail==7) return -1;
        if (fail==8 || (fail==9 && preparations<3)) return 1;
        prepared=true;
        return fail==10 ? -1 : 0;
    }
    void settle() { assert(!prepared && !enabled); pump(); }
    bool rollback() {
        if (!prepared) return true;
        assert(!enabled && !resumes);
        ++resumes;
        prepared=false;
        return fail!=11;
    }
    bool enabled=true;
    bool healthy() const { return !(fail==6 && steps==1); }
    bool up() const { return fail!=1 && enabled; }
    void power(bool on) { assert(enabled!=on); enabled=on; ++calls; }
    void pump() { ++steps; }
    bool off() const { return !enabled && fail!=2 && !(fail==3 && steps==2); }
    bool flush() { assert(!enabled && steps==2); ++flushes; return fail!=4; }
    bool idle() const { return enabled && fail!=5; }
};
static void test_hold() {
    for (int failure=7;failure<=11;++failure) {
        FakeRadio radio{};
        radio.fail=failure;
        const auto result=cycleInterface(radio,true);
        if (failure==9 || failure==11) {
            assert(result==Held && radio.prepared && !radio.enabled);
            assert(restoreInterface(radio)==(failure==11 ? ResumeFailed : Reopened));
        } else assert(result==PrepareFailed);
        assert(radio.enabled==(failure!=11));
        assert(radio.preparations==(failure==8 ? 5 : failure==9 ? 3 : 1));
        assert(!radio.prepared && radio.resumes==(failure>=9 ? 1 : 0));
    }
    for (unsigned scenario=0;scenario<5;++scenario) {
        FakeRadio radio{};
        assert(!g.release());
        assert(g.begin(false,false,true,true));
        tick();tick();
        assert(g.load()&Gate::hold);
        g.after(g.load(),true,[](unsigned &s,bool &,unsigned &f) {
            s=6;f=7;return true;
        },forbidden,[&](){return cycleInterface(radio,true);});
        assert(status()==Held && g.cycling() && !radio.enabled && radio.calls==1);
        assert(!g.begin(false));
        g.cancel();assert(status()==Held);
        assert(!g.resume(false,true,[](){assert(false);return Stopped;}));
        if (scenario!=1 && scenario!=2) {
            assert(g.release() && !g.release());
            assert(status()==Release && g.cycling() && !g.begin(false));
        }
        if (scenario==3) radio.fail=5;
        if (scenario==4) radio.fail=1;
        Producer reader;
        assert(g.resume(scenario==1,scenario!=2,[&](){
            assert(status()==Restoring && !g.release() && !g.begin(false));
            return restoreInterface(radio);
        }));
        const Stage expected[]={Reopened,Expired,LostHold,OpenFailed,Reopened};
        assert(status()==expected[scenario] && !g.cycling() && radio.calls==2);
        assert(!radio.prepared && radio.preparations==1 && radio.resumes==1);
        assert(!g.resume(true,false,[](){assert(false);return Stopped;}));
    }
    Gate failed{};
    failed.word = Gate::set(0, ResumeFailed);
    assert(failed.cycling() && !failed.begin(false) && !failed.release());
    assert(!g.begin(false,false,false,true));
}
static void test_cycle() {
    const Stage expect[]={Reopened,Aborted,CloseFailed,DrainFailed,DrainFailed,OpenFailed,Stopped};
    for(int f=0;f<7;++f) {
        FakeRadio radio{f};
        assert(g.begin(false,false,true));
        tick();tick();
        g.after(g.load(),true,[](unsigned &s,bool &,unsigned &flags) {
            s=6;flags=7;return true;
        },forbidden,[&](){
            assert(g.cycling());
            g.cancel();
            Producer reader;
            assert(g.cycling() && !g.begin(false));
            return cycleInterface(radio);
        });
        assert(status()==expect[f]);
        assert(radio.calls==(f==1 ? 0 : f==6 ? 1 : 2));
        assert(radio.enabled==(f!=6));
        assert(!radio.preparations && !radio.resumes);
        assert(radio.flushes==int(f==0 || f==4 || f==5));
    }
    for(unsigned st : {0u,1u}){
        assert(g.begin(false,false,true));tick(st);
        assert(status()==NotAssociated);
    }
    assert(!g.begin(false,true,true));
    assert(g.begin(false,false,true));tick();tick();
    {Producer writer;}
    assert(status()==Collision);
    assert(g.begin(false,false,true));tick();tick();g.cancel();tick();
    assert(status()==Timeout);
}
int main() {
    test_reopen();
    assert(status()==Idle);
    test_hold();
    test_cycle();
    for (unsigned bit=16;bit<=512;bit<<=1) {
        assert(Gate::qualify(6,7|bit,Quiet)==DeviceBusy);
        assert(Gate::qualify(0,9|bit,Quiet)==DeviceBusy);
        assert(g.begin(false));
        g.after(g.load(),true,[=](unsigned &s,bool &,unsigned &f){s=6;f=7|bit;return true;},forbidden);
        assert(status()==DeviceBusy && ((g.result()>>11)&1023)==(7|bit));
    }
    assert(Gate::qualify(6,0,Quiet)==Mismatch);
    assert(Gate::qualify(0,7,Quiet)==Mismatch);
    assert(Gate::qualify(6,9,Quiet)==Mismatch);
    for (unsigned state : {0u,1u,6u}) {
        assert(g.begin(false) && !g.begin(false));
        tick(state); assert(status()==Reserved);
        tick(state); assert(status()==First);
        tick(state); assert(status()==Quiet && g.station(g.load())==state);
    }
    assert(g.begin(true)); tick(); assert(status()==Collision);
    assert(g.begin(false)); tick(2); assert(status()==Unstable);
    assert(g.begin(false)); tick(); tick(1); assert(status()==Changed);
    assert(g.begin(false)); tick(); tick(6,true); assert(status()==Busy);
    assert(g.begin(false)); tick(); tick(6,false,false); assert(status()==Stopped);
    {
        Producer a,b;
        assert(g.begin(false)); tick(); assert(status()==Occupied);
    }
    assert(g.begin(false));
    const auto old=g.load();
    g.cancel();assert(status()==Timeout);
    assert(g.begin(false));
    g.after(old,true,[](unsigned &,bool &,unsigned &){assert(false);return false;},forbidden);
    assert(status()==Request);
    tick();tick();
    g.after(g.load(),true,[](unsigned &s,bool &,unsigned &){
        std::thread concurrent([](){Producer a;});
        concurrent.join();
        s=6;return true;
    },forbidden);
    assert(status()==Collision);
    assert(!g.begin(true,true));
    for (unsigned st : {1u,6u}) {
        assert(g.begin(false,true));tick(st);assert(status()==NotOff);
    }
    for (unsigned scenario=0;scenario<7;++scenario) {
        assert(g.begin(false,true)); tick(0); tick(0);
        assert(status()==First);
        const auto ticket=g.load();
        unsigned calls=0;
        g.after(ticket,true,[&](unsigned &s,bool &pending,unsigned &flags) {
            s=0; flags=9;
            if (scenario==1) g.cancel();
            if (scenario==2 || (calls && scenario==3)) pending=true;
            return true;
        },[&](){
            ++calls;
            assert(status()==Executing && !g.begin(false));
            g.cancel();assert(status()==Executing);
            if (scenario==4) { Producer p; }
            if (scenario==6) { std::thread t([](){Producer p;}); t.join(); }
            return scenario!=5;
        });
        const Stage expected[]={Flushed,Timeout,Busy,FlushFailed,Collision,FlushFailed,Collision};
        assert(status()==expected[scenario]);
        assert(calls==unsigned(scenario!=1 && scenario!=2));
        assert(g.begin(false));tick(0);tick(0);tick(0);assert(status()==Quiet);
    }
    for (unsigned i=0;i<512;++i) {
        assert(g.begin(false));tick();tick();
        std::thread t([](){g.cancel();});
        tick();t.join();
        assert(status()==Quiet || status()==Timeout);
        assert(!(g.load()&Gate::readers));
    }
}
