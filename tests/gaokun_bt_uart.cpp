// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/native/GaokunGeniUart.h"
#include "../board/gaokun3/native/GaokunBtQca.h"
#include "../board/gaokun3/native/GaokunBtLoop.h"
#include <cassert>
#include <vector>
using namespace gaokun::bt;
using namespace gaokun::bt::geni_uart;
struct TestBoard {
    unsigned clocks[6]={0,0x100000,0,0,0,0x8020};
    unsigned gpio[6]={1,1,1,1,1,0};
    unsigned writes=0;
    bool lock=true,refuse=false;
    unsigned clock(unsigned off){assert(off<=20);return clocks[off/4];}
    void clockWrite(unsigned off,unsigned v){
        assert(off<=16);
        ++writes;
        clocks[off/4]=(off==0&&!refuse)?0:v;
    }
    unsigned index(unsigned off){
        if(off==0xd000)return 4;
        if(off==0xd004)return 5;
        assert(off>=4096 && off<=16384 && !(off%4096));
        return off/4096-1;
    }
    unsigned pin(unsigned off){return gpio[index(off)];}
    void pinWrite(unsigned off,unsigned v){gpio[index(off)]=v;++writes;}
    bool pllLocked(){return lock;}
    void delayUs(unsigned){}
    void waitPower(){assert(gpio[4]==0x3c0 && gpio[5]==2);}
};
struct Bus {
    bool external=false,connected=false;
    unsigned fail=0;
    bool connect(){
        assert(!read(kStatus) && external && read(kLoopback)==0 && read(kSerMClkCfg)==0x41);
        connected=fail!=1;
        if(fail==4)r[kSIrqStatus/4]=1u<<11;
        if(fail==5)rx.push_back(0);
        return connected;
    }
    bool disconnect(){connected=false;return true;}
    uint32_t r[1024]{};
    unsigned echoMode=0;
    uint32_t hz=96000000;
    std::vector<uint8_t> tx,rx;
    unsigned pops=0, stopMode=0, cancels=0, aborts=0, writes=0;
    Bus() {
        r[kFwRevRo/4]=0x204;
        r[kSeHwParam0/4]=0x20202864;
        r[kSeHwParam1/4]=0x00200000;
    }
    void delayUs(unsigned){}
    bool setRootClock(uint32_t,uint32_t &out){out=hz;return true;}
    uint32_t read(unsigned off){
        if(off==kRxFifoStatus && !rx.empty())
            return 0x80000000u | unsigned(rx.size()%4)<<28 | unsigned((rx.size()+3)/4);
        if(off==kRxFifo0) {
            assert(!rx.empty());
            ++pops;
            uint32_t v=0;
            for(unsigned k=0;k<4 && !rx.empty();++k) {
                v|=unsigned(rx.front())<<(8*k);
                rx.erase(rx.begin());
            }
            return v;
        }
        return r[off/4];
    }
    void write(unsigned off,uint32_t val){
        ++writes;
        if(off==kSCmdCtrl) {
            if(val==kCmdCancel)++cancels;
            if(val==kCmdAbort)++aborts;
            if(!stopMode || (stopMode==1 && val==kCmdAbort))r[kStatus/4]&=~kStatusSActive;
        }
        if(off==kSIrqClear)r[kSIrqStatus/4]&=~val;
        if(off==kMIrqClear)r[kMIrqStatus/4]&=~val;
        if(off==kSCmd0)r[kStatus/4]|=kStatusSActive;
        if(off==kTxFifo0){
            for(unsigned j=0;j<4 && tx.size()<r[kTxTransLen/4];++j) {
                unsigned cfg=r[(j<2?kTxPack0:kTxPack1)/4];
                unsigned vec=(cfg>>(10*(j%2)))&1023;
                assert(((vec>>1)&15)==7 && (vec>>5)==8*j && !(vec&16));
                tx.push_back(uint8_t(val>>(vec>>5)));
                if(echoMode) {
                    assert(read(kLoopback)==3 && read(kTxTransCfg)==2);
                    rx.push_back(tx.back()^(echoMode==2));
                }
                if(vec&1)break;
            }
            if(tx.size()==r[kTxTransLen/4]){
                r[kMIrqStatus/4]=1;
                if(external){
                    assert(connected);
                    if(!fail)rx={4,14,18,1,0,0xfc,0,0x19,0,1,2,3,4,5,6,7,8,9,10,11,12};
                    if(fail==3)rx={0xfd};
                }
            }
        }
        r[off/4]=val;
    }
};
struct LevelBus: Bus {
    unsigned clears=0;
    void write(unsigned off,unsigned val) {
        Bus::write(off,val);
        if(off==kMIrqClear) {
            ++clears;
            if(read(kTxWatermark)>0 && !read(kTxFifoStatus))
                r[kMIrqStatus/4]|=txWatermarkIrq;
        }
    }
};
static void uartCases(){
    LevelBus repeat;
    repeat.r[kTxWatermark/4]=1;
    repeat.r[kMIrqStatus/4]=0x48c00000;
    repeat.write(kMIrqClear,repeat.read(kMIrqStatus));
    repeat.write(kTxWatermark,0);
    assert(repeat.read(kMIrqStatus)==txWatermarkIrq);
    VersionReport retry{};
    auto rejected=testFifo(repeat,false,retry);
    assert(!strcmp(rejected.stage,"busy") && repeat.writes==2);
    assert(releaseTxWatermark(repeat));
    assert(!repeat.read(kMIrqStatus) && repeat.clears==2);
    assert(!releaseTxWatermark(repeat));
    repeat.echoMode=1;
    repeat.hz=19200000;
    repeat.r[kSerMClkCfg/4]=0x11;
    auto again=testFifo(repeat,false,retry);
    assert(!strcmp(again.stage,"pass") && again.restored);
    for(unsigned bit=0;bit<32;++bit) {
        if(bit==30)continue;
        Bus other;
        other.r[kMIrqStatus/4]=txWatermarkIrq|(1u<<bit);
        assert(!releaseTxWatermark(other) && !other.writes);
    }
    for(auto off:{kLoopback,kSIrqStatus,kStatus,kSeGsiEventEn,kDmaModeEn,kSeDmaDebug0,
                  kTxFifoStatus,kRxFifoStatus,kTxWatermark,kMIrqEn}) {
        Bus other;
        other.r[kMIrqStatus/4]=txWatermarkIrq;
        other.r[off/4]=off==kMIrqEn?txWatermarkIrq:1;
        assert(!releaseTxWatermark(other) && !other.writes);
    }
    for(unsigned code=0;code<256;++code) {
        Bus tail;
        tail.rx={uint8_t(code)};
        tail.r[kStatus/4]=kStatusSActive;
        assert(stoppedTail(tail)==1 && !tail.pops);
        tail.r[kStatus/4]=0;
        tail.r[kSeDmaDebug0/4]=1;
        assert(stoppedTail(tail)==1 && !tail.pops);
        tail.r[kSeDmaDebug0/4]=0;
        assert(stoppedTail(tail)==(code==0xfe?2u:code==0xfd || code==0xfc?3u:4u));
        assert(tail.pops==1 && !stoppedTail(tail) && tail.rx.empty());
    }
    for(unsigned n=2;n<=128;++n){
        Bus tail;
        tail.rx.resize(n,0xfe);
        assert(stoppedTail(tail)==1 && !tail.pops);
    }
    for(unsigned n=0;n<5;++n){
        TestBoard b;
        ProbeRoute<TestBoard> route{b};
        if(n==1)b.lock=false;
        if(n==2)b.gpio[2]=4;
        if(n==3)b.clocks[5]|=1;
        if(n==4)b.refuse=true;
        const auto *err=route.prepare();
        if(n){
            assert(err && !route.powered);
            if(n==4)assert(!route.restore());
            else assert(!b.writes && route.restore());
        } else {
            assert(!err && b.clocks[1]==0x2601 && b.clocks[2]==384);
            assert(route.connect() && route.disconnect() && route.restore());
            assert(route.readyPins() && b.clocks[1]==0x100000 && !b.clocks[2]);
        }
    }
    for(unsigned n=0;n<6;++n) {
        Bus link;
        link.hz=7372800;
        link.external=true;
        link.fail=n;
        VersionReport report{};
        auto res=testFifo(link,true,report);
        assert(res.idle && res.restored && !link.connected);
        assert(report.sent==(n!=1 && n<4));
        assert(link.tx.size()==(n==1||n>=4?0:5));
        if(n>=4)assert(!strcmp(res.stage,"pre-rx"));
        if(!n)assert(!strcmp(res.stage,"version") && report.version.romVer==0x0807);
        if(n==1)assert(!strcmp(res.stage,"enable"));
        if(n==2 || n==3)assert(!strcmp(res.stage,"rx"));
    }

    const uint32_t watched[]={kLoopback,kMIrqStatus,kSIrqStatus,kStatus,
        kSeGsiEventEn,kDmaModeEn,kSeDmaDebug0,kTxFifoStatus,kRxFifoStatus};
    for(unsigned flags=0;flags<512;++flags) {
        Bus sample;
        for(unsigned bit=0;bit<9;++bit)
            sample.r[watched[bit]/4]=(flags>>bit)&1;
        IdleSnapshot snapshot;
        snapshot.sample(sample);
        assert(snapshot.mask()==flags && !sample.writes && !sample.pops);
        if(flags) {
            VersionReport report{};
            auto res=testFifo(sample,false,report);
            assert(!strcmp(res.stage,"busy") && !sample.writes && !sample.pops);
        }
    }
    for(unsigned i=0;i<6;++i) {
        Bus m;
        m.echoMode=i==0?0:i==2?2:1;
        m.hz=19200000;
        m.r[kSerMClkCfg/4]=0x11;
        if(i==3)m.r[kSeGsiEventEn/4]=1;
        if(i==4)m.stopMode=2;
        if(i==5)m.r[kMIrqStatus/4]=1;
        VersionReport rep{};
        auto res=testFifo(m,false,rep);
        if(i==3 || i==5) {
            assert(!m.writes && !strcmp(res.stage,"busy"));
        } else if(i==4) {
            assert(!res.idle && !res.restored && m.aborts==1);
        } else {
            assert(res.idle && res.restored && m.read(kSerMClkCfg)==0x11 && !m.read(kLoopback));
            assert(!strcmp(res.stage,i==0?"rx":i==2?"mismatch":"pass"));
        }
    }
    Bus bus;
    GeniUart2Transport<Bus> transport(bus,20);
    assert(!transport.initFifo() && transport.clkDiv()==52);
    assert(bus.read(kTxPack0)==bus.read(kRxPack0) && bus.read(kTxPack1)==bus.read(kRxPack1));
    bus.rx={4,14,18,1,0,0xfc,0,0x19,0,1,2,3,4,5,6,7,8,9,10,11,12};
    Wcn6855BtDriver<decltype(transport)> radio(transport);
    QcaSocVersion v{};
    assert(radio.probeSocVersion(v)==BtStatus::Ok);
    assert((bus.tx==std::vector<uint8_t>{1,0,0xfc,1,0x19}));
    assert(v.socId==0x0c0b0a09 && v.romVer==0x807);
    // Mixed read sizes leave a partial FIFO word buffered across calls.
    for(int i=0;i<120;++i)bus.rx.push_back(i);
    uint8_t out[120]{};
    assert(transport.readBytes(out,1));
    for(unsigned i=1;i<117;i+=4)assert(transport.readBytes(out+i,4));
    assert(transport.readBytes(out+117,3));
    for(int i=0;i<120;++i)assert(out[i]==i);
    bus.r[kRxFifoStatus/4]=33;
    assert(!transport.readBytes(out,1));
    bus.r[kRxFifoStatus/4]=0xd0000001;
    assert(!transport.readBytes(out,1));
    for(unsigned off: {kDmaModeEn,kSeHwParam0,kSeHwParam1}){
        Bus failed;
        failed.r[off/4]=0xffffffffu;
        GeniUart2Transport<Bus> dev(failed,20);
        assert(dev.initFifo() && !dev.ready());
        assert(!failed.read(kForceDefault) && !failed.read(kSCmd0));
    }
    for(unsigned count=1;count<=128;++count) {
        for(unsigned stride=1;stride<=8;++stride) {
            Bus fifo;
            GeniUart2Transport<Bus> dev(fifo,20);
            assert(!dev.initFifo());
            for(unsigned x=0;x<count;++x)fifo.rx.push_back(uint8_t(x));
            uint8_t buf[128]{};
            for(unsigned x=0;x<count;x+=stride)
                assert(dev.readBytes(buf+x,(count-x<stride)?count-x:stride));
            for(unsigned x=0;x<count;++x)assert(buf[x]==x);
            assert(fifo.rx.empty() && fifo.pops==(count+3)/4);
        }
    }
    assert(transport.stopFifo() && !transport.ready() && bus.cancels==1 && !bus.aborts);
    for(unsigned mode=0;mode<3;++mode) {
        Bus mock;
        mock.stopMode=mode;
        GeniUart2Transport<Bus> dev(mock,20);
        assert(!dev.initFifo());
        assert(dev.initFifo());
        assert(dev.stopFifo()==(mode!=2));
        assert(!dev.ready() && mock.cancels==1 && mock.aborts==(mode!=0));
    }
    for(unsigned off: {kDmaModeEn,kSeGsiEventEn,kRxFifoStatus,kTxFifoStatus,kStatus}){
        Bus busy;
        busy.r[off/4]=1;
        GeniUart2Transport<Bus> dev(busy,20);
        assert(dev.initFifo() && dev.stopFifo() && !busy.writes);
    }
    Bus slow;
    slow.hz=19200000;
    GeniUart2Transport<Bus> other(slow,20);
    assert(other.initFifo() && !other.ready());
}

