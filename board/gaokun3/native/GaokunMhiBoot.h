// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunMhiBoot.h: Direct reuse of UniXNU-gts8wifi / UniXNU-sheng MhiBoot.{h,c}
// (verified on WCN6855 hw2.1 17cb:1103 + macOS 27.3 26C5035r), header-only so
// both kernel C++ (GaokunWifiProbe.cpp) and host ASan/UBSan tests share the
// exact same state machine without reinventing MHI boot transitions.
#pragma once

#include <stdint.h>

namespace gaokun::wifi::mhiboot {

// MHI registers (offsets in the MHI register space) and boot interfaces' (from BHIOFF / BHIEOFF).
constexpr uint32_t kMhiRegLen = 0x00u;
constexpr uint32_t kMhiVer = 0x08u;
constexpr uint32_t kMhiCfg = 0x10u;
constexpr uint32_t kMhiChdbOff = 0x18u;
constexpr uint32_t kMhiErdbOff = 0x20u;
constexpr uint32_t kMhiBhiOff = 0x28u;
constexpr uint32_t kMhiBhieOff = 0x2cu;
constexpr uint32_t kMhiCtrl = 0x38u;
constexpr uint32_t kMhiStatus = 0x48u;
constexpr uint32_t kMhiCtrlReset = (1u << 1);
constexpr uint32_t kMhiStatusReady = (1u << 0);
constexpr uint32_t kMhiStatusSysErr = (1u << 2);
constexpr uint32_t kMhiStateShift = 8u; // state field 15:8 in both MHI_CTRL and MHI_STATUS

constexpr uint32_t kBhiImgAddrLow = 0x08u;
constexpr uint32_t kBhiImgAddrHigh = 0x0cu;
constexpr uint32_t kBhiImgSize = 0x10u;
constexpr uint32_t kBhiImgTxDb = 0x18u;
constexpr uint32_t kBhiIntVec = 0x20u;
constexpr uint32_t kBhiExecEnv = 0x28u;
constexpr uint32_t kBhiStatus = 0x2cu;
constexpr uint32_t kBhiErrCode = 0x30u;
constexpr uint32_t kBhiErrDbg1 = 0x34u;
constexpr uint32_t kBhiErrDbg2 = 0x38u;
constexpr uint32_t kBhiErrDbg3 = 0x3cu;

constexpr uint32_t kBhieTxVecAddrLow = 0x2cu;
constexpr uint32_t kBhieTxVecAddrHigh = 0x30u;
constexpr uint32_t kBhieTxVecSize = 0x34u;
constexpr uint32_t kBhieTxVecDb = 0x3cu;
constexpr uint32_t kBhieTxVecStatus = 0x44u;

constexpr uint32_t kSeqMask = 0x3fffffffu; // doorbell and status sequence 29:0, status 31:30
constexpr uint32_t kXferSuccess = 2u;
constexpr uint32_t kXferError = 3u;

// WCN6855 hw2.1 BAR0 windowed register constants (gts8_wifi_chip / ath11k pci.h).
constexpr uint32_t kWindowReg = 0x310cu;
constexpr uint32_t kWindowEnable = 0x40000000u;
constexpr uint32_t kWindowStart = 0x80000u;
constexpr uint32_t kWindowMask = 0x7ffffu;
constexpr uint32_t kGlobalReset = 0x3008u;
constexpr uint32_t kSocWake = 0x3004u;
constexpr uint32_t kTcsrSocHwVersion = 0x224u;
constexpr uint32_t kTxVecDb = 0x360u;
constexpr uint32_t kTxVecStatus = 0x368u;
constexpr uint32_t kRxVecDb = 0x394u;
constexpr uint32_t kRxVecStatus = 0x39cu;
constexpr uint32_t kQ6Cookie = 0x1f80500u;
constexpr uint32_t kWarmEntry = 0x1f80504u;
constexpr uint32_t kResetCause = 0x1f8060cu;
constexpr uint32_t kQfpromPwrCtrl = 0x1f8031cu;
constexpr uint32_t kLtssm = 0x1e081b0u;
constexpr uint32_t kLtssmValue = 0x111u;
constexpr uint32_t kHotReset = 0x1e402bcu;
constexpr uint32_t kHotResetValue = 0x10u;
constexpr uint32_t kIntClear = 0x1e08228u;

enum State : uint32_t {
    MhiStateReset = 0, MhiStateReady = 1, MhiStateM0 = 2, MhiStateBhi = 7, MhiStateSysErr = 0xff
};
enum ExecEnv : uint32_t {
    MhiEePbl = 0, MhiEeSbl = 1, MhiEeAmss = 2, MhiEeRddm = 3,
    MhiEeWfw = 4, MhiEePthru = 5, MhiEeEdl = 6, MhiEeFp = 7
};
enum Phase : uint32_t {
    MhiIdle, MhiResetting, MhiSblLoading, MhiWaitReady, MhiNeedContexts,
    MhiWaitSbl, MhiImageLoading, MhiWaitMission, MhiDone, MhiFailed
};
enum Error : uint32_t {
    MhiErrNone, MhiErrLayout, MhiErrNotPbl, MhiErrBhi, MhiErrBhie,
    MhiErrSysErr, MhiErrTimeout, MhiErrState, MhiErrRddm
};

struct MhiIo {
    uint32_t (*read)(void *ctx, uint32_t reg);
    void (*write)(void *ctx, uint32_t reg, uint32_t value);
    void *ctx;
    uint32_t space;
};

struct MhiBoot {
    MhiIo io;
    uint32_t bhi, bhie, reglen;
    uint32_t phase, error, failed_phase, ee, state;
    uint32_t seq, errcode, last_status;
    uint64_t sbl_addr, table_addr;
    uint32_t sbl_size, table_size, msi_vector;
};

struct MhiBhieEntry {
    uint64_t address;
    uint64_t size;
};
static_assert(sizeof(MhiBhieEntry) == 16, "MhiBhieEntry ABI size mismatch");

inline uint32_t rd(MhiBoot *m, uint32_t reg) { return m->io.read(m->io.ctx, reg); }
inline void wr(MhiBoot *m, uint32_t reg, uint32_t value) { m->io.write(m->io.ctx, reg, value); }

inline int open(MhiBoot *m, const MhiIo *io) {
    for (unsigned i = 0; i < sizeof(*m); ++i) reinterpret_cast<uint8_t *>(m)[i] = 0;
    m->io = *io;
    m->reglen = io->space ? io->space : rd(m, kMhiRegLen);
    m->bhi = rd(m, kMhiBhiOff);
    m->bhie = rd(m, kMhiBhieOff);
    const bool good = m->reglen >= 0x100u && m->reglen <= 0x100000u &&
                      m->bhi >= 0x100u && m->bhi + kBhiErrCode + 4u <= m->reglen &&
                      m->bhie >= 0x100u && m->bhie + kBhieTxVecStatus + 4u <= m->reglen &&
                      !(m->bhi & 3u) && !(m->bhie & 3u);
    if (!good) { m->phase = MhiFailed; m->error = MhiErrLayout; return -1; }
    m->phase = MhiIdle;
    return 0;
}

inline uint32_t readEe(MhiBoot *m) { return m->ee = rd(m, m->bhi + kBhiExecEnv); }
inline uint32_t readState(MhiBoot *m) { return m->state = (rd(m, kMhiStatus) >> kMhiStateShift) & 0xffu; }

inline uint32_t fail(MhiBoot *m, uint32_t error) {
    m->failed_phase = m->phase;
    m->error = error;
    m->phase = MhiFailed;
    return m->phase;
}

inline uint32_t startSbl(MhiBoot *m) {
    wr(m, m->bhi + kBhiIntVec, m->msi_vector); // a reset clears it
    wr(m, m->bhi + kBhiImgAddrHigh, static_cast<uint32_t>(m->sbl_addr >> 32));
    wr(m, m->bhi + kBhiImgAddrLow, static_cast<uint32_t>(m->sbl_addr));
    wr(m, m->bhi + kBhiImgSize, m->sbl_size);
    wr(m, m->bhi + kBhiImgTxDb, m->seq);
    m->phase = MhiSblLoading;
    return m->phase;
}

inline uint32_t begin(MhiBoot *m, uint32_t msi_vector, uint64_t sbl_addr, uint32_t sbl_size,
                      uint64_t table_addr, uint32_t table_size, uint32_t seq) {
    if (m->phase != MhiIdle) return fail(m, MhiErrState);
    m->msi_vector = msi_vector;
    m->sbl_addr = sbl_addr; m->sbl_size = sbl_size;
    m->table_addr = table_addr; m->table_size = table_size;
    m->seq = seq & kSeqMask;
    if (!m->seq) m->seq = 1;
    const uint32_t ee = readEe(m);
    if (ee != MhiEePbl && ee != MhiEeEdl) return fail(m, MhiErrNotPbl);
    const uint32_t status = rd(m, kMhiStatus);
    m->state = (status >> kMhiStateShift) & 0xffu;
    wr(m, m->bhi + kBhiIntVec, msi_vector);
    if ((status & kMhiStatusSysErr) || m->state == MhiStateSysErr) {
        wr(m, kMhiCtrl, kMhiCtrlReset);
        m->phase = MhiResetting;
        return m->phase;
    }
    return startSbl(m);
}

inline uint32_t startImage(MhiBoot *m) {
    m->seq = (m->seq + 1u) & kSeqMask;
    if (!m->seq) m->seq = 1u;
    wr(m, m->bhie + kBhieTxVecAddrHigh, static_cast<uint32_t>(m->table_addr >> 32));
    wr(m, m->bhie + kBhieTxVecAddrLow, static_cast<uint32_t>(m->table_addr));
    wr(m, m->bhie + kBhieTxVecSize, m->table_size);
    wr(m, m->bhie + kBhieTxVecDb, m->seq);
    m->phase = MhiImageLoading;
    return m->phase;
}

inline uint32_t step(MhiBoot *m) {
    if (m->phase == MhiIdle || m->phase == MhiDone || m->phase == MhiFailed || m->phase == MhiNeedContexts)
        return m->phase;
    const uint32_t status = rd(m, kMhiStatus);
    if (status == 0xffffffffu) return m->phase; // link retraining while SBL starts
    m->state = (status >> kMhiStateShift) & 0xffu;
    if (m->phase == MhiResetting) {
        if (rd(m, kMhiCtrl) & kMhiCtrlReset) return m->phase;
        return startSbl(m);
    }
    const uint32_t ee = readEe(m);
    if (ee == MhiEeRddm) return fail(m, MhiErrRddm);
    if ((status & kMhiStatusSysErr) || m->state == MhiStateSysErr) return fail(m, MhiErrSysErr);
    switch (m->phase) {
    case MhiSblLoading: {
        const uint32_t bhi = rd(m, m->bhi + kBhiStatus);
        m->last_status = bhi;
        if (bhi == 0xffffffffu) return m->phase;
        if ((bhi >> 30) == kXferError) {
            m->errcode = rd(m, m->bhi + kBhiErrCode);
            return fail(m, MhiErrBhi);
        }
        if ((bhi >> 30) != kXferSuccess) return m->phase;
        m->phase = MhiWaitReady;
        return step(m);
    }
    case MhiWaitReady:
        if ((rd(m, kMhiCtrl) & kMhiCtrlReset) || !(status & kMhiStatusReady)) return m->phase;
        m->phase = MhiNeedContexts;
        return m->phase;
    case MhiWaitSbl:
        if (ee == MhiEeAmss || ee == MhiEeWfw) { m->phase = MhiDone; return m->phase; }
        if (ee != MhiEeSbl) return m->phase;
        return startImage(m);
    case MhiImageLoading: {
        const uint32_t tx = rd(m, m->bhie + kBhieTxVecStatus);
        m->last_status = tx;
        if ((tx & kSeqMask) != m->seq) return m->phase;
        if ((tx >> 30) == kXferError) return fail(m, MhiErrBhie);
        if ((tx >> 30) != kXferSuccess) return m->phase;
        m->phase = MhiWaitMission;
        return step(m);
    }
    case MhiWaitMission:
        if (ee == MhiEeAmss || ee == MhiEeWfw) m->phase = MhiDone;
        return m->phase;
    default:
        return m->phase;
    }
}

inline uint32_t contextsDone(MhiBoot *m) {
    if (m->phase != MhiNeedContexts) return fail(m, MhiErrState);
    wr(m, kMhiCtrl,
       (rd(m, kMhiCtrl) & ~(0xffu << kMhiStateShift) & ~kMhiCtrlReset) |
       (static_cast<uint32_t>(MhiStateM0) << kMhiStateShift));
    m->phase = MhiWaitSbl;
    return step(m);
}

// Board-side poll guard, matching gts8wifi Gts8WifiProbe.cpp:1084-1093.
// Read only the root port while the endpoint retrains. In particular,
// timeout() can itself read BHI_ERRCODE: do not call it on a lost link.
enum class LinkAction { Poll, Wait, Stop };
inline LinkAction linkAction(uint32_t debug0, unsigned elapsedMs) {
    const unsigned state = debug0 & 0x3fu;
    if (state >= 0x11u && state <= 0x14u) return LinkAction::Poll;
    return elapsedMs >= 10000u ? LinkAction::Stop : LinkAction::Wait;
}

inline uint32_t timeout(MhiBoot *m) {
    if (m->phase == MhiIdle || m->phase == MhiDone || m->phase == MhiFailed) return m->phase;
    if (m->phase == MhiSblLoading) m->errcode = rd(m, m->bhi + kBhiErrCode);
    return fail(m, MhiErrTimeout);
}

} // namespace gaokun::wifi::mhiboot
