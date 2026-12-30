// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeMetal RGB565 inside the exact, already scanned boot aperture.
// No spare EFI memory, new display translations, or userspace BO handles.
// Geometry and format: gaokun3-linux fc0dc32e1664 mdp_format.c RGB565,
// registers/display/mdp_common.xml, dpu_hw_sspp.c, dpu_hw_ctl.c.
// Same two-VIG commit as GaokunDpuBackend.h. Boot overlaps both pages:
// a verified seed, not a third independently leased layer, enters this mode.
#pragma once
#include "GaokunDpuProbe.h"

namespace gaokun::packed {
using namespace GaokunDpuProbe;
constexpr uint32_t boot=0xc6200000U, stride=1600*2, bytes=stride*2560;
constexpr uint64_t alias=0x90000000ULL;
constexpr uint64_t gpu(unsigned i) {return alias+i*(bytes+16384ULL);}
constexpr uint32_t plane(unsigned i) {return boot+i*bytes;}
static_assert(bytes==500*16384 && plane(2)==0xc71a0000U);
constexpr uint32_t format=(1u<<17)|(2u<<12)|(1u<<9)|(1u<<4)|(1u<<2)|2u;
constexpr uint32_t unpack=(2u<<16)|1u;
constexpr uint16_t pixel(uint32_t p) {
    return uint16_t(((p>>8)&0xf800)|((p>>5)&0x07e0)|((p>>3)&31));
}

// Like sheng 608c3a2 ShengDpu9Backend, count only confirmed latches.
// These intervals are between dual-INTF observations, not GPU fence times.
// Late polls are explicit: the counters cannot reconstruct the exact edge
// if software next observed both pipes more than one vblank after arm.
struct LatchIntervals {
    enum : unsigned { One, Two, Three, Four, Five, Six, Longer, Late, Gaps, Seen, Count };
    unsigned seq=0,counters[Count]{};
    uint32_t prior=0;
    bool have=false, enabled=false;
    void cut() {have=false;} // same serial owner as settle()
    void observe(uint32_t arm,uint32_t confirmed) {
        if(!enabled)return;
        const uint32_t distance=confirmed-arm;
        const uint32_t delta=confirmed-prior;
        auto add=[&](unsigned n){__atomic_fetch_add(&counters[n],1u,__ATOMIC_RELAXED);};
        __atomic_fetch_add(&seq,1u,__ATOMIC_ACQ_REL);
        if(!distance || distance>=0x80000000U) {
            add(Gaps);
            have=false;
        } else {
            if(distance>1)add(Late);
            if(!have || !delta || delta>=0x80000000U)add(Gaps);
            else add(delta>6?unsigned(Longer):delta-1);
            prior=confirmed;
            have=true;
        }
        add(Seen);
        __atomic_fetch_add(&seq,1u,__ATOMIC_RELEASE);
    }
    bool snapshot(unsigned (&out)[Count]) const {
        if(!enabled)return false;
        for(unsigned retry=0;retry<6;++retry) {
            const auto v=__atomic_load_n(&seq,__ATOMIC_ACQUIRE);
            if(v&1u)continue;
            for(unsigned i=0;i<Count;++i)out[i]=__atomic_load_n(&counters[i],__ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if(v==__atomic_load_n(&seq,__ATOMIC_RELAXED))return true;
        }
        return false;
    }
};

template<class Io> class Scanout {
    static constexpr unsigned flush=kCtlBase+kCtlFlushRegOff;
    Io &io;
    unsigned front=2, queued=2;
    uint32_t armFrame=0;
    // A posted CTL write does not release either page. Only a later
    // bracketed dual-INTF sample and readback can do that (#50765).
    bool settle() {
        if(queued==2)return !blocked;
        Scan s{};
        if(!sample(s) || (s.flush&3U) || s.master==armFrame ||
           uint32_t(s.master-armFrame)>=0x80000000u || !matches(queued))return false;
        __atomic_store_n(&left,s.master,__ATOMIC_RELEASE);
        __atomic_store_n(&right,s.secondary,__ATOMIC_RELEASE);
        front=queued;
        queued=2;
        blocked=false;
        intervals.observe(armFrame,s.master);
        add(flips);
        return true;
    }
    bool owned=false, blocked=false;
    static void add(unsigned &v) {__atomic_add_fetch(&v,1u,__ATOMIC_RELAXED);}
    bool geometry() const {
        if (io.read(kCtlBase+kCtlFetchPipeOff)!=0x30000 ||
            io.read(kCtlBase+kCtlIntfActiveOff)!=6 ||
            io.read(kCtlBase+kCtlDscActiveOff)!=3) return false;
        for(unsigned i=0;i<2;++i) {
            unsigned b=kVigBase+i*kSsppStride;
            if(io.read(b+kSsppSrcXyOff)!=i*800 ||
               io.read(b+kSsppSrcSizeOff)!=((2560u<<16)|800) ||
               io.read(b+kSsppOutSizeOff)!=((2560u<<16)|800) ||
               io.read(b+kSsppOpModeOff)!=0x80000000u) return false;
        }
        return true;
    }
    bool matches(unsigned n) const {
        if(!geometry() || n>2)return false;
        for(unsigned i=0;i<2;++i) {
            unsigned b=kVigBase+i*kSsppStride;
            if(io.read(b+kSsppSrc0AddrOff)!=(n==2?boot:plane(n)) ||
               io.read(b+kSsppYStride0Off)!=(n==2?2*stride:stride) ||
               io.read(b+kSsppSrcFmtOff)!=(n==2?0x237ff:format) ||
               io.read(b+kSsppUnpackOff)!=(n==2?0x03020001:unpack))return false;
        }
        return true;
    }
    bool sample(Scan &s) const {
        return readScan(io,s) && s.activeMask==3 && s.master==s.secondary;
    }
    // #36924/#49028 leave bit 29 set. As in dpu_encoder_phys_vid.c
    // compare only our two VIG bits, never replay other pending bits.
    bool idle(Scan &s) const {
        for(unsigned t=0;t<6;++t) if(sample(s) && !(s.flush & 3U))return true;
        return false;
    }
    // No GPU gate held here. Sample AFTER arming so a boundary between
    // programming the two pipes and CTL_FLUSH cannot release the old page.
    bool program(unsigned n, bool change, bool defer=false) {
        Scan s{};
        if(!idle(s) || !matches(front) || n>2 || n==front)return false;
        blocked=true;
        for(unsigned i=0;i<2;++i) {
            unsigned b=kVigBase+i*kSsppStride;
            if(change) {
                io.write(b+kSsppYStride0Off,n==2?stride*2:stride);
                io.write(b+kSsppSrcFmtOff,n==2?0x237ff:format);
                io.write(b+kSsppUnpackOff,n==2?0x03020001:unpack);
            }
            io.write(b+kSsppSrc0AddrOff,n==2?boot:plane(n));
        }
        io.barrier();
        io.write(flush,3);
        io.barrier();
        if(defer && !change) {
            for(unsigned i=0;i<6;++i) if(sample(s)) {
                armFrame=s.master;
                queued=n;
                add(posts);
                return true;
            }
            // At the frame edge the counters may straddle one increment.
            // In that case use the original synchronous observation below.
        }
        bool armed=false;
        uint32_t serial=0;
        const auto start=io.us();
        for(unsigned t=0;t<80 && io.us()-start<50000;++t) {
            if(sample(s)) {
                if(!armed){serial=s.master;armed=true;}
                else if(!(s.flush & 3U) && s.master!=serial && s.master-serial<=3 && matches(n)) {
                    __atomic_store_n(&left,s.master,__ATOMIC_RELEASE);
                    __atomic_store_n(&right,s.secondary,__ATOMIC_RELEASE);
                    front=n;
                    blocked=false;
                    if(!change)intervals.observe(serial,s.master);
                    else intervals.cut();
                    return true;
                }
            }
            io.pause();
        }
        return false;
    }
public:
    LatchIntervals intervals{};
    unsigned left=0,right=0,cpu=0,posts=0,drains=0;
    uint64_t stallUs=0;
    // Called under the same exclusive held flag as acquire/present.
    // Never sleep from the timer. A quiet desktop may miss many blanks.
    bool poll() {return settle();}
    bool drain() {
        if(settle())return true;
        if(queued==2 || error)return false;
        const auto start=io.us();
        add(drains);
        for(unsigned t=0;t<80 && io.us()-start<50000;++t) {
            io.pause();
            if(settle()) {
                __atomic_fetch_add(&stallUs,io.us()-start,__ATOMIC_RELAXED);
                return true;
            }
        }
        fail(11);return false;
    }
    bool bootForPulse() const {
        return !owned && !blocked && !error && queued==2 && front==2 && matches(2);
    }
    bool readyForTiming() {
        Scan s{};
        // A blank during postScan can legitimately restore the boot format.
        // Still require the exact geometry and full retirement in that case.
        return (owned || (restores && front==2)) && !error && drain() && idle(s) &&
               !(s.flush & (1U<<31)) && matches(front);
    }
    unsigned flips=0, seeds=0, restores=0, error=0, copies=0, waits=0;
    explicit Scanout(Io &bus):io(bus){}
    bool active() const {return owned;}
    bool held() const {return blocked;}
    void fail(unsigned reason) {
        if(!error)__atomic_store_n(&error,reason,__ATOMIC_RELEASE);
    }
    // A foreign-format latch without confirmed linear restore pins both
    // pages, including against CPU blank, rate switch and shutdown fallback.
    void quarantine() {blocked=true; queued=2; fail(12);}
    bool available() const {
        Scan s{};
        return !error && !blocked && !owned && idle(s) && matches(2);
    }
    // Bootstrap once from the fully checked private output. Do not start
    // GPU DMA into the GOP until both halves have stopped reading 32bpp.
    bool seed(volatile uint32_t *dst,const uint32_t *src) {
        if(!dst || !src || !available()){fail(3);return false;}
        for(unsigned i=0;i<bytes/4;++i) dst[i]=src[i];
        io.barrier();
        add(seeds);
        owned=true;
        if(!program(0,true)){fail(4);return false;}
        return true;
    }
    uint64_t acquire(unsigned slot) {
        Scan s{};
        if(!owned || error || !drain() || slot>1 || slot==front ||
           !idle(s) || !matches(front)){fail(5);return 0;}
        return gpu(slot);
    }
    bool present(unsigned slot, bool retired, bool defer=false) {
        if(!retired || !owned || blocked || error || slot>1 || slot==front) {
            fail(6);return false;
        }
        const auto begin=io.us();
        if(!program(slot,false,defer)){fail(7);return false;}
        __atomic_store_n(&waits,unsigned(io.us()-begin),__ATOMIC_RELEASE);
        if(queued==2)add(flips);
        return true;
    }
    // A timed-out switch is never permission to write either page.
    bool restore() {
        if(!drain())return false;
        if(!owned)return true;
        if(front!=2 && !program(2,true)){fail(8);return false;}
        owned=false;
        add(restores);
        return true;
    }
};
}
