// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiMhiTransport.h: retained WCN6855 MHI/IPCR transport (host-testable).
//
// Grounded in:
//   .local/refs/WCN6855-macOS/wifi/qwz/if_qwz_pci.c (event/channel rings, START_CHAN, IPCR 20/21)
//   .local/refs/gaokun3-linux/drivers/net/wireless/ath/ath11k/mhi.c (QCA6390 channel/event config)
//   .local/refs/gaokun3-linux/net/qrtr/mhi.c (8 KiB RX buffers, one EOT per QRTR frame)
//   .local/refs/gaokun3-linux/drivers/bus/mhi/host/init.c (context field layout)
//   .local/refs/gaokun3-linux/drivers/bus/mhi/host/main.c (ring pointer conventions)
//
// Pointer convention follows upstream Linux MHI: event ctxt rp == device write
// index, ctxt wp == LAST host-released slot (initially count-1 = base+len-16,
// per pm.c mhi_pm_por_reset, both in the context and in the first ERDB); after
// recycling event slot k the published wp is that slot k. Channel TRE/wp and
// command ctxt wp are the NEXT write index and are what the doorbell receives
// after publishing a new producer position.
//
// Not here: a real GIC/ITS MSI handler. MSI writes land in the audited sink page;
// the owner observes them and services event rings. Every buffer is inside the
// one SMMU region already owned by W3; this class never frees descriptors or
// detaches the SMMU. A protocol fault halts new submissions and keeps ownership.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::wifi::transport {

// Offsets relative to the retained transport DMA region's IOVA base. The first
// 8 KiB contains shared contexts. This area is separate from the W3 boot image.
constexpr uint32_t kChannelCtxtOff = 0x0000U;
constexpr uint32_t kChannels = 128U;
constexpr uint32_t kChannelCtxtBytes = 44U;
constexpr uint32_t kEventCtxtOff = 0x1800U;
constexpr uint32_t kEventCtxtBytes = 44U;
constexpr uint32_t kCommandCtxtOff = 0x1900U;
constexpr uint32_t kCommandCtxtBytes = 44U;
constexpr uint32_t kCommandRingOff = 0x2000U;
constexpr uint32_t kCommandElements = 128U;
constexpr uint32_t kCommandRingBytes = kCommandElements * 16U;
constexpr uint32_t kEvents = 2U;
constexpr uint32_t kEventOff[kEvents] = {0x3000U, 0x4000U};
constexpr uint32_t kEventCount[kEvents] = {32U, 256U};
constexpr uint32_t kEventIrq[kEvents] = {1U, 2U};
constexpr uint32_t kEventIntmod[kEvents] = {0U, 1U};
constexpr uint32_t kIpcrTxRingOff = 0x7000U;
constexpr uint32_t kIpcrRxRingOff = 0x7400U;
constexpr uint32_t kIpcrElements = 64U;
// Linux get_nr_avail_ring_elements keeps one TRE slot empty to tell a full
// ring from an empty one; at most 63 TX/RX descriptors are in flight.
constexpr uint32_t kIpcrUsable = kIpcrElements - 1U;
constexpr uint32_t kIpcrRingBytes = kIpcrElements * 16U;
constexpr uint32_t kIpcrBufferBytes = 8192U;
constexpr uint32_t kIpcrTxDataOff = 0x8000U;
constexpr uint32_t kIpcrRxDataOff = 0x88000U;
constexpr uint32_t kControlBytes = 0x108000U;
constexpr uint32_t kControlPages = kControlBytes / 4096U;
constexpr uint32_t kChanIpcrOut = 20U;
constexpr uint32_t kChanIpcrIn = 21U;

