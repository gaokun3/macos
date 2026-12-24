// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only W4 quarantine diagnostics. Same-board Linux fc0dc32e1
// arm-smmu-v3.h EVTQ_0/1/2, decoded by Pcie::observeNewEvents().
#pragma once
#include "GaokunWifiLink.h"
#if defined(KERNEL) || defined(GK3_MAIN)
#include <sys/systm.h>
#else
#include <stdio.h>
#endif

namespace gaokun::wifi::w4event {
namespace L = link;
namespace N = GaokunNvme::Pcie;

// Only classify S1 Wi-Fi addresses. Keep both raw event words and addresses
// local. M3 is page-rounded, then leafIndex() leaves a 64 KiB alignment gap.
inline const char *region(const N::EventInfo &e, const qmi::MemSegResp *segments,
                          unsigned count, const L::P::Plan &plan) {
    if (e.sid != L::W::kWifiSid || e.stage2 || e.id < 0x10 || e.id > 0x13) return "na";
    const uint64_t a = e.address;
    if (!a) return "zero";
    if (a < L::W::kWifiIova) return "below-base";
    if (a < L::transportBase) {
        const unsigned page = unsigned((a - L::W::kWifiIova) / L::P::kPageBytes);
        if (page < L::P::kControlPages) return "bhi";
        return plan.readOnly(page) ? "fw-ro" : "fw-rw";
    }
    if (a < L::m3Base) {
        // Mirror WifiOwner::append at leaf granularity. TX and RX TREs
        // share a page, unlike the separately mapped payload buffers.
        const uint64_t page = (a - L::transportBase) & ~4095ULL;
        const bool ro = page == transport::kCommandRingOff ||
                        page == transport::kIpcrTxRingOff ||
                        (page >= transport::kIpcrTxDataOff && page < transport::kIpcrRxDataOff);
        return ro ? "transport-ro" : "transport-rw";
    }
    if (a < L::m3Base + L::m3Pages * 4096ULL) return "m3-ro";
    if (a < L::poolBase) return "align-gap";
    if (a >= L::poolEnd) return "above-pool";
    if (!segments || !count || count > qmi::kMaxMemSegs) return "na";
    uint64_t next = L::poolBase;
    const char *bucket = "pool-spare";
    for (unsigned i = 0; i < count; ++i) {
        const auto &s = segments[i];
        const uint64_t bytes = (uint64_t(s.size) + 4095) & ~4095ULL;
        if (s.iova != next || !bytes || bytes > L::poolEnd - next) return "na";
        if (a >= next && a - next < bytes) {
            if (a - next >= s.size) bucket = "qmi-pad";
            else if (s.type == qmi::MemTypeDdr) bucket = "qmi-ddr";
            else if (s.type == qmi::MemTypeCal) bucket = "qmi-cal";
            else bucket = "qmi-other";
        }
        next += bytes;
    }
    return bucket;
}

// The W3 observer revalidates the queue base, ACK, CONS and PROD on both
// sides of its cache read. Both rows come from a single status() call
// covering exactly the interval latched by IPCR. Never sample again here.
template<class Status>
inline void capture(char (&row)[96], char (&pages)[96], uint32_t before, uint32_t latched,
                    const qmi::MemSegResp *segments, unsigned count, const L::P::Plan &plan,
                    Status status, unsigned *txRo=nullptr) {
    if(txRo)*txRo=UINT32_MAX;
    N::EventInfo e{};
    L::P::Stats stats{plan};
    const auto &p = stats.w4;
    uint32_t after = 0;
    if (plan.retained() && before < latched && latched <= 64 &&
        status(&after, before, &e, &stats) == 0 && after == latched && e.id &&
        stats.plan.mode == plan.mode &&
        e.wifi + e.nvme + e.other == latched - before &&
        p.ro <= stats.writes && stats.writes <= e.wifi) {
        const char *owner = e.sid == L::W::kWifiSid ? "wifi" : e.sid == N::kSid ? "nvme" : "other";
        const int n = snprintf(row, sizeof(row),
            "W4EV id=%x owner=%s region=%s read=%u s2=%u stall=%u count=%u/%u/%u mixed=%u",
            e.id, owner, region(e, segments, count, plan), unsigned(e.read), unsigned(e.stage2),
            unsigned(e.stall), e.wifi, e.nvme, e.other, unsigned(e.mixed));
        // Other includes all nonmatching events, even those on other SIDs.
        // The buckets count faults, whereas uniq counts distinct pages.
        const int m = snprintf(pages, sizeof(pages),
            "W4PG ro=%u other=%u min=%u max=%u uniq=%u phdr14=%u phdr15=%u other_fw=%u",
            p.ro, latched - before - p.ro, p.low, p.high, p.uniq,
            p.phdr14, p.phdr15, p.otherFw);
        if (n > 0 && size_t(n) < sizeof(row) && m > 0 && size_t(m) < sizeof(pages)) {
            if(txRo)*txRo=stats.txRo;
            return;
        }
    }
    snprintf(row, sizeof(row), "W4EV unavailable");
    snprintf(pages, sizeof(pages), "W4PG unavailable");
}
} // namespace gaokun::wifi::w4event
