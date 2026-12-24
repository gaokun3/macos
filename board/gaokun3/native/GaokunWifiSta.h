// SPDX-License-Identifier: BSD-2-Clause-Patent
// WCN6855 hw2.1 management-only STA. Linux fc0dc32e1 ath11k/{mac,wmi}.c,
// WCN6855-macOS 1bbd708 qwz_wmi_mgmt_send and net80211 association IEs.
// One explicit target per boot. No probe, key, peer authorization or netif link.
#pragma once
#include "GaokunWifiHtcWmi.h"

namespace gaokun::wifi::w5 {
struct JoinTarget {
    using Hash = void (*)(const BssEntry &,uint8_t *);
    Hash hash=nullptr;
    uint8_t token[12]{};
    uint32_t mhz=0;
    // j + channel centre MHz + first 96 bits of SHA256(BSSID || exact SSID).
    // A selection filter only. This is not authentication of the network.
    bool parse(const char *text,Hash fn) {
        *this={};
        if(!text || !fn || strncmp(text,"j5745",5))return false;
        unsigned any=0;
        for(unsigned i=0;i<24;i++) {
            const char c=text[5+i];
            const unsigned v=c>='0' && c<='9'?c-'0':c>='a' && c<='f'?10+c-'a':16;
            if(v>15)return false;
            token[i/2]=uint8_t((token[i/2]<<4)|v);
            any|=v;
        }
        if(text[29] || !any)return false;
        mhz=5745;
        hash=fn;
        return true;
    }
    bool matches(const BssEntry &e) const {
        if(!hash || e.freqMhz!=mhz || !e.ssidLen || e.ssidLen>32 || (e.bssid[0]&1))return false;
        uint8_t h[32]{};
        hash(e,h);
        return !memcmp(token,h,sizeof(token));
    }
};

enum class Phase : unsigned {
    Scan, TxEncap, RxDecap, Create, Start, WaitStart, Auth, WaitAuth,
    Assoc, WaitAssoc, Peer, WaitPeer, Up, UpQueued
};
enum class JoinErr : unsigned {
    Ok, NotFound, Unsupported, Timeout, Malformed, Start, Tx, Auth, Assoc, Lost, Queue
};

struct Station {
    static constexpr uint8_t rsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
    JoinTarget target{};
    // Preserve the AP RSNE for comparison with authenticated M3 key data.
    uint8_t beaconRsn[255]{},beaconRsnBytes=0;
    BssEntry ap{};
    Phase phase=Phase::Scan;
    JoinErr error=JoinErr::Ok;
    unsigned match=0, tx=0, ack=0, responses=0, status=0, lost=0;
    uint64_t since=0;
    uint16_t beacon=0, caps=0, aid=0;
    uint8_t dtim=1, rates[8]{}, nrates=0;
    uint8_t cmd[224]{};
    bool enabled() const {return target.hash!=nullptr;}
    bool active() const {return enabled() && error==JoinErr::Ok && phase!=Phase::UpQueued;}
    void fail(JoinErr e,unsigned code=0) {
        if(error==JoinErr::Ok){error=e;status=code;}
    }
    // Accept RSN v1, group CCMP, pairwise CCMP, PSK. Never silently
    // downgrade to open, TKIP, SAE or an unmanaged PMF-required session.
    static bool supported(const uint8_t *p,size_t n) {
        if(n<18 || getLe16(p)!=1 || getLe32(p+2)!=0x04ac0f00)return false;
        size_t pos=6;
        for(unsigned which=0;which<2;which++) {
            if(n-pos<2)return false;
            unsigned count=getLe16(p+pos);
            pos+=2;
            if(count>(n-pos)/4)return false;
            bool ok=false;
            for(unsigned j=0;j<count;j++,pos+=4)
                ok |= getLe32(p+pos)==(which?0x02ac0f00U:0x04ac0f00U);
            if(!ok)return false;
        }
        if(n==pos)return true;
        if(n-pos<2 || (getLe16(p+pos)&0x40))return false;
        pos+=2;
        if(pos==n)return true;
        if(n-pos<2)return false;
        unsigned count=getLe16(p+pos);
        pos+=2;
        if(count>(n-pos)/16)return false;
        pos+=16*count;
        return n-pos==0 || n-pos==4;
    }