static_assert(kEventOff[0] % (kEventCount[0] * 16U) == 0U, "ER0 aligned to its size");
static_assert(kEventOff[1] % (kEventCount[1] * 16U) == 0U, "ER1 aligned to its size");
static_assert(kCommandRingOff % kCommandRingBytes == 0U, "command ring aligned to its size");
static_assert(kIpcrTxRingOff % kIpcrRingBytes == 0U && kIpcrRxRingOff % kIpcrRingBytes == 0U, "IPCR rings aligned");
static_assert(kIpcrTxDataOff >= kIpcrRxRingOff + kIpcrRingBytes, "TX data after rings");
static_assert(kIpcrRxDataOff >= kIpcrTxDataOff + kIpcrElements * kIpcrBufferBytes, "RX data after TX data");
static_assert(kIpcrRxDataOff + kIpcrElements * kIpcrBufferBytes == kControlBytes, "control ends at RX data end");
static_assert(kControlPages == 264U && (16U + 1218U + kControlPages) <= 2560U, "control + audited image fit kMaxBuffers");

constexpr uint32_t kMhiCcabap = 0x58U;
constexpr uint32_t kMhiEcabap = 0x60U;
constexpr uint32_t kMhiCrcbap = 0x68U;
constexpr uint32_t kMhiCrdb = 0x70U;
constexpr uint32_t kMhiCfg = 0x10U;
constexpr uint32_t kMhiChdbOff = 0x18U;
constexpr uint32_t kMhiErdbOff = 0x20U;
constexpr uint32_t kMhiCtrlBase = 0x80U;
constexpr uint32_t kMhiCtrlLimit = 0x88U;
constexpr uint32_t kMhiDataBase = 0x98U;
constexpr uint32_t kMhiDataLimit = 0xA0U;
constexpr uint32_t kMhiBarBytes = 0x100000U;
constexpr uint32_t kChanEnable = 0x201U; // ENABLED, brstmode disabled
constexpr uint32_t kChanDisabled = 0x200U;
constexpr uint32_t kChanOut = 1U;
constexpr uint32_t kChanIn = 2U;
constexpr uint32_t kCmdStartChan = 18U;
constexpr uint32_t kEventStateChange = 0x20U;
constexpr uint32_t kEventCmdComplete = 0x21U;
constexpr uint32_t kEventTx = 0x22U;
constexpr uint32_t kEventEe = 0x40U;
constexpr uint32_t kEvEot = 2U;
constexpr uint32_t kEvSuccess = 1U;
constexpr uint32_t kTreXfer = 2U << 16;
constexpr uint32_t kTreIeot = 1U << 9;
constexpr uint32_t kTreBei = 1U << 10;

// Reject zero, misaligned and wrapping BAR offsets before any doorbell.
inline bool validDoorbells(uint32_t off, unsigned count) {
    return off >= 0x100U && !(off & 7U) && count <= kChannels && off <= 0x80000U - 8U * count;
}

inline uint32_t ld32(const uint8_t *p) {
    uint32_t value;
    __builtin_memcpy(&value,p,4);
    return value; // little-endian host and arm64e target
}
inline uint64_t ld64(const uint8_t *p) {
    const auto lo=ld32(p);
    __atomic_signal_fence(__ATOMIC_ACQUIRE);
    return uint64_t(lo) | (uint64_t(ld32(p+4))<<32);
}
inline void st32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
inline void st64(uint8_t *p, uint64_t v) {
    st32(p+4,uint32_t(v >> 32));
    __atomic_signal_fence(__ATOMIC_RELEASE);
    st32(p,uint32_t(v));
}

// Faults stop new submissions. They are diagnostic codes, not errno values.
enum Fault : uint32_t {
    kOk = 0,
    kBadBarOffset = 1,
    kBadEventPointer = 2,
    kEventOverflow = 3,
    kCommandFailed = 4,
    kCommandUnexpected = 5,
    kCommandOverflow = 6,
    kTxFull = 7,
    kTxInvalid = 8,
    kTxBadEvent = 9,
    kRxBadEvent = 10,
    kMhiNotRunning = 11,
    kChannelNotStarted = 12,
    kTimeout = 13,
    kLinkLost = 14,
    kUnexpectedEvent = 15,
};

struct Stats {
    uint32_t event[2] = {};       // elements consumed per event ring
    uint32_t eventAcks[2] = {};   // release doorbells per event ring
    uint32_t stateEvents = 0, eeEvents = 0, unknownEvents = 0;
    uint32_t cmdSubmitted = 0, cmdOk = 0, cmdErrors = 0;
    uint32_t txSubmitted = 0, txCompleted = 0, txErrors = 0, txOtherChannels = 0;
    uint32_t rxPosted = 0, rxCompleted = 0, rxBytes = 0, rxBad = 0;
    uint32_t halts = 0;           // number of transitions into halted state
};

