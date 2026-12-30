// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunBtQca.h"
#include "GaokunBtTty.h"
#include "GaokunBtCore.h"

namespace gaokun::bt {
// The root control descriptor owns one hardware lifetime. Soft standby
// only changes TTY generations. Preserve the control ABI state numbers.
struct PowerRequest {
    enum State : unsigned { Idle, Starting, Ready, Verified=4, Stopping, Off, Failed, Arming, Armed };
    unsigned state=Idle, opened=0, baseOpens=0, phase=0;
    static constexpr unsigned cycle=1;
    TtyLink *tty=nullptr;
    uint64_t (*streamClock)()=nullptr;
    struct {
        unsigned queries=0,events=0,sessions=0,quietMs=0,wake=0,sleep=0,ack=0;
    } metrics{};
    bool arm() {
        if(!tty || !streamClock || !move(Idle,Arming))return false;
        baseOpens=tty->opens();
        if(baseOpens==UINT32_MAX || tty->active()) {
            finish(false);
            return false;
        }
        return move(Arming,Armed);
    }
    bool begin(bool fromOpen) {
        return !fromOpen && get()==Armed && tty->opens()==baseOpens && move(Armed,Starting);
    }
    bool claim() {
        unsigned zero=0;
        return __atomic_compare_exchange_n(&opened,&zero,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
    }
    State get() const {return State(__atomic_load_n(&state,__ATOMIC_ACQUIRE));}
    bool move(State from,State to) {
        unsigned prev=from;
        return __atomic_compare_exchange_n(&state,&prev,unsigned(to),false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
    void stop() {
        for(;;) {
            const auto s=get();
            if(s==Arming || s==Armed) {
                if(move(s,Failed))return;
                continue;
            }
            if(s==Idle || s>=Stopping || move(s,Stopping))return;
        }
    }
    void close() {
        stop();
        __atomic_store_n(&opened,0u,__ATOMIC_RELEASE);
    }
    // Release the status only after shutdown and GPIO/clock checks.
    void finish(bool ok) {__atomic_store_n(&state,unsigned(ok?Off:Failed),__ATOMIC_RELEASE);}
};

// An interrupted client cannot keep the controller alive. Each packet already
// in flight may finish, but the next packet must see the cancellation.
template<class Port>
struct StartingPort {
    Port &port;
    PowerRequest &power;
    bool writeBytes(const uint8_t *p,size_t n) {
        return power.get()==PowerRequest::Starting && port.writeBytes(p,n);
    }
    bool changeRate(const uint8_t *p,size_t n,void (*wait)(unsigned)) {
        return power.get()==PowerRequest::Starting && port.changeRate(p,n,wait);
    }
    bool pendingRx(){return port.pendingRx();}
    bool readBytes(uint8_t *p,size_t n) {return port.readBytes(p,n);}
};

template<class Port>
const char *holdPower(PowerRequest &power, Port &port, const LocalInfo &info,void (*pauseMs)(unsigned)) {
    using P=PowerRequest;
    if(!pauseMs || port.rxErrors() || power.get()!=P::Starting)return "not-ready";

    if(!power.tty || power.tty->opens()!=power.baseOpens)return "tty-owner";
    TtySession tty(power.tty,true,power.baseOpens);
    if(!power.move(P::Starting,P::Ready))return "not-ready";
    return CorePump<Port,PowerRequest>{port,power,tty}.run(pauseMs,true);
}
} // namespace gaokun::bt
