// SPDX-License-Identifier: BSD-2-Clause-Patent
// WCN6855 single-owner Ethernet bridge. Linux fc0dc32e166 ath11k
// rx_desc.h, hw.c (WCN6855), dp.h, dp_rx.c, dp_tx.c and hal_tx.c.
// No extra mappings. BSD callbacks have no access to the device rings.
#pragma once
#include "GaokunWifiTx.h"

namespace gaokun::wifi::w5 {
struct NetPath {
    using Link=unsigned (*)(const uint8_t *,uint32_t);
    using Output=unsigned (*)(uint8_t *,unsigned);
    using Input=bool (*)(const uint8_t *,unsigned);
    Link link=nullptr;
    Output output=nullptr;
    Input input=nullptr;
    unsigned state=0,unit=0,ip=0,reposts=0,submitted=0,completed=0,acked=0,received=0;
    unsigned drops=0,dropMask=0,dhcp=0,arp=0,echo=0,err=0;
    // R35 GaokunWifiNet.cpp note_frame (691328224104), reduced to
    // direction/flag bits. Do not keep packet identities or names.
    unsigned dns=0,tcp=0,web=0;
    uint32_t xid=0,lease=0;
    uint64_t pn[2][17]{},lastCheck=0,since=0;
    uint32_t cookie=0,address=0;
    bool took=false,returned=false,closed=false;
    uint8_t frame[1514]{};
    bool enabled() const {return link!=nullptr;}
    bool active() const {return state==4 && !closed;}
    void stop() {
        if(!enabled() || closed)return;
        closed=true;
        if(state)link(nullptr,0);
        state=5;ip=0;
    }
    bool fail(unsigned code) {err=code;stop();return false;}
    void reject(unsigned bit) {++drops;dropMask|=bit;}
    // Observations only. Never log addresses or cause a DHCP transaction.
    void observe(const uint8_t *p,unsigned n,bool inbound,const uint8_t *mac) {
        if(n<14)return;
        const unsigned type=wd::getBe16(p+12);
        if(type==0x806 && n>=42) {arp|=inbound?2:1;return;}
        if(type!=0x800 || n<34 || p[14]>>4!=4)return;
        const unsigned h=(p[14]&15)*4, size=wd::getBe16(p+16);
        if(h<20 || size<h+8 || size>n-14 || (wd::getBe16(p+20)&0x3fff))return;
        const auto *u=p+14+h;
        if(p[23]==1 && (u[0]==0 || u[0]==8)) {
            echo|=1U<<((inbound?2:0)+(u[0]==0));return;
        }
        const unsigned remote=wd::getBe16(u+(inbound?0:2));
        const unsigned dir=inbound?2:1;
        if(p[23]==6 && size-h>=20) {
            const unsigned th=(u[12]>>4)*4;
            if(th<20 || th>size-h)return;
            const uint8_t flags=u[13];
            if(!inbound && (flags&0x12)==0x02)tcp|=1;
            if(inbound && (flags&0x12)==0x12)tcp|=2;
            if(inbound && (flags&4))tcp|=4;
            if(size-h>th && !(flags&4) && (remote==80 || remote==443))web|=dir;
            return;
        }
        if(p[23]==17 && remote==53) {
            const unsigned len=wd::getBe16(u+4);
            if(len>=20 && len<=size-h && bool(u[10]&0x80)==inbound)dns|=dir;
            return;
        }
        if(p[23]!=17 || wd::getBe16(u)!=(inbound?67U:68U) ||
           wd::getBe16(u+2)!=(inbound?68U:67U))return;
        const unsigned len=wd::getBe16(u+4);
        if(len<248 || len>size-h)return;
        const auto *b=u+8;
        if(b[0]!=(inbound?2:1) || b[1]!=1 || b[2]!=6 || memcmp(b+28,mac,6) ||
           getLe32(b+236)!=0x63538263)return;
        const auto id=getLe32(b+4);
        for(unsigned i=240;i<len-8;) {
            const unsigned tag=b[i++];
            if(tag==255)return;
            if(!tag)continue;
            if(i>=len-8)return;
            const unsigned count=b[i++];
            if(count>len-8-i)return;
            if(tag==53 && count==1) {
                const unsigned m=b[i];
                if(!inbound && (m==1 || m==3)) {
                    if(m==1 || xid!=id){lease=0;ip=0;dhcp=0;}
                    xid=id;dhcp|=m==1?1:4;
                } else if(inbound && id==xid) {
                    if(m==2 && (dhcp&1))dhcp|=2;
                    if(m==5 && (dhcp&4) && getLe32(b+16)) {
                        dhcp|=8;lease=getLe32(b+16);
                    }
                    if(m==6){lease=0;ip=0;dhcp=0;}
                }
                return;
            }
            i+=count;
        }
    }
    // Only complete, single-MSDU Ethernet frames from the selected AP.
    // Validate HW decryption and PN separately for data and group keys.
    // mpdu_start at 144 = 96 + 40 + 4 padding + 4 tag. PN in LE words.
    void receive(const uint8_t *buf,const uint8_t *p,unsigned n,
                 const uint8_t *local,const uint8_t *ap) {
        if(!active())return;
        const uint32_t att=getLe32(buf+88), done=getLe32(buf+92);
        const auto *mpdu=buf+144;
        const uint32_t info=getLe32(mpdu+44), enc=getLe32(mpdu+28);
        // RX_ATTENTION_INFO1_DIRECTED (25) is normal for unicast. Reject
        // fragments, length, FCS, decrypt and integrity errors.
        constexpr uint32_t invalid=0xfd833380U;
        if(n<14 || n>1514 || !(done>>31) || (att&invalid) ||
           (getLe32(buf+44)&0x30000000U)!=0x30000000U) return reject(1);
        if((done&0x1c00U) || !(info&0x200) || ((enc>>2)&15)!=6)return reject(2);
        if((info&0x7400dU)!=0x5000dU || memcmp(mpdu+66,ap,6))return reject(4);
        // Select the replay domain by 802.11 receiver, not by an inner
        // Ethernet multicast destination delivered over a pairwise key.
        const unsigned group=mpdu[60]&1;
        if(memcmp(mpdu+60,group?p:local,6) || (!(p[0]&1) && memcmp(p,local,6)) ||
           (p[6]&1) || !memcmp(p+6,local,6))return reject(8);
        const uint64_t seq=getLe32(mpdu+12)|(uint64_t(getLe16(mpdu+16))<<32);
        auto &last=pn[group][(info&128)?(enc>>15)&15:16];
        if(!seq || seq<=last)return reject(16);
        last=seq;
        const auto type=wd::getBe16(p+12);
        if(type!=0x800 && type!=0x806 && type!=0x86dd)return reject(32);
        if(!input(p,n))return reject(64);
        ++received;observe(p,n,true,local);
    }
    template<class IO,class Path> bool pump(IO &io,Path &path,const uint8_t *mac,uint64_t now) {
        namespace a=GaokunWifi::Smmu::dp;
        if(!active() || !io.healthy())return fail(1);
        const auto &src=path.srcRing(),&dst=path.dstRing();
        const auto tp=*path.word(a::pointers.off()+4*src.id);
        const auto hp=*path.word(a::pointers.off()+4*dst.id);
        io.clean(path.base,0);
        // First two slots belong to EAPOL. At most one further frame in flight.
        const unsigned prior=((completed+2)%64)*8, end=(prior+8)%512;
        const bool busy=completed!=submitted;
        if((tp!=prior && (!busy || tp!=end)) || (hp!=prior && (!busy || hp!=end)) ||
           (took && tp!=end) || (returned && hp!=end))return fail(2);
        if(busy) {
            if(now<since || now-since>3000)return fail(3);
            if(tp==end)took=true;
            if(!returned && hp==end) {
                auto *d=path.word(a::umac.off()+4096*dst.page+4*prior);
                const uint32_t lo=d[0],hi=d[1],info=d[2];
                if(lo!=address || hi!=cookie || (info&0x800001c0U) ||
                   ((info&7)!=0 && (info&7)!=3))return fail(4);
                if(!(info&7) && !((info>>13)&15))++acked;
                if(!io.healthy())return fail(1);
                io.clean(path.base,0);io.write(dst.bell(),end);
                if(!io.good)return fail(1);
                returned=true;
            }
            if(!took || !returned)return true;
            ++completed;took=returned=false;
        }
        const unsigned len=output(frame,sizeof(frame));
        if(!len)return true;
        if(len<14 || len>sizeof(frame) || memcmp(frame+6,mac,6))return fail(5);
        const auto type=wd::getBe16(frame+12);
        if(type!=0x800 && type!=0x806 && type!=0x86dd)return true;
        // DP_TX_DESC_ID_MSDU_ID [18:2]. Reserve 1/2 and their RO pages for EAPOL.
        const unsigned page=2+submitted%(a::tx.pages-2);
        wd::TclTxParams prm{};
        prm.dmaIova=a::tx.addr()+page*4096;
        prm.cookieId=(3+submitted%131069U)<<2;
        prm.dataLen=uint16_t(len);prm.encap=wd::HalTclEncap::Ethernet;
        prm.encrypt=wd::HalEncryptType::Ccmp128;
        auto d=wd::packTclDataCmd(prm,0);
        d.info0|=(2U<<14)|(1U<<16);
        address=d.bufAddrLow;cookie=d.bufAddrHighAndCookie;
        memcpy(path.base+a::tx.off()+4096*page,frame,len);
        auto *slot=path.base+a::umac.off()+4096*src.page+4*((submitted+2)%64)*8;
        wd::putLe32(slot,PairwiseTx::header);
        memcpy(slot+4,&d,sizeof(d));
        io.clean(path.base,0);
        if(!io.healthy())return fail(1);
        io.write(src.bell(),((submitted+3)%64)*8);
        if(!io.good)return fail(1);
        ++submitted;since=now;observe(frame,len,false,mac);
        return true;
    }
};
} // namespace gaokun::wifi::w5
