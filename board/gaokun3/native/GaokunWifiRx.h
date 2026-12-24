// SPDX-License-Identifier: BSD-2-Clause-Patent
// WCN6855 hw2.1. gaokun3-linux fc0dc32e1 ath11k/{hw,hal,dp,dp_tx,dp_rx}.c,
// rx_desc.h; WCN6855-macOS 1bbd708 qwz.c. Only w6=4 recycles returned buffers,
// after acknowledging the consumer slot and checking the firmware refill TP.
#pragma once
#include "GaokunWifiNet.h"
#include "GaokunWifiSmmu.h"
#include "GaokunWifiQmi.h"
#include "GaokunMhiBoot.h"

namespace gaokun::wifi::w5 {
namespace dp = GaokunWifi::Smmu::dp;

struct UmacRing {
    uint32_t r0,r2;
    unsigned id,shadow,entries,words,page;
    bool dst;
    constexpr bool status() const {return dst;}
    constexpr uint32_t bell() const {return 0x8fc+shadow*4;}
};
constexpr UmacRing umacRings[]={
    // R0, R2 HP, HAL ID, QMI shadow, slots, dwords, page, destination
    {0xa34870,0xa370b0,104,13,256,2,2,false}, // WBM idle links
    {0xa341e8,0xa37018,105,14,64,8,3,false},
    {0xa44690,0xa46000,16,8,64,8,0,false},    // TCL1, gated TX
    {0xa34920,0xa370c0,106,15,64,8,1,true},
    {0xa38244,0xa3b030,0,0,128,16,4,true},    // REO2SW1 spans two pages
    {0xa34a28,0xa370d8,109,18,128,8,6,true},  // WBM2SW3 (pre-BA)
    {0xa38454,0xa3b060,4,4,64,16,7,true},
    {0xa38194,0xa3b020,8,6,32,10,8,false},
    {0xa3855c,0xa3b078,9,7,32,26,9,true}
};
constexpr bool checkUmac() {
    unsigned mask=0;
    for(const auto &r:umacRings) {
        if(r.r0>>19!=0x14 || r.r2>>19!=0x14 ||
           qmi::kWcn6855ShadowRegV2[r.shadow]!=r.r2+4*unsigned(r.dst))return false;
        for(unsigned j=0;j<r.entries*r.words;j+=1024) {
            const auto page=r.page+j/1024;
            if(page>=dp::umac.pages || (mask&(1U<<page)))return false;
            mask|=1U<<page;
        }
    }
    return mask==1023;
}
static_assert(checkUmac());

struct RxPath {
    static constexpr const UmacRing &srcRing(){return umacRings[2];}
    static constexpr const UmacRing &dstRing(){return umacRings[3];}
    PairwiseTx tx{};
    static constexpr unsigned size=2048, descriptor=392, issued=127;
    static constexpr uint32_t aperture(uint32_t reg) {
        return mhiboot::kWindowStart+(reg&mhiboot::kWindowMask);
    }
    unsigned umac=0,lmac=0,consumed=0,tail[2]{},seen=0,ether=0,m1=0,other=0;
    NetPath net{};
    unsigned posted=issued, generation[issued]{};
    bool used[issued]{};
    uint8_t *base=nullptr;
    uint8_t packet[size]{};
    volatile uint32_t *word(unsigned off) {
        return reinterpret_cast<volatile uint32_t *>(base+off);
    }

    template<class IO,class Controller> bool start(IO &io,Controller &ce) {
        if(base || !io.healthy())return false;
        base=ce.data;
        constexpr uint32_t view=mhiboot::kWindowEnable|0x14U;
        io.write(mhiboot::kWindowReg,view);
        if(io.read(mhiboot::kWindowReg)!=view)return false;
        for(const auto &r:umacRings) {
            const unsigned a=aperture(r.r0);
            if((io.read(a+0x10)&0x40) || (io.read(a+0x4c)&0x100))return false;
        }
        // ath11k_hal_tx_init_data_ring. Header must be visible before SRNG enable.
        if(tx.enabled) {
            const auto &r=srcRing();
            auto *d=word(dp::umac.off()+4096*r.page);
            for(unsigned i=0;i<r.entries;i++)d[i*r.words]=PairwiseTx::header;
            io.clean(base,0);
        }
        // ath11k_hal_reo_init_cmd_ring: command numbers start at one.
        for(unsigned i=0;i<32;i++)*word(dp::umac.off()+8*4096+40*i+4)=i+1;
        for(const auto &r:umacRings) {
            if(!ce.setup(io,r,dp::umac.addr()+r.page*4096,dp::pointers.addr()+4*r.id,view))
                return false;
            if(r.id==104) {
                auto *links=word(dp::umac.off()+4096*r.page);
                // One bank of 128-byte descriptors. Leave the sentinel free.
                for(unsigned i=0;i<255;i++) {
                    links[2*i]=dp::link.addr()+128*i;
                    links[2*i+1]=1U<<8;
                }
                io.clean(base,0);
                if(!io.healthy())return false;
                io.write(r.bell(),510);
            }
            ++umac;
        }
        // ath11k_hw_wcn6855_reo_setup, only SW1 is provisioned here.
        if(!io.healthy() || io.read(mhiboot::kWindowReg)!=view)return false;
        constexpr auto reo=aperture(0xa38000);
        io.write(reo,io.read(reo)|12U);
        io.write(reo+0x630,io.read(reo+0x630)&~(15U<<17));
        for(unsigned i=0;i<4;i++)io.write(reo+0x5bc+4*i,40000);
        io.write(reo+12,0x11111111);
        io.write(reo+16,0x11111111);
        return io.healthy() && io.read(reo+12)==0x11111111 && io.read(reo+16)==0x11111111;
    }

