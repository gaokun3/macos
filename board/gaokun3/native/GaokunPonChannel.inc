// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunPonProbe.h"

extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" int armcpu_spi_mask(uint32_t, bool);

// The event address is permanent. No SPMI calls, allocation or logging in IRQ.
static event_t ponEvent() { return reinterpret_cast<event_t>(&gPonCalls); }
static void ponOneShot(void *) {
    if (armcpu_spi_mask(513,true))
        __atomic_store_n(&gPonMaskError,1u,__ATOMIC_RELEASE);
    const bool notify=__atomic_load_n(&gGateResult,__ATOMIC_ACQUIRE)==67u;
    if (!__atomic_fetch_add(&gPonCalls,1u,__ATOMIC_RELEASE) && notify) {
        const int rc=thread_wakeup_one(ponEvent());
        __atomic_store_n(&gPonNotify,rc,__ATOMIC_RELEASE);
    }
}

struct PonChannel {
    bool attached = false;
    IOMemoryMap *pdcMap = nullptr;
    volatile uint32_t *pdcRegs = nullptr;
    IOMemoryMap *map = nullptr;
    volatile uint32_t *regs = nullptr;
    IOMemoryMap *ownerMap = nullptr;
    volatile const uint32_t *owner = nullptr;
    bool uncertain = false;
    unsigned open() {
        using namespace gaokun_spmi;
        if (!gPonRoute.canInspect(g_ponApid,gWakeOwner) || g_ponApid != 389 ||
            gPonRoute.access != 0 || gPonRoute.pending != 0 || !lockEnter()) return PonProbe::Route;
        PonRoute live;
        if (g_arb.ok && g_arb.apids <= 512 && g_arb.version >= kVerV5Min &&
            g_arb.version < kVerV7Min) {
            for (unsigned i=0; i<g_arb.apids; ++i) {
                const uint32_t v = g_arb.core[kApidMapV5/4+i];
                if (((v>>8)&0xfffu)==kPonPpid)
                    live.observe(i,v,g_arb.cnfg[kOwnerV5/4+i]);
            }
        }
        lockLeave();
        if (!live.canInspect(g_ponApid,gWakeOwner)) return PonProbe::Route;
        if (!parentMasked()) return PonProbe::Parent;
        map = mapMmio(0x0c600000ULL + 389ULL*0x10000ULL,0x4000);
        if (!map) return PonProbe::Map;
        regs = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        if (!regs) { close(); return PonProbe::Map; }
        for (unsigned i=0;i<3;++i) __atomic_store_n(&gAccSamples[i],0u,__ATOMIC_RELEASE);
        __atomic_store_n(&gGateResult,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&gPonEarly,-1,__ATOMIC_RELEASE);
        for (auto &v : gPonWaits) __atomic_store_n(&v,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&gPonNotify,-1,__ATOMIC_RELEASE);
        auto *pdc = mapMmio(0x0b220000ULL,0x4000);
        if (!pdc) { close(); return PonProbe::Map; }
        auto *base = reinterpret_cast<volatile const uint32_t *>(pdc->getVirtualAddress());
        if (base) inspectPdc(base);
        pdcMap = pdc;
        pdcRegs = reinterpret_cast<volatile uint32_t *>(pdc->getVirtualAddress());
        if (!base) { close(); return PonProbe::Map; }
        ownerMap = mapMmio(0x0e700000ULL,0x4000);
        if (ownerMap) owner = reinterpret_cast<volatile const uint32_t *>(ownerMap->getVirtualAddress());
        if (!owner) { close(); return PonProbe::Map; }
        sampleOwner(owner,0);
        return 0;
    }
    void close() {
        pdcRegs = nullptr;
        if (pdcMap) pdcMap->release();
        pdcMap = nullptr;
        if (owner) sampleOwner(owner,2);
        owner = nullptr;
        if (ownerMap) ownerMap->release();
        ownerMap = nullptr;
        regs = nullptr;
        map->release();
        map = nullptr;
    }
    bool parentMasked() const {
        return parentState()==0;
    }
    // A registered route is accepted only after this worker acquired it.
    unsigned parentState() const {
        const unsigned lines=armcpu_gaokun_wake_lines();
        if ((lines&0x1608u)!=(attached ? 0x608u : 0x600u)) return 16u;
        return lines&7u;
    }
    unsigned gateRead() const { return regs[0x100/4]; }
    bool parentReady() const {
        return !parentState() && !gateRead() &&
            __atomic_load_n(&gPdcVersion,__ATOMIC_ACQUIRE)==0x020400u &&
            __atomic_load_n(&gPdcType,__ATOMIC_ACQUIRE)==4 &&
            __atomic_load_n(&gAccSamples[0],__ATOMIC_ACQUIRE)==1;
    }
    bool gateReady() const {
        using namespace gaokun_spmi;
        const uint32_t entry = g_arb.core[kApidMapV5/4+389];
        return (entry & 0x010fff00u)==(0x01000000u | (kPonPpid<<8)) &&
               !(g_arb.cnfg[kOwnerV5/4+389]&7u) &&
               owner[389/32]==(1u<<(389%32)) && pending()==kPowerBit && parentReady();
    }
    unsigned irqCount() const { return __atomic_load_n(&gPonCalls,__ATOMIC_ACQUIRE); }
    bool setMasked(bool mask) const {
        const int rc=armcpu_spi_mask(513,mask);
        if (rc && mask) __atomic_store_n(&gPonMaskError,1u,__ATOMIC_RELEASE);
        return rc==0;
    }
    bool configured() const {
        const unsigned lines=armcpu_gaokun_wake_lines();
        // Group may read as zero from the nonsecure view. Verify the priority,
        // level configuration, boot CPU affinity, and installed handler.
        return attached && (lines&0xff5608u)==0xa04608u &&
               !__atomic_load_n(&gPonMaskError,__ATOMIC_ACQUIRE);
    }
    bool attachMasked() {
        if (!parentReady() || pending() || owner[389/32] ||
            __atomic_load_n(&gPdcEnabled,__ATOMIC_ACQUIRE)!=0) return false;
        if (attached) return configured() && !irqCount() && quiet();
        uint32_t rb=0;
        if (armcpu_spi_attach(513,false,ponOneShot,nullptr,&rb,nullptr)) return false;
        attached=true;
        __atomic_store_n(&gPonAttached,1u,__ATOMIC_RELEASE);
        if (!setMasked(true) || (rb&0xff06u)!=0xa000u || !configured() ||
            !parentReady() || pending() || irqCount()) return false;
        uint8_t rt,en,latch;
        return read(0x10,rt) && !(rt&kPowerBit) && read(0x15,en) && !en &&
               read(0x18,latch) && !latch && quiet();
    }
    bool directReady() const {
        using namespace gaokun_spmi;
        if (!configured() || irqCount() || uncertain || !lockEnter()) return false;
        const uint32_t entry=g_arb.core[kApidMapV5/4+389];
        const bool ok=(entry & 0x010fff00u)==(0x01000000u | (kPonPpid<<8)) &&
            !(g_arb.cnfg[kOwnerV5/4+389]&7u) && !owner[389/32] && !pending() && parentReady();
        lockLeave();
        return ok;
    }
    bool directLive() const {
        return configured() && parentState()==1 && gateRead()==1 && !pending();
    }
    void recordGate(unsigned flags) const {
        __atomic_store_n(&gGateResult,flags,__ATOMIC_RELEASE);
    }
    __attribute__((noinline)) void directWrite(unsigned value) {
        // This worker is the only writer and holds the channel mapping.
        gateWrite(value&1u);
    }
    bool deliveryReady() const {
        return configured() && !irqCount() && owner[389/32]==(1u<<(389%32)) &&
               pending()==kPowerBit && gateRead()==1 && parentState()==2;
    }
    void gateWrite(unsigned v) {
        regs[0x100/4]=v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    __attribute__((noinline)) void sampleGate(bool deliver) {
        using namespace gaokun_spmi;
        if (!regs || !owner || uncertain || !lockEnter()) return;
        const unsigned result=ponGateSample(*this,deliver);
        lockLeave();
        __atomic_store_n(&gGateResult,result,__ATOMIC_RELEASE);
    }
    bool gateClosed() const { return !(regs[0x100/4]&1u); }
    unsigned pending() const { return regs[0x104/4]&255u; }
    bool quiet() const {
        return parentMasked() && gateClosed() && !pending();
    }
    // Linux spmi-pmic-arb v5 qpnpint_irq_ack: PIC first, PMIC second.
    // Acknowledge only with ACC_ENABLE closed and an isolated new event.
    __attribute__((noinline)) bool ackPower() {
        using namespace gaokun_spmi;
        if (!regs || !owner || uncertain) return false;
        sampleOwner(owner,1);
        if (!lockEnter()) return false;
        const uint32_t entry = g_arb.core[kApidMapV5/4+389];
        bool allowed = (entry & 0x010fff00u) == (0x01000000u | (kPonPpid<<8)) &&
                       !(g_arb.cnfg[kOwnerV5/4+389]&7u) &&
                       parentMasked() && gateClosed() && pending() == kPowerBit;
        if (allowed) {
            regs[0x108/4] = kPowerBit;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        lockLeave();
        return allowed;
    }
    void recordRecheck() const {
        __atomic_fetch_add(&gPonRechecks,1u,__ATOMIC_RELAXED);
    }
    void settle() const {
        IODelay(10);
    }
    uint64_t time() const {
        uint64_t t;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
        return t;
    }
    bool expired(uint64_t start) const {
        return time() - start >= 180ULL*19200000ULL;
    }
    bool read(uint8_t reg, uint8_t &v) const {
        return !gaokun_spmi::readObs8(g_ponApid,reg,&v);
    }
    // SC8280XP v5 EXT_WRITEL, fixed SID0 PON channel, single data byte.
    // No command may follow an indeterminate write on a busy channel.
    __attribute__((noinline)) unsigned write(unsigned reg) {
        using namespace gaokun_spmi;
        if (reg != 0x14 && reg != 0x15 && reg != 0x16) return 32;
        if (uncertain || !regs || !lockEnter()) return 33;
        const uint32_t entry = g_arb.core[kApidMapV5/4+389];
        if ((entry & 0x010fff00u) != (0x01000000u | (kPonPpid<<8)) ||
            (g_arb.cnfg[kOwnerV5/4+389]&7u)) {
            lockLeave();
            return 34;
        }
        regs[0x10/4] = kPowerBit;
        __asm__ volatile("dsb st" ::: "memory");
        regs[0] = reg << 4;
        __asm__ volatile("dsb sy" ::: "memory");
        unsigned rc = 16;
        for (unsigned t=0; t<1000; ++t) {
            const uint32_t st = regs[0x08/4];
            if (st & 1u) { rc = st & 14u; break; }
            IODelay(1);
        }
        uncertain = (rc == 16);
        lockLeave();
        return rc;
    }
};
static PonChannel gPonChannel;

// Linux routes the PMIC arbiter's level-high SPI 481 via PDC input 1.
// No polarity changes or acknowledgements. Only CPU0 can run here, in
// the interval after the seven CPU_OFF observations and before CPU_ON.
struct GaokunPdcPin {
    static bool change(volatile uint32_t *base, bool arm) {
        if (!base || base[0x1000/4]!=0x020400u || (base[0x114/4]&7u)!=4u) return false;
        constexpr unsigned bit=2u;
        const uint32_t before=base[0x10/4];
        if (bool(before&bit)==arm) return false;
        // Read the live bank on both paths so changes to other lines survive.
        const uint32_t target=before^bit;
        base[0x10/4]=target;
        __asm__ volatile("dsb sy" ::: "memory");
        const uint32_t seen=base[0x10/4];
        if (seen==target) return true;
        if (arm && (seen&bit)) {
            base[0x10/4]=base[0x10/4]&~bit;
            __asm__ volatile("dsb sy" ::: "memory");
            (void)base[0x10/4];
        }
        return false;
    }
};

extern "C" int gaokun_pdc_pin(int arm);
extern "C" int gaokun_pdc_pin(int arm) {
    if (!gPonChannel.attached || !gPonChannel.pdcMap) return 0;
    return GaokunPdcPin::change(gPonChannel.pdcRegs,arm!=0) ? 1 : 0;
}

static PonProbe gPonProbe;
extern "C" int gaokun_nap_timer_returned(void);

struct PonButtonWait {
    bool signaled() const { return gPonChannel.irqCount()!=0; }
    bool beginWait() const {
        return assert_wait_timeout(ponEvent(),THREAD_UNINT,25,kMillisecondScale)==THREAD_WAITING;
    }
    void cancel() const { clear_wait(current_thread(),THREAD_AWAKENED); }
    PonWait block() const {
        const auto result=thread_block(THREAD_CONTINUE_NULL);
        if (result==THREAD_TIMED_OUT) return PonTick;
        return result==THREAD_AWAKENED && signaled() ? PonWoken : PonWaitError;
    }
};
static __attribute__((noinline)) void ponButtonDelay() {
    if ((gPonProbe.get()&255)!=PonProbe::Armed || !gPonProbe.direct) {
        IOSleep(25);
        return;
    }
    PonButtonWait wait;
    const auto result=ponWaitOnce(wait);
    __atomic_fetch_add(&gPonWaits[result],1u,__ATOMIC_RELEASE);
    if (result==PonWaitError) IOSleep(25);
}