struct RxSink {
    virtual void onRx(const uint8_t *data, uint32_t len) = 0;
protected:
    ~RxSink() = default;
};

// Bar concept: uint32_t read(off); void write(off,val); void doorbell(off,uint64_t);
// void clean(void *va, size_t bytes) (clean+invalidate host cache lines).
template <class Bar>
class Controller {
public:
    Controller() = default;

    void init(Bar *bar, uint8_t *dma, uint64_t iova) {
        bar_ = bar; dma_ = dma; iova_ = iova; resetState();
    }
    void rebind(Bar *bar) { bar_ = bar; }

    void resetState() {
        memset(&stats_, 0, sizeof(stats_));
        halted_ = false; fault_ = kOk; busy_ = false;
        for (unsigned r = 0; r < kEvents; ++r) {
            erRp_[r] = 0U;
            // Linux pm.c mhi_pm_por_reset() initialises a software event ring's
            // wp to the last slot (base + len - 16) before the first ERDB.
            erWp_[r] = kEventCount[r] - 1U;
        }
        cmdWp_ = 0U; cmdPending_ = false; cmdSlot_ = 0U; cmdChan_ = 0U;
        txRp_ = 0U; txWp_ = 0U; txInFlight_ = 0U;
        rxRp_ = 0U; rxWp_ = 0U; startedOut_ = false; startedIn_ = false; rxPosted_ = false;
        for (uint32_t i = 0; i < kIpcrElements; ++i) rxBufOfSlot[i] = i;
    }

    const Stats &stats() const { return stats_; }
    bool halted() const { return halted_; }
    bool busy() const { return busy_; } // inside service()/a transport call or sink callback
    Fault fault() const { return fault_; }
    bool cmdPending() const { return cmdPending_; }
    bool startedOut() const { return startedOut_; }
    bool startedIn() const { return startedIn_; }
    bool rxPosted() const { return rxPosted_; }
    uint32_t txInFlight() const { return txInFlight_; }
    uint32_t erRp(unsigned r) const { return erRp_[r]; }
    uint32_t erWp(unsigned r) const { return erWp_[r]; }

