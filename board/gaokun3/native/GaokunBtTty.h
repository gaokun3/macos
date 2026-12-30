// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

namespace gaokun::bt {
// The controller worker owns UART traffic.
// The opt-in core mode passes H4 through the upstream transport.
struct TtyLink {
    void (*online)(bool);
    bool (*active)();
    unsigned (*opens)();
    unsigned (*pending)();
    unsigned (*take)(unsigned,uint8_t *,unsigned);
    unsigned (*receive)(unsigned,const uint8_t *,unsigned);
    bool (*drained)(unsigned)=nullptr;
    unsigned (*snapshot)(bool *,unsigned *,bool *)=nullptr;
};

struct TtySession {
    TtyLink *link;
    unsigned base=0;

    explicit TtySession(TtyLink *l,bool armed=false,unsigned generation=0):link(l) {
        if(link) {
            base=armed?generation:link->opens();
            link->online(true);
        }
    }
    ~TtySession() {if(link)link->online(false);}
    TtySession(const TtySession &)=delete;
    TtySession &operator=(const TtySession &)=delete;

    unsigned take(uint8_t *p,unsigned n) const {
        return link->take(base+1,p,n);
    }
    unsigned receive(const uint8_t *p,unsigned n) const {
        return link->receive(base+1,p,n);
    }
    bool sameClient() const {
        return link->active() && link->opens()==base+1;
    }
};
} // namespace gaokun::bt
