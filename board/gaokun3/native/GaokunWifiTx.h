// SPDX-License-Identifier: BSD-2-Clause-Patent
// WCN6855 hw2.1 single STA. ath11k fc0dc32e1664 dp.c, dp_tx.c, hal_tx.c,
// wmi.c:4934. See WCN6855-macOS 1bbd7086915f ieee80211_pae_output.c
// send_4way_msg2/4. w6=3 follows Ath12kWifi b5c542a nw_sta.c:417-495
// with explicit ACK and key-completion gates. w6=4 hands off to NetPath.
#pragma once
#include "GaokunWifiSta.h"
#include "GaokunWifiCrypto.h"
#include "GaokunWifiSmmu.h"

namespace gaokun::wifi::w5 {
namespace wc=GkWifiCrypto;
namespace wd=GkWifiData;
enum class KeyError : unsigned {
    Ok, Unwrap, Rsn, Group, Format, NoAck, Timeout, Lost, BadEvent, Rejected, Queue
};
struct TxProgress {
    bool sent=false, consumed=false, done=false;
    unsigned source=0, reason=0;
    bool ack() const {return consumed && done && !source && !reason;}
};
struct KeyProgress : TxProgress {
    uint64_t initialRsc=0;
    unsigned issued=0, accepted=0, status=0;
    bool authQueued=false;
    KeyError error=KeyError::Ok;
    unsigned commands() const {return issued+unsigned(authQueued);}
};
struct PairwiseTx : TxProgress {
    enum class Error : unsigned { Ok, Index, Return, Source, Expired, Context, Nonce, Link };
    static constexpr unsigned bytes=14+99+sizeof(Station::rsn);
    // MAC 0, MSDU 1, pool 0. No cookie or slot reuse for this lifetime.
    static constexpr uint32_t cookie=1U<<2;
    static constexpr uint32_t address=GaokunWifi::Smmu::dp::tx.addr();
    static constexpr uint32_t header=(324U<<1)|(sizeof(wd::HalTclDataCmd)<<10);
    bool live=false,enabled=false,pending=false,valid=false,confirm=false;
    unsigned invalid=0,groupId=0;
    KeyProgress finish{};
    static constexpr unsigned lastBytes=14+99;
    // Distinct RO slot and distinct MSDU cookie. No DMA buffer recycling.
    static_assert(GaokunWifi::Smmu::dp::tx.pages>=2);
    Error error=Error::Ok;
    struct Secrets {
        uint8_t pmk[32],snonce[32],anonce[32],kck[16];
        uint64_t replay,rsc;
        uint8_t kek[16],tk[16],gtk[16];
    } key{};
    uint64_t when=0;
    static bool nonzero(const uint8_t *p,unsigned n) {
        uint8_t x=0;
        while(n--)x|=*p++;
        return x!=0;
    }
    void clear() {wc::secureZero(&key,sizeof(key));pending=false;live=false;}
    bool fail(Error e) {if(error==Error::Ok)error=e;clear();return false;}
    bool provision(const uint8_t *file,size_t len,const JoinTarget &target,const uint8_t *nonce) {
        if(enabled || !target.hash || !file || !nonce || len!=4096 ||
           memcmp(file,"GK3PMK01",8) || memcmp(file+8,target.token,12) ||
           !nonzero(file+20,32) || !nonzero(nonce,32) || nonzero(file+52,4096-52))return false;
        memcpy(key.pmk,file+20,32);
        memcpy(key.snonce,nonce,32);
        enabled=live=true;
        return true;
    }

    void stop(KeyError why) {
        if(finish.error==KeyError::Ok && !finish.authQueued)finish.error=why;
        clear();
    }

