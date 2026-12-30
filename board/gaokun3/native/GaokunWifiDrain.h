// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Desktop rehearsal only. A new producer aborts the reservation before
// publishing work. No packet or control request waits for power management.
// Quiet is a point-in-time observation, never permission to cut power.
namespace GaokunWifiDrain {
enum Stage : unsigned {
    Idle, Request, Inject, Reserved, First, Quiet, Collision, Busy, Changed,
    Timeout, Stopped, Occupied, Unstable, DeviceBusy, Mismatch,
    Executing, Interrupted, NotOff, FlushFailed, Flushed,
    Cycling, NotAssociated, CloseFailed, DrainFailed, OpenFailed, Reopened, Aborted, Held, Release, Restoring, Expired, LostHold, PrepareFailed, ResumeFailed
};
struct Gate {
    // Flush and cycle requests, generation, ten driver flags, station state, stage, active submitters
    uint64_t word;
    static constexpr uint64_t readers=65535, step=65536, generation=1ULL<<37, flush=1ULL<<63, cycle=1ULL<<62, hold=1ULL<<61;
    static Stage stage(uint64_t s) { return Stage((s>>16)&255); }
    static unsigned station(uint64_t s) { return unsigned(s>>24)&7; }
    static bool active(Stage s) { return (s>=Request && s<=First) || s==Executing || s==Interrupted || s==Cycling; }
    static uint64_t set(uint64_t s,Stage to) {
        return (s & ~(255*step)) | uint64_t(to)*step;
    }
    // Valid + running + ON for IDLE/UP, valid + OFF for radio off.
    // Any scan, queue backlog, in-flight frame or crash invalidates the sample.
    static Stage qualify(unsigned state,unsigned flags,Stage next) {
        if ((flags&15)!=(state==0 ? 9u : 7u)) return Mismatch;
        return (flags&~15u) ? DeviceBusy : next;
    }
    uint64_t load() const { return __atomic_load_n(&word,__ATOMIC_ACQUIRE); }
    bool replace(uint64_t from,uint64_t to) {
        return __atomic_compare_exchange_n(&word,&from,to,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
    void enter() {
        for (;;) {
            auto s=load();
            // Saturation leaves probes permanently unavailable. Never wrap.
            if ((s&readers)==readers) return;
            auto next=(stage(s)==Reserved || stage(s)==First) ? set(s,Collision) : s;
            if (stage(s)==Executing) next=set(s,Interrupted);
            if (replace(s,next+1)) return;
        }
    }
    void leave() {
        for (;;) {
            auto s=load();
            if ((s&readers)==readers || !(s&readers) || replace(s,s-1)) return;
        }
    }
    bool begin(bool inject,bool wantFlush=false,bool wantCycle=false,bool wantHold=false) {
        auto s=load();
        if ((inject && wantFlush) || (wantCycle && (inject || wantFlush)) ||
            (wantHold && !wantCycle) || active(stage(s)) || blocked(stage(s)) ||
            (s&readers)==readers) return false;
        auto next=((s&~(generation-1))+generation) | (s&readers);
        next=(next&~(flush|cycle|hold)) | (wantFlush ? flush : 0) |
            (wantCycle ? cycle : 0) | (wantHold ? hold : 0);
        return replace(s,set(next,inject ? Inject : Request));
    }
    void cancel() {
        for (;;) {
            auto s=load();
            // The dispatcher owns any in-progress operation until its return.
            if (stage(s)==Executing || stage(s)==Interrupted || stage(s)==Cycling || !active(stage(s)) ||
                replace(s,set(s,Timeout))) return;
        }
    }
    static bool blocked(Stage s) {
        return s==Cycling || s==Held || s==Release || s==Restoring || s==ResumeFailed;
    }
    bool cycling() const { return blocked(stage(load())); }
    bool release() {
        for (;;) {
            auto s=load();
            if (stage(s)!=Held) return false;
            if (replace(s,set(s,Release))) return true;
        }
    }
    template<class Restore> bool resume(bool expired,bool off,Restore restore) {
        for (;;) {
            auto s=load();
            if (stage(s)!=Release && !(stage(s)==Held && (expired || !off))) return false;
            if (!replace(s,set(s,Restoring))) continue;
            Stage result=restore();
            if (result==Reopened && !off) result=LostHold;
            else if (result==Reopened && stage(s)==Held) result=Expired;
            for (;;) {
                const auto current=load();
                if (replace(current,set(current,result))) return true;
            }
        }
    }
    // ticket was taken before nw_wifi_step, preserving completion processing.
    // Count only complete dispatcher passes after closing admission.
    template<class Sample,class Finish> void after(uint64_t ticket,bool online,Sample sample,Finish finish) {
        after(ticket,online,sample,finish,[](){return Aborted;});
    }
    template<class Sample,class Finish,class Cycle>
    void after(uint64_t ticket,bool online,Sample sample,Finish finish,Cycle runCycle) {
        Stage at=stage(ticket);
        if (!active(at) || at==Executing || at==Interrupted || at==Cycling) return;
        if (!online) { replace(ticket,set(ticket,Stopped)); return; }
        if (ticket&readers) { replace(ticket,set(ticket,Occupied)); return; }
        if (at==Request || at==Inject) {
            if (!replace(ticket,set(ticket,Reserved))) return;
            ticket=set(ticket,Reserved);
            if (at==Inject) { enter(); leave(); return; }
        }
        unsigned state=0,flags=0;
        bool pending=false;
        const bool stable=sample(state,pending,flags);
        const bool first=at==Request || at==Inject;
        Stage next=first ? Reserved : at==Reserved ? First : Quiet;
        if (!stable) next=Unstable;
        else if (!first && station(ticket)!=state) next=Changed;
        else if (pending) next=Busy;
        else next=qualify(state,flags,next);
        if ((ticket&flush) && (next==Reserved || next==First || next==Quiet)) {
            if (state!=0) next=NotOff;
            else if (next==Quiet) next=Executing;
        }
        if ((ticket&cycle) && (next==Reserved || next==First || next==Quiet)) {
            if (state!=6) next=NotAssociated;
            else if (next==Quiet) next=Cycling;
        }
        const uint64_t updated=(set(ticket,next)&~(8191ULL<<24)) |
            (uint64_t(state&7)<<24) | (uint64_t(flags&1023)<<27);
        if (!replace(ticket,updated)) return;
        if (next==Cycling) {
            const Stage result=runCycle();
            for (;;) {
                const auto s=load();
                if (replace(s,set(s,result))) return;
            }
        }
        if (next!=Executing) return;
        // Only this dispatcher consumes published requests. A new producer
        // can still queue but invalidates the result even if it exits early.
        const bool ok=load()==updated && finish() && sample(state,pending,flags) &&
            !state && !pending && flags==9;
        for (;;) {
            const auto s=load();
            const Stage result=stage(s)==Interrupted ? Collision : ok ? Flushed : FlushFailed;
            if (replace(s,set(s,result))) return;
        }
    }
    unsigned result() const { return unsigned(load()>>16)&0x7fffffff; }
};
// The dispatcher is the only consumer of the radio mailbox. Each call to
// pump runs a complete pass. Restore the original ON request after any
// close/drain error unless the controller is shutting down.
template<class Radio> Stage restoreInterface(Radio &radio) {
    if (!radio.healthy()) return Stopped;
    if (!radio.rollback()) return ResumeFailed;
    radio.power(true);
    radio.pump();
    if (!radio.healthy()) return Stopped;
    return radio.idle() ? Reopened : OpenFailed;
}
template<class Radio> Stage cycleInterface(Radio &radio,bool pause=false) {
    if (!radio.healthy() || !radio.up()) return Aborted;
    radio.power(false);
    radio.pump();
    if (!radio.healthy()) return Stopped;
    Stage result=CloseFailed;
    if (radio.off()) {
        radio.pump();
        if (!radio.healthy()) return Stopped;
        result=radio.off() && radio.flush() ? Reopened : DrainFailed;
    }
    if (pause && result==Reopened) {
        for (unsigned attempt=0;attempt<5 && radio.healthy() && radio.off();++attempt) {
            const int rc=radio.prepare();
            if (!rc) return Held;
            result=PrepareFailed;
            if (rc!=1 || attempt==4) break;
            radio.settle();
        }
    }
    const Stage reopened=restoreInterface(radio);
    if (pause && result==Reopened) result=LostHold;
    return reopened==Reopened ? result : reopened;
}
extern Gate gate;
struct Producer {
    Producer() { gate.enter(); }
    ~Producer() { gate.leave(); }
    Producer(const Producer &)=delete;
    Producer &operator=(const Producer &)=delete;
};
}
