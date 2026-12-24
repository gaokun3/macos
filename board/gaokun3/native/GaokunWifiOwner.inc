// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in GaokunWifiProbe.cpp after the W3 loaders. One owner per boot.
// The only lifetime transition that frees anything is BEFORE SMMU publication.
namespace WL = gaokun::wifi::link;
namespace WT = gaokun::wifi::transport;
namespace WB = gaokun::wifi::mhiboot;
namespace WS = GaokunWifi::Smmu;
namespace W5=gaokun::wifi::w5;
static bool gIpcrRequested, gQmiRequested, gW5Requested, gW6Requested, gPairwiseRequested, gConfirmRequested, gNetRequested;
extern "C" unsigned gaokun_wifi_net_link(const uint8_t *,uint32_t);
extern "C" bool gaokun_wifi_net_input(const uint8_t *,unsigned);
extern "C" unsigned gaokun_wifi_net_pull(uint8_t *,unsigned);
static bool gMenuRequested,gBurstRequested;
extern "C" void gaokun_wifi_menu_heard(const uint8_t *,const char *,unsigned,unsigned,int,
                                        unsigned,unsigned,const uint8_t *,unsigned);
extern "C" bool gaokun_wifi_menu_state(unsigned,const uint8_t *,const char *,unsigned);
extern "C" void gaokun_wifi_menu_stats(char *);
static W5::JoinTarget gJoin;
static void joinHash(const W5::BssEntry &e,uint8_t *digest) {
    SHA256_CTX hash;
    SHA256_Init(&hash);
    SHA256_Update(&hash,e.bssid,6);
    SHA256_Update(&hash,e.ssid,e.ssidLen);
    SHA256_Final(digest,&hash);
}
static unsigned gWifiStopping;
static bool stopping() {return __atomic_load_n(&gWifiStopping,__ATOMIC_ACQUIRE)!=0;}

struct WifiBlob {
    IOBufferMemoryDescriptor *mem=nullptr;
    uint8_t *bytes=nullptr;
    uint32_t length=0;
    bool load(const char *name,uint32_t expected,const uint8_t (&sha)[32]) {
        unsigned src=0;
        int rc=0;
        const char *why=nullptr;
        if(!loadWifiFirmware(name,expected,expected,0,WS::kMaxBuffers,
                             &mem,&bytes,&length,&src,&rc,&why))return false;
        SHA256_CTX ctx;
        uint8_t digest[32];
        SHA256_Init(&ctx);
        SHA256_Update(&ctx,bytes,length);
        SHA256_Final(digest,&ctx);
        return length==expected && memcmp(digest,sha,32)==0;
    }
    void discard() {
        if(mem){mem->complete();mem->release();mem=nullptr;}
    }
};

static const char *loadRadioFiles(WifiBlob &board,WifiBlob &m3) {
    // Fixed p12 WCN6855/hw2.1 inventory. Only m3 is exposed to DMA.
    static constexpr uint8_t boardSha[32]={
        0x7a,0x82,0xa2,0x97,0xf4,0x46,0xdd,0xe7,
        0x5c,0x73,0xdf,0x47,0x44,0x3a,0xa4,0x99,
        0x70,0xec,0x61,0xb5,0x2b,0x31,0xcd,0xc2,
        0x12,0xcb,0x7c,0x39,0xd1,0x96,0xb1,0xff,
    };
    static constexpr uint8_t m3Sha[32]={
        0x0c,0x59,0x08,0x81,0x87,0x0d,0x0e,0x6e,
        0x98,0xfc,0x7d,0x39,0x3c,0xe0,0x56,0x90,
        0xe0,0x92,0x87,0x93,0x3b,0x1b,0x53,0x5e,
        0x93,0x5b,0xf5,0xd9,0x8b,0x77,0x71,0x3f,
    };
    if(!board.load("board-2.bin",7237524,boardSha))return "board-file";
    if(!m3.load("m3.bin",WL::m3Bytes,m3Sha))return "m3-file";
    return nullptr;
}