    // Compare the authenticated RSNE to the AP advertisement, not the
    // smaller RSNE sent by our station. Require exactly one CCMP-128 GTK.
    KeyError parseData(const Station &sta,const uint8_t *data,unsigned bytes) {
        bool rsn=false;
        const uint8_t *group=nullptr;
        for(unsigned i=0;i<bytes;) {
            const unsigned tag=data[i++];
            if(tag==221 && !nonzero(data+i,bytes-i))break; // dd 00.. padding
            if(i==bytes)return KeyError::Format;
            const unsigned n=data[i++];
            if(n>bytes-i)return KeyError::Format;
            const auto *p=data+i;
            if(tag==48) {
                if(rsn || !n || n!=sta.beaconRsnBytes || memcmp(p,sta.beaconRsn,n))
                    return KeyError::Rsn;
                rsn=true;
            } else if(tag==221 && n>=4 && getLe32(p)==0x01ac0f00U) {
                if(group || n!=22 || !(p[4]&3) || (p[4]&0xf8) || p[5] ||
                   !nonzero(p+6,16))return KeyError::Group;
                group=p;
            }
            i+=n;
        }
        if(!rsn)return KeyError::Rsn;
        if(!group)return KeyError::Group;
        groupId=group[4]&3;
        memcpy(key.gtk,group+6,16);
        return KeyError::Ok;
    }

    void acceptM3(const Station &sta,const uint8_t *e,const wd::EapolKeyInfo &k) {
        uint8_t plain[128]{};
        KeyError rc=KeyError::Unwrap;
        if(wc::aes128KeyUnwrap(key.kek,e+99,k.keyDataLen,plain,sizeof(plain))) {
            rc=parseData(sta,plain,k.keyDataLen-8);
        }
        wc::secureZero(plain,sizeof(plain));
        wc::secureZero(key.kek,sizeof(key.kek));
        if(rc!=KeyError::Ok){stop(rc);return;}
        if(e[71] || e[72]){stop(KeyError::Format);return;}
        key.rsc=getLe32(e+65)|(uint64_t(getLe16(e+69))<<32);
        finish.initialRsc=key.rsc;
        key.replay=k.replayCounter;
    }

    // Caller already matched unicast DA/SA against the selected STA/AP.
    // Copy only from the private completed-RX snapshot. Ignore retries after
    // the first accepted M1. Never reply to different nonces in this attempt.
    void receive(const Station &sta,uint8_t *p,unsigned len,const wd::EapolKeyInfo &k) {
        if(!live || error!=Error::Ok || valid || len<113 || k.descriptorType!=2 ||
           k.keyLen!=16 || (p[14]!=1 && p[14]!=2) ||
           113U+k.keyDataLen!=len || wd::getBe16(p+16)!=95U+k.keyDataLen)return;
        auto *e=p+14;
        if(!sent && !pending && k.keyInfo==0x008a && k.kind==wd::EapolMsgKind::Msg1) {
            if(!nonzero(e+17,32) || !memcmp(e+17,key.snonce,32)) {fail(Error::Nonce);return;}
            key.replay=k.replayCounter;
            memcpy(key.anonce,e+17,32);
            pending=true;
        } else if(sent && k.kind==wd::EapolMsgKind::Msg3 && k.keyInfo==0x13ca &&
                  k.keyDataLen>=24 && !(k.keyDataLen&7) && k.replayCounter>key.replay &&
                  !memcmp(e+17,key.anonce,32)) {
            uint8_t got[16],expect[16];
            memcpy(got,e+81,16);
            memset(e+81,0,16);
            wc::computeEapolMic128(key.kck,e,len-14,expect);
            valid=wc::constTimeEq(got,expect,16);
            wc::secureZero(expect,16);
            wc::secureZero(got,16);
            if(valid && confirm)acceptM3(sta,e,k);
            else if(valid)clear();
            else if(invalid<127)++invalid;
        }
    }
    void message2(uint8_t *frame,const uint8_t *ap,const uint8_t *local) {
        memset(frame,0,bytes);
        memcpy(frame,ap,6);memcpy(frame+6,local,6);
        frame[12]=0x88;frame[13]=0x8e;
        auto *e=frame+14;
        e[0]=2;e[1]=3;e[3]=bytes-18;
        e[4]=2;e[5]=1;e[6]=0x0a; // pairwise MIC, HMAC-SHA1-128, RSN key length zero
        wc::storeBe64(e+9,key.replay);
        memcpy(e+17,key.snonce,32);
        e[98]=sizeof(Station::rsn);
        memcpy(e+99,Station::rsn,sizeof(Station::rsn));
        wc::PtkKeys ptk{};
        wc::deriveWpa2Ptk(key.pmk,ap,local,key.anonce,key.snonce,ptk);
        memcpy(key.kck,ptk.kck,16);
        if(confirm) {
            memcpy(key.kek,ptk.kek,16);
            memcpy(key.tk,ptk.tk,16);
        }
        wc::secureZero(&ptk,sizeof(ptk));
        wc::secureZero(key.pmk,32);
        wc::secureZero(key.snonce,32);
        wc::computeEapolMic128(key.kck,e,bytes-14,e+81);
    }

