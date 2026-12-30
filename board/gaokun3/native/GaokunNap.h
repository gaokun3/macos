// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// One trial per ticket. Pack phase and expiry together so an expired
// authorization cannot be renewed by an unrelated flush.
class GaokunNap {
    uint64_t word;
    uint32_t dirtyFlag, completed;
    static constexpr uint64_t mask=15;
    uint64_t load() const { return __atomic_load_n(&word,__ATOMIC_ACQUIRE); }
    bool change(uint64_t old,uint64_t next) {
        return __atomic_compare_exchange_n(&word,&old,next,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
    static bool live(uint64_t v,uint64_t now) { return (v>>4)>now; }
    static uint64_t timed(unsigned s,uint64_t now,uint32_t delta) {
        return now<(UINT64_MAX>>4)-delta ? ((now+delta)<<4)|s : 0;
    }
public:
    enum Phase : unsigned { Idle, Prepared, Armed, Queued, Waiting, Rejected, Returned, Expired, Continuing, Recycling };
    unsigned previous() const { return __atomic_load_n(&completed,__ATOMIC_ACQUIRE); }
    // Only a completed return may be retired. Never clear write tracking,
    // failed admissions or timeouts. Each new attempt needs a fresh flush.
    template<class Check> bool recycle(unsigned entries, Check check, bool repeat=false) {
        if (!entries || entries >= (repeat ? UINT32_MAX/8 : 3u) || !change(Returned,Recycling)) return false;
        if (entries != previous()+1 || !check()) {
            (void)change(Recycling,Returned);
            return false;
        }
        __atomic_store_n(&completed,entries,__ATOMIC_RELEASE);
        return change(Recycling,Idle);
    }
    unsigned phase(uint64_t now) const {
        const auto v=load();
        const unsigned p=v&mask;
        return ((p>=Prepared && p<=Queued) || p==Continuing) && !live(v,now) ? unsigned(Expired) : p;
    }
    bool dirty() const { return __atomic_load_n(&dirtyFlag,__ATOMIC_ACQUIRE)!=0; }
    // Internal NVMe queue 1 has one worker. The separate journal uses FUA.
    void writeStarted() {
        __atomic_store_n(&dirtyFlag,1u,__ATOMIC_RELEASE);
        const auto old=load();
        if ((old&mask)==Prepared) (void)change(old,Idle);
    }
    void flushed() { __atomic_store_n(&dirtyFlag,0u,__ATOMIC_RELEASE); }
    bool prepare(uint64_t now) {
        const auto old=load(), next=timed(Prepared,now,3000000u);
        return next && !dirty() && (old&mask)<=Prepared && change(old,next);
    }
    // Drop only an unconsumed preparation. Never reset an accepted demand.
    void cancelPreparation() {
        const auto old=load();
        if ((old&mask)==Prepared || (old&mask)==Armed) (void)change(old,Idle);
    }
    bool arm(uint64_t now) {
        const auto old=load(), next=timed(Armed,now,5000000u);
        return next && !dirty() && (old&mask)==Prepared && live(old,now) && change(old,next);
    }
    bool allows(uint64_t now,bool software,bool finalCheck) const {
        const unsigned p=phase(now);
        return software && (finalCheck ? (p==Queued || p==Continuing) : p==Armed);
    }
    bool queue(uint64_t now) {
        const auto old=load(), next=timed(Queued,now,30000000u);
        return next && !dirty() && (old&mask)==Armed && live(old,now) && change(old,next);
    }
    // Only the gated dark-wake continuation may claim this transition.
    // Preserve the original deadline. PM may still be flushing writes.
    bool continueSleep(uint64_t now) {
        const auto old=load();
        return (old&mask)==Queued && live(old,now) && change(old,(old&~mask)|Continuing);
    }
    // All secondary CPUs are quiesced at this point. No polling or storage
    // calls with IRQs masked. A failed recheck requests an immediate return.
    bool enter(uint64_t now,bool idle) {
        const auto old=load();
        if ((old&mask)!=Continuing) return false;
        const bool ok=idle && !dirty() && live(old,now);
        return change(old,ok?Waiting:Rejected) && ok;
    }
    void finish() { (void)change(Waiting,Returned); }
};
