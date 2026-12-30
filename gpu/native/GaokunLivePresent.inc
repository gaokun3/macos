// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by GaokunDesktop inside the board's private namespace.
// Only the display work loop calls this, with a read-only CPU mapping held
// until the producer frame is consumed. Do not journal synchronously here.
extern "C" {
uint64_t kvtophys(uint64_t);
bool gaokun_live_take(void);
void gaokun_live_drop(void);
bool gaokun_live_valid(void);
void gaokun_live_resume(void);
uint32_t gaokun_flush_epoch(void);
bool gaokun_can_await_flush(void);
bool gaokun_await_flush(uint32_t,uint64_t);
void gaokun_live_before_unmap(const void *,uint64_t);
int gaokun_live_present(volatile void *,uint64_t,uint64_t,const void *,uint64_t,
                        uint64_t,const uint8_t *,uint32_t,void (*)(void *),void *,
                        nm::live::Segment=nullptr,void *memory=nullptr);
bool gaokun_descriptor_source(void);
bool gaokun_descriptor_isolated(void);
bool gaokun_wc_pages(const NativeAdrenoMemory *);
bool gaokun_sw_pages(const NativeAdrenoMemory *);
bool gaokun_native_view(void);
}
#if GK3_MAIN
extern "C" unsigned gaokun_runtime_hz(void);
extern "C" {
extern uint32_t gk_display_submit;
void gaokun_capture_scan(uint32_t);
void gaokun_release_scan(uint32_t);
uint32_t gaokun_scan_waiter=0;
bool gaokun_wait_rotation(uint32_t *,uint32_t,uint32_t);
void gaokun_rotation_wake(uint32_t *);
}
unsigned trialQualified=0;
#endif
struct LivePanel {
    nm::live::Presenter<NativeAdrenoMemory> job;
    NativeAdrenoRingClock clock{};
    bool parallel=false,split=false,timed=false;
    bool pairRequested=false;
    bool descriptorRequested=false;
    bool nativeView=false,softwareView=false;
    bool guardStream=false, postResize=false, preserveSeed=false, tileMode=false, guard120=false;
    unsigned seedViews=0;
    unsigned guarded=0,retries=0,rescued=0;
    bool blitRequested=false;
    unsigned blits=0,blitTests=0,blitRot=1,blitQuant=0,blitBad=0;
    unsigned blitWrong=0,blitReverse=0,blitSwap=0,blitWaiting=0;
    unsigned wcViews=0,wcUsed=0,wcLost=0;
    unsigned swUsed=0,swLost=0,swGrants=0,expiredBefore=0,expiredSeen=0;
    bool postFenceRequested=false, bgraRequested=false;
    unsigned bgraFrames=0;
    unsigned descriptorFast=0,descriptorSlow=0,descriptorBad=0,descriptorRace=0;
#if GK3_MAIN
    // Only the submit lock owner mutates recovery. One matching ordered
    // scanout advances it, never a guessed VBlank or a user-space timer.
    bool flow=false, orderedScan=false;
    gkproof::Recovery recovery{};
    gkproof::ScanFence scanFence{};
    unsigned caughtUp=0,scanWaits=0,scanMisses=0;
    unsigned resumed=0,overlapped=0,blocked=0,aborts=0;
    // Session publishes the read-only mapping, then the converter owns the
    // experiment until it publishes a single immutable result to the HUD.
    ReadBus trialMdss{};
    unsigned trialState=0;
    ubwc4_pack::Commands trialCmd{};
    ubwc_trial::Result trialResult{};
    void endTrial(ubwc_trial::Result r) {
        trialResult=r;
        __atomic_store_n(&trialState,3u,__ATOMIC_RELEASE);
    }
#endif
#if GK3_MAIN || defined(GK3_PACKED_TEST)
    PackedBus bus{};
    packed::Scanout<PackedBus> scan{bus};
#if GK3_MAIN
    bool ubwcScanRequested=false, ubwcFailed=false, ubwcFlagsInit[2]{false,false};
    unsigned ubwcNextSlot=0;
    uint32_t ubwcDbg[4]{};
    FullUbwcBus fullUbwcBus{bus};
    struct MdssUbwcBus {
        IOMemoryMap *window = nullptr;
        ~MdssUbwcBus() { if (window) window->release(); }
        bool map(uint32_t address, uint32_t length) {
            if (window) { window->release(); window = nullptr; }
            IODeviceMemory *mem = IODeviceMemory::withRange(address, length);
            window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
            if (mem) mem->release();
            return window && window->getVirtualAddress() && window->getPhysicalAddress()==address &&
                   window->getLength()==length && (window->getMapOptions() & kIOMapCacheMask)==kIOMapInhibitCache;
        }
        uint32_t read(unsigned offset) const {
            if (!window || (offset & 3U) || uint64_t(offset)+4 > window->getLength()) return UINT32_MAX;
            const auto v = reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4U];
            __asm__ volatile("dsb ld" ::: "memory");
            return v;
        }
        void write(unsigned offset, uint32_t value) const {
            if (!window || (offset & 3U) || uint64_t(offset)+4 > window->getLength()) return;
            if (offset != GaokunDsiProbe::kMdssUbwcStaticOff &&
                offset != GaokunDsiProbe::kMdssUbwcCtrl2Off &&
                offset != GaokunDsiProbe::kMdssUbwcPredOff) return;
            reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset / 4U] = value;
            __asm__ volatile("dsb st" ::: "memory");
        }
    };
    MdssUbwcBus fullUbwcMdss{};
    dpu_ubwc_rot::Scanout<MdssUbwcBus, FullUbwcBus, false> ubwcScan{fullUbwcMdss, fullUbwcBus};
    bool openFullUbwcMdss() {
        return fullUbwcMdss.window || fullUbwcMdss.map(GaokunDpuProbe::kMdss0Base, GaokunDpuProbe::kMdss0Len);
    }
    void sampleUbwcBuf(unsigned physSlot) {
        if(physSlot>1)return;
        const uint32_t addr=dpu_ubwc_rot::fullUbwcBase(physSlot);
        const auto offset=ubwc4::scanoutLayout(fullUbwcBus.rotateInDpu).pixelOffset;
        const uint32_t bytes=offset + 0x10000U;
        IODeviceMemory *mem=IODeviceMemory::withRange(addr,bytes);
        IOMemoryMap *m=mem?mem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
        if(mem)mem->release();
        if(!m || !m->getVirtualAddress() || m->getLength()<bytes) { if(m)m->release(); return; }
        auto *w=reinterpret_cast<volatile const uint32_t *>(m->getVirtualAddress());
        ubwcDbg[0]=w[0];
        ubwcDbg[1]=w[0x8000/4];
        ubwcDbg[2]=w[offset/4];
        ubwcDbg[3]=w[(offset+0x8000)/4];
        m->release();
    }
    bool initUbwcFlags(unsigned physSlot) {
        if(physSlot>1)return false;
        const uint32_t addr=dpu_ubwc_rot::fullUbwcBase(physSlot);
        const uint32_t bytes=ubwc4::scanoutLayout(fullUbwcBus.rotateInDpu).flagBytes;
        IODeviceMemory *mem=IODeviceMemory::withRange(addr,bytes);
        IOMemoryMap *m=mem?mem->map(kIOMapAnywhere|kIOMapWriteCombineCache):nullptr;
        if(mem)mem->release();
        if(!m || !m->getVirtualAddress() || m->getLength()<bytes) {
            if(m)m->release();
            return false;
        }
        auto *w=reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
        for(unsigned i=0;i<bytes/4;++i)w[i]=ubwc4::kUncompressedFlagU32;
        __asm__ volatile("dsb sy":::"memory");
        m->release();
        ubwcFlagsInit[physSlot]=true;
        return true;
    }