    // HTT_SRING_SETUP: host -> FW refill, two FW -> HW, two error DST.
    // Head/tail fields point at separate NC words, not BAR offsets.
    static constexpr unsigned head(unsigned i){return dp::pointers.off()+4096+8*i;}
    template<class IO,class Controller> bool post(IO &io,Controller &ce) {
        if(!base || umac!=9 || lmac || !io.healthy())return false;
        auto *buf=word(dp::lmac.off());
        for(unsigned i=0;i<issued;i++) {
            buf[2*i]=dp::rx.addr()+size*i;
            buf[2*i+1]=(4U<<8)|((i+1)<<11); // SW1, cookie zero reserved
        }
        io.clean(base,0);
        *word(head(0))=issued*2;
        io.clean(base,0);
        for(unsigned i=0;i<5;i++) {
            uint8_t msg[52]{};
            const unsigned mac=i?1+((i-1)&1):0;
            const unsigned kind=i==0?2:i<3?1:0;
            const unsigned id=i==0?5:i<3?0:7;
            const unsigned words=i<3?2:8,entries=i==0?128:64;
            putLe32(msg,11|(mac<<8)|(id<<16)|(kind<<24));
            putLe32(msg+4,dp::lmac.addr()+4096*i);
            putLe32(msg+12,words*entries|(words<<16)|(kind==1?1U<<25:0));
            const uint32_t hp=dp::pointers.addr()+4096+8*i;
            putLe32(msg+16,hp);
            putLe32(msg+24,hp+4);
            if(!ce.httSend(io,msg,sizeof(msg)))return false;
            ++lmac;
        }
        return true;
    }

    // Only classify a completed Ethernet-II RX for this exact station.
    // No bytes, MACs, nonce, key material or DMA addresses leave the owner.
    bool firstMessage(const Station &sta,const uint8_t *local) {
        const unsigned pad=(getLe32(packet+44)>>26)&3U;
        const unsigned len=getLe32(packet+104)&0x3fffU;
        if(!(getLe32(packet+92)&0x80000000U) || (getLe32(packet+88)&0x80000000U) ||
           ((getLe32(packet+108)>>8)&3U)!=2 || len<14 || len>size-descriptor-pad)return false;
        ++ether;
        uint8_t *p=packet+descriptor+pad;
        if(net.active() && wd::getBe16(p+12)!=wd::kEtherTypeEapol) {
            net.receive(packet,p,len,local,sta.ap.bssid);
            return false;
        }
        if(sta.responses!=3 || !sta.aid || sta.error!=JoinErr::Ok ||
           memcmp(p,local,6) || memcmp(p+6,sta.ap.bssid,6))return false;
        GkWifiData::EapolKeyInfo k{};
        if(!GkWifiData::parseEapolKeyFromEth(p,len,k))return false;
        if(tx.enabled && !sta.lost)tx.receive(sta,p,len,k);
        return k.kind==GkWifiData::EapolMsgKind::Msg1 && k.descriptorType==2 &&
               k.keyInfo==0x008a && k.keyLen==16;
    }

    template<class IO> bool drain(IO &io,const Station &sta,const uint8_t *local) {
        if(!io.healthy() || lmac!=5)return false;
        const unsigned pos=*word(head(0)+4);
        if(pos%2 || pos>issued*2)return false;
        const unsigned advance=(pos/2+128-(consumed%128))%128;
        if(advance>posted-consumed)return false;
        consumed+=advance;
        io.clean(base,0);
        for(unsigned i=0;i<2;i++) {
            const auto &r=umacRings[4+i];
            const unsigned hp=*word(dp::pointers.off()+4*r.id);
            io.clean(base,0);
            if(hp%r.words || hp>=r.words*r.entries)return false;
            const unsigned old=tail[i];
            while(tail[i]!=hp) {
                auto *d=word(dp::umac.off()+4096*r.page+4*tail[i]);
                // Only direct MSDU buffers. Never follow device link pointers.
                const bool link=i?(d[2]&0x1c0U):(d[7]&0x100U);
                if(link){++other;return false;}
                const uint32_t hi=d[1];
                const unsigned token=hi>>11,cookie=token&127;
                if(!cookie || used[cookie-1] || (hi&255U) || token>>7!=generation[cookie-1] ||
                   d[0]!=dp::rx.addr()+(cookie-1)*size)return false;
                used[cookie-1]=true;
                ++seen;
                memcpy(packet,base+dp::rx.off()+(cookie-1)*size,size);
                if(firstMessage(sta,local))++m1;
                memset(packet,0,sizeof(packet));
                tail[i]=(tail[i]+r.words)%(r.entries*r.words);
            }
            if(old!=tail[i]) {
                if(!io.healthy())return false;
                io.clean(base,0);
                io.write(r.bell(),tail[i]);
            }
        }
        if(!net.enabled() || net.closed || !io.good)return io.good;
        // The host refill ring and the two destination rings progress independently.
        // Only a copied, returned buffer can be reposted. Keep one slot vacant.
        const unsigned before=posted;
        for(unsigned i=0;i<issued && posted-consumed<issued;i++) {
            if(!used[i])continue;
            generation[i]=(generation[i]+1)&0x7ff;
            const unsigned token=(generation[i]<<7)|(i+1);
            auto *d=word(dp::lmac.off()+8*(posted%128));
            memset(base+dp::rx.off()+i*size,0,descriptor);
            d[0]=dp::rx.addr()+size*i;
            d[1]=(4U<<8)|(token<<11);
            used[i]=false;
            ++posted;++net.reposts;
        }
        if(posted!=before) {
            if(!io.healthy())return false;
            io.clean(base,0);
            *word(head(0))=(posted%128)*2;
            io.clean(base,0);
        }
        return io.good;
    }
};
} // namespace gaokun::wifi::w5