#include "../board/gaokun3/native/GaokunBtProbe.h"
#include <cassert>
#include <cstdio>
#include <vector>
using namespace gaokun::bt;
using Blob=std::vector<uint8_t>;

struct Mock {
    const Blob &image;
    unsigned mode;
    size_t cursor=0, pending=0, replies=0;
    uint8_t reply[8]={4,14,5,1,0,0xfc,0,0x1e};
    bool writeBytes(const uint8_t *p,size_t n) {
        assert(!pending && n>=7 && n<=249);
        assert(p[0]==1 && p[1]==0 && p[2]==0xfc && p[3]==n-4 && p[4]==0x1e && p[5]==n-6);
        assert(cursor+n-6<=image.size());
        assert(!memcmp(p+6,image.data()+cursor,n-6));
        cursor+=n-6;
        if(!mode || cursor==image.size()) {
            pending=sizeof reply;
            ++replies;
        }
        return true;
    }
    bool readBytes(uint8_t *p,size_t n) {
        if(n>pending)return false;
        memcpy(p,reply+sizeof(reply)-pending,n);
        pending-=n;
        return true;
    }
};
static void run(const Blob &image,unsigned mode) {
    Mock mock{image,mode};
    Wcn6855BtDriver<Mock> dev(mock);
    uint32_t sent=0;
    assert(dev.downloadTlvImage(image.data(),image.size(),sent)==BtStatus::Ok);
    assert(sent==(image.size()+242)/243 && !mock.pending && mock.cursor==image.size());
    assert(mock.replies==(mode?1u:sent));
    printf("bytes=%zu segments=%u acknowledgments=%zu\n",image.size(),sent,mock.replies);
    for(unsigned bad: {1u,2u,4u,5u,6u,7u}) {
        Mock negative{image,mode};
        negative.reply[bad]^=1;
        Wcn6855BtDriver<Mock> test(negative);
        assert(test.downloadTlvImage(image.data(),image.size(),sent)!=BtStatus::Ok);
    }
    Mock shortImage{image,mode};
    Wcn6855BtDriver<Mock> test(shortImage);
    assert(test.downloadTlvImage(image.data(),image.size()-1,sent)==BtStatus::InvalidArg);
    assert(!shortImage.cursor && !sent);
}
struct LocalPort {
    Blob event;
    unsigned sent=0,mode=0;
    bool writeBytes(const uint8_t *p,size_t n) {
        constexpr uint8_t allowed[]={1,3,5};
        assert(sent<3 && n==4 && p[0]==1 && p[1]==allowed[sent] && p[2]==0x10 && p[3]==0);
        assert(event.empty());
        ++sent;
        event={4,14,12,1,p[1],0x10,0};
        if(sent==1)event.insert(event.end(),{12,0x34,0x12,12,0x1d,0,1,0});
        if(sent==2)event.insert(event.end(),{0,0,0,0,0x40,0,0,0});
        if(sent==3){
            event[2]=11;
            event.insert(event.end(),{0xfd,3,0,8,0,0,0});
        }
        if(mode==1)event[4]^=2;
        if(mode==2)event[3]=0;
        if(mode==3)event[2]=255;
        if(mode==4)event.resize(6);
        if(mode==5 && sent==2){event[6]=1;event.resize(7);event[2]=4;}
        if(mode==6 && sent==3)event[10]=0;
        if(mode==7)event[1]=15;
        if(mode==8)event[0]=2;
        return mode!=9;
    }
    bool readBytes(uint8_t *p,size_t n) {
        if(n>event.size())return false;
        memcpy(p,event.data(),n);
        event.erase(event.begin(),event.begin()+n);
        return true;
    }
};

