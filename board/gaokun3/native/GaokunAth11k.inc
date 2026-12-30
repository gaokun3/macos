// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single SC8280XP PCIe4 owner for the pinned Linux driver (Tab S8 board ABI).
// Only the arena is visible to the chip. The original firmware containers,
// control socket and network buffers never appear in the stream table.
extern "C" int gaokun_wifi_service_result;
extern "C" void gaokun_wifi_msi_quiesce(void) __attribute__((weak_import));
extern "C" void gts8_wifi_stack_run(vm_offset_t,uint32_t,vm_offset_t,GaokunAthDma *,uint64_t,uint32_t);
extern "C" void gaokun_wifi_net_stats(char *);
struct AthOwner {
    RadioBar io;
    GaokunAthDma window{};
    SharedBlock arena[GaokunAthDma::count]{};
    char wcFailure[21]{};
    WifiBlob amss,board,m3;
    GaokunWifiBdf::Slice bdf,reg;
    bool pinned=false, master=false;
    unsigned bhi=0;
    static constexpr unsigned bytes=WS::kAthPages*4096U;
    static_assert(bytes==GaokunAthDma::bytes && GaokunAthDma::slab%WS::kPage==0 &&
                  !(WS::kWifiIova%GaokunAthDma::slab));
    const char *prepare(const GaokunWifi::Report &r) {
        namespace B=GaokunWifiBdf;
        namespace P=GaokunWifi::Paging;
        constexpr unsigned barSize=0x100000U;
        if(r.mapped<GaokunWifi::kMemBase || r.mapped>GaokunWifi::kMemEnd-barSize ||
           (r.mapped&(barSize-1)) || !GaokunWifi::validBhiOffset(r.bhiOff,r.mapLen))return "range";
        bhi=r.bhiOff;
        if(!amss.load("amss.bin",P::kImageBytes,P::kDigest))return "image";
        if(const auto err=loadRadioFiles(board,m3))return err;
        // #15211 stopped at the single 80 MiB WC descriptor. Each slab is
        // smaller than the already exercised W4 WC pool (2608 x 4 KiB).
        for(unsigned i=0;i<GaokunAthDma::count;++i) {
            unsigned page=0;
            if(auto why=arena[i].allocateChecked(GaokunAthDma::slab,page)) {
                snprintf(wcFailure,sizeof(wcFailure),"wc-%s-%u-%u",why,i,page);
                return wcFailure;
            }
            window.base[i]=arena[i].base;
        }
        if(!window.valid(WS::kWifiIova,bytes))return "wc-layout";
        if(!io.smmu.map(GaokunNvme::Pcie::kBase,GaokunNvme::Pcie::kMapBytes) ||
           !radioWindows(io,r,barSize))return "windows";
        B::Query q{};
        const auto sub=io.cfg.read(0x2c);
        if(!sub || sub==UINT32_MAX)return "subsystem";
        q.subsystemVendor=uint16_t(sub);
        q.subsystemDevice=uint16_t(sub>>16);
        if(B::resolveBoardData(board.bytes,board.length,q,&bdf)!=B::StatusOk ||
           bdf.matchLevel!=B::MatchExactVariant || !bdf.isElf || !bdf.len)return "bdf";
        if(B::resolveRegdbData(board.bytes,board.length,nullptr,0,q,&reg)!=B::StatusOk ||
           !reg.len || (reg.matchLevel!=B::MatchExactVariant &&
           reg.matchLevel!=B::MatchFallbackBusOnly))return "regdb";
        constexpr size_t size=WS::kAthPages*(sizeof(uint64_t)+1);
        auto *pa=static_cast<uint64_t *>(IOMallocData(size));
        if(!pa)return "segments";
        auto *attrs=reinterpret_cast<uint8_t *>(pa+WS::kAthPages);
        bool valid=true;
        for(unsigned i=0;i<WS::kAthPages;i+=4) {
            IOByteCount length=0;
            const auto offset=i*4096U;
            auto *mem=arena[offset/GaokunAthDma::slab].mem;
            auto base=mem->getPhysicalSegment(offset%GaokunAthDma::slab,&length,kIOMemoryMapperNone);
            if(!base || length<WS::kPage || base%WS::kPage){valid=false;break;}
            for(unsigned j=0;j<4;++j){pa[i+j]=base+j*4096U;attrs[i+j]=2;}
        }
        uint64_t iova=0;
        // Prove link and bus-master quiescence first. With a USB root the
        // PCIe queues are still off here. attach_raw starts them under the
        // owner lock. attachWifi checks live queues before publishing a
        // stream, then healthy() checks again before enabling the radio.
        valid=valid && io.good && io.link() && io.cfg.read(0)==GaokunWifi::kExpectedId &&
            !((io.cfg.read(4)|io.dbi.read(4))&GaokunWifi::kCmdBme);
        const char *err=gaokun_wifi_smmu_attach_raw(valid,pa,attrs,WS::kAthPages,&iova,
            &io.baseline,&pinned,nullptr,0);
        IOFreeData(pa,size);
        if(err)return err;
        if(!pinned || iova!=WS::kWifiIova || io.baseline || !io.healthy())return "mapping";
        master=true;
        return enableRadio(io.dbi,io.cfg,&io,r,barSize);
    }
    void quiesce() {
        // Do not release or remap pages once the stream may have been published.
        if(gaokun_wifi_msi_quiesce)gaokun_wifi_msi_quiesce();
        io.good=false;
        if(master && WB::linkAction(io.dbi.read(0x728),0)==WB::LinkAction::Poll &&
           io.cfg.read(0)==GaokunWifi::kExpectedId) {
            MmioBus *buses[]={&io.cfg,&io.dbi};
            for(auto *bus:buses) {
                auto cmd=bus->read(4);
                if(cmd!=UINT32_MAX)bus->write(4,(cmd&0xffffU)&~GaokunWifi::kCmdBme);
            }
        }
        master=false;
        if(!pinned)for(auto &block:arena)block.discard();
    }
};
static AthOwner *ath;
#if GK3_MAIN
static GaokunWifiHold::Trial wifiHold{};
extern "C" void sheng_wifi_wake(void);
extern "C" int gaokun_ath_drain(int);
extern "C" int gaokun_ath_drain(int mode) {
    auto &g=GaokunWifiDrain::gate;
    if (!mode) return int(g.result());
    if (mode==6) {
        if (!g.release()) return -1;
        sheng_wifi_wake();
        return 0;
    }
    if ((mode<1 || mode>5) || stopping() ||
        !g.begin(mode==2,mode==3,mode>=4,mode==5)) return -1;
    sheng_wifi_wake();
    for (unsigned i=0;i<400 && g.active(g.stage(g.load()));++i) IOSleep(5);
    g.cancel();
    // Cancellation lost to the final dispatcher CAS. Keep napOwner until
    // the Linux helper has returned, even on a slow system.
    while (g.active(g.stage(g.load()))) IOSleep(5);
    return 0;
}
struct WifiPause {
    void ms(unsigned delay) const { IOSleep(delay); }
};
extern "C" int gaokun_ath_hold(int);
extern "C" int gaokun_ath_hold(int mode) {
    if (!mode) return int(wifiHold.load());
    if (mode!=1 || stopping()) return -1;
    WifiPause pause;
    return wifiHold.run(pause) ? 0 : -1;
}
#endif
struct AthTrace {
    const char *phase="waiting";
    unsigned stage=0,scans=0,bss=0,frames=0,peak=0,flags=0,evt=0,errors=0,ee=0;
    int error=0;
};
static AthTrace athTrace;
static unsigned traceLock;
static void athPublish(const char *phase,int err) {
    if(__atomic_exchange_n(&traceLock,1U,__ATOMIC_ACQUIRE))return;
    athTrace.phase=phase;
    athTrace.error=err;
    if(ath){athTrace.evt=ath->io.evt;athTrace.errors=ath->io.errors;}
    __atomic_store_n(&traceLock,0U,__ATOMIC_RELEASE);
}
extern "C" int gaokun_ath_file(const char *,const uint8_t **,size_t *);
extern "C" int gaokun_ath_file(const char *name,const uint8_t **data,size_t *len) {
    if(!ath || !name || !data || !len)return -1;
    // API-1 fallback in the Tab S8 overlay. Do not let Linux choose a
    // generic PCI variant from board-2.bin in place of HW_GK3.
    if(!strcmp(name,"boardg.bin") || !strcmp(name,"board.bin")) {
        *data=ath->bdf.data;*len=ath->bdf.len;
    } else if(!strcmp(name,"regdb.bin")) {*data=ath->reg.data;*len=ath->reg.len;}
    else if(!strcmp(name,"m3.bin")) {*data=ath->m3.bytes;*len=ath->m3.length;}
    else if(!strcmp(name,"amss.bin")) {*data=ath->amss.bytes;*len=ath->amss.length;}
    else return -1;
    return *data && *len ? 0 : -1;
}
extern "C" void gaokun_ath_fail(int);
extern "C" void gaokun_ath_fail(int error) {
    if(ath)ath->quiesce();
    athPublish(stopping()?"stopped":"quarantine",error);
}
extern "C" bool gaokun_ath_healthy(void);
extern "C" bool gaokun_ath_healthy(void) {
    return ath && ath->io.healthy();
}
// Only the worker may call healthy(): it mutates good, evt and errors.
// The owner's DBI mapping stays pinned for the hardware lifetime.
extern "C" bool gaokun_ath_irq_link(void);
extern "C" bool gaokun_ath_irq_link(void) {
    return ath && ath->io.physicalLink();
}
// Verify the pinned bus-1 window without touching the endpoint BAR.
extern "C" bool gaokun_ath_cfg_route(void);
extern "C" bool gaokun_ath_cfg_route(void) {
    namespace P=GaokunPciePower;
    if(!ath || !ath->master || !ath->pinned || !ath->io.healthy())return false;
    auto &root=ath->io.dbi;
    return P::ready(root) && P::status(root,true,true)==(P::Valid|P::Master|P::NoSoftReset) &&
        P::routed(root,GaokunWifi::kCfgBase) && P::ready(root);
}
extern "C" bool gaokun_ath_stopping(void);
extern "C" bool gaokun_ath_stopping(void) {
    return stopping();
}
extern "C" void gaokun_ath_report(unsigned,int,unsigned,unsigned,unsigned,unsigned,unsigned);
extern "C" void gaokun_ath_report(unsigned stage,int err,unsigned scans,unsigned bss,
                                 unsigned frames,unsigned peak,unsigned flags) {
    if(!gaokun_ath_healthy())return;
    const uint32_t ee=ath->io.read(ath->bhi+GaokunWifi::kBhiExecEnv);
    if(!__atomic_exchange_n(&traceLock,1U,__ATOMIC_ACQUIRE)) {
        athTrace={"driver",stage,scans,bss,frames,peak,flags,ath->io.evt,ath->io.errors,ee,err};
        __atomic_store_n(&traceLock,0U,__ATOMIC_RELEASE);
    }
    if(ee==WB::MhiEeRddm || ee==UINT32_MAX)ath->io.good=false;
#if GK3_MAIN
    const auto held=wifiHold.load();
    if (held==GaokunWifiHold::Requested || held==GaokunWifiHold::Returned) {
        if (stopping() || !ath->io.good || !(flags&1U)) { wifiHold.stop(); return; }
        WifiPause pause;
        wifiHold.checkpoint(pause);
    }
#endif
}
static unsigned athRows(char rows[][96]) {
    if(__atomic_exchange_n(&traceLock,1U,__ATOMIC_ACQUIRE))return 0;
    const auto t=athTrace;
    __atomic_store_n(&traceLock,0U,__ATOMIC_RELEASE);
    snprintf(rows[0],96,"ATH end=%.20s install=%d step=%u rc=%d ee=%x evt=%u err=%x",
        t.phase,gaokun_wifi_service_result,t.stage,t.error,t.ee,t.evt,t.errors);
    snprintf(rows[1],96,"ATH core=%u ctl=%u scan=%u bss=%u frames=%u peak=%u",
        t.flags&1U,(t.flags>>1)&1U,t.scans,t.bss,t.frames,t.peak);
    gaokun_wifi_net_stats(rows[2]);
    return 3;
}
static void startAth(const GaokunWifi::Report &rep) {
    if(gaokun_wifi_service_result){athPublish("services",0);return;}
    ath=new AthOwner;
    if(!ath){athPublish("owner",ENOMEM);return;}
    if(auto err=ath->prepare(rep)) {
        ath->quiesce();
        ath->amss.discard();ath->m3.discard();ath->board.discard();
        athPublish(err,EIO);return;
    }
    athPublish("start",0);
    gts8_wifi_stack_run(ath->io.bar.window->getVirtualAddress(),ath->io.bar.mappedLen,
        ath->io.cfg.window->getVirtualAddress(),&ath->window,WS::kWifiIova,AthOwner::bytes);
    if(ath->master)gaokun_ath_fail(EIO);
}
