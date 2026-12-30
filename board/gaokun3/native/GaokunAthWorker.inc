// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included inside the pinned Gts8WifiStack.cpp platform adapter.
#include "GaokunWifiBoot.h"
extern "C" int nwk_nw_mainline_pending(void);
extern "C" unsigned nw_wifi_gaokun_state(void);
extern "C" int nw_wifi_gaokun_flush(void);
extern "C" int nw_wifi_gaokun_prepare(void);
extern "C" int nw_wifi_gaokun_rollback(void);
extern "C" int nw_wifi_gaokun_parked(void);
extern "C" unsigned nw_wifi_gaokun_pm_status(void);
extern "C" unsigned nw_wifi_gaokun_ipcr(unsigned);
#include "GaokunWifiMsi.h"
#include "GaokunPowerPolicy.h"
extern "C" void gaokun_wifi_power_ready(void);
extern "C" void gaokun_wifi_ps_sync_property(void);
extern "C" void nw_wifi_rx_state(char *, int);
extern "C" bool gaokun_wifi_pm_allowed(void);
extern "C" void gaokun_wifi_pm_lost(void);
extern "C" void gaokun_wifi_request_counts(unsigned *,unsigned *);
extern "C" int gaokun_ath_file(const char *, const uint8_t **, size_t *);
extern "C" bool gaokun_ath_healthy(void);
extern "C" bool gaokun_ath_irq_link(void);
extern "C" bool gaokun_ath_stopping(void);
extern "C" void gaokun_ath_report(unsigned, int, unsigned, unsigned, unsigned, unsigned, unsigned);
extern "C" bool gaokun_ath_bind(const uint8_t *);
extern "C" void gaokun_ath_fail(int);
extern "C" int armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));