#endif
    bool flipRequested=false, asyncFlip=false;
    unsigned stopping=0, timingGate=0, gateSkips=0;
#endif
    unsigned delivered[2]{};
    // convert has one writer (held). Never take the submit lock from HUD.
    // Exclude the first full-pixel verification, CPU fallbacks and failed swaps.
    unsigned stamp=0;
    uint64_t totals[5]{};
    bool sampleTimes(uint64_t (&values)[5],unsigned &framesOut) const {
        const auto before=__atomic_load_n(&stamp,__ATOMIC_SEQ_CST);
        if(!timed || (before&1))return false;
        for(unsigned i=0;i<5;++i)values[i]=__atomic_load_n(&totals[i],__ATOMIC_SEQ_CST);
        framesOut=before/2;
        return __atomic_load_n(&stamp,__ATOMIC_SEQ_CST)==before;
    }
    void addTimes(uint64_t issue,uint64_t wait,uint64_t relock,uint64_t inv,uint64_t store) {
        const uint64_t values[]={issue,wait,relock,inv,store};
        __atomic_add_fetch(&stamp,1u,__ATOMIC_SEQ_CST);
        for(unsigned i=0;i<5;++i)__atomic_add_fetch(&totals[i],values[i],__ATOMIC_SEQ_CST);
        __atomic_add_fetch(&stamp,1u,__ATOMIC_SEQ_CST);
    }
    // Only accessed under the renderer gate. The panel owns its command and
    // output mappings until shutdown. holdJob pins the imported source.
    uint64_t pendingHandle=0,submittedAt=0;
    unsigned yields=0,advanced=0,joined=0,lastOutsideUs=0,lastGateUs=0;
    unsigned lastGpuUs=0,lastAcquireUs=0,lastStoreUs=0;
    unsigned held=0,frames=0,busy=0,unmatched=0,changed=0,stop=0,us=0;
    unsigned fastSrc=0,syncSrc=0,missPa=0,missVm=0,raceSrc=0;
    unsigned paZero=0,paAlign=0,paRange=0,paRetry=0,paRecovered=0;
    void halt(unsigned n) {
        if(job.coherent)gaokun_revoke_coherence();
        __atomic_store_n(&stop,n,__ATOMIC_RELEASE);
    }
    unsigned get(const unsigned &n) const {return __atomic_load_n(&n,__ATOMIC_ACQUIRE);}
    static void bump(unsigned &n) { __atomic_fetch_add(&n,1u,__ATOMIC_RELAXED); }
    static constexpr unsigned waitBudget=25000;
    unsigned remaining() const {
        const uint64_t used=NmPort::monotonicUs()-submittedAt;
        return used<waitBudget ? waitBudget-unsigned(used) : 0;
    }
    // Called with the renderer gate held. No user job is retired here.
    // A later completion is valid only on our single, ordered CP ring.
    // Failure leaves the mapping pinned and this presenter disarmed.
    bool finish(Desktop &s,unsigned budget) {
        if (!pendingHandle || get(stop)) return true;
        auto &events=s.platform->events;
        if (!gaokun_live_valid() || faulted(events) ||
            __atomic_load_n(&events.stopping,__ATOMIC_ACQUIRE)) { halt(7);return true; }
        auto &ring=*s.ring;
        uint32_t seen=0;
        const auto previous=ring.completedFence();
        const auto state=ring.wait(job.seq,budget?&clock:nullptr,budget,&seen);
        if (state==NativeAdrenoRingFenceTimeout && !budget) return false;
        if (state!=NativeAdrenoRingFenceComplete || seen<job.seq || seen<previous ||
            seen>ring.lastSubmitted() || ring.completedFence()!=seen ||
            !gaokun_live_valid() || faulted(events)) {halt(5);return true;}
        if (s.vm.retireJobAfterCompletion(pendingHandle)) {halt(6);return true;}
        pendingHandle=0;
        return true;
    }
    unsigned waitOutside(Desktop &s,uint64_t h,uint64_t &relock) {
        pendingHandle=h;
        submittedAt=NmPort::monotonicUs();
        uint64_t outside=0;
        bool yielded=false;
        for (;;) {
            const auto epoch=gaokun_flush_epoch();
            if (finish(s,0)) break;
            const auto left=remaining();
            if (!left) {halt(5);break;}
            const auto before=NmPort::monotonicUs();
            gaokun_live_drop();
            // Same interrupt epoch and bounded sleep as WaitFence. It is
            // only a hint. Never access VM, FIFO or mutable job state here.
            const bool slept=gaokun_await_flush(epoch,left);
            const auto woke=timed?NmPort::monotonicUs():0;
            gaokun_live_resume();
            const auto reacquired=NmPort::monotonicUs();
            if(timed)relock+=reacquired-woke;
            outside+=reacquired-before;
            yielded=true;
            if (!slept) {
                // Non-sleepable caller: use the original bounded CP wait
                // with just the remainder of this submission's budget.
                if (!finish(s,remaining())) halt(5);
                break;
            }
        }
        __atomic_store_n(&lastOutsideUs,unsigned(outside),__ATOMIC_RELAXED);
        if (get(stop)) return get(stop);
        if (pendingHandle || !gaokun_live_valid()) return 5;
        if (yielded) {
            bump(yields);
            if (s.ring->lastSubmitted()>job.seq) bump(advanced);
        }
        return 0;
    }