// WC on arm64 is Normal Non-cacheable, unlike kIOMapInhibitCache (Device).
// Verify the actual XNU page attribute before exposing any of these pages.
// An additional cached kernel mapping or a per-slot dc civac is not safe.
struct SharedBlock {
    IOBufferMemoryDescriptor *mem=nullptr;
    uint8_t *base=nullptr;
    bool allocate(unsigned bytes) {
        unsigned page=0;
        return allocateChecked(bytes,page)==nullptr;
    }
    const char *allocateChecked(unsigned bytes,unsigned &page) {
        page=0;
        if(!bytes || bytes%WS::kPage)return "size";
        IOOptionBits opts=IOOptionBits(kIODirectionInOut)|kIOMemoryMapperNone|kIOMapWriteCombineCache;
        mem=IOBufferMemoryDescriptor::withOptions(opts,bytes,WS::kPage);
        if(!mem)return "alloc";
        if(mem->prepare()!=kIOReturnSuccess){mem->release();mem=nullptr;return "prepare";}
        base=static_cast<uint8_t *>(mem->getBytesNoCopy());
        if(!base || mem->getLength()!=bytes || uintptr_t(base)%WS::kPage)return "base";
        for(unsigned i=0;i<bytes;i+=WS::kPage) {
            page=i/WS::kPage;
            IOByteCount len=0;
            auto pa=mem->getPhysicalSegment(i,&len,kIOMemoryMapperNone);
            if(!pa || pa%WS::kPage || len<WS::kPage)return "segment";
            if((pmap_cache_attributes(ppnum_t(atop(pa)))&VM_WIMG_MASK)!=VM_WIMG_WCOMB)return "attr";
        }
        bzero(base,bytes);
        __asm__ volatile("dsb sy":::"memory");
        return nullptr;
    }
    void discard() {
        if(mem){mem->complete();mem->release();mem=nullptr;}
    }
};

struct RadioBar {
    MmioBus bar,dbi,cfg;
    gaokun::ReadBus smmu;
    uint32_t baseline=0,evt=0,errors=0;
    bool good=true;
    uint32_t erdb=0,chdb=0;
    bool link() const {
        return !stopping() && WB::linkAction(dbi.read(0x728U),0)==WB::LinkAction::Poll;
    }
    bool healthy() {
        namespace P=GaokunNvme::Pcie;
        if(!good || !link())return good=false;
        const auto a=smmu.read(0x60U), b=smmu.read(0x64U);
        errors=(a==UINT32_MAX || b==UINT32_MAX) ? UINT32_MAX : a^b;
        evt=smmu.read(P::kEvtProd);
        return good=(!errors && evt==baseline && smmu.read(P::kEvtCons)==0 &&
                     smmu.read(P::kAck)==WS::kLiveCr0);
    }
    uint32_t read(uint32_t off) {
        if(!good || !link()){good=false;return UINT32_MAX;}
        const auto v=bar.read(off);
        if(v==UINT32_MAX)good=false;
        // Doorbell bases are immutable from M0 through shutdown. Never
        // accept a changed device offset as a different writable register.
        if(off==WT::kMhiErdbOff || off==WT::kMhiChdbOff) {
            auto &base=(off==WT::kMhiErdbOff)?erdb:chdb;
            if(base && v!=base)good=false;
            else base=v;
        }
        return good?v:UINT32_MAX;
    }
    void write(uint32_t off,uint32_t v) {
        if(good && link())bar.write(off,v);else good=false;
    }
    void write64(uint32_t off,uint64_t v) {
        write(off,uint32_t(v));write(off+4U,uint32_t(v>>32));
    }
    void doorbell(uint32_t off,uint64_t v) {
        const bool known=off==WT::kMhiCrdb ||
            (erdb && (off==erdb || off==erdb+8U)) ||
            (chdb && (off==chdb+8U*WT::kChanIpcrOut || off==chdb+8U*WT::kChanIpcrIn));
        if(!known || (off&7U) || off>=WB::kWindowStart || !healthy()){good=false;return;}
        __asm__ volatile("dsb oshst":::"memory");
        bar.ringDoorbell(off,v);
    }
    // Applies only to the fully NC transport allocation. Also orders device
    // TRE writes after reading rp and before copying a recycled RX buffer.
    void clean(void *,size_t) {__asm__ volatile("dsb osh":::"memory");}
};

