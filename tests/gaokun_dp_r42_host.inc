// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by test_gaokun_dp_bringup.py after its existing bus emulators.
static DpEdidReadResult r42Edid(bool cta, bool alternateDtd=false) {
    DpEdidReadResult e{};
    auto bytes=glueEdid1440();
    std::memcpy(e.raw,bytes.data(),128);
    auto checksum=[](uint8_t *p) {
        p[127]=0;
        for (unsigned i=0;i<127;++i) p[127]=uint8_t(p[127]-p[i]);
    };
    // Distinguish EDID ordering from public timing ids. 720p is deliberately
    // first in the extension. VIC 31 is 1080p50 and must never be selected.
    if (cta) {
        e.raw[126]=1;
        auto *p=e.raw+128;
        p[0]=2;p[1]=3;p[2]=8;p[4]=0x43;p[5]=4;p[6]=31;p[7]=16;
        checksum(p);
    }
    if (alternateDtd) glueDtd(e.raw+90,14850,1920,280,1080,45,88,44,4,5);
    checksum(e.raw);
    e.blocksRead=cta?2:1;
    e.transport=DpAuxStatus::Ok;
    e.parse=parseEdid(e.raw,size_t(e.blocksRead)*128u,e.info);
    CHECK(edidReadOk(e) && e.info.valid);
    return e;
}

struct R42Bus {
    MockRegs dpu;
    MockLinkHw link;
    const DpPortMap &port;
    int pixelFailures=0;
    bool dropIdle=false, invalidIdle=false, pollingIdle=false;
    unsigned idleReads=0;
    MockDpAuxDevice *sink=nullptr;
    unsigned gatedAccess=0;
    uint32_t translatedAux(uint32_t a) const {
        if (!sink || a==port.dpAhbBase+kDpAhbIntrStatus2) return 0;
        if (a-port.dpAhbBase<kDp0AhbLen) return kDp0AhbBase+(a-port.dpAhbBase);
        if (a-port.dpAuxBase<kDp0AuxLen) return kDp0AuxBase+(a-port.dpAuxBase);
        return 0;
    }
    void checkClock(uint32_t a) {
        if (sink && (a-port.dpLinkBase<kDp0LinkLen || a-port.dpP0Base<kDp0P0Len) &&
            !(link.regs[0x0af00000u+port.dispccLinkIntfCbcr]&1u)) ++gatedAccess;
    }
    explicit R42Bus(const DpPortMap &p):port(p) { seedDsiState(dpu); }
    static uint32_t read(void *ctx,uint32_t a) {
        auto &b=*static_cast<R42Bus *>(ctx);
        b.checkClock(a);
        if (a==b.port.dpAhbBase+kDpAhbIntrStatus2 && b.pollingIdle) {
            ++b.idleReads;
            if (b.invalidIdle) return kMmioReadInvalid;
        }
        if (const uint32_t aa=b.translatedAux(a)) return b.sink->read32(aa);
        if (a>=0x0ae01000u && a<0x0ae6f000u) return b.dpu.read32(a);
        if (a==0x0af00000u+b.port.dispccPixel0CmdRcg+4u && b.pixelFailures) {
            --b.pixelFailures;
            return kMmioReadInvalid;
        }
        return b.link.read32(a);
    }
    static void write(void *ctx,uint32_t a,uint32_t v) {
        auto &b=*static_cast<R42Bus *>(ctx);
        if (a>=0x0ae01000u && a<0x0ae6f000u) {b.dpu.write32(a,v); return;}
        b.checkClock(a);
        if (const uint32_t aa=b.translatedAux(a)) {b.sink->write32(aa,v);return;}
        const auto l=b.port.dpLinkBase;
        const auto irq=b.port.dpAhbBase+kDpAhbIntrStatus2;
        if (a==irq) {
            // Status triplets: writing the ACK bit clears only its latch.
            b.link.regs[irq]&=~((v>>1)&9u);
            return;
        }
        b.link.write32(a,v);
        if (a==l+kDpLinkStateCtrl) {
            b.link.regs[l+kDpLinkMainlinkReady]=v?0xffu:0u;
            if (v&0x80u) b.link.regs[irq]|=1u;
            b.pollingIdle=(v&0x100u)!=0;
            if (b.pollingIdle && !b.dropIdle) b.link.regs[irq]|=8u;
        }
    }
    static void delay(void *ctx,uint32_t us) {
        auto &b=*static_cast<R42Bus *>(ctx);
        if (b.sink) b.sink->delayUs(us);
    }
    MmioBus bus() {return MmioBus{this,read,write,delay,&port};}
};