static void testLocal() {
    for(unsigned m=0;m<10;++m) {
        LocalPort port;
        port.mode=m;
        LocalInfo h{};
        Wcn6855BtDriver<LocalPort> d(port);
        auto status=d.inspectLocal(h);
        if(!m) {
            assert(status==BtStatus::Ok && h.completed==3 && port.event.empty());
            assert(h.hci==12 && h.lmp==12 && h.revision==0x1234 && h.manufacturer==29);
            assert(h.le && h.classic && h.aclBytes==1021 && h.aclPackets==8);
        } else {
            assert(status!=BtStatus::Ok);
            assert(port.sent==(m==5?2u:m==6?3u:1u));
            if(m==5)assert(h.status==1 && h.opcode==0x1003 && h.completed==1);
        }
    }
}

struct Controller {
    LocalPort local;
    Blob pending{};
    unsigned segments=0;
    bool fail=false, resetError=false, stale=false, wrongVendor=false, noLe=false;
    bool writeBytes(const uint8_t *p,size_t n) {
        assert(pending.empty() && n>=4 && p[0]==1 && n==4u+p[3]);
        if(p[2]==0x10) {
            assert(segments==656);
            if(!local.writeBytes(p,n))return false;
            pending.swap(local.event);
            if(wrongVendor && p[1]==1)pending[11]=0;
            if(noLe && p[1]==3)pending[11]=0;
        } else if(p[2]==0xfc && p[4]==0x1e) {
            ++segments;
            if(segments>=629)pending={4,14,5,1,0,0xfc,uint8_t(fail),0x1e};
        } else if(p[2]==12 && p[1]==3) {
            assert(segments==656);
            pending={4,14,4,1,3,12,uint8_t(resetError)};
        } else {
            assert(segments==656 && p[4]==0x19);
            pending={4,14,18,1,0,0xfc,0,0x19,0,0x13,0,0,0,0x74,0x86,1,2,0x11,0x12,0x0c,0x40};
            if(stale)pending[13]=0;
        }
        return true;
    }
    bool readBytes(uint8_t *p,size_t n) {
        if(n>pending.size())return false;
        memcpy(p,pending.data(),n);
        pending.erase(pending.begin(),pending.begin()+n);
        return true;
    }
};
static void trial(){
    Blob patch(152784),nvm(6450);
    for(auto p:{&patch,&nvm}){
        const size_t n=p->size()-4;
        (*p)[1]=uint8_t(n);(*p)[2]=uint8_t(n>>8);(*p)[3]=uint8_t(n>>16);
    }
    patch[0]=1;patch[14]=3;nvm[0]=2;
    const char *expected[]={"loaded","patch","identity","hci-ok","hci-fail","reset","different",
                            "hci-profile","hci-profile"};
    for(unsigned i=0;i<sizeof(expected)/sizeof(*expected);++i){
        FirmwareTrial f{};
        f.patch=patch.data();f.patchBytes=patch.size();
        f.nvm=nvm.data();f.nvmBytes=nvm.size();
        f.pauseMs=[](unsigned){};
        QcaSocVersion v{0x13,0x38e6,0x201,0x400c1211};
        Controller c;
        f.inspect=i!=0;
        if(i==4)c.local.mode=5;
        if(i==1)c.fail=true;
        if(i==2)++v.productId;
        c.resetError=i==5;
        c.stale=i==6;
        c.wrongVendor=i==7;
        c.noLe=i==8;
        auto rc=tryFirmware(c,v,f);
        assert(!strcmp(rc,expected[i]));
        assert(f.linkReady==(i==3));
        assert(c.local.sent==(i==3 || i>=7?3u:i==4?2u:0u));
        if(f.linkReady) {
            auto previous=f;
            previous.stop();
            assert(!previous.linkReady);
            ++v.romVer;
            assert(!strcmp(tryFirmware(c,v,f),"identity"));
            assert(!f.linkReady && !f.reset && f.info.completed==0 && !f.after.socId);
        }
        assert(c.segments==(i==1?629u:i==2?0u:656u));
    }
}
static void tlvCases(){
    testLocal();
    trial();
    for(unsigned size:{242u,243u,244u,486u,487u}){
        Blob b(size);
        b[0]=1;
        b[1]=uint8_t(size-4);
        b[2]=uint8_t((size-4)>>8);
        b[14]=3;
        run(b,3);
        b[14]=0;
        run(b,0);
    }
}

