// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunIrq.h"
#include <cassert>
#include <cstdio>
namespace {
using namespace gaokun;
enum Variant { Clean, Mixed, Lost, Blocked, Duplicate, BadReadback, ArmFault };
struct Peer {
    Events events;
    void (*handler[lineCount])(void *);
    void *cookies[lineCount];
    unsigned int mask, keep, hits, cleared, mode;
};
Peer *peer;
unsigned slot(uint32_t id) {
    for (unsigned i=0; i<lineCount; ++i) if (gicIds[i] == id) return i;
    assert(false);
    return 0;
}
int attach(uint32_t id, bool edge, void (*fn)(void *), void *ctx, uint32_t *bits, uint64_t *router) {
    unsigned n=slot(id);
    if (peer->mode==Duplicate && n==4) return -1;
    assert(!edge && !peer->handler[n]);
    peer->handler[n]=fn;
    peer->cookies[n]=ctx;
    *bits = peer->mode==BadReadback ? 6 : 2;
    *router=0;
    if (peer->mode==ArmFault) fn(ctx);
    return 0;
}
int mask(uint32_t id, bool disabled) {
    assert(disabled && peer->handler[slot(id)]);
    peer->mask |= 1u<<slot(id);
    return 0;
}
int read(void *cookie, size_t off, uint32_t *out) {
    assert(peer->keep==1);
    if (cookie==&peer->events.gmu) {
        assert(off==0x9310*4);
        *out=peer->mode==Blocked;
    } else {
        assert(off==0x201*4);
        ++peer->hits;
        *out=0x100000 | (peer->mode==Mixed ? 0x200 : 0);
    }
    return 0;
}
int write(void *cookie, size_t off, uint32_t val) {
    if (cookie==&peer->events.gmu) {
        assert(off==0x50c3*4 && val<=1);
        peer->keep=val;
    } else {
        assert(off==0x37*4 && peer->keep && peer->hits==1);
        if (peer->mode==Lost) return -1;
        peer->cleared=val;
    }
    return 0;
}
int barrier(void *) { return 0; }
}
void irqTests() {
    for (unsigned mode=Clean; mode<=ArmFault; ++mode) {
        Peer p{};
        peer=&p;
        p.mode=mode;
        auto &e=p.events;
        e.attach=attach;
        e.mask=mask;
        e.gpu={&e.gpu,0x40000,read,nullptr,write,nullptr,barrier};
        e.gmu={&e.gmu,0x26000,read,nullptr,write,nullptr,barrier};
        assert(armEvents(e,Step::CpPrepare)!=0 && !e.installed);
        int rc=armEvents(e,Step::Translation);
        if (mode>=Duplicate) {
            assert(rc && faulted(e) && p.mask==8 && e.installed==8);
            continue;
        }
        assert(!rc && e.installed==120);
        assert(!armEvents(e,Step::Gmu) && e.installed==126);
        assert(!armEvents(e,Step::CpPrepare) && e.installed==127);
        p.handler[0](p.cookies[0]);
        assert(!p.keep);
        if (mode==Clean) {
            assert(e.completed==1 && !p.mask && !faulted(e) && p.cleared==0x100000);
            p.handler[6](p.cookies[6]);
            assert(e.first==713 && p.mask==64);
        } else {
            assert(!e.completed && e.first==332 && p.mask==1);
            assert(p.hits==(mode==Blocked ? 0u : 1u));
        }
        unsigned hits=p.hits;
        p.handler[0](p.cookies[0]);
        assert(faulted(e) && p.hits==hits);
        stopEvents(e);
        assert(e.masked==127 && p.mask==127);
    }
    puts("PASS IRQ phases, ownership conflict, attach race, fenced GX, error+completion, W1C failure and CB1 fault");
}