    // Program channel, event and command contexts before the device enters M0.
    // Only host-owned MHI registers are touched. The caller cleans the whole
    // DMA region afterwards; no firmware/MSI/vector memory is modified here.
    bool prepare(Bar &bar, bool preload=false) {
        if (!bar_ || !dma_ || halted_ || busy_ || cmdPending_ || startedOut_ ||
            startedIn_ || txInFlight_ || rxPosted_) return false;
        for (uint32_t ch = 0; ch < kChannels; ++ch) {
            uint8_t *c = chCtxt(ch);
            st32(c + 0U, kChanDisabled);
            st32(c + 4U, 0U);
            st32(c + 8U, 0U);
            st64(c + 12U, 0ULL); st64(c + 20U, 0ULL);
            st64(c + 28U, 0ULL); st64(c + 36U, 0ULL);
        }
        st32(chCtxt(kChanIpcrOut) + 4U, kChanOut);
        st32(chCtxt(kChanIpcrOut) + 8U, 1U);
        st32(chCtxt(kChanIpcrIn) + 4U, kChanIn);
        st32(chCtxt(kChanIpcrIn) + 8U, 1U);
        for (unsigned r = 0; r < kEvents; ++r) {
            const uint32_t at = kEventCtxtOff + r * kEventCtxtBytes;
            const uint64_t base = iova_ + kEventOff[r];
            const uint64_t len = uint64_t(kEventCount[r]) * 16U;
            st32(dma_ + at + 0U, kEventIntmod[r] << 16);
            st32(dma_ + at + 4U, 1U); // MHI_ER_TYPE_VALID
            st32(dma_ + at + 8U, kEventIrq[r]);
            st64(dma_ + at + 12U, base);
            st64(dma_ + at + 20U, len);
            // Linux init.c sets both to rbase, then pm.c mhi_pm_por_reset()
            // moves the software/host event wp to the last slot before M0.
            st64(dma_ + at + 28U, base); // rp: device write index (empty = rp)
            st64(dma_ + at + 36U, base + len - 16U); // wp: last released slot
            erRp_[r] = 0U; erWp_[r] = kEventCount[r] - 1U;
        }
        const uint64_t cmdBase = iova_ + kCommandRingOff;
        const uint32_t c = kCommandCtxtOff;
        st32(dma_ + c + 0U, 0U); st32(dma_ + c + 4U, 0U); st32(dma_ + c + 8U, 0U);
        st64(dma_ + c + 12U, cmdBase);
        st64(dma_ + c + 20U, kCommandRingBytes);
        st64(dma_ + c + 28U, cmdBase);
        st64(dma_ + c + 36U, cmdBase);
        bar.clean(dma_, kIpcrTxRingOff);
        bar.write64(kMhiCcabap, iova_ + kChannelCtxtOff);
        bar.write64(kMhiEcabap, iova_ + kEventCtxtOff);
        bar.write64(kMhiCrcbap, iova_ + kCommandCtxtOff);
        bar.write64(kMhiCtrlBase, 0ULL); bar.write64(kMhiCtrlLimit, 0xFFFFFFFFULL);
        bar.write64(kMhiDataBase, 0ULL); bar.write64(kMhiDataLimit, 0xFFFFFFFFULL);
        // gts8wifi programs the layout before BHI and again at READY.
        // PBL may not yet provide working doorbell offsets. Only READY
        // publishes ER write indices to hardware, never an old/W3 cursor.
        if(preload)return true;
        const uint32_t cfg = bar.read(kMhiCfg);
        if(cfg==UINT32_MAX) {halt(kBadBarOffset);return false;}
        bar.write(kMhiCfg, (cfg & ~0xFFFF0000U) | (kEvents << 16));
        const uint32_t erdb = bar.read(kMhiErdbOff);
        if (!validDoorbells(erdb,kEvents)) { halt(kBadBarOffset); return false; }
        // Linux mhi_init_mmio initially writes er_ctxt rp = wp = rbase, then
        // pm.c mhi_pm_por_reset() publishes the last slot (base + len - 16)
        // as wp and rings ERDB with it before M0. Publishing rbase here would
        // make the hardware consider the ring full and desynchronise every
        // subsequent recycled wp by one element.
        for (unsigned r = 0; r < kEvents; ++r)
            bar.doorbell(erdb + 8U * r, iova_ + kEventOff[r] + uint64_t(kEventCount[r]) * 16U - 16U);
        return true;
    }

    // Classify and release all events the device has published. Returns the
    // number of ring elements consumed. On any fault the controller latches
    // halted_ and publishes no further channel/command doorbells.
    uint32_t service(Bar &bar, RxSink *sink) {
        if (!bar_ || !dma_ || halted_ || busy_) return 0U;
        busy_ = true;
        const uint32_t erdb = bar.read(kMhiErdbOff);
        if (!validDoorbells(erdb,kEvents)) {
            halt(kBadBarOffset);
            busy_ = false; // an early return must not leave the controller permanently busy
            return 0U;
        }
        uint32_t consumed = 0U;
        for (unsigned r = 0; r < kEvents && !halted_; ++r) {
            const uint32_t consumedBefore = consumed;
            const uint32_t at = kEventCtxtOff + r * kEventCtxtBytes;
            const uint64_t base = iova_ + kEventOff[r];
            const uint64_t len = uint64_t(kEventCount[r]) * 16U;
            // Invalidate the host view of this event context before reading rp.
            bar.clean(dma_ + at, kEventCtxtBytes);
            // 44-byte slots can split a 64-bit field across a cache line.
            // All ring addresses are below 4 GiB. Read a single aligned
            // low word and require a zero high word before consuming TREs.
            const uint64_t seen = ld64(dma_ + at + 28U);
            const uint32_t target = seen >= base && seen < base + len && ((seen - base) & 15U) == 0U
                                 ? uint32_t((seen - base) / 16U) : 0xFFFFFFFFU;
            if (target == 0xFFFFFFFFU) { halt(kBadEventPointer); break; }
            uint32_t budget = totalEventsPending(r, target);
            if (budget > kEventCount[r]) { halt(kEventOverflow); break; }
            while (budget--) {
                const uint32_t slot = kEventOff[r] + erRp_[r] * 16U;
                bar.clean(dma_ + slot, 16U);
                const uint32_t tre0 = ld32(dma_ + slot + 8U);
                const uint32_t tre1 = ld32(dma_ + slot + 12U);
                // Release this event slot exactly once (Linux mhi_recycle_ev_ring_element).
                erRp_[r] = (erRp_[r] + 1U) % kEventCount[r];
                erWp_[r] = (erWp_[r] + 1U) % kEventCount[r];
                ++stats_.event[r]; ++consumed;
                dispatch(r, ld64(dma_ + slot), tre0, tre1, bar, sink);
                if (halted_) break;
            }
            if (halted_) break;
            if (consumed == consumedBefore) continue;
            // Publish ctxt.wp after releasing consumed elements. erWp_ is the
            // last slot released (Linux mhi_recycle_ev_ring_element): start at
            // count-1, so after releasing slot 0 the published wp is slot 0.
            st64(dma_ + at + 36U, base + uint64_t(erWp_[r]) * 16U);
            bar.clean(dma_ + at, kEventCtxtBytes);
            bar.doorbell(erdb + 8U * r, base + uint64_t(erWp_[r]) * 16U);
            ++stats_.eventAcks[r];
        }
        busy_ = false;
        return consumed;
    }