    bool parameters(const uint8_t *p,size_t n) {
        if(n<36 || !ap.privacy || !ap.hasRsn || (getLe16(p+34)&3)!=1 ||
           ap.channel!=(target.mhz-5000)/5)return false;
        beacon=getLe16(p+32);
        caps=getLe16(p+34);
        bool rsn=false;
        unsigned names=0, mask=0;
        for(size_t pos=36;pos<n;) {
            if(n-pos<2)return false;
            const unsigned id=p[pos], len=p[pos+1];
            pos+=2;
            if(len>n-pos)return false;
            const auto *ie=p+pos;
            if(id==0)++names;
            if(id==5 && len>=4)dtim=ie[1];
            if(id==48) {
                if(rsn || !supported(ie,len))return false;
                memcpy(beaconRsn,ie,len);
                beaconRsnBytes=uint8_t(len);
                rsn=true;
            }
            if(id==1 || id==50)for(unsigned i=0;i<len;i++) {
                unsigned bit=0;
                for(unsigned j=0;j<8;j++)
                    if((ie[i]&127)==GkWifiData::kOfdmRates[j])bit=1U<<j;
                if(!bit && (ie[i]&128))return false;
                mask|=bit;
            }
            pos+=len;
        }
        if(!rsn || !beacon || !dtim || names!=1 || (mask&0x15)!=0x15)return false;
        for(unsigned i=0;i<8;i++)if(mask&(1U<<i))rates[nrates++]=GkWifiData::kOfdmRates[i];
        return true;
    }

    // Only accept a target beacon from the actual scan and unicast responses
    // from that same transmitter. The ACK and the response may be reordered.
    void management(const uint8_t *p,size_t n,uint32_t mhz,const uint8_t *mac,bool scanning) {
        if(n<24 || mhz!=target.mhz || (getLe16(p)&0x470f) || (getLe16(p+22)&15))return;
        if(phase==Phase::Scan) {
            BssEntry e{};
            if(!scanning || match || p[0]!=0x80 || memcmp(p+10,p+16,6) ||
               !parseBeaconOrProbeResp(p,n,uint16_t(mhz),0,e) || !target.matches(e))return;
            ap=e;
            match=1;
            if(!parameters(p,n))fail(JoinErr::Unsupported);
            return;
        }
        if(!match || memcmp(p+10,ap.bssid,6) || memcmp(p+16,ap.bssid,6) || memcmp(p+4,mac,6))return;
        if((p[0]==0xa0 || p[0]==0xc0) && n>=26) {
            lost=getLe16(p+24);
            if(phase!=Phase::UpQueued)fail(JoinErr::Lost,lost);
            return;
        }
        if(n<30)return;
        if(phase==Phase::WaitAuth && p[0]==0xb0 && !getLe16(p+24) && getLe16(p+26)==2) {
            if(getLe16(p+28))return fail(JoinErr::Auth,getLe16(p+28));
            responses|=1;
        } else if(phase==Phase::WaitAssoc && p[0]==0x10) {
            if(getLe16(p+26))return fail(JoinErr::Assoc,getLe16(p+26));
            aid=getLe16(p+28)&0x3fff;
            if(!aid || aid>2007)return fail(JoinErr::Malformed);
            responses|=2;
        }
    }

    void event(W5ControlSession::Received r,const uint8_t *mac,bool scanning) {
        if(!enabled() || error!=JoinErr::Ok || !r.wmi || r.len<4)return;
        const uint32_t id=getLe32(r.wmi)&0xffffffU;
        unsigned tag=0,minimum=0;
        if(id==WmiEvtMgmtRx){tag=WmiTagMgmtRxHdr;minimum=kWmiMgmtRxHdrBytes;}
        else if(id==0x5001 && phase==Phase::WaitStart){tag=40;minimum=40;}
        else if(id==0x7006 && (phase==Phase::WaitAuth || phase==Phase::WaitAssoc)){tag=423;minimum=20;}
        else if(id==0x6006 && phase==Phase::WaitPeer){tag=434;minimum=12;}
        else return;
        WmiTlvReader reader(r.wmi+4,r.len-4);
        WmiTlvView item{},header{},frame{};
        while(reader.next(item)) {
            if(item.tag==tag) {
                if(header.data || item.len<minimum)return fail(JoinErr::Malformed);
                header=item;
            } else if(item.tag==WmiTagArrayByte && id==WmiEvtMgmtRx) {
                if(frame.data)return fail(JoinErr::Malformed);
                frame=item;
            }
        }
        const auto *p=header.data;
        if(reader.malformed() || !p)return fail(JoinErr::Malformed);
        if(id==WmiEvtMgmtRx) {
            const auto n=getLe32(p+16);
            if(!getLe32(p+20) && frame.data && n<=frame.len)
                management(frame.data,n,getLe32(p+64),mac,scanning);
        } else if(id==0x5001 && !getLe32(p) && !getLe32(p+4) && !getLe32(p+8)) {
            if(getLe32(p+12))return fail(JoinErr::Start,getLe32(p+12));
            phase=Phase::Auth;
        } else if(id==0x7006) {
            const unsigned desc=phase==Phase::WaitAuth?0:1;
            if(getLe32(p)!=desc)return;
            if(getLe32(p+4))return fail(JoinErr::Tx,getLe32(p+4));
            ack|=1U<<desc;
        } else if(id==0x6006 && !getLe32(p) && !memcmp(p+4,ap.bssid,6)) {
            phase=Phase::Up;
        }
    }