#if GK3_MAIN
    // The descriptor remains prepared by the display work loop. Do not carry
    // a VM mapping across the unlock or retire a user's jobs on this path.
    bool catchUp(Desktop &s,uint32_t &fence) {
        // A grant belongs to one producer and mapping. Following a later
        // page-table fence may never change the identity of a grant.
        if(!scanFence.eligible(orderedScan,gkcache::rotationPending()))return false;
        auto &ring=*s.ring;
        const uint32_t tail=ring.lastSubmitted();
        uint32_t epoch=0;
        bool waited=false;
        auto poll=[&](uint32_t &seen) {
            epoch=gaokun_flush_epoch();
            return gaokun_live_valid() && !faulted(s.platform->events) &&
                !get(stopping) && !get(stop) && job.armed && !pendingHandle &&
                !__atomic_load_n(&s.platform->events.stopping,__ATOMIC_ACQUIRE) &&
                ring.lastSubmitted()==tail && !ring.fenceValue(&seen);
        };
        auto pause=[&](unsigned left) {
            waited=true;
            gaokun_live_drop();
            const bool slept=gaokun_await_flush(epoch,left);
            gaokun_live_resume();
            return slept;
        };
        const bool reserved=scanFence.active()==fence;
        const bool ok=scanFence.follow(fence,tail,NmPort::monotonicUs,poll,pause);
        if(waited)bump(scanWaits);
        if(waited || reserved)gaokun_rotation_wake(&scanFence.ticket);
        bump(ok?caughtUp:scanMisses);
        return ok;
    }