    void message4(uint8_t *frame,const uint8_t *ap,const uint8_t *local) {
        memset(frame,0,lastBytes);
        memcpy(frame,ap,6);memcpy(frame+6,local,6);
        frame[12]=0x88;frame[13]=0x8e;
        auto *e=frame+14;
        e[0]=2;e[1]=3;e[3]=95;e[4]=2;e[5]=3;e[6]=0x0a;
        wc::storeBe64(e+9,key.replay);
        wc::computeEapolMic128(key.kck,e,lastBytes-14,e+81);
        wc::secureZero(key.kck,sizeof(key.kck));
    }

    // ath11k wmi.h:669-671,1157-1159,4652. START_RESP=0x5001,
    // STOPPED=0x5002, INSTALL_KEY_COMPLETE=0x5003. One outstanding key.
    void event(W5ControlSession::Received r,const Station &sta) {
        auto &k=finish;
        if(!confirm || !live || !r.wmi || r.len<4 || (getLe32(r.wmi)&0xffffff)!=0x5003)return;
        if(!k.ack() || k.issued!=k.accepted+1 || k.issued>2 || sta.lost)
            return stop(KeyError::BadEvent);
        WmiTlvReader reader(r.wmi+4,r.len-4);
        WmiTlvView item{};
        const uint8_t *p=nullptr;
        while(reader.next(item))if(item.tag==42) {
            if(p || item.len<24)return stop(KeyError::BadEvent);
            p=item.data;
        }
        bool group=k.issued==2;
        if(!p || reader.malformed() || getLe32(p) || memcmp(p+4,sta.ap.bssid,6) ||
           getLe32(p+12)!=(group?groupId:0) || getLe32(p+16)!=unsigned(group))
            return stop(KeyError::BadEvent);
        k.status=getLe32(p+20);
        if(k.status)return stop(KeyError::Rejected);
        ++k.accepted;
    }

    // ath11k mac.c:4556 and wmi.c:1859: both STA keys use the AP peer.
    // WMI_PEER_AUTHORIZE only reports command submission, never a DHCP lease.
    unsigned nextCommand(const Station &sta,uint8_t (&cmd)[128]) const {
        const auto &k=finish;
        if(!confirm || !live || !valid || !k.ack() || k.error!=KeyError::Ok ||
           k.issued!=k.accepted || k.authQueued || sta.lost || sta.phase!=Phase::UpQueued ||
           sta.error!=JoinErr::Ok || !sta.aid || !sta.target.matches(sta.ap))return 0;
        if(k.accepted<2) {
            const bool group=k.accepted==1;
            return unsigned(wd::buildInstallKeyCmd(cmd,sizeof(cmd),0,sta.ap.bssid,group?groupId:0,
                unsigned(group),wd::kWmiCipherAesCcm,group?key.gtk:key.tk,16,group?key.rsc:0));
        }
        if(k.accepted!=2)return 0;
        memset(cmd,0,28);
        putLe32(cmd,wd::kWmiCmdPeerSetParam);
        putLe32(cmd+4,wd::wmiTlvHeader(wd::kWmiTagPeerSetParamCmd,20));
        wd::packWmiMacAddr(cmd+12,sta.ap.bssid);
        putLe32(cmd+20,3);putLe32(cmd+24,1);
        return 28;
    }
    void queued() {
        if(finish.issued==2) {
            finish.authQueued=true;
            clear();
        } else {
            wc::secureZero(finish.issued?key.gtk:key.tk,16);
            ++finish.issued;
        }
    }

    // Linux uses VDEV metadata (bit 0), ADDRY and default search on
    // !htt_peer_map_v2. Soc pdev, LMAC and VDEV are all zero. TO_FW is for
    // four-address multicast, not unicast EAPOL. Hardware inserts ring tags.
    static wd::HalTclDataCmd descriptor(bool fourth=false) {
        wd::TclTxParams p{};
        p.dmaIova=address+(fourth?4096:0);
        p.cookieId=fourth?2*cookie:cookie;
        p.dataLen=fourth?lastBytes:bytes;
        p.encap=wd::HalTclEncap::Ethernet;
        // Encryption field only used for RAW; Ethernet follows peer state.
        auto d=wd::packTclDataCmd(p,0);
        d.info0|=(2U<<14)|(1U<<16);
        return d;
    }

