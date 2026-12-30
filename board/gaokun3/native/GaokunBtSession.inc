// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in GaokunSession's anonymous namespace to share the GCC vote bus.
// Writable views are restricted to the four SE2 muxes, BT_EN, and the
// SE2 clock source. Never write the shared PLL or a regulator.
struct BtProbeBoard {
    IOMemoryMap *root=nullptr,*pins=nullptr;
    gaokun::ReadBus pll;
    ~BtProbeBoard(){if(root)root->release();if(pins)pins->release();}
    static bool mapPage(IOMemoryMap *&w,uint32_t addr,uint32_t len) {
        auto *mem=IODeviceMemory::withRange(addr,len);
        w=mem?mem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(mem)mem->release();
        return w && w->getPhysicalAddress()==addr && w->getVirtualAddress() &&
               w->getLength()==len && (w->getMapOptions()&kIOMapCacheMask)==kIOMapInhibitCache;
    }
    bool map() {
        return pll.map(0x100000,0x1000) && mapPage(root,0x117000,0x1000) &&
               mapPage(pins,0xf178000,0x10000);
    }
    static uint32_t loadReg(IOMemoryMap *w,unsigned off) {
        const auto v=reinterpret_cast<volatile const uint32_t *>(w->getVirtualAddress())[off/4];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    static void writeReg(IOMemoryMap *w,unsigned off,uint32_t v) {
        reinterpret_cast<volatile uint32_t *>(w->getVirtualAddress())[off/4]=v;
        __asm__ volatile("dsb st" ::: "memory");
    }
    uint32_t clock(unsigned off) const {return off<=20?loadReg(root,0x3a8+off):UINT32_MAX;}
    void clockWrite(unsigned off,uint32_t v) {
        if(off<=16 && !(off&3u))writeReg(root,0x3a8+off,v);
    }
    bool pllLocked() const {
        const auto m=pll.read(0);
        return m!=UINT32_MAX && (m&0x80000000u);
    }
    uint32_t pin(unsigned off) const {return off<=0xd004?loadReg(pins,off):UINT32_MAX;}
    void pinWrite(unsigned off,uint32_t v) {
        switch(off) {
        case 0x1000:case 0x2000:case 0x3000:case 0x4000:case 0xd000:case 0xd004:
            writeReg(pins,off,v);break;
        }
    }
    void delayUs(unsigned us) const {IODelay(us);}
    void waitPower() const {IOSleep(120);}
};

struct BtLoopBus {
    gaokun::bt::ProbeRoute<BtProbeBoard> *route=nullptr;
    bool connect(){return route && route->connect();}
    bool disconnect(){return route && route->disconnect();}
    IOMemoryMap *window=nullptr;
    ~BtLoopBus() { if(window)window->release(); }
    bool map() {
        constexpr uint32_t base=0x00988000U;
        IODeviceMemory *mem=IODeviceMemory::withRange(base,0x1000U);
        window=mem?mem->map(kIOMapAnywhere | kIOMapInhibitCache):nullptr;
        if(mem)mem->release();
        return window && window->getVirtualAddress() && window->getPhysicalAddress()==base &&
               window->getLength()==0x1000U &&
               (window->getMapOptions()&kIOMapCacheMask)==kIOMapInhibitCache;
    }
    uint32_t read(unsigned off) const {
        if(!window || (off&3u) || off>=0x1000u)return UINT32_MAX;
        uint32_t v=reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[off/4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(unsigned off,uint32_t value) {
        using namespace gaokun::bt::geni_uart;
        switch(off) {
        case kForceDefault:case kCgcCtrl:case kOutputCtrl:case kLoopback:
        case kByteGran:case kTxTransCfg:case kTxWordLen:case kTxStopBitLen:
        case kTxParityCfg:case kTxPack0:case kTxPack1:case kRxTransCfg:
        case kRxWordLen:case kRxParityCfg:case kRxPack0:case kRxPack1:
        case kRxStaleCnt:case kTxWatermark:case kRxWatermark:case kRxRfrWatermark:
        case kSeIrqEn:case kMIrqEn:case kSIrqEn:case kMIrqClear:case kSIrqClear:
        case kClkSel:case kSerMClkCfg:case kSerSClkCfg:case kManualRfr:
        case kTxTransLen:case kMCmd0:case kSCmd0:case kMCmdCtrl:case kSCmdCtrl:
        case kTxFifo0:break;
        default:return;
        }
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[off/4U]=value;
        __asm__ volatile("dsb st" ::: "memory");
    }
    void delayUs(unsigned us) { IODelay(us); }
    bool setRootClock(uint32_t rate,uint32_t &hz) const {
        if(route) {
            if(rate==gaokun::bt::kOperBaudRate) {hz=48000000u;return route->fastClock();}
            hz=7372800u;return rate==115200u;
        }
        hz=19200000U; // Caller checked the unchanged BT3 clock profile.
        return rate==120000u;
    }
};

// Firmware comes from the developer-supplied ADT.
// A digest mismatch must prevent touching UART or its pins.
struct BtTrialInputs {
    IORegistryEntry *entry=nullptr;
    gaokun::bt::FirmwareTrial trial{};
    ~BtTrialInputs(){if(entry)entry->release();}
    const uint8_t *checked(const char *key,unsigned size,const uint8_t *expected) {
        auto *data=OSDynamicCast(OSData,entry->getProperty(key));
        if(!data || data->getLength()!=size)return nullptr;
        const auto *ptr=static_cast<const uint8_t *>(data->getBytesNoCopy());
        if(!ptr)return nullptr;
        SHA256_CTX sha;
        uint8_t out[32];
        SHA256_Init(&sha);
        SHA256_Update(&sha,ptr,size);
        SHA256_Final(out,&sha);
        return memcmp(out,expected,32)==0?ptr:nullptr;
    }
    static void pauseMs(unsigned ms){IOSleep(ms);}
    bool prepare() {
        static const uint8_t patchDigest[]={0x77,0xd8,0x97,0x9d,0xa5,0xc6,0x13,0xc8,0x55,0x50,0x54,0x9d,0xce,0xf8,0xfb,0x8e,0xc6,0xfe,0x2e,0x55,0x76,0x94,0x28,0x55,0xea,0x03,0x17,0x9a,0x11,0x59,0x7c,0x1f};
        static const uint8_t nvmDigest[]={0x4d,0x15,0xf3,0x57,0xb4,0x1d,0xc8,0x30,0x6d,0x04,0x04,0xdd,0x1a,0x06,0x8c,0x66,0x85,0x49,0xf1,0xb8,0x3d,0x32,0x94,0x93,0x4a,0xb2,0xff,0xb4,0x09,0x07,0x79,0xc1};
        entry=IORegistryEntry::fromPath("/chosen",gIODTPlane);
        if(!entry)return false;
        trial.patchBytes=152784;
        trial.nvmBytes=6450;
        trial.patch=checked("gk-bt-patch",152784,patchDigest);
        trial.nvm=checked("gk-bt-config",6450,nvmDigest);
        trial.pauseMs=pauseMs;
        trial.switched=[](unsigned e,int rc){IOLog("[GaokunBT] FC48=%08x rc=%d\n",e,rc);};
        return trial.patch && trial.nvm;
    }
};

using BtPower=gaokun::bt::PowerRequest;
BtPower btPower;
struct BtRun { BtTrialInputs &inputs; bool clean=false; };

bool btFifoRun(const GkPeriphBridge::BtSurveyResult &r,
               const GkPeriphBridge::BtVoteSurvey &vs,void *context) {
    auto &ctx=*static_cast<BtRun *>(context);
    // Returning true permits clock release. Only ctx.clean reports success.
    if(r.fwRev!=0x204u || r.ifDisable || r.geniStatus || vs.dmaDebug ||
       vs.gsi || vs.dmaModeEn || vs.txStatus || vs.rxStatus ||
       vs.hwParam0!=0x20202864u || vs.hwParam1!=0x20204800u ||
       vs.rcgCmd || vs.rcgCfg!=0x100000u || vs.dfs!=0x8020u ||
       vs.mclk!=0x11u || vs.sclk) {
        IOLog("[GaokunBT] unexpected UART profile\n");
        return true;
    }
    gaokun::ReadBus pins;
    if(!pins.map(0x0f178000u,0x10000u) || pins.read(0x1000)!=1 ||
       pins.read(0x2000)!=1 || pins.read(0x3000)!=1 || pins.read(0x4000)!=1 ||
       pins.read(0xd000)!=1 || pins.read(0xd004)!=0) {
        IOLog("[GaokunBT] unexpected pin state\n");
        return true;

    }
    BtLoopBus bus;
    if(!bus.map())return true;
    gaokun::bt::VersionReport version{};
    version.trial=&ctx.inputs.trial;
    BtProbeBoard board;
    gaokun::bt::ProbeRoute<BtProbeBoard> route{board};
    gaokun::ReadBus wrapper;
    if(!wrapper.map(0x009c0000u,0x1000))return true;
    const auto qup=wrapper.read(4);
    if(qup<0x20050000u || qup==UINT32_MAX || !board.map())return true;
    if(route.prepare())return route.restore();
    bus.route=&route;
    auto result=gaokun::bt::testFifo(bus,true,version,&btPower);
    const bool rootOk=result.idle && route.restore();
    ctx.clean=result.powerVerified && result.hciVerified && result.restored &&
              rootOk && route.readyPins();
    IOLog("[GaokunBT] session=%s clean=%u\n",result.stage,unsigned(ctx.clean));
    return rootOk;
}

bool runBtResident() {
    namespace PB=GkPeriphBridge;
    BtTrialInputs inputs;
    if(!inputs.prepare())return false;
    inputs.trial.inspect=true;
    BtRun ctx{inputs};
    gaokun::ReadBus gcc,bus;
    GccVoteBus voteBus;
    if(!gcc.map(PB::kGccBase,PB::kGccMapLen) ||
       !voteBus.map(PB::kGccVotePage,PB::kGccVoteLen) ||
       !PB::isAllowedBtBase(PB::kBtUart2Base) ||
       !bus.map(static_cast<uint32_t>(PB::kBtUart2Base),0x1000U))return false;
    PB::BridgePolicy pol{};
    pol.btMode=PB::BringupMode::ReadOnlySurvey;
    PB::BtVoteSurvey vs{};
    PB::surveyBtUart2WithClockVote(
        [&](uint64_t,uint32_t off){return gcc.read(off);},voteBus,
        [&](uint64_t,uint32_t off){return bus.read(off);},
        pol,vs,200u,true,btFifoRun,&ctx);
    return ctx.clean && vs.restored;
}

void ttyWake(void *) {}
int ttyRequestPower(void *,bool on,bool fromOpen);
void ttyOnline(bool on) {
    if(on)IOLog("[GaokunBT] 3000000 verified after reset\n");
    qbt_transport_power_result(on,0,on?"WCN6855":nullptr,on?gaokun::bt::kOperBaudRate:115200);
}
unsigned ttyOpens() {
    return __atomic_load_n(&qbt_transport_activity[2],__ATOMIC_RELAXED);
}
gaokun::bt::TtyLink ttyLink{ttyOnline,qbt_transport_active,ttyOpens,
    qbt_transport_tx_pending,qbt_transport_tx_take_for,qbt_transport_receive_for,qbt_transport_drained,qbt_transport_snapshot};

void ttyWorker(void *arg,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-bt-session");
    auto &p=*static_cast<BtPower *>(arg);

    const bool ok=p.get()==BtPower::Starting && runBtResident();
    // Also release waiters if the UART never reached holdPower.
    if(!ok)qbt_transport_power_result(false,EIO,nullptr,115200);
    p.finish(ok);
    thread_terminate(current_thread());
}
int ttyRequestPower(void *,bool on,bool fromOpen) {
    auto &p=btPower;
    if(!on || !p.begin(fromOpen))return EBUSY;
    thread_t worker=nullptr;
    if(kernel_thread_start(ttyWorker,&p,&worker)!=KERN_SUCCESS) {
        p.finish(false);
        return EIO;
    }
    thread_deallocate(worker);
    return 0;
}
int powerOpen(dev_t,int,int,struct proc *) {
    return btPower.claim()?0:EBUSY;
}
int powerClose(dev_t,int,int,struct proc *) {
    btPower.close();
    return 0;
}
int powerControl(dev_t,unsigned long cmd,caddr_t data,int,struct proc *) {

    switch(cmd) {
    case _IOR('Q',4,unsigned):
        *reinterpret_cast<unsigned *>(data)=unsigned(btPower.get());
        return 0;
    case _IO('Q',3): btPower.stop();return 0;
    case _IO('Q',11):
        return btPower.get()==BtPower::Ready && qbt_transport_quiesce()?0:EBUSY;
    case _IO('Q',8): return btPower.arm()?0:EBUSY;
    default: return ENOTTY;
    }
}

uint64_t scanMilliseconds() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000000ULL;
}

int publishBtPower() {
    static struct cdevsw table={powerOpen,powerClose,eno_rdwrt,eno_rdwrt,powerControl,
        eno_stop,eno_reset,nullptr,eno_select,eno_mmap,eno_strat,eno_getc,eno_putc,0};
    int slot=cdevsw_add(-24,&table);
    if(slot<0)return 1;
    if(devfs_make_node(makedev(slot,0),DEVFS_CHAR,0,0,0600,"gkbtctl"))return 0;
    (void)cdevsw_remove(slot,&table);
    return 2;
}

void publishBtResident() {
    BtTrialInputs inputs;
    if(!inputs.prepare()) {
        IOLog("[GaokunBT] missing or mismatched firmware\n");
        return;
    }
    const qbt_transport_ops ops{nullptr,ttyWake,ttyRequestPower};
    btPower.tty=&ttyLink;
    btPower.streamClock=scanMilliseconds;
    if(qbt_transport_init(&ops))return;
    ttyOnline(false);
    IOLog("[GaokunBT] control=%d\n",publishBtPower());
}