static bool r42Valid=true;
static unsigned r42Polls=0,r42DisconnectAt=0;
static bool r42Current(){return r42Valid && (!r42DisconnectAt || ++r42Polls<r42DisconnectAt);}
static bool r42Healthy(){return true;}
static bool r42Sync(void *,const DpScanSlot &,size_t){return true;}

struct R42Rig {
    static constexpr uint32_t rate=kDpRateHbrKbps, addr=0xc8200000u, stride=10240u;
    R42Bus hw;
    MmioBus bus;
    DpDpuPipe pipe;
    DpCtrl ctrl;
    DpStream stream;
    DpRetimer changer;
    DpEdidReadResult edid;
    DpDisplayMode q{},f{};
    std::vector<uint8_t> buf;
    DpScanSlot slot;
    explicit R42Rig(const DpPortMap &p,bool dtd=false)
        :hw(p),bus(hw.bus()),pipe(bus),ctrl(bus,p),stream(bus,p,ctrl),
         changer(pipe,stream,bus,addr,stride,rate,4,r42Current,r42Healthy),
         edid(r42Edid(!dtd,dtd)),buf(stride*1440u),slot{buf.data(),buf.size(),addr,stride,false} {
        r42Valid=true; r42Polls=0;r42DisconnectAt=0;
        CHECK(dpQhdTrialMode(edid,q));
        CHECK(dpFindFhd60(edid,f));
        CHECK(pipe.selectPort(p));
        CHECK(ctrl.enableMainlink());
        DpDpuResult prep{};
        CHECK_EQ(pipe.preparePackedTrial(q,addr,stride,prep,false),DpDpuError::Ok);
        CHECK_EQ(stream.program(q,rate,4),DpStreamError::Ok);
        CHECK_EQ(pipe.kickoff(),DpDpuError::Ok);
    }
    void geometry(const DpDisplayMode &m) {
        const auto &p=hw.port;
        const uint32_t sz=uint32_t(m.height)<<16 | m.width;
        const auto &r=pipe.last();
        CHECK(pipe.active() && r.guardOk && !r.twoLm);
        CHECK_EQ(r.width,m.width);
        CHECK_EQ(r.height,m.height);
        CHECK_EQ(r.iova,addr);
        CHECK_EQ(r.strideBytes,stride);
        CHECK_EQ(hw.dpu.regs[kDpDpuVig2Base+kSsppSrcSize],sz);
        CHECK_EQ(hw.dpu.regs[kDpDpuLm2Base+kLmOutSize],sz);
        CHECK_EQ(hw.link.regs[p.dpLinkBase+kDpLinkActiveHorVer],sz);
        CHECK_EQ(hw.link.regs[p.dpLinkBase+kDpLinkMsaHorVer],(uint32_t(m.vTotal)<<16)|m.hTotal);
        const auto pixel=0x0af00000u+p.dispccPixel0CmdRcg;
        uint32_t mv=0,nv=0,dv=0;
        CHECK(dpPixelClockMnd(rate,m.pixelClockKHz,mv,nv,dv));
        CHECK_EQ(hw.link.regs[pixel+8u],mv);
        CHECK_EQ(hw.link.regs[pixel+12u],nv);
        CHECK_EQ(hw.link.regs[pixel+16u],dv);
        CHECK_EQ((hw.link.regs[pixel+4u]>>8)&7u,p.port?4u:2u);
        const auto &other=p.port?kDpPortC0:kDpPortC1;
        CHECK(hw.link.regs.count(other.dpLinkBase+kDpLinkActiveHorVer)==0);
        CHECK(hw.link.regs.count(0x0af00000u+other.dispccPixel0CmdRcg+4u)==0);
        uint32_t fc=0;
        CHECK(changer.sample(fc) && fc>0);
    }
};