    template<class IO,class Path> bool poll(IO &io,Path &path,const Station &sta,
           const uint8_t *local,bool mapped,uint64_t now) {
        namespace a=GaokunWifi::Smmu::dp;
        if(!enabled)return true;
        if(error!=Error::Ok)return false;
        if(!io.healthy())return fail(Error::Link);
        const auto &src=path.srcRing(),&dst=path.dstRing();
        const unsigned tp=*path.word(a::pointers.off()+4*src.id);
        const unsigned hp=*path.word(a::pointers.off()+4*dst.id);
        io.clean(path.base,0);
        // No wrap. Slot 1 cannot be submitted until slot 0 is consumed
        // and completed. Never index a ring with a device-provided offset.
        const bool fourth=finish.sent;
        auto &progress=fourth?static_cast<TxProgress &>(finish):static_cast<TxProgress &>(*this);
        const unsigned prior=fourth?8:0, end=prior+8;
        if((tp!=prior && (!progress.sent || tp!=end)) ||
           (hp!=prior && (!progress.sent || hp!=end)) ||
           (progress.consumed && tp!=end) || (progress.done && hp!=end))return fail(Error::Index);
        if(tp==end)progress.consumed=true;
        if(!progress.done && hp==end) {
            auto *r=path.word(a::umac.off()+4096*dst.page+prior*4);
            const uint32_t lo=r[0],hi=r[1],info=r[2];
            const auto expected=descriptor(fourth);
            if(lo!=expected.bufAddrLow || hi!=expected.bufAddrHighAndCookie ||
               (info&0x800001c0U))return fail(Error::Return);
            progress.source=info&7;
            if(progress.source!=0 && progress.source!=3)return fail(Error::Source);
            progress.reason=(info>>(progress.source==0?13:9))&15U;
            if(!io.healthy())return fail(Error::Link);
            io.clean(path.base,0);
            io.write(dst.bell(),end);
            if(!io.good)return fail(Error::Link);
            progress.done=true;
        }
        if(progress.sent && (!progress.done || !progress.consumed) &&
            (now<when || now-when>3000))return fail(Error::Expired);
        if(!live)return true;
        if(sta.lost || sta.error!=JoinErr::Ok || (sent && !mapped)) {
            if(confirm)stop(KeyError::Lost);
            else clear();
            return true;
        }
        if(sent && (now<when || now-when>5000)) {
            if(confirm)stop(KeyError::Timeout);
            else clear();
            return true;
        }
        if(confirm && progress.done && (progress.source || progress.reason)) {
            stop(KeyError::NoAck);
            return true;
        }
        if(!sent) {
            if(!pending || sta.phase!=Phase::UpQueued)return true;
        } else if(!confirm || fourth || !valid || !ack() || !groupId)return true;
        if(!mapped || !sta.enabled() || !sta.match || !sta.aid || sta.responses!=3 ||
           sta.ack!=3 || sta.tx!=8 || !sta.target.matches(sta.ap) ||
           !nonzero(local,6) || (local[0]&1))return fail(Error::Context);

        const bool last=sent;
        uint8_t frame[bytes]{};
        if(last)message4(frame,sta.ap.bssid,local);
        else message2(frame,sta.ap.bssid,local);
        const auto cmd=descriptor(last);
        memcpy(path.base+a::tx.off()+(last?4096:0),frame,last?lastBytes:bytes);
        wc::secureZero(frame,bytes);
        auto *slot=path.base+a::umac.off()+4096*src.page+(last?32:0);
        wd::putLe32(slot,header);
        memcpy(slot+4,&cmd,sizeof(cmd));
        io.clean(path.base,0);
        if(!io.healthy())return fail(Error::Link);
        pending=false;
        if(last)finish.sent=true;
        else sent=true;
        when=now;
        io.write(src.bell(),last?16:8);
        return io.good || fail(Error::Link);
    }
};
} // namespace gaokun::wifi::w5
