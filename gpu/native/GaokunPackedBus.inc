// SPDX-License-Identifier: BSD-2-Clause-Patent
// Like the 60/120 switch, scoped to DPU0, never the SMMU or timing registers.
extern "C" bool gaokun_can_await_flush(void);
struct PackedBus {
    IOMemoryMap *window=nullptr;
    static bool console() {
        PE_Video v{};
        return !PE_current_console(&v) && v.v_baseAddr==packed::boot &&
            v.v_width==1600 && v.v_height==2560 && v.v_depth==32 && v.v_rowBytes==6400 && !v.v_rotate;
    }
    static bool mayWait() {return gaokun_can_await_flush();}
    bool open() {
        using namespace GaokunDpuProbe;
        if(!mayWait() || !console())return false;
        if(!window) {
            auto *mem=IODeviceMemory::withRange(kDpu0Base,kDpu0Len);
            window=mem?mem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
            if(mem)mem->release();
        }
        return window && window->getVirtualAddress() && window->getPhysicalAddress()==kDpu0Base &&
            window->getLength()==kDpu0Len;
    }
    static uint64_t us(){return NmPort::monotonicUs();}
    static void pause(){IOSleep(1);}
    static void barrier(){__asm__ volatile("dsb sy":::"memory");}
    uint32_t read(unsigned off) const {
        if(!window || off>=GaokunDpuProbe::kDpu0Len || (off&3))return UINT32_MAX;
        const auto v=reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[off/4];
        __asm__ volatile("dsb ld":::"memory");
        return v;
    }
    void write(unsigned off,uint32_t v) {
        using namespace GaokunDpuProbe;
        bool ok=off==kCtlBase+kCtlFlushRegOff && v==3;
        for(unsigned i=0;i<2;++i) {
            const auto b=kVigBase+i*kSsppStride;
            ok|=(off==b+kSsppSrc0AddrOff && (v==packed::boot || v==packed::plane(1))) ||
                (off==b+kSsppYStride0Off && (v==packed::stride || v==packed::stride*2)) ||
                (off==b+kSsppSrcFmtOff && (v==packed::format || v==0x237ff)) ||
                (off==b+kSsppUnpackOff && (v==packed::unpack || v==0x03020001));
        }
        if(ok && window)reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[off/4]=v;
    }
};

// Dedicated adapter for the single-frame lease. No writable MDSS mapping.
struct TrialBus {
    PackedBus &bus;
    unsigned slot;
    uint32_t oldMeta[2];
    TrialBus(PackedBus &b,unsigned s):bus(b),slot(s) {
        for(unsigned i=0;i<2;i++)
            oldMeta[i]=bus.read(GaokunDpuProbe::kVigBase+i*GaokunDpuProbe::kSsppStride+
                                dpu_ubwc_rot::kSsppSrc2AddrOff);
    }
    static uint64_t us(){return PackedBus::us();}
    static void pause(){PackedBus::pause();}
    static void barrier(){PackedBus::barrier();}
    uint32_t read(unsigned off) const {return bus.read(off);}
    void write(unsigned off,uint32_t value) {
        using namespace GaokunDpuProbe;
        using namespace dpu_ubwc_rot;
        if(!bus.window || slot>1 || !trialWriteAllowed(off,value))return;
        for(unsigned i=0;i<2;i++) {
            const unsigned base=kVigBase+i*kSsppStride;
            if(off==base+kSsppSrc0AddrOff && value!=packed::plane(slot^1U) &&
               value!=trialSurface(slot).pixelIova)return;
            if(off==base+kSsppSrc2AddrOff && value!=oldMeta[i] &&
               value!=trialSurface(slot).flagIova)return;
        }
        reinterpret_cast<volatile uint32_t *>(bus.window->getVirtualAddress())[off/4]=value;
    }
};

// Whitelisted adapter for full-screen 32-bit UBWC 4.0 double-buffered DPU scanout.
struct FullUbwcBus {
    PackedBus &bus;
    uint32_t oldMeta[2]{};
    bool metaSaved=false;
    explicit FullUbwcBus(PackedBus &b):bus(b) {}
    void snapshotOldMeta() {
        if(metaSaved || !bus.window)return;
        for(unsigned i=0;i<2;i++)
            oldMeta[i]=bus.read(GaokunDpuProbe::kVigBase+i*GaokunDpuProbe::kSsppStride+
                                dpu_ubwc_rot::kSsppSrc2AddrOff);
        metaSaved=true;
    }
    static uint64_t us(){return PackedBus::us();}
    static void pause(){PackedBus::pause();}
    static void barrier(){PackedBus::barrier();}
    uint32_t read(unsigned off) const {return bus.read(off);}
    void write(unsigned off,uint32_t value) {
        using namespace GaokunDpuProbe;
        using namespace dpu_ubwc_rot;
        if(!bus.window || !fullUbwcWriteAllowed(off,value))return;
        for(unsigned i=0;i<2;i++) {
            const unsigned base=kVigBase+i*kSsppStride;
            if(off==base+kSsppSrc2AddrOff && value!=oldMeta[i] &&
               value!=fullUbwcSurface(0).flagIova && value!=fullUbwcSurface(1).flagIova)return;
        }
        reinterpret_cast<volatile uint32_t *>(bus.window->getVirtualAddress())[off/4]=value;
    }
};