    // Send START_CHAN on the primary command ring. Completion is observed by
    // service(). One command in flight; no retry or replay is performed.
    bool sendStart(uint32_t chan) {
        if (!bar_ || !dma_ || halted_ || busy_ || cmdPending_) return false;
        Bar &bar = *bar_;
        if (chan != kChanIpcrOut && chan != kChanIpcrIn) { halt(kCommandUnexpected); return false; }
        if (chan == kChanIpcrOut && startedOut_) return true;
        if (chan == kChanIpcrIn && startedIn_) return true;
        const uint32_t ch = chCtxtOff(chan);
        const uint32_t ring = chan == kChanIpcrOut ? kIpcrTxRingOff : kIpcrRxRingOff;
        const uint64_t rbase = iova_ + ring;
        st64(dma_ + ch + 12U, rbase);
        st64(dma_ + ch + 20U, kIpcrRingBytes);
        st64(dma_ + ch + 28U, rbase);
        st64(dma_ + ch + 36U, rbase);
        st32(dma_ + ch + 0U, kChanEnable);
        bar.clean(dma_ + ch, kChannelCtxtBytes);
        const uint32_t slot = cmdWp_;
        uint8_t *e = dma_ + kCommandRingOff + slot * 16U;
        st64(e + 0U, 0ULL);
        st32(e + 8U, 0U);
        st32(e + 12U, ((chan & 0xFFU) << 24) | ((kCmdStartChan & 0xFFU) << 16));
        bar.clean(e, 16U);
        cmdWp_ = (cmdWp_ + 1U) % kCommandElements;
        st64(dma_ + kCommandCtxtOff + 36U, iova_ + kCommandRingOff + uint64_t(cmdWp_) * 16U);
        bar.clean(dma_ + kCommandCtxtOff, kCommandCtxtBytes);
        cmdSlot_ = slot; cmdChan_ = chan; cmdPending_ = true;
        ++stats_.cmdSubmitted;
        bar.doorbell(kMhiCrdb, iova_ + kCommandRingOff + uint64_t(cmdWp_) * 16U);
        return true;
    }