struct WifiOwner {
    RadioBar io{};
    SharedBlock transport{},pool{},ce{},dp{};
    W5::PassiveScan *scan=nullptr;
    WifiBlob board{},m3{};
    WL::Session<RadioBar> session{};
    IOBufferMemoryDescriptor *boot=nullptr;
    bool pinned=false,mission=false,prepared=false,msi=false;
    uint32_t bhi=0,msiWord=0;
    uint32_t liveMhi=UINT32_MAX,liveEe=UINT32_MAX,extraPolls=0;
    unsigned menuState=0;
    bool barReadable=false;
    void syncMenu(bool terminal=false) {
        if(!scan || !gMenuRequested)return;
        const auto &b=scan->sta.ap;
        unsigned value=terminal || scan->path.net.closed ? 3U :
            scan->path.net.active()?2U:scan->finished?1U:0U;
        if(value!=menuState && gaokun_wifi_menu_state(value,b.bssid,b.ssid,b.ssidLen))
            menuState=value;
    }
    const char *stage="prepare";
    WL::P::Plan paging{};

    // One 4 KiB p5 record, never mapped into the radio. Do not fall back to
    // a credentials file in a user-writable path, or derive a key in a poll.
    bool provisionPairwise() {
        IOBufferMemoryDescriptor *mem=nullptr;
        uint8_t *bytes=nullptr;
        uint32_t len=0;
        int rc=0;
        const char *why=nullptr;
        if(!tryLoadFwMac27Efi("GK3JOIN.BIN",4096,4096,0,1,&mem,&bytes,&len,&rc,&why))
            return false;
        uint8_t nonce[32]{};
        read_random(nonce,sizeof(nonce));
        bool ok=scan->path.tx.provision(bytes,len,scan->sta.target,nonce);
        GkWifiCrypto::secureZero(nonce,sizeof(nonce));
        GkWifiCrypto::secureZero(bytes,len);
        mem->complete();
        mem->release();
        return ok;
    }
    const char *allocate(bool qmi) {
        session.startQmi=qmi;
        if(gW5Requested) {
            if(!qmi || !ce.allocate(WS::kCePages*4096))return "wc-ce";
            scan=new W5::PassiveScan;
            if(!scan)return "ce-alloc";
            scan->sta.target=gJoin;
            if(gW6Requested) {
                if(!dp.allocate(((WS::dp::pages+3U)&~3U)*4096))return "wc-dp";
                scan->data=dp.base;
                if(gPairwiseRequested && !provisionPairwise())return "join-input";
                scan->path.tx.confirm=gConfirmRequested;
                if(gNetRequested) {
                    if(gMenuRequested) {
                        scan->prepareMenu();
                        scan->ctrl.heard=gaokun_wifi_menu_heard;
                    }
                    scan->path.net.link=gaokun_wifi_net_link;
                    scan->path.net.input=gaokun_wifi_net_input;
                    scan->path.net.output=gaokun_wifi_net_pull;
                }
            }
            session.startCe=true;
        }
        session.burst=static_cast<WL::Burst *>(IOMallocData(sizeof(WL::Burst)));
        if(!session.burst)return "rx-alloc";
        if(!io.smmu.map(GaokunNvme::Pcie::kBase,GaokunNvme::Pcie::kMapBytes))return "watch-map";
        if(!transport.allocate(WT::kControlBytes))return "wc-transport";
        if(qmi) {
            if(auto error=loadRadioFiles(board,m3))return error;
            session.files={board.bytes,board.length,0};
            cleanDmaRange(m3.bytes,m3.length);
            if(!pool.allocate(WL::backingBytes))return "wc-pool";
        }
        session.ctl.init(&io,transport.base,WL::transportBase);
        return nullptr;
    }
    void discardInactive() {
        if(pinned)return;
        if(session.burst)IOFreeData(session.burst,sizeof(WL::Burst));
        if(scan)scan->path.tx.clear();
        delete scan;scan=nullptr;ce.discard();dp.discard();
        transport.discard();pool.discard();board.discard();m3.discard();
    }
    bool append(uint64_t *pa,uint8_t *flags,unsigned end) {
        unsigned cursor=WL::first;
        auto add=[&](IOBufferMemoryDescriptor *mem,unsigned count,uint8_t attr) {
            if(!mem || cursor>end || count>end-cursor)return false;
            for(unsigned i=0;i<count;++i) {
                IOByteCount len=0;
                pa[cursor]=mem->getPhysicalSegment(i*4096U,&len,kIOMemoryMapperNone);
                if(!pa[cursor] || len<4096U)return false;
                flags[cursor++]=attr;
            }
            return true;
        };
        if(!add(transport.mem,WT::kControlPages,2))return false;
        // Device may read TX data and command/channel TREs but not alter them.
        for(unsigned off=WT::kIpcrTxDataOff;off<WT::kIpcrRxDataOff;off+=4096)
            flags[WL::first+off/4096]|=1;
        flags[WL::first+WT::kIpcrTxRingOff/4096]|=1;
        flags[WL::first+WT::kCommandRingOff/4096]|=1;
        if(session.startQmi && (!add(m3.mem,WL::m3Pages,1) || !add(pool.mem,WL::memPages,2)))return false;
        if(session.startCe) {
            if(cursor!=WS::kQmiCount || !add(ce.mem,WS::kCePages,2))return false;
            for(unsigned i=8;i<40;i++)flags[WS::kQmiCount+i]=3; // NC + device RO
        }
        if(gW6Requested) {
            if(cursor!=WS::kCeCount || !add(dp.mem,WS::dp::pages,2))return false;
            for(unsigned i=0;i<WS::dp::ro;i++)flags[WS::kCeCount+i]=3;
        }
        return cursor==end;
    }
    bool prepareM0() {
        if(prepared || !msi || !io.healthy())return false;
        prepared=session.ctl.prepare(io) && io.good;
        return prepared;
    }
    void fault(WL::Error e) {
        session.fail(e);
        io.good=false;
        stage="quarantine";
    }
};
static WifiOwner *gOwner;
static unsigned snapshotBusy;
struct Snapshot { char lines[7][96]; char health[96]; };
static Snapshot radioRows;
// BSS records are private journal data. Hex-encode arbitrary SSID bytes, never
// interpolate an over-the-air string or issue an IOLog with network names.
struct ScanSnapshot {
    char lines[5][96];
    char join[96],htt[96],dp[96],net[2][96];
    unsigned count;
    W5::BssEntry results[W5::W5ControlSession::kMaxScanResults];
};
static ScanSnapshot scanRows,scanTerminal;
static void hexText(char *out,const void *data,unsigned bytes) {
    const char hex[]="0123456789abcdef";
    auto *p=static_cast<const uint8_t *>(data);
    for(unsigned i=0;i<bytes;i++) {*out++=hex[p[i]>>4];*out++=hex[p[i]&15];}
    *out=0;
}
static void scanSnapshot(ScanSnapshot &r,const WifiOwner &o,unsigned txRo) {
    if(!o.scan || o.scan->mem==nullptr)return;
    const auto &s=*o.scan;
    const auto &c=s.ctrl;
    const auto &h=c.htc();
    const bool ready=c.stage()==W5::W5Stage::Ready;
    char mac[13];
    hexText(mac,c.macAddr(),6);
    snprintf(r.lines[0],96,"W5A state=%u err=%u cr=%u sz=%u max=%u htt=%u ep=%u msg=%u setup=%u",
             unsigned(c.stage()),unsigned(s.error),h.creditCount,h.creditSize,h.maxEndpoints,
             c.httEndpoint(),c.wmiEndpoint(),c.wmiMax(),unsigned(s.tx>=3));
    // WaitWlanCfgResp and WaitModeResp both validate QMI result before Ready.
    const unsigned ack=o.session.qmi.stage()==WL::Q::W4Stage::Ready;
    snprintf(r.lines[1],96,"W5W build=%x rf=%u req=%u ext=%u/%u phy=%x cfg=%u mode=%u",
             c.fwBuildVersion(),c.numRfChains(),c.hostMemReqsReported(),unsigned(c.extSeen()),
             unsigned(c.ext2Seen()),c.phyPdev(),ack,ack);
    snprintf(r.lines[2],96,"W5I init=%u ready=%u mac=%s n=%u sta=%u pdev=0 id=%x passive=%u status=%x",
             s.tx>=4?332U:0U,unsigned(ready),mac,s.commands?s.channelCount():0U,
             unsigned(s.commands>=2),c.activeScanId(),unsigned(s.commands==3),c.readyStatus());
    r.count=unsigned(c.scanResultCount());
    snprintf(r.lines[3],96,"W5C start=%u done=%u reason=%u bss=%u rx=%u tx=%u",
             unsigned(c.scanStarted()),unsigned(s.finished),c.scanReason(),r.count,s.rx,s.tx-s.sta.tx-unsigned(s.dbs)-s.path.tx.finish.commands());
    if(s.data && s.path.tx.confirm) {
        const auto &k=s.path.tx.finish;
        snprintf(r.htt,96,"HTT dbs=%u tx=%u rx=%u ver=%u.%u seen=%u map=%u m4=%u/%u/%u/%u/%u k=%u/%u/%u f=%u s=%x",
            unsigned(s.dbs),s.httTx,s.httRx,s.major,s.minor,unsigned(s.peerSeen),unsigned(s.mapped),
            unsigned(k.sent),unsigned(k.consumed),unsigned(k.done),k.source,k.reason,
            k.issued,k.accepted,unsigned(k.authQueued),unsigned(k.error),k.status);
    } else if(s.data)snprintf(r.htt,96,"HTT dbs=%u tx=%u rx=%u ver=%u.%u seen=%u map=%u",
        unsigned(s.dbs),s.httTx,s.httRx,s.major,s.minor,unsigned(s.peerSeen),unsigned(s.mapped));
    const auto &p=s.path;
    const auto &t=p.tx;
    if(s.data && t.enabled)
        snprintf(r.dp,96,"W6R u=%u l=%u take=%u rx=%u eth=%u m1=%u other=%u m2=%u/%u/%u/%u/%u m3=%u/%u e=%u",
                 p.umac,p.lmac,p.consumed,p.seen,p.ether,p.m1,p.other,
                 unsigned(t.sent),unsigned(t.consumed),unsigned(t.done),t.source,t.reason,
                 unsigned(t.valid),t.invalid,unsigned(t.error));
    else if(s.data)snprintf(r.dp,96,"W6R u=%u l=%u take=%u rx=%u eth=%u m1=%u other=%u",
        p.umac,p.lmac,p.consumed,p.seen,p.ether,p.m1,p.other);
    if(p.net.enabled()) {
        const auto &b=p.net;
        snprintf(r.net[0],96,"W6N p=%u u=%u tx=%u c=%u a=%u rx=%u r=%u e=%u",
                 b.state,b.unit,b.submitted,b.completed,b.acked,b.received,b.reposts,b.err);
        if(o.paging.mode==5)
            snprintf(r.net[1],96,"W6I ip=%u dh=%x arp=%x ic=%x drop=%u mask=%x dns=%x tcp=%x web=%x",
                     b.ip,b.dhcp,b.arp,b.echo,b.drops,b.dropMask,b.dns,b.tcp,b.web);
        else snprintf(r.net[1],96,"W6I ip=%u dh=%x arp=%x ic=%x drop=%u mask=%x",
                 b.ip,b.dhcp,b.arp,b.echo,b.drops,b.dropMask);
    }
    const auto &j=s.sta;
    if(j.enabled())snprintf(r.join,96,"JOIN p=%u e=%u hit=%u tx=%u ack=%u rsp=%u aid=%u st=%x lost=%u",
        unsigned(j.phase),unsigned(j.error),j.match,j.tx,j.ack,j.responses,j.aid,j.status,j.lost);
    const unsigned events=o.io.evt>=o.io.baseline && o.io.evt<=64?o.io.evt-o.io.baseline:UINT32_MAX;
    snprintf(r.lines[4],96,"W5D faults=%u txro=%u hdr=%u",events,txRo,c.hdrDrops());
    for(unsigned i=0;i<r.count;i++)r.results[i]=c.scanResult(i);
}
static unsigned scanSample(char (*rows)[96],const ScanSnapshot &r,unsigned available) {
    if(!r.lines[0][0] || available<5)return 0;
    memcpy(rows,r.lines,sizeof(r.lines));
    static unsigned cursor;
    unsigned n=5;
    const bool join=r.join[0] && available>5;
    const bool htt=join && r.htt[0] && available>7;
    const bool net=htt && r.net[0][0] && available>=10;
    for(unsigned i=0;!net && i<r.count && n+2+unsigned(join)+2*unsigned(htt)<=available;i++) {
        if(cursor>=r.count)cursor=0;
        const auto &e=r.results[cursor];
        char mac[13],name[65];
        hexText(mac,e.bssid,6);
        hexText(name,e.ssid,e.ssidLen);
        snprintf(rows[n++],96,"W5B i=%u mac=%s mhz=%u ch=%u dbm=%d rsn=%u",
                 cursor,mac,e.freqMhz,e.channel,int(e.rssiDbm),unsigned(e.hasRsn));
        snprintf(rows[n++],96,"W5S i=%u hex=%s",cursor,e.ssidLen?name:"-");
        ++cursor;
    }
    if(join)memcpy(rows[n++],r.join,96);
    if(htt){memcpy(rows[n++],r.htt,96);memcpy(rows[n++],r.dp,96);}
    if(net){memcpy(rows+n,r.net,sizeof(r.net));n+=2;}
    return n;
}
// Single service thread, one terminal sample. Publish it separately so a
// concurrent HUD reader cannot drop the final event or splice two samples.
static Snapshot w4Terminal;
static unsigned w4TerminalReady;
// Never hold this gate across DMA, BAR access, a sleep or journal I/O.
static void publishRadio(WifiOwner &o, bool finalSample=false) {
    Snapshot r{};
    auto &s=o.session;
    const auto &v=s.ctl.stats();
    if((gMenuRequested || gBurstRequested) && o.paging.mode==5)
        snprintf(r.health,96,"W6H mhi=%x ee=%x bar=%u burst=%u err=%u",
                 o.liveMhi,o.liveEe,unsigned(o.barReadable),o.extraPolls,unsigned(s.error));
    snprintf(r.lines[0],96,"IPCR end=%s phase=%u err=%u fault=%u cmd=%u/%u rxp=%u",
             o.stage,unsigned(s.phase),unsigned(s.error),unsigned(s.ctl.fault()),
             v.cmdSubmitted,v.cmdOk,v.rxPosted);
    snprintf(r.lines[1],96,"IPCR er=%u/%u tx=%u/%u rx=%u msi=%x evt=%u/%u ge=%x",
             v.event[0],v.event[1],v.txSubmitted,v.txCompleted,v.rxCompleted,o.msiWord,
             o.io.baseline,o.io.evt,o.io.errors);
    if(s.startQmi) {
        snprintf(r.lines[2],96,"W4 step=%u err=%u mem=%u bytes=%llu bdf=%u reg=%u",
                 unsigned(s.qmi.stage()),unsigned(s.qmi.lastError()),s.memoryCount,
                 (unsigned long long)s.memoryBytes,s.bdfChunks,s.regChunks);
        snprintf(r.lines[3],96,"W4 init=%u fw=%u resume=%u ready=%u",
                 unsigned(s.qmi.fwInitDoneSeen()),unsigned(s.qmi.fwReadySeen()),
                 s.qmi.resumeTxCount(),unsigned(s.phase==WL::Phase::Ready));
        const auto &mem=s.memoryInfo;
        snprintf(r.lines[4],96,"W4M cap=%u need=%u code=%u a=%u/%u b=%u/%u",WL::memPages,
                 mem.pages,unsigned(mem.result),mem.types[0],mem.sizes[0],mem.types[1],mem.sizes[1]);
        if(finalSample && o.pinned && o.mission && s.phase==WL::Phase::Quarantined &&
           o.io.evt>o.io.baseline) {
            unsigned txRo=UINT32_MAX;
            gaokun::wifi::w4event::capture(r.lines[5],r.lines[6],o.io.baseline,o.io.evt,
                s.assignedSegments(),s.memoryCount,o.paging,gaokun_wifi_smmu_status,&txRo);
            scanSnapshot(scanTerminal,o,txRo);
            w4Terminal=r;
            __atomic_store_n(&w4TerminalReady,1U,__ATOMIC_RELEASE);
            return;
        }
    }
    if(finalSample && o.scan) {
        // A concurrent HUD copy must not discard a timeout or wire failure.
        scanSnapshot(scanTerminal,o,0);
        w4Terminal=r;
        __atomic_store_n(&w4TerminalReady,1U,__ATOMIC_RELEASE);
        return;
    }
    if(!__atomic_exchange_n(&snapshotBusy,1U,__ATOMIC_ACQUIRE)) {
        radioRows=r;
        scanSnapshot(scanRows,o,0);
        __atomic_store_n(&snapshotBusy,0U,__ATOMIC_RELEASE);
    }
}
static unsigned radioSample(char (*rows)[96]) {
    if(!gIpcrRequested || __atomic_exchange_n(&snapshotBusy,1U,__ATOMIC_ACQUIRE))return 0;
    unsigned n=0;
    const bool final=__atomic_load_n(&w4TerminalReady,__ATOMIC_ACQUIRE)!=0;
    const auto &snapshot=final?w4Terminal:radioRows;
    for(const auto &line:snapshot.lines)if(line[0])memcpy(rows[n++],line,96);
    if(gW5Requested)n+=scanSample(rows+n,final?scanTerminal:scanRows,15-n);
    if(snapshot.health[0])memcpy(rows[n++],snapshot.health,96);
    if(gMenuRequested)gaokun_wifi_menu_stats(rows[n++]);
    __atomic_store_n(&snapshotBusy,0U,__ATOMIC_RELEASE);
    return n;
}
static uint64_t wifiMs() {
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
    return ns/1000000ULL;
}