    size_t mgmt(bool assoc,const uint8_t *mac,uint8_t *slot,uint32_t addr) {
        uint8_t f[128]{};
        memcpy(f+4,ap.bssid,6);
        memcpy(f+10,mac,6);
        memcpy(f+16,ap.bssid,6);
        unsigned len=30;
        if(!assoc) {
            f[0]=0xb0; // Open System authentication transaction 1 for WPA2
            putLe16(f+26,1);
        } else {
            putLe16(f+22,1U<<4);
            putLe16(f+24,uint16_t(0x11|(caps&0x400)));
            putLe16(f+26,1);
            f[29]=ap.ssidLen;
            memcpy(f+30,ap.ssid,ap.ssidLen);
            len+=ap.ssidLen;
            f[len++]=1;
            f[len++]=nrates;
            memcpy(f+len,rates,nrates);
            len+=nrates;
            memcpy(f+len,rsn,sizeof(rsn));
            len+=sizeof(rsn);
        }
        memcpy(slot,f,len);
        return GkWifiData::buildMgmtSend(cmd,sizeof(cmd),unsigned(assoc),addr,f,len);
    }

    // Each call emits at most one WMI command. No retry, no reuse of the
    // two DMA slots, even on failure. UpQueued never means port authorized.
    size_t next(uint64_t now,bool credits,const uint8_t *mac,uint8_t *dma,uint32_t base) {
        if(!active())return 0;
        if(phase==Phase::Scan) {
            if(!match){fail(JoinErr::NotFound);return 0;}
            phase=Phase::TxEncap;
            since=now;
        }
        if(now<since || now-since>3000){fail(JoinErr::Timeout);return 0;}
        if(phase==Phase::WaitAuth && ack==1 && responses==1)phase=Phase::Assoc;
        if(phase==Phase::WaitAssoc && ack==3 && responses==3)phase=Phase::Peer;
        if(!credits)return 0;
        namespace D=GkWifiData;
        size_t len=0;
        switch(phase) {
        case Phase::TxEncap: case Phase::RxDecap:
            putLe32(cmd,D::kWmiCmdVdevSetParam);
            putLe32(cmd+4,D::wmiTlvHeader(D::kWmiTagVdevSetParamCmd,12));
            putLe32(cmd+8,0);
            putLe32(cmd+12,phase==Phase::TxEncap?0x30:0x5b);
            putLe32(cmd+16,2); // ATH11K_HW_TXRX_ETHERNET
            len=20;
            phase=phase==Phase::TxEncap?Phase::RxDecap:Phase::Create;
            break;
        case Phase::Create:
            len=D::buildPeerCreateCmd(cmd,sizeof(cmd),0,ap.bssid);
            phase=Phase::Start;
            break;
        case Phase::Start:
            len=D::buildVdevStartCmd(cmd,sizeof(cmd),0,target.mhz,target.mhz,0,
                reinterpret_cast<const uint8_t *>(ap.ssid),ap.ssidLen,beacon,dtim);
            phase=Phase::WaitStart;
            break;
        case Phase::Auth: case Phase::Assoc: {
            const bool assoc=phase==Phase::Assoc;
            const unsigned off=assoc?2048:0;
            len=mgmt(assoc,mac,dma+off,base+off);
            phase=assoc?Phase::WaitAssoc:Phase::WaitAuth;
            break;
        }
        case Phase::Peer:
            len=D::buildPeerAssocCmd(cmd,sizeof(cmd),0,ap.bssid,aid,4,0,1,caps,rates,nrates);
            phase=Phase::WaitPeer;
            break;
        case Phase::Up:
            len=D::buildVdevUpCmd(cmd,sizeof(cmd),0,aid,ap.bssid);
            phase=Phase::UpQueued;
            break;
        default:return 0;
        }
        since=now;
        if(!len)fail(JoinErr::Queue);
        return len;
    }
};
} // namespace gaokun::wifi::w5