    // Queue one frame on IPCR outbound (channel 20). The whole QRTR message
    // must be <= one 8 KiB MHI buffer. Caller never reuses a returned slot.
    bool sendFrame(const uint8_t *bytes, uint32_t len) {
        if (halted_ || busy_ || !bar_ || !dma_) return false;
        if (!startedOut_ || !startedIn_ || !rxPosted_ || cmdPending_) return false;
        if (!bytes || len == 0U || len > kIpcrBufferBytes) return false;
        if (txInFlight_ >= kIpcrUsable) return false;
        const uint32_t chdb = bar_->read(kMhiChdbOff);
        if (!validDoorbells(chdb,kChannels)) { halt(kBadBarOffset); return false; }
        const uint32_t slot = txWp_;
        uint8_t *buf = dma_ + kIpcrTxDataOff + uint64_t(slot) * kIpcrBufferBytes;
        memcpy(buf, bytes, len);
        bar_->clean(buf, len);
        uint8_t *e = dma_ + kIpcrTxRingOff + slot * 16U;
        st64(e + 0U, iova_ + kIpcrTxDataOff + uint64_t(slot) * kIpcrBufferBytes);
        st32(e + 8U, len & 0xFFFFU);
        st32(e + 12U, kTreXfer | kTreIeot);
        bar_->clean(e, 16U);
        txWp_ = (txWp_ + 1U) % kIpcrElements;
        st64(chCtxt(kChanIpcrOut) + 36U, iova_ + kIpcrTxRingOff + uint64_t(txWp_) * 16U);
        bar_->clean(dma_ + chCtxtOff(kChanIpcrOut), kChannelCtxtBytes);
        ++txInFlight_; ++stats_.txSubmitted;
        bar_->doorbell(chdb + 8U * kChanIpcrOut,
                       iova_ + kIpcrTxRingOff + uint64_t(txWp_) * 16U);
        return true;
    }

    // Called only after START_CHAN(21) completed on ER0. Posts the entire RX
    // ring (63 of 64 x 8192-byte buffers) then rings the channel doorbell once with
    // the next producer index (Linux mhi_queue_buf batches + mhi_ring_chan_db).
    bool postRx() {
        if (!bar_ || !dma_ || halted_ || busy_) return false;
        if (!startedIn_) return false;
        if (rxPosted_) return true;
        const uint32_t chdb = bar_->read(kMhiChdbOff);
        if (!validDoorbells(chdb,kChannels)) { halt(kBadBarOffset); return false; }
        for (uint32_t i = 0; i < kIpcrElements; ++i) rxBufOfSlot[i] = i;
        for (uint32_t i = 0; i < kIpcrUsable; ++i) {
            uint8_t *e = dma_ + kIpcrRxRingOff + i * 16U;
            st64(e + 0U, iova_ + kIpcrRxDataOff + uint64_t(i) * kIpcrBufferBytes);
            st32(e + 8U, kIpcrBufferBytes);
            st32(e + 12U, kTreXfer | kTreIeot | kTreBei);
        }
        bar_->clean(dma_ + kIpcrRxRingOff, kIpcrRingBytes);
        rxRp_ = 0U; rxWp_ = kIpcrUsable; rxPosted_ = true; // slot 63 stays empty; next producer index is 63
        st64(chCtxt(kChanIpcrIn) + 36U, iova_ + kIpcrRxRingOff + uint64_t(rxWp_) * 16U);
        bar_->clean(dma_ + chCtxtOff(kChanIpcrIn), kChannelCtxtBytes);
        ++stats_.rxPosted;
        bar_->doorbell(chdb + 8U * kChanIpcrIn,
                       iova_ + kIpcrRxRingOff + uint64_t(rxWp_) * 16U);
        return true;
    }

    Fault faultCode() const { return fault_; }
    // Owner-side quarantine: stop all new doorbells but keep ring/buffer state.
    void quarantine(Fault f) { if (!halted_) { halted_ = true; fault_ = f; ++stats_.halts; } }

private:
    uint32_t chCtxtOff(uint32_t chan) const { return kChannelCtxtOff + chan * kChannelCtxtBytes; }
    uint8_t *chCtxt(uint32_t chan) { return dma_ + chCtxtOff(chan); }
    uint32_t totalEventsPending(unsigned r, uint32_t target) const {
        return (target + kEventCount[r] - erRp_[r]) % kEventCount[r];
    }
    void halt(Fault f) {
        if (!halted_) { halted_ = true; fault_ = f; ++stats_.halts; }
    }