#endif
    bool convert(Desktop &s,volatile void *dst,uint64_t stride,const void *src,
                 const uint8_t *lut,uint32_t fence,void (*maintain)(void *),void *ctx,
                 bool &discard,nm::live::Segment segment=nullptr,void *memory=nullptr) {
        using namespace nm::live;
        auto &p=*s.platform;
        if (get(stop) || !job.armed || faulted(p.events) ||
            __atomic_load_n(&p.events.stopping,__ATOMIC_ACQUIRE)) return false;
#if GK3_MAIN || defined(GK3_PACKED_TEST)
        job.scanTarget=0;
        job.pack565=false;
        job.a2d=0;
        if(flipRequested && get(stopping))return false;
        bool useFullUbwc=false;
        unsigned ubwcPhysSlot=1U;
#if GK3_MAIN
        // CB0 has either the two UBWC aliases or the two packed aliases for
        // the whole boot. The second RGB565 alias is not valid in UBWC mode.
        if(ubwcScanRequested && get(frames)>=8) {
            if(ubwcFailed || job.input8 || !job.paired)return false;
            if(!split || !bus.mayWait() || !gaokun_can_await_flush())return false;
            if(stride!=6400 || !bus.open() || !openFullUbwcMdss()) {
                ubwcFailed=true;
                return false;
            }
            fullUbwcBus.snapshotOldMeta();
            if(ubwcScan.active()) {
                if(!ubwcScan.acquireFlagIova(ubwcNextSlot)) {
                    ubwcScan.restore(true);
                    ubwcFailed=true;
                    return false;
                }
                ubwcPhysSlot=(ubwcNextSlot==0U)?1U:0U;
                job.scanTarget=dpu_ubwc_rot::fullUbwcGpuVa(ubwcPhysSlot);
                job.pack565=true;
                useFullUbwc=true;
            } else {
                if(!ubwcFlagsInit[1] && !initUbwcFlags(1)) {
                    ubwcFailed=true;
                    return false;
                }
                ubwcPhysSlot=1U;
                job.scanTarget=dpu_ubwc_rot::fullUbwcGpuVa(1U);
                job.pack565=true;
                useFullUbwc=true;
            }
        } else
#endif
        if(flipRequested && !get(scan.error) && job.paired && get(frames)>=8) {
            if(!bus.mayWait())return false;
            if(stride!=6400 || !bus.open())scan.fail(2);
            else if(scan.active()) {
                job.scanTarget=scan.acquire(job.slot);
                if(!job.scanTarget)return false;
                job.pack565=true;
            } else if(job.slot==0) {
                if(!scan.available())scan.fail(3);
                else job.pack565=true;
            }
            if(get(scan.error) && scan.active())return false;
        }
        static_assert(packed::gpu(0)==nm::blit::scan(0) && packed::gpu(1)==nm::blit::scan(1));
        // Only already qualified hardware can write to the leased WC page.
        // An unqualified frame is redirected below before issuing its IB.
        if(blitRequested && job.pack565 && !useFullUbwc && !job.input8 && lut && !get(blitBad) &&
           (get(blitQuant) || (get(blitTests)<3 && get(blitWaiting)<1024)))job.a2d=get(blitRot);
#endif
#if GK3_MAIN
        volatile uint32_t *trialDst=nullptr;
        if(!job.a2d && !job.input8 && get(trialState)==1 && split && asyncFlip && job.pack565 &&
           job.slot<2 && get(delivered[job.slot]) && job.scanTarget==packed::gpu(job.slot) &&
           !job.coherent && !pendingHandle && gaokun_runtime_hz()==60) {
            trialDst=static_cast<volatile uint32_t *>(dst)+job.slot*(packed::bytes/4);
            ubwc_trial::prepare(trialDst);
            bus.barrier();
        }
#endif
        // A prepared descriptor stays pinned until the display workloop
        // returns. Don't fault the CPU view or walk it under the GPU lock.
        // Only already-seeded slots are eligible for this fast path.
        const unsigned accepted=get(frames);
        uint32_t expected[72]{};
        uint16_t half565[72]{};
        const unsigned sourceBytes=job.input8?bgraBytes:inputBytes;
        const unsigned sourceCount=sourceBytes/page;
        auto pixel=[src,lut](unsigned x,unsigned y) {
            if(!lut)return static_cast<const uint32_t *>(src)[y*width+x]|0xff000000u;
            return gkpanel::bgra(static_cast<const uint64_t *>(src)[y*width+x],lut);
        };
        auto halfPixel=[src](unsigned x,unsigned y) {
            return nm::blit::direct(static_cast<const uint64_t *>(src)[y*width+x]);
        };
        auto remember=[&](unsigned i,unsigned x,unsigned y) {
            expected[i]=pixel(x,y);
            if(job.a2d)half565[i]=halfPixel(x,y);
            return true;
        };
        auto match=[this,sourceBytes](auto *spans,size_t count){
            return samePages(job.pages,spans,count,sourceBytes);
        };
        auto healthy=[&] {
            return !faulted(p.events) && !__atomic_load_n(&p.events.stopping,__ATOMIC_ACQUIRE);
        };
        auto current=[&] {return s.ring->lastSubmitted()==fence && healthy();};
        auto produced=[&] {
            // Match native_adreno_fences_detail. The completion cursor may
            // still be behind the DMA word when the user wait was delegated.
            uint32_t seen=0;
            return fence && !s.ring->poisoned() && !s.ring->fenceValue(&seen) && seen==fence;
        };
        uint64_t checkedVa=0,checkedHandle=0;
        bool descriptorMatched=false,descriptorWc=false,descriptorSw=false,gateHeld=false;
#if GK3_MAIN
        bool tried=false;
#endif
        auto takeForScan=[&]() {
            if(gaokun_live_take())return true;
#if GK3_MAIN
            if(guardStream && !tried && segment && (job.pack565 || useFullUbwc) && job.scanTarget &&
               !get(stopping) && !get(stop)) {
                tried=true;
                bump(retries);
                if(gkproof::retake(&gaokun_scan_waiter,gaokun_live_take,gaokun_wait_rotation)) {
                    bump(rescued);
                    return true;
                }
            }
#endif
            return false;
        };
        if(segment && maintain) {
            if(descriptorRequested && (job.pack565 || useFullUbwc) && job.scanTarget && split &&
               job.slot<2 && (get(delivered[job.slot]) || useFullUbwc) && accepted>=8 &&
               gaokun_descriptor_source()) {
                if(!sourcePages(job.pages,segment,memory,sourceBytes))bump(descriptorBad);
                else if(takeForScan()) {
                    bool wb=false;
                    if((current() || (useFullUbwc && healthy())) && gaokun_descriptor_isolated() &&
                       s.vm.compositorSource(gkproof::frameBase,gkproof::frameEnd(),sourceBytes,match,
                                             checkedVa,checkedHandle,wb) &&
                       s.vm.handleIsolated(checkedHandle)) {
                        descriptorWc=!wb && nativeView && !job.input8 &&
                            s.vm.panelWc(checkedHandle,checkedVa,sourceBytes,gaokun_wc_pages);
                        // #99115: some NC full-screen imports now have WB CPU
                        // views. Reuse the producer fence and pinned descriptor,
                        // never the WC skip, for these exact mappings only.
                        descriptorSw=!wb && !descriptorWc && softwareView && nativeView &&
                            !job.input8 && current() && produced() &&
                            s.vm.panelWc(checkedHandle,checkedVa,sourceBytes,gaokun_sw_pages);
                        descriptorMatched=wb || descriptorWc || descriptorSw;
                    }
                    // Full UBWC verifies the private GPU marker, never the
                    // sampled linear pixels. A coherent/WC descriptor needs
                    // no CPU access between the two mapping checks.
                    gateHeld=useFullUbwc && descriptorMatched && !descriptorSw;
                    if(!gateHeld)gaokun_live_drop();
                }
            }
            if(descriptorMatched) {
                // Same full maintenance as the slow path, after completion
                // and with neither the VM nor the submission lock held.
                if(descriptorSw)maintain(ctx);
                // As with the original overlap branch, sample before ring
                // submission. A cold read can fault here without holding the
                // submit lock. Revalidate the exact handle and fence below.
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                if(!useFullUbwc)grid(accepted,remember);
            } else {
                bump(descriptorSlow);
                maintain(ctx);
            }
            // Descriptor mode never enters legacy defer/retry logic.
            maintain=nullptr;
        }
        // kvtophys only looks up resident translations. A new read-only
        // mapping can still be cold when the display deferred its flush.
        // Run the original maintenance at most once, outside the gate, and
        // never combine a partial page list with the post-flush addresses.
        bool retried=false;
        for (unsigned n=0;!descriptorMatched && n<sourceCount;) {
            const uint64_t pa=kvtophys(uintptr_t(src)+n*page);
            if (!pa && maintain && !retried) {
                retried=true;
                bump(paRetry);
                maintain(ctx);
                bump(syncSrc);
                n=0;
                continue;
            }
            if (!pa || pa%page || pa>=(1ull<<36)) {
                bump(!pa ? paZero : pa>=(1ull<<36) ? paRange : paAlign);
                bump(missPa);bump(unmatched);return false;
            }
            job.pages[n++]=pa;
        }
        if(retried)bump(paRecovered);
        auto raced=[&] {
            bump(raceSrc);bump(changed);discard=true;return false;
        };
        if (!gateHeld && !takeForScan()) {
            if(retried)return raced();
            bump(busy);return false;
        }
        uint64_t va=0,h=0;
        bool coherent=false;
#if GK3_MAIN
        if(gateHeld) {
            // A switch back from a per-process VM can itself append a
            // framed NOP. Include it in the fixed tail before rechecking
            // all source pages, the import handle and its cache policy.
            if(!healthy() || get(stopping) || get(stop) || !job.armed ||
               s.ring->lastSubmitted()<fence) {
                gaokun_live_drop();
                return raced();
            }
            if(s.submit.ensureTable(&s.vm,&clock,true)!=kIOReturnSuccess) {
                gaokun_live_drop();
                halt(20);
                return false;
            }
            if(!current() && !catchUp(s,fence)) {
                gaokun_live_drop();
                return raced();
            }
        }
#endif
        if(!current() || (retried && (get(stop) || !job.armed))) {
            gaokun_live_drop();
            if(retried)return raced();
            bump(changed);return false;
        }
        if(!s.vm.compositorSource(gkproof::frameBase,gkproof::frameEnd(),sourceBytes,match,va,h,coherent)) {
            bump(missVm);bump(unmatched);gaokun_live_drop();return false;
        }
        if(descriptorMatched) {
            if(va!=checkedVa || h!=checkedHandle || !gaokun_descriptor_source() ||
               !gaokun_descriptor_isolated() || !s.vm.handleIsolated(h) || coherent==(descriptorWc || descriptorSw) ||
               (descriptorWc && !s.vm.panelWc(h,va,sourceBytes,gaokun_wc_pages)) ||
               (descriptorSw && (!produced() ||
                                 !s.vm.panelWc(h,va,sourceBytes,gaokun_sw_pages)))) {
                if(descriptorWc)bump(wcLost);
                if(descriptorSw)bump(swLost);
                bump(descriptorRace);gaokun_live_drop();return raced();
            }
            if(descriptorWc)bump(wcUsed);
            if(descriptorSw) {bump(swUsed);bump(descriptorSlow);}
            else bump(descriptorFast);
        }
        if(maintain && !retried) {
            // The work loop retains the IOSurface mapping. Keep only values
            // across the unlock, never a borrowed VM record or span pointer.
            if(coherent && gaokun_defer_surface_flush()) {
                bump(fastSrc);
            } else {
                gaokun_live_drop();
                maintain(ctx);
                bump(syncSrc);
                for(unsigned n=0;n<sourceCount;++n)
                    if(kvtophys(uintptr_t(src)+n*page)!=job.pages[n])return raced();
                if(!gaokun_live_take())return raced();
                uint64_t nextVa=0,nextHandle=0;
                bool nextCoherent=false;
                if(!current() || get(stop) || !job.armed ||
                   !s.vm.compositorSource(gkproof::frameBase,gkproof::frameEnd(),sourceBytes,match,
                                          nextVa,nextHandle,nextCoherent) ||
                   nextVa!=va || nextHandle!=h || nextCoherent!=coherent) {
                    gaokun_live_drop();return raced();
                }
            }
        }
#if GK3_MAIN || defined(GK3_PACKED_TEST)
        bool privateOnly=false;
        if(job.a2d && !get(blitQuant)) {
            // #101099: the first three black startup swaps match in BOTH
            // directions. Don't spend an attempt on an uninformative seed.
            // Only the preflight uses this heuristic, never acceptance.
            if(!descriptorMatched)grid(accepted,remember);
            bool chroma=false,contrast=false;
            for(unsigned i=0;i<68;++i) {
                const int r=int((expected[i]>>16)&255),b=int(expected[i]&255);
                if(r-b>16 || b-r>16)chroma=true;
                if((expected[i]^expected[0])&0xe0e0e0)contrast=true;
            }
            if(!chroma || !contrast) {
                bump(blitWaiting);
                job.a2d=0;
            } else if(job.scanTarget) {
                // acquire() drained any older flip. Keep the current front
                // unchanged and retry the same leased slot next swap.
                privateOnly=true;
                job.scanTarget=0;
            }
        }
#endif
        unsigned result=1;
        // Validate the first whole frame as before. Later snapshots must
        // precede unlock: a subsequent batch may already reuse this source.
        const bool firstForSlot=job.paired && !get(delivered[job.slot]);
        const bool overlap=(useFullUbwc || ((!job.pack565 || job.scanTarget) && !firstForSlot)) && split && accepted && gaokun_can_await_flush();
        uint64_t issueEnd=0,relock=0;
        const auto begin=NmPort::monotonicUs();
        if (!current()) {
            bump(changed);
        } else {
            if (!gateHeld && s.submit.ensureTable(&s.vm,&clock,true)!=kIOReturnSuccess) result=20;
            else if (overlap) {
#if GK3_MAIN
                if(useFullUbwc) {
                    result=job.issueWith(s.vm,*s.ring,fence,va,h,[&] {
                        const auto words=nm::blit::encodeUbwc4(
                            trialCmd.ib,256U,va,dpu_ubwc_rot::fullUbwcGpuVa(ubwcPhysSlot),
                            job.targetAt(job.slot),fence+1,job.slot,fullUbwcBus.rotateInDpu);
                        if(words)__builtin_memcpy(job.ro.mapping(),trialCmd.ib,words*4U);
                        return words;
                    });
                } else if(trialDst) {
                    __atomic_store_n(&trialState,2u,__ATOMIC_RELEASE);
                    for(unsigned i=0;i<ubwc_trial::samples;i++)
                        expected[i]=ubwc4::bgraToUbwcAbgr(pixel(ubwc_trial::sampleX(i),
                                               ubwc_trial::crop+2*ubwc_trial::sampleY(i)));
                    result=job.issueWith(s.vm,*s.ring,fence,va,h,[&] {
                        const auto words=ubwc_trial::encode(job.slot,job.scanTarget,va,job.base,
                                         job.targetAt(job.slot),fence+1,ubwc4HalfProgram,trialCmd);
                        if(words)__builtin_memcpy(job.ro.mapping(),&trialCmd,sizeof(trialCmd));
                        return words;
                    });
                } else
#endif
                {
                    if(!descriptorMatched)grid(accepted,remember);
                    result=job.issue(s.vm,*s.ring,fence,va,h);
                }
                if (!result) {
#if GK3_MAIN
                    // issueWith retained this mapping and submitted fence+1.
                    // The next producer can queue behind it on the same ring.
                    if(useFullUbwc)gaokun_release_scan(fence);
                    if(postFenceRequested)gkcache::queuedRotation(fence,h,va);
#endif
                    if(timed)issueEnd=NmPort::monotonicUs();
                    result=waitOutside(s,h,relock);
                }
            } else result=job.transform(s.vm,*s.ring,clock,fence,va,h);
            if (result==1) bump(changed);
        }
        if (overlap && !result) {
            const auto elapsed=NmPort::monotonicUs()-begin;
            const auto released=get(lastOutsideUs);
            __atomic_store_n(&lastGateUs,elapsed>released?unsigned(elapsed-released):0u,__ATOMIC_RELAXED);
        }
        // Only remember a source after the descriptor was checked twice
        // and the GPU actually finished reading it. Use the reacquired
        // gate and look up the handle again, never retain a Mapping *.
#if GK3_MAIN
        if(postFenceRequested && !job.input8 && descriptorMatched && overlap && !result &&
           !get(stop) && !pendingHandle && gaokun_descriptor_isolated()) {
            uint64_t stamp=NmPort::monotonicUs();
            if(s.vm.panelMapping(h,va,inputBytes,&stamp,true,descriptorWc?gaokun_wc_pages:nullptr,
                                 descriptorSw?gaokun_sw_pages:nullptr) && flow &&
               recovery.completed(stamp))bump(resumed);
        }
#endif
        gaokun_live_drop();
#if GK3_MAIN
        if(trialDst && overlap && get(trialState)==2) {
            // Do not arm a display fetch, touch WC pixels, or reuse an IB
            // before both the CP completion and its private marker agree.
            if(result || pendingHandle || faulted(p.events) || !job.acquire(parallel)) {
                endTrial({30+result});
                if(!job.armed) {scan.quarantine();halt(result ? result : 8);}
                return false;
            }
            bus.barrier();
            job.armed=true;
            ubwc_trial::Result r{};
            r.rc=ubwc_trial::verify(trialDst,expected);
            if(!r.rc && (get(stopping) || faulted(p.events) || gaokun_runtime_hz()!=60 ||
                    __atomic_load_n(&p.events.stopping,__ATOMIC_ACQUIRE) ||
                    scan.acquire(job.slot)!=job.scanTarget))r.rc=27;
            if(!r.rc) {
                TrialBus io(bus,job.slot);
                r=ubwc_trial::show(trialMdss,io,job.slot);
                if(r.unsafe || scan.acquire(job.slot)!=job.scanTarget) {
                    r.unsafe=true;
                    if(!r.rc)r.rc=28;
                    scan.quarantine();
                }
            }
            endTrial(r);
            // The RGB565 front has not changed. The next ordinary render
            // must overwrite this same retired slot before it can be shown.
            return !r.rc;
        }
#endif
        if (result) {
            if (result>1) halt(result);
            return false;
        }
        // No reads of scratch behind an uncertain fence. No lock held for
        // invalidation, comparison or the final linear firmware scanout.
        if (faulted(p.events)) {halt(7);return false;}
        const auto beginAcquire=NmPort::monotonicUs();
        auto *out=job.acquire(parallel);
        const auto endAcquire=NmPort::monotonicUs();
        if (!out) {halt(8);return false;}
#if GK3_MAIN
        if(useFullUbwc) {
            __asm__ volatile("dsb sy":::"memory");
            if(faulted(p.events) || get(stopping) ||
               __atomic_load_n(&p.events.stopping,__ATOMIC_ACQUIRE)) {
                if(ubwcScan.active())ubwcScan.restore(true);
                ubwcFailed=true;
                return false;
            }
            if(!ubwcScan.active()) {
                sampleUbwcBuf(ubwcPhysSlot);
                const dpu_ubwc_rot::SurfaceDesc surfs[2]={
                    dpu_ubwc_rot::fullUbwcSurface(1U,fullUbwcBus.rotateInDpu),
                    dpu_ubwc_rot::fullUbwcSurface(0U,fullUbwcBus.rotateInDpu),
                };
                if(!ubwcScan.template preflight<true>(16U,true) ||
                   !ubwcScan.enter(surfs,2U,dpu_ubwc_rot::Orientation::ClockwiseMac)) {
                    ubwcFailed=true;
                    return false;
                }
                if(!ubwcFlagsInit[0] && !initUbwcFlags(0U)) {
                    ubwcFailed=true;
                    return false;
                }
                ubwcNextSlot=1U;
            } else {
                if(!ubwcScan.present(ubwcNextSlot,true,asyncFlip)) {
                    ubwcScan.restore(true);
                    ubwcFailed=true;
                    return false;
                }
                ubwcNextSlot^=1U;
            }
            const auto end=NmPort::monotonicUs();
            __atomic_store_n(&lastGpuUs,unsigned(beginAcquire-begin),__ATOMIC_RELAXED);
            __atomic_store_n(&lastAcquireUs,unsigned(endAcquire-beginAcquire),__ATOMIC_RELAXED);
            __atomic_store_n(&lastStoreUs,0u,__ATOMIC_RELAXED);
            __atomic_store_n(&us,unsigned(end-begin),__ATOMIC_RELAXED);
            bump(delivered[job.slot]);
            job.slot^=1U;
            bump(frames);
            job.armed=true;
            return true;
        }
#endif
#if GK3_MAIN || defined(GK3_PACKED_TEST)
        // First packed dispatch into scratch must match every pixel.
        // Later GPU writes go straight to the inactive half of the WC GOP.
        if(job.pack565) {
            __asm__ volatile("dsb sy" ::: "memory");
            auto *v=job.scanTarget ? reinterpret_cast<volatile const uint32_t *>(dst)+
                         job.slot*(packed::bytes/4) : out;
            bool valid=true;
            auto read=[&](unsigned k) {return uint16_t(v[k/2]>>((k&1)*16));};
            if(job.a2d && !job.scanTarget && !get(blitQuant)) {
                // Full private comparison, before any format change. A flat
                // or centrosymmetric desktop cannot prove the direction.
                nm::blit::Proof result{};
                for(unsigned y=0;y<height;++y)for(unsigned x=0;x<width;++x) {
                    const unsigned k=x*height+height-1-y;
                    const auto rgb=pixel(x,y);
                    result.add(read(k),read(pixels-1-k),packed::pixel(rgb),
                               nm::blit::nearest(rgb),halfPixel(x,y));
                }
                bump(blitTests);
                __atomic_store_n(&blitWrong,result.wrong,__ATOMIC_RELEASE);
                __atomic_store_n(&blitReverse,result.backWrong,__ATOMIC_RELEASE);
                __atomic_store_n(&blitSwap,result.swapped,__ATOMIC_RELEASE);
                if(!result.forward || result.reverse) {
                    if(faulted(p.events) || get(stopping) ||
                       __atomic_load_n(&p.events.stopping,__ATOMIC_ACQUIRE)) {
                        scan.fail(9);return false;
                    }
                    // Only retry a direction proven in reverse or an
                    // ambiguous seed. No retry on a fault or bad fence.
                    if(!result.reverse || get(blitTests)>=3)bump(blitBad);
                    else if(!result.forward)__atomic_store_n(&blitRot,4u-job.a2d,__ATOMIC_RELEASE);
                    job.armed=true;
                    discard=true;
                    return false;
                }
                __atomic_store_n(&blitQuant,result.forward,__ATOMIC_RELEASE);
            } else {
                auto quant=get(blitQuant);
                auto compare=[&](unsigned i,unsigned x,unsigned y) {
                    const auto value=read(x*height+height-1-y);
                    const auto rgb=overlap?expected[i]:pixel(x,y);
                    if(!job.a2d)return value==packed::pixel(rgb);
                    quant&=nm::blit::match(value,packed::pixel(rgb),nm::blit::nearest(rgb),
                                            overlap?half565[i]:halfPixel(x,y));
                    return quant!=0;
                };
                if(job.scanTarget)valid=grid(accepted,compare);
                else for(unsigned x=0;valid && x<width;++x)
                    for(unsigned y=0;y<height;++y)if(!compare(0,x,y)){valid=false;break;}
                if(job.a2d) {
                    if(valid)__atomic_store_n(&blitQuant,quant,__ATOMIC_RELEASE);
                    else bump(blitBad);
                }
            }
            if(!valid || faulted(p.events) || get(stopping) ||
               __atomic_load_n(&p.events.stopping,__ATOMIC_ACQUIRE)) {
                scan.fail(9);return false;
            }
            if(privateOnly) {
                job.armed=true;
                discard=true;
                return false;
            }
            const bool shown=job.scanTarget ? scan.present(job.slot,true,asyncFlip) :
                scan.seed(static_cast<volatile uint32_t *>(dst),out);
            if(!shown)return false;
            if(job.a2d && job.scanTarget)bump(blits);
            const auto end=NmPort::monotonicUs();
            __atomic_store_n(&lastGpuUs,unsigned(beginAcquire-begin),__ATOMIC_RELAXED);
            __atomic_store_n(&lastAcquireUs,unsigned(endAcquire-beginAcquire),__ATOMIC_RELAXED);
            __atomic_store_n(&lastStoreUs,0u,__ATOMIC_RELAXED);
            __atomic_store_n(&us,unsigned(end-begin),__ATOMIC_RELAXED);
            if(timed && overlap && issueEnd>=begin && beginAcquire>=issueEnd &&
               relock<=beginAcquire-issueEnd)
                addTimes(issueEnd-begin,beginAcquire-issueEnd,relock,endAcquire-beginAcquire,0);
            bump(delivered[job.slot]);
            job.slot^=1U;
            bump(frames);
            job.armed=true;
            return true;
        }
        if(flipRequested) {
            if(!scan.restore())return false;
            bump(scan.copies);
        }
#endif
        const bool checked=overlap ? grid(accepted,[&](unsigned i,unsigned x,unsigned y) {
            return out[x*height+height-1-y]==expected[i];
        }) : matches(out,firstForSlot?0U:accepted,pixel);
        if (!checked) {halt(9);return false;}
        if (faulted(p.events) || __atomic_load_n(&p.events.stopping,__ATOMIC_ACQUIRE)) {
            halt(10); return false;
        }
        const auto beginStore=NmPort::monotonicUs();
        using Pair=uint64_t __attribute__((__may_alias__));
        static_assert((height % 16) == 0);
#if defined(__aarch64__)
        // Single-threaded 64-byte GPR burst writes (4x stp) to WC GOP memory:
        // zero FP/NEON registers, half the store issue count, full WC line fill.
        if ((uintptr_t(dst) & 15u) == 0 && (stride & 15u) == 0) {
            for (unsigned n=0;n<width;++n) {
                auto *row=reinterpret_cast<volatile uint8_t *>(uintptr_t(dst)+n*stride);
                auto *from=reinterpret_cast<const Pair *>(out+n*height);
                for (unsigned x=0;x<height/2;x+=8) {
                    const uint64_t a0=from[x+0], a1=from[x+1], a2=from[x+2], a3=from[x+3];
                    const uint64_t b0=from[x+4], b1=from[x+5], b2=from[x+6], b3=from[x+7];
                    auto *p=row+x*8;
                    __asm__ volatile(
                        "stp %[a0], %[a1], [%[p], #0]\n\t"
                        "stp %[a2], %[a3], [%[p], #16]\n\t"
                        "stp %[b0], %[b1], [%[p], #32]\n\t"
                        "stp %[b2], %[b3], [%[p], #48]"
                        :
                        : [p]"r"(p), [a0]"r"(a0), [a1]"r"(a1), [a2]"r"(a2), [a3]"r"(a3),
                          [b0]"r"(b0), [b1]"r"(b1), [b2]"r"(b2), [b3]"r"(b3)
                        : "memory");
                }
            }
        } else
#endif
        for (unsigned n=0;n<width;++n) {
            auto *row=reinterpret_cast<volatile Pair *>(uintptr_t(dst)+n*stride);
            auto *from=reinterpret_cast<const Pair *>(out+n*height);
            for (unsigned x=0;x<height/2;++x) row[x]=from[x];
        }
        __asm__ volatile("dsb sy" ::: "memory");
        const auto end=NmPort::monotonicUs();
        __atomic_store_n(&lastGpuUs,unsigned(beginAcquire-begin),__ATOMIC_RELAXED);
        __atomic_store_n(&lastAcquireUs,unsigned(endAcquire-beginAcquire),__ATOMIC_RELAXED);
        __atomic_store_n(&lastStoreUs,unsigned(end-beginStore),__ATOMIC_RELAXED);
        __atomic_store_n(&us,unsigned(end-begin),__ATOMIC_RELAXED);
        if(timed && overlap && issueEnd>=begin && beginAcquire>=issueEnd &&
           relock<=beginAcquire-issueEnd)
            addTimes(issueEnd-begin,beginAcquire-issueEnd,relock,endAcquire-beginAcquire,end-beginStore);
        if(job.paired) {
            // This consumer is still the serialized GOP copy. The DPU
            // consumer must instead pick its slot from SplitBackend::acquire.
            bump(delivered[job.slot]);
            job.slot^=1U;
        }
        bump(frames);
        job.armed=true;
        return true;
    }
};
LivePanel *livePanel;
#if GK3_MAIN
// The capture reserves scheduling order, never a surface or a VM pointer.
// Only a pending user submission on a working UBWC desktop qualifies.
extern "C" void gaokun_capture_scan(uint32_t target) {
    auto *panel=livePanel;
    if(!panel || !panel->ubwcScanRequested || !panel->split ||
       !panel->scanFence.eligible(panel->orderedScan,gkcache::rotationPending()) ||
       target!=__atomic_load_n(&gk_display_submit,__ATOMIC_ACQUIRE) ||
       panel->get(panel->stopping) || panel->get(panel->stop) ||
       !panel->get(panel->ubwcScan.flips) || panel->get(panel->ubwcScan.restores) ||
       panel->get(panel->ubwcScan.ubwcErrors) || !gaokun_descriptor_isolated())return;
    panel->scanFence.reserve(target,NmPort::monotonicUs());
}
extern "C" void gaokun_release_scan(uint32_t target) {
    auto *panel=__atomic_load_n(&published,__ATOMIC_ACQUIRE)?livePanel:nullptr;
    if(panel && panel->scanFence.release(target))
        gaokun_rotation_wake(&panel->scanFence.ticket);
}
#endif
// NativeAdrenoVm::unmap is already under g.lock. A matching close/free may
// overtake the waiter. Only that source may join its in-flight rotation.
// Keep the original nonzero-jobs veto for every other reference or failure.
extern "C" void gaokun_live_before_unmap(const void *vm,uint64_t handle) {
    auto *s=__atomic_load_n(&published,__ATOMIC_ACQUIRE);
    if (!s || vm!=&s->vm || !livePanel || !livePanel->split || !handle ||
        handle!=livePanel->pendingHandle || livePanel->get(livePanel->stop)) return;
    if (!livePanel->finish(*s,livePanel->remaining())) livePanel->halt(5);
    if (!livePanel->pendingHandle) livePanel->bump(livePanel->joined);
}
extern "C" int gaokun_live_present(volatile void *dst,uint64_t length,uint64_t stride,
                                      const void *src,uint64_t bytes,uint64_t srcPitch,
                                      const uint8_t *lut,uint32_t fence,
                                      void (*maintain)(void *),void *ctx,
                                      nm::live::Segment segment,void *memory) {
    using namespace nm::live;
    auto *s=__atomic_load_n(&published,__ATOMIC_ACQUIRE);
    // The only caller that supplies no LUT is the checked, single-plane BGRA swap.
    if (!s || !livePanel || !dst || !src || !fence ||
        (lut ? (srcPitch!=pitch || bytes<inputBytes) :
               (!livePanel->bgraRequested || srcPitch!=bgraPitch || bytes!=bgraBytes)) ||
        uintptr_t(src)%page ||
        uintptr_t(dst)%8 || stride%8 || stride<height*4 || stride>length/width) return false;
    if (__atomic_exchange_n(&livePanel->held,1u,__ATOMIC_ACQUIRE)) {
#if GK3_MAIN || defined(GK3_PACKED_TEST)
        bool acquired=false;
        if(livePanel->get(livePanel->timingGate) && livePanel->bus.mayWait()) {
            for(unsigned t=0;t<32;++t) {
                livePanel->bus.pause();
                if(!__atomic_exchange_n(&livePanel->held,1u,__ATOMIC_ACQUIRE)) {
                    acquired=true;
                    break;
                }
                if(!livePanel->get(livePanel->timingGate))break;
            }
        }
        if(!acquired) {
            // No lease: the other owner can change Scanout::owned, so do
            // not inspect it here. Never fall through to a live CPU store.
            if(!livePanel->asyncFlip)return (livePanel->flipRequested || livePanel->ubwcScanRequested) ? -1 : 0;
            livePanel->bump(livePanel->gateSkips);
            return -1;
        }
#else
        return false;
#endif
    }
    const bool alreadyStopped=livePanel->get(livePanel->stop)!=0;
    bool discard=false;
    livePanel->job.input8=!lut;
    bool ok=livePanel->convert(*s,dst,stride,src,lut,fence,maintain,ctx,discard,segment,memory);
    if(ok && !lut)livePanel->bump(livePanel->bgraFrames);
    // Do not read a possibly reused source a second time on the failed
    // swap. Subsequent swaps use the ordinary, gated CPU fallback.
#if GK3_MAIN
    if(!ok && livePanel->ubwcScanRequested &&
       (livePanel->ubwcScan.active() || livePanel->ubwcScan.held())) {
        // A transient source race must not write linear BGRA over the two live UBWC pages.
        discard=true;
        if(!livePanel->job.armed || livePanel->get(livePanel->stop) || livePanel->ubwcFailed) {
            livePanel->ubwcScan.restore(true);
            livePanel->ubwcFailed=true;
        }
    }
#endif
#if GK3_MAIN || defined(GK3_PACKED_TEST)
    if(!ok && livePanel->flipRequested) {
        if(!livePanel->job.armed || livePanel->get(livePanel->stop))livePanel->scan.fail(10);
        // A transient source race must not write BGRA over the two live pages.
        if(livePanel->scan.active()) {
            discard=true;
            if(livePanel->get(livePanel->scan.error))livePanel->scan.restore();
        }
    }
#endif
    const bool drop=livePanel->split && !alreadyStopped && livePanel->get(livePanel->stop);
    __atomic_store_n(&livePanel->held,0u,__ATOMIC_RELEASE);
    return (drop || discard) ? -1 : int(ok);
}