// Drive the same AUX, source, clock, pattern and scanout code used by the
// worker. In particular, a mock that only accepts SEND_VIDEO misses R42b.
static void testR42Retrain(const DpPortMap &p) {
    r42Valid=true;r42DisconnectAt=0;r42Polls=0;
    R42Bus b(p);
    MockDpAuxDevice sink;
    b.sink=&sink;
    const uint8_t raw[16]={0x14,0x1e,0xc4,0x81,0,0,0x03,0x85,
                           0x02,0x10,0x04,0x08,0x10,0x03,0x84,0x03};
    sink.dpcd.assign(0x300,0);
    for (unsigned i=0;i<16;++i) sink.dpcd[i]=raw[i];
    for (unsigned i=0;i<6;++i) sink.dpcd[0x202+i]=0x77;
    auto bus=b.bus();DpAux aux(bus);DpLinkHardware hw(bus,p,p.port==1);
    CHECK(hw.prepare());
    CHECK_EQ(aux.init(),DpAuxStatus::Ok);
    DpDpcdInfo caps{};
    CHECK_EQ(aux.readDpcd(caps),DpAuxStatus::Ok);
    DpLinkConfig cfg{};
    cfg.desiredRateKbps=kDpRateHbrKbps;cfg.desiredLanes=4;
    cfg.allowTps3=cfg.allowTps4=false;cfg.singleAttempt=true;
    DpLinkTrainer trainer(aux,hw.phyOps(),cfg);DpLinkResult ls{};
    CHECK_EQ(trainer.run(caps,ls),DpLinkError::Ok);
    DpDisplayMode q{},f{};const auto e=r42Edid(true);
    CHECK(dpQhdTrialMode(e,q));CHECK(dpFindFhd60(e,f));
    const uint32_t addr=0xc7000000u,stride=10240u;
    DpDpuPipe pipe(bus);CHECK(pipe.selectPort(p));DpDpuResult prep{};
    DpStream stream(bus,p,hw.ctrl());
    CHECK_EQ(pipe.preparePackedTrial(q,addr,stride,prep,false),DpDpuError::Ok);
    CHECK_EQ(stream.program(q,kDpRateHbrKbps,4),DpStreamError::Ok);
    CHECK_EQ(pipe.kickoff(),DpDpuError::Ok);
    DpRetimer rt(pipe,stream,bus,addr,stride,kDpRateHbrKbps,4,r42Current,r42Healthy);
    rt.bindLink(hw,aux,caps,cfg);
    size_t cmdOffset=sink.cmds.size();
    auto verify=[&](uint8_t expectedBw,uint32_t width) {
        int rates=0,off=0;
        for (;cmdOffset<sink.cmds.size();++cmdOffset) {
            const auto &c=sink.cmds[cmdOffset];
            if (!c.native || c.read || c.payload.empty()) continue;
            if (c.addr==0x100u) {++rates;CHECK_EQ(c.payload[0],expectedBw);}
            if (c.addr==0x102u && c.payload[0]==0) ++off;
        }
        CHECK_EQ(rates,1);CHECK_EQ(off,1);
        CHECK(pipe.active() && pipe.last().guardOk && !rt.failed());
        CHECK_EQ(pipe.last().width,width);
        CHECK_EQ(pipe.last().strideBytes,stride);
        CHECK_EQ(rt.forward().stage,RetimeStage::Running);
        CHECK_EQ(rt.restore().stage,RetimeStage::None);
        CHECK_EQ(b.gatedAccess,0u);
    };
    for (unsigned i=0;i<2;++i) {
        CHECK_EQ(rt.change(q,f),RetimeResult::Ok);
        verify(6,1920);
        CHECK_EQ(rt.change(f,q),RetimeResult::Ok);
        verify(10,2560);
    }
    b.pixelFailures=1;
    CHECK_EQ(rt.change(q,f),RetimeResult::Restored);
    CHECK_EQ(rt.forward().stage,RetimeStage::Stream);
    CHECK_EQ(rt.forward().error,int32_t(DpStreamError::PixelClockFailed));
    CHECK_EQ(rt.restore().stage,RetimeStage::Running);
    CHECK_EQ(rt.restore().rate,kDpRateHbrKbps);
    CHECK(pipe.active() && pipe.last().width==q.width && !rt.failed());
    // Miss the first CR during the new mode. The failed trainer drops
    // link clocks itself. Undo must reinitialize COM and never read gated LINK.
    unsigned trains=0;
    sink.statusGen=[&](int,const Cmd &c) {
        if (!c.read && c.addr==0x100) ++trains;
        if (trains==1 && c.read && c.addr==0x202) return uint32_t(0);
        return kDpIntrAuxXferDone;
    };
    CHECK_EQ(rt.change(q,f),RetimeResult::Restored);
    CHECK_EQ(trains,2u);
    CHECK_EQ(rt.forward().stage,RetimeStage::Train);
    CHECK(rt.forward().error!=0);
    CHECK_EQ(rt.restore().stage,RetimeStage::Running);
    CHECK(pipe.active() && pipe.last().width==q.width && !rt.failed());
    CHECK_EQ(b.gatedAccess,0u);
    CHECK_EQ(pipe.stop(),DpDpuError::Ok);stream.stop();CHECK(hw.finishVideo());
}