static unsigned pciTrial;
#ifdef GAOKUN_WIFI_D3
#include "GaokunWifiD3.h"
extern "C" bool gaokun_ath_cfg_route(void);
struct RadioConfig {
    bool route() const {
        return gCfg && gMsiCap==0x50 && gPcieCap==0x70 && gaokun_ath_cfg_route();
    }
    uint32_t read(unsigned offset) const {
        const auto v=gCfg[offset/4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return v;
    }
    __attribute__((noinline)) void power(unsigned state) const {
        if (state!=0 && state!=3) return;
        gCfg[0x44/4]=state;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void settle() const { IOSleep(20); }
};
static GaokunWifiD3::Transaction pciTransaction{};
static __attribute__((noinline)) bool wifiPowerDown() {
    RadioConfig bus;
    pciTrial=pciTransaction.stop(bus);
    return pciTrial==GaokunWifiD3::Held;
}
static __attribute__((noinline)) bool wifiPowerUp() {
    RadioConfig bus;
    pciTrial=pciTransaction.start(bus);
    return pciTrial!=GaokunWifiD3::DownUnknown && pciTrial!=GaokunWifiD3::UpUnknown &&
        pciTrial!=GaokunWifiD3::LostConfig && pciTrial!=GaokunWifiD3::Held;
}
#endif

struct GaokunRadioCycle {
    bool healthy() const { return gaokun_ath_healthy() && !gaokun_ath_stopping(); }
    bool match(unsigned state,unsigned flags) const {
        nw_wifi_status st{};
        nw_wifi_status_get(&st);
        return st.state==state && nw_wifi_gaokun_state()==flags;
    }
    bool up() const {
        return gaokun_wifi_pm_allowed() && match(NW_STA_UP,7) &&
            !nwk_nw_mainline_pending() && !nw_wifi_control_pending();
    }
    bool off() const { return match(NW_STA_OFF,9); }
    bool idle() const { return match(NW_STA_IDLE,7); }
    bool flush() const { return nw_wifi_gaokun_flush()==0; }
    int prepare() const {
        pciTrial=0;
        const int rc=nw_wifi_gaokun_prepare();
#ifdef GAOKUN_WIFI_D3
        if (!rc && nw_wifi_gaokun_parked() && nw_wifi_gaokun_pm_status()==28 &&
            (!off() || !wifiPowerDown())) return -EIO;
#endif
        return rc;
    }
    bool rollback() const {
#ifdef GAOKUN_WIFI_D3
        if (nw_wifi_gaokun_parked() && nw_wifi_gaokun_pm_status()==28 &&
            (!off() || !wifiPowerUp())) return false;
#endif
        return nw_wifi_gaokun_rollback()==0;
    }
    void settle() const { IOSleep(12); pump(); }
    void power(bool on) const { nw_wifi_power(on); }
    void pump() const { (void)nw_wifi_step(); }
};

// SC8280XP PCIe4 (WCN6855) DesignWare RC internal MSI receiver:
// DBI = 0x30000000, msi0 = GIC_SPI 141 (INTID 32 + 141 = 173, level-high).
constexpr uint64_t kWifiDbi = 0x30000000ULL;
constexpr uint32_t kMsiAddrLo = 0x820, kMsiAddrHi = 0x824, kMsiEnable0 = 0x828, kMsiMask0 = 0x82c, kMsiStatus0 = 0x830, kMsiSpi = 141;
struct MsiWindow { IOMemoryMap *map; volatile uint32_t *va; };
MsiWindow gMsiDbi;
gaokun_wifi_msi::Controller gMsi;
volatile uint32_t gMsiWake;

bool cfgValid(uint32_t off, int size) {
    return (size == 1 || size == 2 || size == 4) && off < 4096 &&
        !(off & (unsigned(size)-1)) && gaokun_ath_healthy();
}
void logLine(int, const char *) {} // no Linux log containing device IDs or keys
void gaokun_wifi_wake_irq() {
    // A worker with an outstanding signal cannot go to sleep before
    // consuming it. Coalesce bursts, but publish all producers' work.
    if (!__atomic_exchange_n(&gMsiWake, 1u, __ATOMIC_ACQ_REL))
        thread_wakeup(event_t(&gMsiWake));
}
void msiDisableDbi() {
    if (gMsiDbi.va && gaokun_ath_irq_link()) {
        gMsiDbi.va[kMsiEnable0 / 4] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
    }
}
void msiMaskSpi() {
    if (armcpu_spi_mask) (void)armcpu_spi_mask(32 + kMsiSpi, true);
}
void msiQuiesce() {
    gMsi.shutdown(gaokun_ath_irq_link, msiDisableDbi, msiMaskSpi, gaokun_wifi_wake_irq);
}
void halt() {
    msiQuiesce();
    gaokun_ath_fail(EIO);
    for (;;) IOSleep(10000);
}
void msiIrq(void *) {
    gMsi.handleIrq(
        []() { return gMsiDbi.va != nullptr && gaokun_ath_irq_link(); },
        []() {
            const uint32_t s = gMsiDbi.va[kMsiStatus0 / 4];
            __asm__ volatile("dsb ld" ::: "memory");
            return s;
        },
        [](uint32_t s) {
            gMsiDbi.va[kMsiStatus0 / 4] = s; // W1C before EOI
            __asm__ volatile("dsb sy" ::: "memory");
        },
        []() { msiDisableDbi(); },
        []() { msiMaskSpi(); },
        []() { gaokun_wifi_wake_irq(); }, gaokun_ath_stopping());
}
int msiAttach() {
    if (!armcpu_spi_attach || !armcpu_spi_mask) return -78;
    if (!gaokun_ath_healthy()) return -EIO;
    if (!gMsiDbi.va) {
        IODeviceMemory *memory = IODeviceMemory::withRange(kWifiDbi, 0x1000);
        gMsiDbi.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (memory) memory->release();
        if (!gMsiDbi.map) return -ENOMEM;
        if (gMsiDbi.map->getPhysicalAddress() != kWifiDbi || gMsiDbi.map->getLength() != 0x1000 ||
            !gMsiDbi.map->getVirtualAddress()) {
            gMsiDbi.map->release();
            gMsiDbi.map = nullptr;
            return -EIO;
        }
        gMsiDbi.va = reinterpret_cast<volatile uint32_t *>(gMsiDbi.map->getVirtualAddress());
    }
    if (!gMsi.beginAttach()) return -EBUSY;
    // Do not touch the receiver if another handler owns this SPI.
    const int rc = armcpu_spi_attach(32 + kMsiSpi, false, msiIrq, nullptr, nullptr, nullptr);
    if (rc) {
        (void)gMsi.finishAttach(rc);
        return rc;
    }
    // Publish Active only after the final enable write. A stop during
    // registration/programming leaves all receiver cleanup to this worker.
    auto cancel = []() {
        (void)gMsi.beginQuiesce();
        gMsi.cleanup(gaokun_ath_irq_link, msiDisableDbi, msiMaskSpi, gaokun_wifi_wake_irq);
        return -EIO;
    };
    if (gMsi.snapshot().state != gaokun_wifi_msi::Attaching || !gaokun_ath_healthy())
        return cancel();
    gMsiDbi.va[kMsiEnable0 / 4] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    gMsiDbi.va[kMsiAddrLo / 4] = uint32_t(gMem.pa);
    gMsiDbi.va[kMsiAddrHi / 4] = uint32_t(gMem.pa >> 32);
    gMsiDbi.va[kMsiMask0 / 4] = 0;
    gMsiDbi.va[kMsiStatus0 / 4] = 0xffffffffu;
    if (gMsi.snapshot().state != gaokun_wifi_msi::Attaching || !gaokun_ath_healthy())
        return cancel();
    gMsiDbi.va[kMsiEnable0 / 4] = 0xffffffffu;
    __asm__ volatile("dsb sy" ::: "memory");
    if (!gMsi.finishAttach(0)) return cancel();
    return 0;
}
void msiWait(unsigned ms) {
    if (__atomic_exchange_n(&gMsiWake, 0u, __ATOMIC_ACQ_REL)) return;
    if (assert_wait_timeout(event_t(&gMsiWake), THREAD_UNINT, ms, NSEC_PER_MSEC) != THREAD_WAITING) return;
    if (__atomic_exchange_n(&gMsiWake, 0u, __ATOMIC_ACQ_REL)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
    // Consume the signal that woke us before the next pump drains pending.
    (void)__atomic_exchange_n(&gMsiWake, 0u, __ATOMIC_ACQ_REL);
}
void poll() {
    if (!gaokun_ath_healthy()) halt();
    const unsigned fbMs = gaokun::power_p0::wifiFallbackMs(gaokun_pm_p0_mask());
    nw_wifi_irq_mode(gMsi.pollIrqMode(nowMs(), fbMs));
    const uint32_t pending = gMsi.takePending();
    if (pending) nw_wifi_irq_pending(pending);
    nw_wifi_poll();
}