#if GK3_MAIN || defined(GK3_PACKED_TEST)
#if GK3_MAIN
// Only a verified return to the original linear boot buffer is eligible.
// Never settle a pending flip as a side effect of a diagnostic.
extern "C" unsigned gaokun_pulse_present(unsigned (*)(void *,bool (*)(void)),void *);
static bool gaokun_pulse_linear() {
    auto *n=__atomic_load_n(&published,__ATOMIC_ACQUIRE)?livePanel:nullptr;
    return n && !n->get(n->stopping) && !n->get(n->stop) &&
        !n->scanFence.active() && !gkcache::rotationPending() &&
        n->ubwcScan.linearForPulse() && n->scan.bootForPulse();
}
extern "C" unsigned gaokun_pulse_present(unsigned (*run)(void *,bool (*)(void)),void *arg) {
    auto *n=__atomic_load_n(&published,__ATOMIC_ACQUIRE)?livePanel:nullptr;
    if(!n || !n->asyncFlip || !n->bus.mayWait() || n->get(n->stopping) ||
       __atomic_exchange_n(&n->held,1u,__ATOMIC_ACQUIRE))return 6;
    unsigned status=7;
    __atomic_store_n(&n->timingGate,1u,__ATOMIC_RELEASE);
    if(!n->scanFence.active() && !gkcache::rotationPending() && !n->get(n->stop)) {
        status=8;
        if(n->bus.open() && gaokun_pulse_linear()) {
            status=run(arg,gaokun_pulse_linear);
            if(status>=20) {
                n->scan.intervals.cut();
                n->ubwcScan.intervals.cut();
            }
        }
    }
    __atomic_store_n(&n->timingGate,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&n->held,0u,__ATOMIC_RELEASE);
    return status;
}