static const Blob command{1,0x48,0xfc,1,14};
struct ClockBus : Bus {
    bool reject=false;
    bool setRootClock(unsigned rate,unsigned &out) {
        if(rate==115200) {out=7372800;return true;}
        assert(rate==3000000 && read(kManualRfr)==kRfrDisable && tx==command);
        out=48000000;
        return !reject;
    }
};
struct FastController : Controller {
    Blob reply,nvm;
    bool corrupt=false;
    bool pendingRx(){return !pending.empty();}
    bool changeRate(const uint8_t *cmd,size_t n,void (*wait)(unsigned)){
        assert(Blob(cmd,cmd+n)==command);
        wait(3);
        pending=reply;
        return true;
    }
    bool writeBytes(const uint8_t *p,size_t n) {
        if(!segments && n==5 && p[4]==0x19) {
            assert(pending.empty());
            pending={4,14,18,1,0,0xfc,0,0x19,0,0x13,0,0,0,0xe6,0x38,1,2,0x11,0x12,0x0c,0x40};
            if(corrupt)pending[13]=0;
            return true;
        }
        if(segments>=629 && n>=7 && p[4]==0x1e)nvm.insert(nvm.end(),p+6,p+n);
        return Controller::writeBytes(p,n);
    }
};

// Synthetic inputs match the pinned lengths and tag offsets. No firmware needed.
static Blob tlvImage(uint8_t type,unsigned length) {
    Blob out(length);
    out[0]=type;
    for(unsigned i=0;i<3;++i)out[1+i]=uint8_t((length-4)>>(8*i));
    return out;
}
int main() {
    uartCases();
    tlvCases();
    TestBoard b;
    ProbeRoute<TestBoard> route{b};
    assert(!route.fastClock() && !route.prepare() && !route.fastClock() && route.connect());
    b.lock=false;assert(!route.fastClock());b.lock=true;
    assert(route.fastClock() && b.clock(8)==4 && b.clock(12)==65514 && b.clock(16)==65510);
    assert(!route.fastClock() && route.disconnect() && route.restore() && b.clock(4)==0x100000);
    for(unsigned i=0;i<3;i++){
        ClockBus bus;
        GeniUart2Transport<ClockBus> port(bus,20);
        assert(!port.initFifo(115200,false,false));
        bus.reject=i==1;
        if(i==2)bus.rx.push_back(1);
        assert(port.changeRate(command.data(),command.size(),[](unsigned v){assert(v==3);})==(i==0));
        assert(!bus.read(kManualRfr));
        if(!i)assert(port.baud()==3000000 && port.clkDiv()==1 && bus.read(kRxRfrWatermark)==20);
        if(i==2)assert(bus.tx.empty());
    }
    auto nvm=tlvImage(2,6450),patch=tlvImage(1,152784);
    patch[14]=3;
    nvm[4]=1;nvm[6]=119;
    nvm[135]=17;nvm[137]=6;
    nvm[153]=27;
    nvm[155]=uint8_t(nvm.size()-165);
    nvm[156]=uint8_t((nvm.size()-165)>>8);
    run(nvm,0);
    run(patch,3);
    const auto saved=nvm;
    assert(baudIndex(nvm.data(),nvm.size())==148);
    for(size_t i=0;i<nvm.size();++i)assert(!baudIndex(nvm.data(),i));
    for(auto idx:{135,137,148}){
        Blob bad=nvm;bad[idx]^=1;assert(!baudIndex(bad.data(),bad.size()));
    }
    const Blob replies[]={{4,14,4,1,0x48,0xfc,0},{4,255,2,0x92,1},{},
        {4,14,4,1,0x48,0xfc,1},{4,14,4,1,0x48,0xfc,2},{4,14,4,1,0,0xfc,0},{4,14,4,1},{4,255,1,3},
        {4,14,255},{4,15,4,0,1,0x48,0xfc},{0x92},{4,14,4,0,0x48,0xfc,0}};
    unsigned runs=0;
    for(auto &reply:replies){
        FastController c;
        c.reply=reply;
        FirmwareTrial f{};
        f.nvm=nvm.data();f.nvmBytes=nvm.size();f.patch=patch.data();f.patchBytes=patch.size();
        f.inspect=true;f.pauseMs=[](unsigned){};
        QcaSocVersion v{0x13,0x38e6,0x201,0x400c1211};
        const char *out=tryFirmware<true>(c,v,f);
        if(runs++<4){
            assert(!strcmp(out,"hci-ok") && f.linkReady && c.segments==656);
            Blob expected=saved;expected[148]=14;
            assert(c.nvm==expected && nvm==saved);
        }else assert(!strcmp(out,"baud-switch") && !c.segments && !f.linkReady);
    }
    for(unsigned i=0;i<3;i++) {
        FastController c;c.corrupt=i==0;c.resetError=i==1;c.stale=i==2;
        FirmwareTrial f{};
        f.nvm=nvm.data();f.nvmBytes=nvm.size();f.patch=patch.data();f.patchBytes=patch.size();
        f.inspect=true;f.pauseMs=[](unsigned){};
        QcaSocVersion v{0x13,0x38e6,0x201,0x400c1211};
        assert(!strcmp(tryFirmware<true>(c,v,f),i==0?"baud-probe":i==1?"reset":"different"));
        assert(!f.linkReady && (i || !c.segments));
    }
    puts("BT56 OK: clock, RFR, EDL, 629+27 segments, NVM one-byte delta, reset and HCI");
}
