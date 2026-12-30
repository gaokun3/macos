// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sample only on initialization and debounced power transitions.
// No acknowledgement or interrupt mask writes.
static int gWakeOwner = -1;
// PDC pin 1 and the EE0 owner status group containing APID 389.
// Linux qcom-pdc.c and spmi-pmic-arb.c (SC8280XP v5).
static uint32_t gPdcVersion, gAccSamples[3], gGateResult;
static unsigned gPonAttached, gPonCalls, gPonMaskError;
static int gPonEarly=-1;
static unsigned gPonWaits[4];
static int gPonNotify=-1;
static unsigned gPonRechecks;
static int gPdcType=-1, gPdcEnabled=-1;
static __attribute__((noinline)) void inspectPdc(volatile const uint32_t *base) {
    const uint32_t v=base[0x1000/4];
    int type=-1, enabled=-1;
    // Avoid reading a bank on a layout we do not recognize.
    // Linux uses the enable bank below 3.2. Include the observed 2.4.0.
    if (v==0x020400 || (v>=0x020700 && v<0x040000)) {
        const uint32_t cfg=base[0x114/4];
        type=int(cfg&7u);
        enabled=int(v>=0x030200 ? ((cfg>>3)&1u) : ((base[0x10/4]>>1)&1u));
    }
    __atomic_store_n(&gPdcType,type,__ATOMIC_RELEASE);
    __atomic_store_n(&gPdcEnabled,enabled,__ATOMIC_RELEASE);
    __atomic_store_n(&gPdcVersion,v,__ATOMIC_RELEASE);
}
static __attribute__((noinline)) void sampleOwner(volatile const uint32_t *base, unsigned slot) {
    // Zero means no sample. Bit 0 marks a sample, bit 1 is PON and
    // bit 2 notes activity elsewhere in this 32-channel group.
    const uint32_t mask=1u<<(389%32), bits=base[389/32];
    const unsigned value=1u | ((bits&mask)?2u:0u) | ((bits&~mask)?4u:0u);
    __atomic_store_n(&gAccSamples[slot],value,__ATOMIC_RELEASE);
}
static uint32_t gWakeSamples[3], gWakeDown, gWakeUp, gWakeErrors;
// Linux spmi-pmic-arb.c, v5: the highest matching IRQ-owner APID wins.
// Keep write and IRQ ownership separate even when there is only one match.
struct PonRoute {
    unsigned matches = 0, flagged = 0, local = 0;
    int channel = -1, receiver = -1, ee = -1;
    int access = -1, pending = -1;

    void observe(unsigned i, uint32_t entry, uint32_t owner) {
        if (!entry || ((entry >> 8) & 0xfffu) != kPonPpid) return;
        ++matches;
        if ((owner & 7u) == 0) {
            channel = int(i);
            ++local;
        }
        if (entry & (1u << 24)) {
            ++flagged;
            receiver = int(i);
            ee = int(owner & 7u);
        }
    }
    bool canInspect(int apid, int writer) const {
        return writer == 0 && apid >= 0 && apid < 512 && apid == channel &&
               local == 1 && flagged == 1 && receiver == apid && ee == 0;
    }
};

static PonRoute gPonRoute;
static void inspectPonRoute() {
    using namespace gaokun_spmi;
    if (g_ponApid < 0 || !lockEnter()) return;
    PonRoute r;
    if (g_arb.ok && g_arb.apids <= 512 && g_arb.version >= kVerV5Min &&
        g_arb.version < kVerV7Min) {
        for (unsigned i = 0; i < g_arb.apids; ++i) {
            const uint32_t v = g_arb.core[kApidMapV5/4 + i];
            if (((v >> 8) & 0xfffu) == kPonPpid)
                r.observe(i, v, g_arb.cnfg[kOwnerV5/4 + i]);
        }
    }
    lockLeave();
    // sc8280xp.dtsi: chnls at 0xc600000, 512 x 64 KiB. Never touch
    // command or clear registers. Only sample this channel once at boot.
    if (r.canInspect(g_ponApid, gWakeOwner)) {
        const uint64_t base = 0x0c600000ULL + uint64_t(r.channel) * 0x10000ULL;
        auto *map = mapMmio(base, 0x4000);
        if (map) {
            auto *regs = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress());
            if (regs) {
                r.access = int(regs[0x100/4] & 1u);
                r.pending = int(regs[0x104/4] & 0xffu);
            }
            map->release();
        }
    }
    gPonRoute = r;
}

