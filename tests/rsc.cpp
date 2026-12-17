// SPDX-License-Identifier: BSD-2-Clause-Patent
// Isolated response model. No hardware access.
#include "GaokunRsc.h"
#include <cassert>
#include <cstdio>
using namespace gaokun;
namespace {
struct Peer {
    uint32_t r[16384]{};
    unsigned slot, stride, status, ctrl, bell, writes, fault;
    uint64_t now;
    unsigned base() const { return 0xd00 + slot * 672; }
    uint32_t &reg(unsigned n) { return r[(base()+n)/4]; }
    int setup(uint32_t id, unsigned channel) {
        slot = channel;
        bool v3 = (id >> 16) == 3;
        stride = v3 ? 24 : 20;
        status = v3 ? 0x40 : 0x3c;
        ctrl = v3 ? 0x24 : 0x14;
        r[0] = id;
        r[3] = (16u << 27) | (8u << 12);
        r[0xd00/4] = 3;
        for (unsigned i=0; i<2; i++) r[(0xd00+i*672+ctrl+4)/4]=1;
        return 0;
    }
};
int rd(void *c, size_t off, uint32_t *v) {
    assert(off < 65536 && !(off & 3));
    *v = static_cast<Peer *>(c)->r[off/4];
    return 0;
}
int wr(void *c, size_t off, uint32_t v) {
    auto &m = *static_cast<Peer *>(c);
    ++m.writes;
    if (off == 0xd08) {
        assert(v == (1u << m.slot));
        m.r[0xd04/4] &= ~v;
        return 0;
    }
    assert(off >= m.base() && off < m.base()+672 && !(off & 3));
    if (m.fault == 1) return -1;
    m.r[off/4] = v;
    if (off == m.base()+m.ctrl && v == 0x01010000) {
        assert(m.reg(m.ctrl+8) == 7 && m.reg(m.ctrl-4) == 7);
        assert(++m.bell <= 2);
        const uint32_t address[2][3] = {{0x30010,0x30000,0x30050},{0x50000,0x50004,0x500ac}};
        const uint32_t value[2][3] = {{2,5,3},{0x60000000u|(9u<<14)|7000u,
                                                0x60000000u|(5u<<14)|1603u,0x60000009u}};
        for (unsigned i=0; i<3; i++) {
            unsigned status = m.status + m.stride*i;
            assert(m.reg(status-12) == 0x10108 && m.reg(status-8)==address[m.bell-1][i]);
            assert(m.reg(status-4) == value[m.bell-1][i]);
            m.reg(status) = (m.fault == 2 && i==2) ? 0x100 : 0x10100;
        }
        if (m.fault != 3) m.r[0xd04/4] |= 1u<<m.slot;
    }
    return 0;
}
int ok(void *) {return 0;}
int now(void *c, uint64_t *v) {*v=static_cast<Peer *>(c)->now; return 0;}
int wait(void *c, unsigned n) {static_cast<Peer *>(c)->now += n; return 0;}
} // namespace

void rscTests(const Power &p) {
    for (unsigned i=0; i<10; ++i) {
        Peer m{};
        m.setup(i == 0 ? 0x20700 : 0x30000, i % 2);
        Rsc r{};
        r.io={&m,65536,rd,nullptr,wr,nullptr,ok};
        r.cookie=&m; r.healthy=ok; r.nowUs=now; r.waitUs=wait;
        r.lease={true,true,m.slot,3,5,1,{9,5,0},{7000,99,1}};
        Grant g{};
        assert(voteRsc(r, Vote::Bandwidth, p, g) && !m.writes);
        if (i==2) r.lease.known=false;
        if (i==3) m.r[0xd04/4]=1;
        if (i==4) m.reg(m.ctrl+8)=1;
        if (i==5) r.lease.exclusive=false;
        if (i==6) m.r[0]=0x50000;
        if (i>=7) m.fault=i-6;
        int rc=voteRsc(r, Vote::Rails, p, g);
        if (i<2) {
            assert(!rc && r.confirmed==3 && !g.peakKbps && g.cx==5 && g.mx==2 && g.gfx==3);
            assert(!voteRsc(r, Vote::Bandwidth, p, g));
            assert(g.mc0==7000 && g.sh0==1603 && g.acv==9 && r.confirmed==6 && m.bell==2);
        } else {
            assert(rc && !r.confirmed && !g.gfx);
            if (i<7) assert(!m.writes);
            if (i==8) assert(rc==-52);
            if (i==9) assert(rc==-51);
        }
        unsigned writes=m.writes;
        assert(voteRsc(r, Vote::Rails, p, g) && m.writes==writes);
    }
    puts("PASS DRV2 simulated v2.7 and v3, existing votes preserved, partial/stale/missing ACK rejected");
}