static void serviceRadio(WifiOwner &o) {
    auto &s=o.session;
    o.stage="starting";
    uint64_t start=wifiMs(),progress=start,lastSample=0;
    if(!o.mission || !o.prepared || !o.io.healthy() || !s.begin())o.fault(WL::Error::Bootstrap);
    publishRadio(o);
    unsigned extra=0;
    while(!stopping() && !s.ctl.halted()) {
        const uint64_t now=wifiMs();
        if(!o.io.healthy()) {o.fault(o.io.link()?WL::Error::Smmu:WL::Error::Link);break;}
        const uint32_t mhi=o.io.read(WB::kMhiStatus);
        const uint32_t ee=o.io.read(o.bhi+WB::kBhiExecEnv);
        o.liveMhi=mhi;o.liveEe=ee;o.barReadable=o.io.good;
        if(!o.io.good || (mhi&WB::kMhiStatusSysErr) ||
           ((mhi>>8)&255)!=WB::MhiStateM0 || ee!=WB::MhiEeAmss) {
            o.fault(WL::Error::Mission);break;
        }
        const auto prior=s.phase;
        const auto *net=o.scan?&o.scan->path.net:nullptr;
        const unsigned tx=net?net->completed:0,rx=net?net->received:0;
        const auto q=s.qmi.stage();
        const auto chunks=s.bdfChunks+s.regChunks;
        if(!s.poll(o.io) || !o.io.good) {o.fault(WL::Error::Transport);break;}
        o.msiWord=*reinterpret_cast<volatile uint32_t *>(o.transport.base+0x6000);
        if(s.phase==WL::Phase::Ready && o.scan) {
            auto &scan=*o.scan;
            if(scan.path.tx.live && now-start>30000) {
                if(scan.path.tx.confirm)scan.path.tx.stop(W5::KeyError::Timeout);
                else scan.path.tx.clear();
            }
            if((!scan.armed && !scan.start(o.io,o.ce.base,now)) || !scan.poll(o.io,now)) {
                o.fault(o.io.evt!=o.io.baseline ? WL::Error::Smmu : WL::Error::Transport);
                break;
            }
        }
        o.syncMenu();
        const bool idle=s.phase==WL::Phase::Rx || s.phase==WL::Phase::Ready;
        const bool moved=prior!=s.phase || q!=s.qmi.stage() || chunks!=s.bdfChunks+s.regChunks;
        if(moved)progress=now;
        if(!idle && (now-progress>5000 || now-start>30000)) {o.fault(WL::Error::Timeout);break;}
        o.stage=idle ? (s.startQmi?"ready":"channels") : "running";
        if(moved || now-lastSample>=250) {publishRadio(o);lastSample=now;}
        const bool running=o.scan && o.scan->path.net.active();
        // Like a bounded NAPI poll: drain only on demonstrated progress.
        // Each pass returns through the link, SMMU, MHI and completion guards.
        // Never retry a failed transfer or skip the idle sleep on a busy TX slot.
        if(gBurstRequested && running && extra<7 && (tx!=net->completed || rx!=net->received)) {
            ++extra;++o.extraPolls;
            continue;
        }
        extra=0;
        IOSleep(running?2:idle && !(o.scan && o.scan->armed && (!o.scan->finished || o.scan->sta.active()))?20:2);
    }
    if(stopping() && !s.ctl.halted())o.stage="stopped";
    if(o.scan)o.scan->path.net.stop();
    o.syncMenu(true);
    publishRadio(o,true);
}