static void testLiveModes() {
    testR42Retrain(kDpPortC0);
    testR42Retrain(kDpPortC1);
    std::printf("[R42: two ports, native modes, rollback, stale frames, disconnect]\n");
    DpDisplayMode f{};
    CHECK(!dpFindFhd60(r42Edid(false),f));
    CHECK(dpFindFhd60(r42Edid(true),f));
    CHECK(dpFindFhd60(r42Edid(false,true),f));
    f.hSyncPositive=false; CHECK(!dpFhd60(f));
    CHECK(dpCtaVicMode(31,f)); CHECK(!dpFhd60(f));
    auto invalid=r42Edid(false);invalid.info.modeCount=255u;
    CHECK(!dpFindFhd60(invalid,f));
    for (const DpPortMap *port:{&kDpPortC0,&kDpPortC1}) {
        {
            R42Rig stale(*port);
            stale.hw.link.regs[port->dpAhbBase+kDpAhbIntrStatus2]|=8u;
            stale.hw.dropIdle=true;
            CHECK_EQ(stale.changer.change(stale.q,stale.f),RetimeResult::Ok);
            CHECK_EQ(stale.changer.forward().idle,DpIdleResult::Timeout);
            CHECK_EQ(stale.hw.idleReads,301u);
            stale.hw.dropIdle=false;
            stale.hw.invalidIdle=true;
            CHECK_EQ(stale.changer.change(stale.f,stale.q),RetimeResult::Ok);
            CHECK_EQ(stale.changer.forward().idle,DpIdleResult::InvalidRead);
            CHECK_EQ(stale.hw.idleReads,302u);
            stale.hw.invalidIdle=false;
            stale.hw.pixelFailures=1;
            CHECK_EQ(stale.changer.change(stale.q,stale.f),RetimeResult::Restored);
            CHECK_EQ(stale.changer.forward().idle,DpIdleResult::Confirmed);
            // A pixel clock failure never armed the next video stream.
            CHECK_EQ(stale.changer.restore().idle,DpIdleResult::NotRequested);
            CHECK_EQ(stale.hw.idleReads,303u);
        }
        R42Rig rig(*port,port->port!=0u);
        rig.geometry(rig.q);
        const auto &e=rig.edid;
        DpModeList modes{};
        CHECK(dpBuildModeList(e,false,modes));
        DpTimingElement els[kDpDisplayMaxModes]{};
        for (uint8_t i=0;i<modes.count;++i)
            CHECK(dpBuildTimingElement(modes.modes[i],i,modes.preferredIndex,els[i]));
        DesktopTimings ids{};
        CHECK(ids.choose(modes,els,modes.count,false));
        CHECK_EQ(ids.count,1);
        CHECK(ids.choose(modes,els,modes.count,true));
        CHECK_EQ(ids.count,2);
        uint8_t qi=0,fi=0;
        CHECK(!ids.find(0u,fi) && !ids.find(2002u,fi));
        CHECK(ids.find(2000u,qi) && ids.find(2001u,fi));
        CHECK(dpFhd60(modes.modes[fi]));
        if (!port->port) CHECK(fi>1u);
        BridgeEvents ev;
        DesktopHooks h{&ev,deskStage,deskPublish,deskNotify,deskReadyHook};
        DpDesktop desk(rig.pipe,h,DpDisplayLimits{});
        CHECK(desk.connect(e,0,rig.slot,rig.slot,nullptr,r42Sync,true,rig.changer.control()));
        const uint32_t token=desk.token();
        CHECK(token && desk.dynamic() && desk.canRetime(fi));
        DpDisplayMode actual{};
        CHECK(desk.mode(fi,actual) && dpFhd60(actual));
        std::vector<uint8_t> src(rig.buf.size(),0x51);
        CHECK(desk.present(token,&ev,10240u,src.data(),src.size(),8));
        CHECK_EQ(desk.retime(fi),RetimeResult::Busy);
        desk.cancelPendingSwap();
        CHECK(!desk.pending());
        CHECK_EQ(desk.retime(255),RetimeResult::Invalid);
        for (unsigned i=0;i<3;++i) {
            CHECK_EQ(desk.retime(fi),RetimeResult::Ok);
            rig.geometry(rig.f);
            CHECK_EQ(desk.token(),token);
            const auto writes=rig.hw.dpu.writes.size();
            CHECK_EQ(desk.retime(fi),RetimeResult::Ok);
            CHECK_EQ(rig.hw.dpu.writes.size(),writes);
            const auto row=7680u,bytes=row*1080u;
            src[bytes-1]=0x47;
            CHECK(!desk.present(token,&ev,row,src.data(),bytes-1,20+i*40u));
            CHECK(desk.present(token,&ev,row,src.data(),bytes,20+i*40u));
            CHECK(desk.frame(token,30+i*40u));
            CHECK_EQ(rig.buf[1079u*10240u+row-1],0x47);
            if (i==0u) {
                // The compositor can also hand us an RGhA (half float)
                // surface. Only the 1920 active pixels per row may change.
                std::vector<uint64_t> half(1920u*1080u,0x0000000300020001ull);
                std::vector<uint8_t> lut(32768u);
                lut[1]=0x11;lut[2]=0x22;lut[3]=0x33;
                auto *data=reinterpret_cast<const uint8_t *>(half.data());
                rig.buf[row]=0x6d;
                CHECK(desk.presentHalf(token,&ev,15360u,data,half.size()*8u,31,lut.data()));
                CHECK(desk.frame(token,32));
                CHECK_EQ(bgraAt(rig.buf,10240u,1919,1079),0xff112233u);
                CHECK_EQ(rig.buf[row],0x6d);
            }
            CHECK_EQ(desk.retime(qi),RetimeResult::Ok);
            rig.geometry(rig.q);
            CHECK(!desk.present(token,&ev,row,src.data(),bytes,40+i*40u));
            CHECK(desk.present(token,&ev,10240u,src.data(),src.size(),40+i*40u));
            CHECK(desk.frame(token,50+i*40u));
        }
        // Failed pixel program must restore the old QHD controller state
        // without a fake mode commit or a new display identity.
        rig.hw.pixelFailures=1;
        CHECK_EQ(desk.retime(fi),RetimeResult::Restored);
        rig.geometry(rig.q);
        CHECK(!rig.changer.failed());
        CHECK(desk.present(token,&ev,10240u,src.data(),src.size(),190));
        CHECK(desk.frame(token,200));
        CHECK_EQ(ev.hot1,1);
        r42Valid=false;
        CHECK_EQ(desk.retime(fi),RetimeResult::Invalid);
        CHECK(desk.stopFetch());
        CHECK(!desk.dynamic() && !desk.canRetime(fi));
        rig.stream.stop();
        CHECK(desk.finishDisconnect());
        CHECK_EQ(ev.hot0,1);
        CHECK(!desk.present(token,&ev,10240u,src.data(),src.size(),101));
    }
    {
        R42Rig rig(kDpPortC1);
        r42DisconnectAt=3; // after prepare, before enabling the next stream
        CHECK_EQ(rig.changer.change(rig.q,rig.f),RetimeResult::Lost);
        CHECK(rig.changer.failed());
        CHECK(!rig.pipe.active());
    }
    {
        R42Rig rig(kDpPortC1);
        rig.hw.pixelFailures=2;
        CHECK_EQ(rig.changer.change(rig.q,rig.f),RetimeResult::Lost);
        CHECK(rig.changer.failed());
        CHECK_EQ(rig.changer.change(rig.q,rig.f),RetimeResult::Invalid);
        uint32_t fc=0;CHECK(!rig.changer.sample(fc));
    }
    {
        R42Rig rig(kDpPortC0);
        rig.hw.dpu.stuck=true;rig.hw.dpu.resetWorks=false;
        const auto before=rig.hw.link.writes.size();
        CHECK_EQ(rig.changer.change(rig.q,rig.f),RetimeResult::Lost);
        CHECK_EQ(rig.hw.link.writes.size(),before); // retain pixel clock while blocked
        CHECK(rig.changer.failed());
    }
    for (uint32_t owned:{0u,1u}) {
        R42Bus hw(kDpPortC1);
        auto bus=hw.bus();
        DpCtrl ctrl(bus,hw.port);
        DpStream stream(bus,hw.port,ctrl);
        const uint32_t branch=0x0af00000u+hw.port.dispccPixel0Cbcr;
        hw.link.regs[branch]=0x80000020u|owned;
        CHECK_EQ(stream.program(dpMode1080p60(),kDpRateHbrKbps,4),DpStreamError::PixelClockFailed);
        CHECK_EQ(hw.link.regs[branch],0x80000020u|owned);
    }
}
