// SPDX-License-Identifier: BSD-2-Clause-Patent
// WCN6855 hw2.1 control CE only. Same-board ath11k fc0dc32e1664:
// hw.c wcn6855_regs, hal.c hal_srng_{src,dst}_hw_init, hal_desc.h, ce.c.
// Single retained radio owner. Polling only. No DMA teardown.
#pragma once
#include "GaokunMhiBoot.h"
#include "GaokunWifiSta.h"
#include "GaokunWifiRx.h"
#include "GaokunWifiQmi.h"
#include "GaokunWifiSmmu.h"

namespace gaokun::wifi::w5 {
namespace sm = GaokunWifi::Smmu;
constexpr uint32_t ringsBase=sm::kWifiIova+4096*sm::kCeRings;
constexpr uint32_t txBase=sm::kWifiIova+4096*sm::kCeTx;
constexpr uint32_t rxBase=sm::kWifiIova+4096*sm::kCeRx;
static_assert(ringsBase==0xa1050000 && txBase==0xa105c000 && rxBase==0xa1080000);
constexpr unsigned txOff=8*4096, rxOff=40*4096, stride=2048, pointers=4*4096;
constexpr uint32_t channels[]={2412,2417,2422,2427,2432,2437,2442,2447,2452,2457,2462,
                               5180,5200,5220,5240};
constexpr unsigned nChannels=sizeof(channels)/sizeof(channels[0]);

struct Ring {
    uint32_t r0,r2;
    unsigned id,shadow,entries,words;
    constexpr uint32_t bell() const { return 0x8fc+shadow*4; }
    constexpr bool status() const { return id==81 || id==82; }
    constexpr bool valid() const {
        return qmi::kWcn6855ShadowRegV2[shadow]==r2+(status()?4:0) &&
               (r0>>19)==0x37 && (r2>>19)==0x37;
    }
};
// HP/TP are dword indices. CE1/2 STATUS are HAL_SRNG_DIR_DST rings.
// CE1 and CE4 remain idle unless explicitly enabled with the W6 option.
constexpr Ring rings[]={
    {0x1b80000,0x1b80400,32,20,16,4},
    {0x1b85000,0x1b85400,58,23,64,2},
    {0x1b85058,0x1b85408,82,24,64,4},
    {0x1b86000,0x1b86400,35,25,32,4}
};
static_assert(rings[0].valid() && rings[1].valid() && rings[2].valid() && rings[3].valid());

// hw.c service_to_pipe, hal.c. CE4 SRC, CE1 buffer and CE1 status.
// The firmware transport (HTT) is separate from the HTC control service.
constexpr Ring httRings[]={
    {0x1b88000,0x1b88400,36,26,16,4},
    {0x1b83000,0x1b83400,57,21,8,2},
    {0x1b83058,0x1b83408,81,22,8,4}
};
static_assert(httRings[0].valid() && httRings[1].valid() && httRings[2].valid());
constexpr uint32_t window= mhiboot::kWindowEnable | (rings[0].r0>>19);
constexpr uint32_t aperture(uint32_t reg) {
    return mhiboot::kWindowStart+(reg & mhiboot::kWindowMask);
}
enum class CeError : unsigned { Ok, Guard, Window, Busy, Setup, Index, Length, Wire, Queue, Timeout, Scan, Umac, Rx };

struct PassiveScan {
    W5ControlSession ctrl{};
    Station sta{};
    // In menu mode cover the W5a passive list and the explicit W5b target.
    // Put the target first. The station still filters by the selected hash.
    uint32_t menuChannels[nChannels+1]{};
    void prepareMenu() {
        menuChannels[0]=sta.target.mhz;
        memcpy(menuChannels+1,channels,sizeof(channels));
    }
    unsigned channelCount() const {return menuChannels[0]?nChannels+1:sta.enabled()?1U:nChannels;}
    const uint32_t *frequencies() const {return menuChannels[0]?menuChannels:sta.enabled()?&sta.target.mhz:channels;}
    // W5a CE0 owns TX slots 0..15 and CE3 owns 16..47. Reserve the
    // final RO page for the two independent MGMT_TX_SEND frame bodies.
    static constexpr unsigned mgmtOff=62*stride;
    static_assert((16+rings[3].entries)*stride<=mgmtOff && txOff+mgmtOff+4096==rxOff);
    template<class IO> bool advanceStation(IO &io,uint64_t now) {
        if(!sta.active())return true;
        const size_t n=sta.next(now,ctrl.txCredits()!=0,ctrl.macAddr(),
                                mem+txOff+mgmtOff,txBase+mgmtOff);
        if(n) {
            if(!ctrl.stationCommand(sta.cmd,n,packet) || !send(io)) {
                sta.fail(JoinErr::Queue);
                return fail(CeError::Wire);
            }
            ++sta.tx;
        }
        return true;
    }
    CeError error=CeError::Ok;
    bool armed=false,finished=false;
    unsigned commands=0,rx=0,tx=0;
    uint64_t since=0;
    W5Packet packet{};
    uint8_t frame[stride]{};
    uint8_t *mem=nullptr;
    unsigned slot[4]{};
    bool fail(CeError e) {
        if(error==CeError::Ok)error=e;
        return false;
    }
    volatile uint32_t *at(unsigned off) {
        return reinterpret_cast<volatile uint32_t *>(mem+off);
    }
    // The owner verifies Normal-NC over the entire backing allocation.
    // Order the endpoint's DMA before the CPU snapshot and the CPU's stores
    // before the shadow doorbell. No device-provided address is dereferenced.
    template<class IO> bool remote(IO &io,unsigned i,unsigned &index) {
        const auto &r=rings[i];
        const auto pos=*at(pointers+i*4);
        io.clean(mem,0);
        if(pos>=r.entries*r.words || pos%r.words)return fail(CeError::Index);
        index=pos/r.words;
        return true;
    }
    template<class IO> bool notify(IO &io,unsigned i) {
        if(!io.healthy())return fail(CeError::Guard);
        io.clean(mem,0);
        io.write(rings[i].bell(),slot[i]*rings[i].words);
        return io.good || fail(CeError::Guard);
    }
    template<class IO> bool refill(IO &io) {
        unsigned tp=0;
        if(!remote(io,1,tp))return false;
        const auto prior=slot[1];
        // Never re-post a buffer whose completion was not copied, even if TP runs ahead.
        while(((slot[1]+1)&63)!=tp && ((slot[1]+1)&63)!=slot[2]) {
            auto *d=at(4096+slot[1]*8);
            d[0]=rxBase+slot[1]*stride;
            d[1]=0;
            slot[1]=(slot[1]+1)&63;
        }
        return prior==slot[1] || notify(io,1);
    }
    template<class IO,class R> bool setup(IO &io,const R &r,uint32_t base,uint32_t ptr,
                                          uint32_t view=window) {
        if(!io.healthy() || io.read(mhiboot::kWindowReg)!=view)return fail(CeError::Guard);
        const auto a=aperture(r.r0), h=aperture(r.r2);
        io.write(a,base);
        io.write(a+4,(r.words*r.entries)<<8);
        io.write(a+8,r.words|(r.status()?r.id<<8:0));
        if(r.status())io.write(a+0x24,0);
        else {io.write(a+0x30,0);io.write(a+0x34,0);}
        const auto dma=a+(r.status()?0x14:0x1c);
        if(r.id!=104) { // WBM idle link has no remote TP
            io.write(dma,ptr);
            io.write(dma+4,0);
        }
        io.write(h,0);
        io.write(h+4,0);
        if(r.id==57 || r.id==58)io.write(a+0xb0,(io.read(a+0xb0)&0xffff0000U)|stride);
        if(!io.good || io.read(a)!=base ||
           (r.id!=104 && io.read(dma)!=ptr))return fail(CeError::Setup);
        io.clean(mem,0);
        io.write(a+0x10,r.status()?0x40:0x42);
        if(!(io.read(a+0x10)&0x40) || !io.good)return fail(CeError::Setup);
        return true;
    }

