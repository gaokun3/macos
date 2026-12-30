// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// A display reservation is independent of the software sleep ticket.
// Only a confirmed resume may start another blank-panel qualification.
class GaokunPark {
    unsigned state;
    enum : unsigned { Starting=1, Qualified=2, Parked=15, Claimed=16, Restoring=17, Resumed=26 };
    bool change(unsigned from,unsigned to) {
        return __atomic_compare_exchange_n(&state,&from,to,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
public:
    static bool supports(unsigned seconds) {return seconds==20 || seconds==120;}
    static bool resumed(unsigned result) {return result==Resumed;}
    unsigned load() const {return __atomic_load_n(&state,__ATOMIC_ACQUIRE);}
    bool begin(int cmd) {
        const auto s=load();
        if(s==Resumed)return cmd==1 && change(Resumed,Starting);
        if(s==Starting || s>=Parked)return false;
        if(cmd!=1 && !((cmd==90 || cmd==91) && s==Qualified))return false;
        return change(s,Starting);
    }
    void complete(unsigned result) {__atomic_store_n(&state,result,__ATOMIC_RELEASE);}
    void ready() {complete(Parked);}
    bool entered() const {return load()==Claimed;}
    bool admit() const {
        const auto s=load();
        return s!=Starting && s!=Claimed && s!=Restoring;
    }
    bool claim() {
        const auto s=load();
        if(s==Parked)return change(Parked,Claimed);
        return s!=Starting && s!=Claimed && s!=Restoring;
    }
    // A queued software sleep can receive a temporary PM veto while
    // powerd holds its dark-wake assertion. Only PM can retry and grant
    // entry. The display worker keeps its original deadline.
    static bool cancelForPM(unsigned error,bool queued) {
        return error!=0 && !(queued && error==5);
    }
    bool stop(uint64_t us,bool cancel) {
        if(!cancel && us<8000000)return false;
        if(change(Parked,Restoring))return true;
        // Only the boot CPU ran during the wait. A rejected or abandoned
        // entry must not strand scanout if the worker gets scheduled again.
        return (cancel || us>=30000000) && change(Claimed,Restoring);
    }
};
