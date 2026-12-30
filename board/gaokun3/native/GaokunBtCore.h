// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "gk_runtime.h"
namespace gaokun::bt {
// Gate on the exact open generation throughout the transfer. No global
// descriptor is shared with the board worker or a later UART client.
template<class Port,class Request>
struct CorePump {
    Port &port;
    Request &power;
    TtySession &tty;
    bool fault=false;
    bool gap=false;
    unsigned frames=0;
    uint64_t lastTx=0;
    bool valid() const {return !fault && power.get()==Request::Ready && tty.sameClient();}
    static uint64_t ticks(void *p){
        return static_cast<CorePump *>(p)->power.streamClock()*1000000ULL;
    }
    static size_t send(void *p,const uint8_t *data,size_t n) {
        auto &self=*static_cast<CorePump *>(p);
        if(self.gap) {
            // Only wake acknowledgements and local sleep are legal here.
            if(self.power.get()!=Request::Ready || n!=1 ||
               (data[0]!=0xfc && data[0]!=0xfe)) {self.fault=true;return 0;}
        } else if(!self.valid())return 0;
        // Limit work per FIFO operation. A failed write may already have sent a
        // prefix, so never resubmit the same bytes on this UART.
        if(n>32)n=32;
        if(!self.port.writeBytes(data,n)){self.fault=true;return 0;}
        return n;
    }
    static size_t deliver(void *p,const uint8_t *data,size_t n){
        auto &self=*static_cast<CorePump *>(p);
        if(!self.valid())return 0;
        unsigned put=self.tty.receive(data,unsigned(n));
        if(put>n){self.fault=true;return 0;}
        auto &events=self.power.metrics.events;
        events=put>UINT32_MAX-events?UINT32_MAX:events+put;
        return put;
    }
    // No descriptor owns the line here. Only the IBS link layer can
    // exchange bytes. Never queue an old H4 event for the next opener.
    bool drainControls(qbt *q) {
        // A step can enqueue SLEEP_IND after the transmit phase. Never
        // retry a failed UART write or advance a partially delivered H4.
        if(!gk_runtime_boundary(q))return false;
        for(unsigned i=0;i<2;++i) {
            qbt_step(q);
            if(fault || gk_runtime_failed(q))return false;
            if(gk_runtime_idle(q))return true;
        }
        return false;
    }
    const char *serviceGap(qbt *q) {
        if(!gk_runtime_idle(q) && !drainControls(q))return "core-gap-tx";
        for(unsigned controls=0;port.pendingRx();++controls) {
            uint8_t b=0;
            if(controls>=32 || !port.readBytes(&b,1) || port.rxErrors() ||
               (b!=0xfd && b!=0xfe && b!=0xfc))return "core-gap";
            if(qbt_receive(q,&b,1)!=1)return "core-gap-rx";
            if(!drainControls(q))return "core-gap-tx";
        }
        // Idle expiry may require sending a sleep indication even if no
        // interrupt or new client wakes this polling worker.
        if(!drainControls(q))return "core-gap-tx";
        return nullptr;
    }
    const char *run(void (*pauseMs)(unsigned),bool resident=false){
        if(!pauseMs || !tty.link || !power.streamClock || !tty.link->drained ||
           tty.base==UINT32_MAX)return "core-profile";
        if(resident ? !tty.link->snapshot : !valid())return "core-owner";
        qbt_platform ops{};
        ops.context=this;
        ops.now_ns=ticks;
        ops.uart_write=send;
        ops.receive=deliver;
        ops.uart_drained=[](void *){return true;}; // GENI writes wait for CMD_DONE.
        // Keep the vote until board teardown. There is no RX wake IRQ here.
        ops.clock=[](void *,bool on){return on?0:-1;};
        auto *q=gk_runtime_attach(&ops);
        if(!q)return "core-busy";
        struct Detach {struct qbt *q; ~Detach(){gk_runtime_detach(q);}} guard{q};
        auto &m=power.metrics;
        if(resident)gk_runtime_track(q);
        gap=resident;
        m.sessions=resident?0:1;
        uint64_t prev=power.streamClock(),progress=prev;
        lastTx=prev;
        bool pending=false;
        uint8_t held=0;
        for(;;){
            const auto now=power.streamClock();
            if(now<prev)return "core-clock";
            prev=now;
            if(port.rxErrors() || fault || gk_runtime_failed(q))return "core-uart";
            if(power.get()!=Request::Ready)return "core-cancel";
            if(!gap && !tty.sameClient()){
                unsigned gen=tty.base+1;
                if(pending || !gk_runtime_boundary(q) || !tty.link->drained(gen))
                    return "core-undrained";
                if(!resident) {
                    if(!frames || tty.link->active() || tty.link->opens()!=gen || port.pendingRx())
                        return "core-undrained";
                    gk_runtime_counts(q,&m.wake,&m.sleep,&m.ack);
                    return power.move(Request::Ready,Request::Verified)?"power-ok":"core-close";
                }
                // base now identifies the last fully drained generation.
                tty.base=gen;
                gap=true;
            }
            if(gap) {
                if(const char *why=serviceGap(q))return why;
                bool active=false,stopping=false;
                unsigned drained=0;
                const unsigned gen=tty.link->snapshot(&active,&drained,&stopping);
                if(m.sessions && drained!=tty.base)return "core-undrained";
                if(!active) {
                    if(gen!=tty.base)return "core-generation";
                    if(stopping) {
                        gk_runtime_counts(q,&m.wake,&m.sleep,&m.ack);
                        return power.move(Request::Ready,Request::Verified)?"power-ok":"core-close";
                    }
                    pauseMs(1);
                    continue;
                }
                if(stopping || tty.base==UINT32_MAX || gen!=tty.base+1 || !tty.sameClient())
                    return "core-generation";
                gap=false;
                ++m.sessions;
                progress=now;
            }
            qbt_step(q);
            if(fault || gk_runtime_failed(q))return "core-tx";
            for(unsigned i=0;i<256 && (pending || port.pendingRx());++i){
                if(!pending && (!port.readBytes(&held,1) || port.rxErrors()))return "core-rx";
                if(!qbt_receive(q,&held,1)){pending=true;break;}
                pending=false;
                if(fault || gk_runtime_failed(q))return "core-frame";
            }
            const auto cap=qbt_transmit_capacity(q);
            if(cap && tty.link->pending()){
                uint8_t part[128];
                unsigned max=cap>sizeof(part)?sizeof(part):unsigned(cap);
                unsigned n=tty.take(part,max);
                if(n>max || !valid())return "core-generation";
                if(n){
                    if(qbt_transmit(q,part,n))return "core-input";
                    if(frames<UINT32_MAX)++frames; // TX chunks, not HCI commands
                    m.queries=frames;
                    lastTx=now;
                    __atomic_store_n(&power.phase,frames,__ATOMIC_RELEASE);
                }
            }
            qbt_step(q);
            if(fault || gk_runtime_failed(q))return "core-fault";
            if(!pending && gk_runtime_idle(q))progress=now;
            if(now-progress>3000)return "core-stall";
            if(now-lastTx>m.quietMs)m.quietMs=now-lastTx>UINT32_MAX?UINT32_MAX:unsigned(now-lastTx);
            pauseMs(1);
        }
    }
};
} // namespace gaokun::bt