// Rehearse ownership on a blank display. Do not call readyForTiming() here:
// it may drain a pending flip and latch an error on timeout.
// 0: panel denied, 1: no async owner, 2: busy. Successful reservation
// sets bit 2, plus bit 3 for UBWC, 4 for no queued flip and 5 for no
// sampled rotation/scan fence. A fresh fence can appear after this call.
extern "C" unsigned gaokun_dark_inspect(void (*sample)(void *), void *context);
extern "C" unsigned gaokun_dark_inspect(void (*sample)(void *), void *context) {
    auto *n=__atomic_load_n(&published,__ATOMIC_ACQUIRE)?livePanel:nullptr;
    if(!n || !n->asyncFlip)return 1;
    if(n->get(n->stopping) || __atomic_exchange_n(&n->held,1u,__ATOMIC_ACQUIRE))return 2;
    unsigned flags=4;
    if(!n->get(n->stopping) && !n->get(n->stop)) {
        if(n->ubwcScan.active())flags|=8;
        if(n->ubwcScan.idleForProbe())flags|=16;
        if(!n->scanFence.active() && !gkcache::rotationPending())flags|=32;
        sample(context);
        if(n->scanFence.active() || gkcache::rotationPending())flags&=~32u;
        if(n->get(n->stopping) || n->get(n->stop))flags=4;
    }
    __atomic_store_n(&n->held,0u,__ATOMIC_RELEASE);
    return flags;
}
#endif
// Reuse the converter's exclusion for the timer, SPI worker and shutdown.
// No submit lock or references to a reusable IOSurface cross a VBlank.
extern "C" bool gaokun_scan_gate(bool timing, bool release);
extern "C" bool gaokun_scan_gate(bool timing, bool release) {
    auto *n=__atomic_load_n(&published,__ATOMIC_ACQUIRE)?livePanel:nullptr;
    if(!n || !n->asyncFlip)return false;
    if(release) {
        __atomic_store_n(&n->timingGate,0u,__ATOMIC_RELAXED);
        __atomic_store_n(&n->held,0u,__ATOMIC_RELEASE);
        return true;
    }
    if(n->get(n->stopping) || __atomic_exchange_n(&n->held,1u,__ATOMIC_ACQUIRE))return false;
    if(timing && !n->get(n->stopping) && !n->get(n->stop) && n->bus.mayWait()) {
        __atomic_store_n(&n->timingGate,1u,__ATOMIC_RELEASE);
        if((n->ubwcScan.active() ? n->ubwcScan.readyForTiming() : n->scan.readyForTiming()) && !n->get(n->stopping)) {
            if(n->ubwcScan.active())n->ubwcScan.intervals.cut();
            else n->scan.intervals.cut();
            return true;
        }
        __atomic_store_n(&n->timingGate,0u,__ATOMIC_RELEASE);
    }
    if(!timing) {
        if(n->ubwcScan.active())n->ubwcScan.poll();
        else n->scan.poll();
    }
    __atomic_store_n(&n->held,0u,__ATOMIC_RELEASE);
    return false;
}
// Called on the serialized framebuffer path before any CPU fallback or
// blank. A concurrent converter, uncertain DMA or latch vetoes a CPU store.
extern "C" bool gaokun_live_return(bool shutdown) {
    auto *s=__atomic_load_n(&published,__ATOMIC_ACQUIRE);
    auto *n=s?livePanel:nullptr;
    if(!n || !n->flipRequested)return true;
    if(shutdown)__atomic_store_n(&n->stopping,1u,__ATOMIC_RELEASE);
    if(!n->bus.mayWait())return false;
    unsigned retries=shutdown?(n->asyncFlip?400u:64u):(n->get(n->timingGate)?32u:0u);
    while(__atomic_exchange_n(&n->held,1u,__ATOMIC_ACQUIRE)) {
        if(!retries--)return false;
        n->bus.pause();
    }
    bool ok=!(n->job.scanTarget && n->get(n->stop)) &&
            (n->ubwcScanRequested ? n->ubwcScan.restore(true) : n->scan.restore());
    if(ok && n->ubwcScanRequested) {
        // A subsequent linear CPU frame may overwrite the first flag plane.
        n->ubwcFlagsInit[0]=false;
    }
    if(ok && !shutdown)n->bump(n->scan.cpu);
    __atomic_store_n(&n->held,0u,__ATOMIC_RELEASE);
    return ok;
}
#endif