    RxPath path{};
    uint8_t *data=nullptr;
    unsigned httSlot[3]{}, httTx=0,httRx=0;
    uint64_t versionAt=0;
    unsigned major=0,minor=0,peer=0;
    bool dbs=false,peerSeen=false,mapped=false;
    volatile uint32_t *httAt(unsigned off) {
        return reinterpret_cast<volatile uint32_t *>(data+dp::htt.off()+off);
    }
    template<class IO> bool httIndex(IO &io,unsigned i,unsigned &idx) {
        const auto &r=httRings[i];
        const uint32_t pos=*httAt(12288+4*i);
        io.clean(data,0);
        if(pos>=r.entries*r.words || pos%r.words)return fail(CeError::Index);
        idx=pos/r.words;
        return true;
    }
    template<class IO> bool httNotify(IO &io,unsigned i) {
        if(!io.healthy())return fail(CeError::Guard);
        io.clean(data,0);
        io.write(httRings[i].bell(),httSlot[i]*httRings[i].words);
        return io.good || fail(CeError::Guard);
    }
    template<class IO> bool httRefill(IO &io) {
        unsigned tp=0;
        if(!httIndex(io,1,tp))return false;
        const unsigned prior=httSlot[1];
        while(((httSlot[1]+1)&7)!=tp && ((httSlot[1]+1)&7)!=httSlot[2]) {
            auto *d=httAt(4096+8*httSlot[1]);
            d[0]=dp::htt.addr()+16384+stride*httSlot[1];
            d[1]=0;
            httSlot[1]=(httSlot[1]+1)&7;
        }
        return prior==httSlot[1] || httNotify(io,1);
    }
    template<class IO> bool httSend(IO &io,const uint8_t *body,unsigned bytes) {
        unsigned tp=0;
        if(!httIndex(io,0,tp))return false;
        const unsigned i=httSlot[0],next=(i+1)&15;
        if(next==tp)return fail(CeError::Queue);
        const auto ep=ctrl.httEndpoint();
        if(!ep || !bytes || bytes>1016)return fail(CeError::Wire);
        auto n=encodeHtcTxFrame(ep,false,uint8_t(httTx),body,bytes,
                                data+dp::httTx.off()+1024*i,1024);
        if(n!=bytes+8)return fail(CeError::Wire);
        auto *d=httAt(16*i);
        d[0]=dp::httTx.addr()+1024*i;
        d[1]=uint32_t(n)<<16;
        d[2]=ep;
        d[3]=0;
        httSlot[0]=next;
        if(!httNotify(io,0))return false;
        ++httTx;
        return true;
    }
    // ath11k dp_rx.c / qwz_dp_htt_htc_t2h_msg_handler. Never accept a
    // different VDEV or another BSSID as evidence for our station.
    bool httEvent(unsigned len) {
        const uint8_t *p=nullptr;
        size_t bytes=0;
        HtcHdr h{};
        if(!decodeHtcFrame(frame,len,h,&p,&bytes,nullptr,nullptr) ||
           !ctrl.httEndpoint() || h.endpointId!=ctrl.httEndpoint() ||
           !ctrl.onRxHtcFrame(frame,len,packet) || packet.len)return fail(CeError::Wire);
        if(!bytes)return true;
        if(bytes<4)return fail(CeError::Length);
        const uint32_t info=getLe32(p),id=info&255;
        if(id==0) {
            if(!httTx || major)return fail(CeError::Wire);
            major=(info>>16)&255;
            minor=(info>>8)&255;
            if(major!=3)return fail(CeError::Wire);
        } else if(id==3 || id==0x1e) {
            if(bytes<(id==3?12U:16U))return fail(CeError::Length);
            if(major==3 && sta.match && sta.tx>=3 && !(info&0xff00) &&
               !memcmp(p+4,sta.ap.bssid,6)) {
                if(mapped && peer!=(info>>16))return fail(CeError::Wire);
                peer=info>>16;
                peerSeen=mapped=true;
            }
        } else if((id==4 || id==0x1f) && mapped && (info>>16)==peer) {
            if(path.tx.confirm && path.tx.live)path.tx.stop(KeyError::Lost);
            mapped=false;
        }
        return true;
    }
    template<class IO> bool httDrain(IO &io) {
        unsigned hp=0;
        if(!httIndex(io,2,hp))return false;
        while(httSlot[2]!=hp) {
            const unsigned i=httSlot[2];
            auto *desc=httAt(8192+i*16);
            const uint32_t flags=desc[0],len=flags>>16;
            if((flags&0x800) || len<8 || len>stride)return fail(CeError::Length);
            memcpy(frame,data+dp::htt.off()+16384+i*stride,len);
            desc[0]=0;
            httSlot[2]=(i+1)&7;
            if(!httNotify(io,2))return false;
            ++httRx;
            if(!httEvent(len))return false;
        }
        return httRefill(io);
    }
    template<class IO> bool start(IO &io,uint8_t *base,uint64_t now) {
        if(mem || error!=CeError::Ok || !base || uintptr_t(base)%4096 || !io.healthy())
            return fail(CeError::Guard);
        if(data && (!sta.enabled() || uintptr_t(data)%16384))return fail(CeError::Guard);
        mem=base;
        ctrl.reset();
        since=now;
        if(data && !path.start(io,*this))return fail(CeError::Umac);
        io.write(mhiboot::kWindowReg,window);
        if(io.read(mhiboot::kWindowReg)!=window)return fail(CeError::Window);
        for(const auto &r:rings) {
            const auto a=aperture(r.r0);
            if((io.read(a+0x10)&0x40) || (io.read(a+0x4c)&0x100))
                return fail(CeError::Busy);
        }
        if(data)for(const auto &r:httRings) {
            const auto a=aperture(r.r0);
            if((io.read(a+0x10)&0x40) || (io.read(a+0x4c)&0x100))
                return fail(CeError::Busy);
        }
        // Poll only. No interrupt enables or MSI addresses. One private
        // index per ring in the fifth page, no live firmware pointers reused.
        for(unsigned i=0;i<4;i++)
            if(!setup(io,rings[i],ringsBase+4096*i,ringsBase+pointers+4*i))return false;
        if(data) {
            for(unsigned i=0;i<3;i++)
                if(!setup(io,httRings[i],dp::htt.addr()+4096*i,dp::htt.addr()+12288+4*i))return false;
            if(!httRefill(io))return false;
        }
        if(!refill(io))return false;
        armed=true;
        return true;
    }
    template<class IO> bool send(IO &io) {
        if(!ctrl.txPending() || packet.len<8 || packet.len>stride ||
           (packet.cePipe!=0 && packet.cePipe!=3))return fail(CeError::Wire);
        const unsigned i=packet.cePipe;
        const unsigned next=(slot[i]+1)%rings[i].entries;
        unsigned tp=0;
        if(!remote(io,i,tp) || next==tp)return fail(CeError::Queue);
        const auto off=((i?16:0)+slot[i])*stride;
        memcpy(mem+txOff+off,packet.bytes,packet.len);
        auto *d=at(4096*i+16*slot[i]);
        d[0]=txBase+off;
        d[1]=uint32_t(packet.len)<<16;
        d[2]=packet.bytes[0];
        d[3]=0;
        slot[i]=next;
        const bool sent=notify(io,i);
        if(!ctrl.completeTx(sent) || !sent)return fail(CeError::Queue);
        ++tx;
        return true;
    }
    // Only one install command may be outstanding. Retain its DMA bytes
    // until CE3 has consumed the slot. Clear scratch storage on all paths.
    unsigned keySlot=0; // one-based CE3 slot, zero when not owned
    template<class IO> bool advanceKeys(IO &io) {
        auto &p=path.tx;
        if(!p.confirm)return true;
        if(keySlot) {
            unsigned tp=0;
            if(!remote(io,3,tp))return false;
            if(tp!=keySlot%rings[3].entries)return true;
            wc::secureZero(mem+txOff+(16+keySlot-1)*stride,8+128);
            io.clean(mem,0);
            keySlot=0;
        }
        if(!p.live || !mapped || !p.finish.ack() || !ctrl.txCredits())return true;
        uint8_t cmd[128]{};
        const unsigned n=p.nextCommand(sta,cmd);
        if(!n)return true;
        const auto current=slot[3];
        bool ok=ctrl.stationCommand(cmd,n,packet);
        wc::secureZero(cmd,sizeof(cmd));
        if(ok)ok=send(io);
        wc::secureZero(packet.bytes,sizeof(packet.bytes));
        packet.len=0;
        if(!ok) {
            p.stop(KeyError::Queue);
            return fail(CeError::Queue);
        }
        if(n==128)keySlot=current+1;
        p.queued();
        return true;
    }
    template<class IO> bool dataPoll(IO &io,uint64_t now) {
        auto &net=path.net;
        auto &t=path.tx;
        const auto &k=t.finish;
        const auto *mac=ctrl.macAddr();
        if(net.enabled() && !net.closed && (sta.lost || (net.state && !mapped)))
            net.stop();
        if(!path.drain(io,sta,mac))return fail(CeError::Rx);
        if(!net.state && t.enabled && !t.poll(io,path,sta,mac,mapped,now))
            return fail(CeError::Guard);
        if(!advanceKeys(io))return false;
        if(!net.enabled() || net.closed || !k.authQueued)return true;
        if(!t.valid || !k.ack() || t.error!=PairwiseTx::Error::Ok || k.error!=KeyError::Ok ||
           k.accepted!=2 || k.status || sta.phase!=Phase::UpQueued || sta.error!=JoinErr::Ok ||
           !mapped || !sta.target.matches(sta.ap))return fail(CeError::Guard);
        if(!net.state) {
            // No port indication before the device consumes PEER_AUTHORIZE.
            unsigned tp=0;
            if(!remote(io,3,tp))return false;
            if(tp!=slot[3])return true;
            for(auto &pn:net.pn[1])pn=k.initialRsc;
            net.state=1;
        }
        if(!net.lastCheck || now-net.lastCheck>=500) {
            if(!io.healthy())return fail(CeError::Guard);
            net.lastCheck=now;
            const unsigned info=net.link(mac,net.lease);
            const unsigned level=info&15;
            if(level<1 || level>4 || (net.active() && level!=4)) {
                net.stop();return true;
            }
            net.state=level;net.ip=(info>>4)&3;net.unit=(info>>8)&255;
        }
        if(net.active() && !net.pump(io,path,mac,now))return fail(CeError::Guard);
        return true;
    }
    template<class IO> bool poll(IO &io,uint64_t now) {
        if(!armed || error!=CeError::Ok || !io.healthy())return fail(CeError::Guard);
        if(!finished && (now<since || now-since>(commands==3?22000U:10000U)))
            return fail(CeError::Timeout);
        unsigned hp=0;
        if(!remote(io,2,hp))return false;
        // Freeze one HP snapshot. CE2 posts and completes in FIFO order.
        // Copy out before acknowledging the status and recycling its buffer.
        while(slot[2]!=hp) {
            auto *desc=at(8192+slot[2]*16);
            const uint32_t flags=desc[0], len=flags>>16;
            if((flags&0x800) || len<8 || len>stride)return fail(CeError::Length);
            memcpy(frame,mem+rxOff+slot[2]*stride,len);
            desc[0]=0;
            slot[2]=(slot[2]+1)&63;
            if(!notify(io,2))return false;
            ++rx;
            W5ControlSession::Received event{};
            if(!ctrl.onRxHtcFrame(frame,len,packet,sta.enabled()?&event:nullptr))return fail(CeError::Wire);
            if(sta.enabled())sta.event(event,ctrl.macAddr(),ctrl.scanActive());
            if(path.tx.confirm)path.tx.event(event,sta);
            if(packet.len && !send(io))return false;
        }
        if(!refill(io))return false;
        if(data && !httDrain(io))return false;
        if(ctrl.stage()!=W5Stage::Ready)return true;
        if(data && !major) {
            if(!dbs) {
                if(!ctrl.txCredits())return true;
                if(!ctrl.buildDbs(packet) || !send(io))return fail(CeError::Wire);
                dbs=true;
                const uint8_t request[4]{}; // HTT_H2T_MSG_TYPE_VERSION_REQ
                versionAt=now;
                return httSend(io,request,sizeof(request));
            }
            return (now>=versionAt && now-versionAt<3000) || fail(CeError::Timeout);
        }
        if(data) {
            if(!path.lmac && !path.post(io,*this))return fail(CeError::Rx);
            if(!dataPoll(io,now))return false;
        }
        if(finished)return advanceStation(io,now);
        if(commands==3) {
            if(ctrl.scanActive())return true;
            if(!ctrl.scanStarted() || !ctrl.scanCompleted() || ctrl.scanReason())return fail(CeError::Scan);
            finished=true;
            return true;
        }
        if(!ctrl.txCredits())return true;
        bool ok=false;
        switch(commands) {
        case 0: ok=ctrl.buildChannelList(frequencies(),channelCount(),packet);break;
        case 1: ok=ctrl.buildSta(packet);break;
        case 2:
            ok=ctrl.buildStartScan(0xa000,0,frequencies(),channelCount(),packet,false) &&
                packet.len>=100 && getLe32(packet.bytes+72)==0x31 &&
                !getLe32(packet.bytes+88) && !getLe32(packet.bytes+96);
            break;
        }
        if(!ok || !send(io))return fail(CeError::Wire);
        if(++commands==3)since=now;
        return true;
    }
};
} // namespace gaokun::wifi::w5