static void recordWake(unsigned slot) {
    if (slot == 0) inspectPonRoute();
    uint32_t bits = 0;
    // Linux spmi-pmic-arb: RT, edge type, high/low polarity, enable, latch.
    constexpr uint8_t reg[] = {0x10, 0x11, 0x12, 0x13, 0x15, 0x18};
    if (g_ponApid >= 0) {
        for (unsigned i = 0; i < 6; ++i) {
            uint8_t v = 0;
            if (gaokun_spmi::readObs8(g_ponApid, reg[i], &v) != 0) {
                __atomic_fetch_add(&gWakeErrors, 1u, __ATOMIC_RELAXED);
                break;
            }
            bits |= 1u << (i+6);
            if (v & kPowerBit) bits |= 1u << i;
        }
    }
    bits |= (armcpu_gaokun_wake_lines() & 4095u) << 12;
    __atomic_store_n(&gWakeSamples[slot], bits | (1u << 31), __ATOMIC_RELEASE);
    if (slot == 1) __atomic_fetch_add(&gWakeDown, 1u, __ATOMIC_RELEASE);
    if (slot == 2) __atomic_fetch_add(&gWakeUp, 1u, __ATOMIC_RELEASE);
}

static int wakeRead(char *s, size_t n) {
    const uint32_t boot = __atomic_load_n(&gWakeSamples[0], __ATOMIC_ACQUIRE);
    if (!boot) return 0;
    const uint32_t lines = armcpu_gaokun_wake_lines();
    const int len = snprintf(s,n,
        "v=2 apid=%d owner=%d down=%u up=%u errors=%u boot=%u press=%u release=%u gic=%u"
        " matches=%u local=%u flags=%u rx=%d ee=%d access=%d pending=%d"
        " pdc=%u type=%d enabled=%d acc0=%u acc1=%u acc2=%u"
        " edge=%u group=%u bootcpu=%u prio=%u gate=%u handler=%u calls=%u maskerr=%u early=%d ticks=%u woke=%u raced=%u waiterr=%u notify=%d rechecks=%u",
        g_ponApid, gWakeOwner, __atomic_load_n(&gWakeDown, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gWakeUp, __ATOMIC_ACQUIRE), __atomic_load_n(&gWakeErrors, __ATOMIC_ACQUIRE),
        boot, __atomic_load_n(&gWakeSamples[1], __ATOMIC_ACQUIRE),
        __atomic_load_n(&gWakeSamples[2], __ATOMIC_ACQUIRE), lines & 4095u,
        gPonRoute.matches, gPonRoute.local, gPonRoute.flagged, gPonRoute.receiver,
        gPonRoute.ee, gPonRoute.access, gPonRoute.pending,
        __atomic_load_n(&gPdcVersion,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPdcType,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPdcEnabled,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gAccSamples[0],__ATOMIC_ACQUIRE),
        __atomic_load_n(&gAccSamples[1],__ATOMIC_ACQUIRE),
        __atomic_load_n(&gAccSamples[2],__ATOMIC_ACQUIRE),
        (lines>>12)&1u, (lines>>13)&1u, (lines>>14)&1u, (lines>>16)&255u,
        __atomic_load_n(&gGateResult,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonAttached,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonCalls,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonMaskError,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonEarly,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonWaits[0],__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonWaits[1],__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonWaits[2],__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonWaits[3],__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonNotify,__ATOMIC_ACQUIRE),
        __atomic_load_n(&gPonRechecks,__ATOMIC_RELAXED));
    return len > 0 && size_t(len) < n ? len+1 : 0;
}