    void completeCommand(uint64_t ptr, uint32_t tre0, uint32_t tre1) {
        const uint64_t base = iova_ + kCommandRingOff;
        const uint32_t code = (tre0 >> 24) & 0xFFU;
        (void)tre1; // Linux ignores the event CHID for command completions.
        if (!cmdPending_ || ptr < base || ptr >= base + kCommandRingBytes || ((ptr - base) & 15U) != 0U) {
            halt(kCommandUnexpected); return;
        }
        const uint32_t idx = uint32_t((ptr - base) / 16U);
        if (idx != cmdSlot_) { halt(kCommandUnexpected); return; }
        // The event is only a hint; the submitted command TRE is authoritative
        // for the channel id (Linux mhi_process_cmd_completion).
        bar_->clean(dma_ + kCommandRingOff + idx * 16U, 16U);
        const uint32_t cmdCh = (ld32(dma_ + kCommandRingOff + idx * 16U + 12U) >> 24) & 0xFFU;
        cmdPending_ = false;
        if (code != kEvSuccess || cmdCh != cmdChan_) {
            ++stats_.cmdErrors; halt(kCommandFailed); return;
        }
        ++stats_.cmdOk;
        if (cmdChan_ == kChanIpcrOut) startedOut_ = true;
        else if (cmdChan_ == kChanIpcrIn) startedIn_ = true;
    }

    void completeTx(uint32_t chid, uint32_t code, uint32_t evlen, uint64_t ptr, RxSink *sink) {
        if (code != kEvEot) { ++stats_.txErrors; halt(kTxBadEvent); return; }
        if (chid != kChanIpcrOut && chid != kChanIpcrIn) { ++stats_.unknownEvents; halt(kUnexpectedEvent); return; }
        const uint64_t base = iova_ + (chid == kChanIpcrOut ? kIpcrTxRingOff : kIpcrRxRingOff);
        if (ptr < base || ptr >= base + kIpcrRingBytes || ((ptr - base) & 15U) != 0U) {
            if (chid == kChanIpcrIn) ++stats_.rxBad; else ++stats_.txErrors;
            halt(chid == kChanIpcrOut ? kTxBadEvent : kRxBadEvent); return;
        }
        const uint32_t last = uint32_t((ptr - base) / 16U);
        if (chid == kChanIpcrOut) {
            if (txInFlight_ == 0U || txInFlight_ > kIpcrUsable) { ++stats_.txErrors; halt(kTxBadEvent); return; }
            // The event names the last TRE of a completed prefix. That prefix
            // must be within the currently outstanding span (Linux parse_xfer_event).
            const uint32_t span = (last + kIpcrElements - txRp_) % kIpcrElements + 1U;
            if (span > txInFlight_) { ++stats_.txErrors; halt(kTxBadEvent); return; }
            const uint32_t next = (last + 1U) % kIpcrElements;
            txInFlight_ -= span; stats_.txCompleted += span; txRp_ = next;
            (void)evlen;
            return;
        }
        // Inbound: Linux walks from tre ring rp to the event pointer inclusive.
        const uint32_t posted = (rxWp_ + kIpcrElements - rxRp_) % kIpcrElements;
        const uint32_t span = (last + kIpcrElements - rxRp_) % kIpcrElements + 1U;
        if (!rxPosted_ || posted != kIpcrUsable || span > posted) { ++stats_.rxBad; halt(kRxBadEvent); return; }
        // For every descriptor except the last, the completion length is the
        // originally posted buffer length; the last uses the event's length.
        // TRE slots and buffers are independent pools (Linux buf_ring/tre_ring).
        uint32_t freedBuffer[kIpcrElements];
        for (uint32_t n = 0U; n < span; ++n) {
            const uint32_t i = rxRp_;
            const uint32_t bufIndex = rxBufOfSlot[i];
            if (bufIndex >= kIpcrElements) { ++stats_.rxBad; halt(kRxBadEvent); return; }
            uint32_t len = (i == last) ? evlen : kIpcrBufferBytes;
            if (len > kIpcrBufferBytes) { ++stats_.rxBad; halt(kRxBadEvent); return; }
            const uint8_t *buf = dma_ + kIpcrRxDataOff + uint64_t(bufIndex) * kIpcrBufferBytes;
            if (len != 0U) { bar_->clean(const_cast<uint8_t *>(buf), len); }
            rxRp_ = (rxRp_ + 1U) % kIpcrElements;
            freedBuffer[n] = bufIndex;
            if (len != 0U) {
                if (sink) sink->onRx(buf, len);
                ++stats_.rxCompleted; stats_.rxBytes += len;
            }
            if (halted_) return;
        }
        // Re-post the freed buffers into the producer slots starting at the old
        // wp (Linux mhi_queue_buf writes tre_ring->wp and advances wp).
        for (uint32_t n = 0U; n < span; ++n) {
            const uint32_t dest = (rxWp_ + n) % kIpcrElements;
            const uint32_t bufIndex = freedBuffer[n];
            uint8_t *e = dma_ + kIpcrRxRingOff + dest * 16U;
            st64(e + 0U, iova_ + kIpcrRxDataOff + uint64_t(bufIndex) * kIpcrBufferBytes);
            st32(e + 8U, kIpcrBufferBytes);
            st32(e + 12U, kTreXfer | kTreIeot | kTreBei);
            bar_->clean(e, 16U);
            rxBufOfSlot[dest] = bufIndex;
        }
        rxWp_ = (rxWp_ + span) % kIpcrElements;
        st64(chCtxt(kChanIpcrIn) + 36U, iova_ + kIpcrRxRingOff + uint64_t(rxWp_) * 16U);
        bar_->clean(dma_ + chCtxtOff(kChanIpcrIn), kChannelCtxtBytes);
        const uint32_t chdb = bar_->read(kMhiChdbOff);
        if (!validDoorbells(chdb,kChannels)) { halt(kBadBarOffset); return; }
        bar_->doorbell(chdb + 8U * kChanIpcrIn,
                       iova_ + kIpcrRxRingOff + uint64_t(rxWp_) * 16U);
    }

