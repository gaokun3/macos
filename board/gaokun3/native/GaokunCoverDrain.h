// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Serialized by the cover lock. No USB or IOKit calls while holding it.
// One user spans start(). Each accepted read and worker owns another.
// Delay pipe abort until submission returns, including a synchronous callback.
struct GaokunCoverDrain {
    unsigned users=1, submitting=0;
    bool stopping=false, terminating=false, closed=false;

    bool begin(bool read=false) {
        if(stopping)return false;
        ++users;
        if(read)++submitting;
        return true;
    }
    bool submitted() {
        return --submitting==0 && stopping;
    }
    bool stop() {
        if(stopping)return false;
        stopping=true;
        return submitting==0;
    }
    bool ready() {
        if(!terminating || closed || users)return false;
        closed=true;
        return true;
    }
    bool finish() {
        terminating=true;
        return ready();
    }
    bool end() {
        --users;
        return ready();
    }
};

// Old clients can finish terminating after their replacements are live.
template<class Client>
struct GaokunCoverOwners {
    Client *auxiliary=nullptr, *primary=nullptr;
    void publish(Client *who,bool aux) {
        (aux?auxiliary:primary)=who;
    }
    bool remove(Client *who,bool aux) {
        auto &slot=aux?auxiliary:primary;
        if(slot!=who)return false;
        slot=nullptr;
        return true;
    }
};