    void dispatch(unsigned r, uint64_t ptr, uint32_t tre0, uint32_t tre1, Bar &bar, RxSink *sink) {
        (void)bar;
        const uint32_t code = (tre0 >> 24) & 0xFFU;
        const uint32_t len = tre0 & 0xFFFFU;
        const uint32_t type = (tre1 >> 16) & 0xFFU;
        const uint32_t chid = (tre1 >> 24) & 0xFFU;
        if (type == kEventStateChange) {
            if(code==0xffU)halt(kMhiNotRunning); // MHI_STATE_SYS_ERR
            ++stats_.stateEvents; return;
        }
        if (type == kEventEe) {
            if(code==3U)halt(kMhiNotRunning); // MHI_EE_RDDM
            ++stats_.eeEvents; return;
        }
        if (type == kEventCmdComplete) {
            if (r != 0U) { halt(kCommandUnexpected); return; }
            completeCommand(ptr, tre0, tre1); return;
        }
        if (type == kEventTx) {
            if (r != 1U || (chid != kChanIpcrOut && chid != kChanIpcrIn)) {
                ++stats_.unknownEvents; halt(kUnexpectedEvent); return;
            }
            completeTx(chid, code, len, ptr, sink); return;
        }
        // EOB/OVERFLOW/DB_MODE/OOB/BAD_TRE/UNDEF or any other event is not part
        // of this single-TRE IPCR contract: stop rather than guess a release.
        ++stats_.unknownEvents;
        halt(kUnexpectedEvent);
    }

    Bar *bar_ = nullptr;
    uint8_t *dma_ = nullptr;
    uint64_t iova_ = 0U;
    Stats stats_{};
    bool halted_ = false;
    Fault fault_ = kOk;
    uint32_t erRp_[kEvents] = {};
    uint32_t erWp_[kEvents] = {};
    uint32_t cmdWp_ = 0U, cmdSlot_ = 0U, cmdChan_ = 0U;
    bool cmdPending_ = false;
    uint32_t txRp_ = 0U, txWp_ = 0U, txInFlight_ = 0U;
    uint32_t rxRp_ = 0U, rxWp_ = 0U;
    uint32_t rxBufOfSlot[kIpcrElements] = {};
    bool startedOut_ = false, startedIn_ = false, rxPosted_ = false;
    bool busy_ = false; // no re-entry from an RxSink callback; keep a single writer
};

} // namespace gaokun::wifi::transport
