// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunDpProvider.h"
#include "GaokunDpDpu.h"
#include "GaokunDpStream.h"
#include "GaokunDpLink.h"
#include "GaokunDpMainlink.h"

namespace GaokunDp {

// The published timing IDs are dense, whereas the broker retains the sink's
// EDID order (which can contain many unsupported rates between QHD and FHD).
inline bool dpFhd60(const DpDisplayMode &m) {
    return !m.interlaced && m.width==1920 && m.height==1080 &&
           m.hTotal==2200 && m.vTotal==1125 && m.pixelClockKHz==148500 &&
           m.hFrontPorch==88 && m.hSyncWidth==44 && m.hBackPorch==148 &&
           m.vFrontPorch==4 && m.vSyncWidth==5 && m.vBackPorch==36 &&
           m.refreshMilliHz==60000 && m.hSyncPositive && m.vSyncPositive;
}

inline bool dpFindFhd60(const DpEdidReadResult &edid,DpDisplayMode &out) {
    if (!edidReadOk(edid) || !edid.info.valid) return false;
    DpModeList list{};
    if (!dpBuildModeList(edid,false,list)) return false;
    for (unsigned i=0;i<list.count;++i) {
        if (dpFhd60(list.modes[i])) {out=list.modes[i];return true;}
    }
    return false;
}

struct DesktopTimings {
    uint8_t brokerIndex[2]{};
    uint8_t count=0;
    bool choose(const DpModeList &list,const DpTimingElement *els,uint8_t n,bool canRetime) {
        count=0;
        if (!els || !n || n!=list.count || n>kDpDisplayMaxModes) return false;
        for (uint8_t i=0;i<n;++i) {
            if (els[i].score!=kExtActiveScore) continue;
            if (count || !list.modes[i].refreshMilliHz) return false;
            brokerIndex[count++]=i;
        }
        if (!count) return false;
        const auto &first=list.modes[brokerIndex[0]];
        if (canRetime && first.width==2560 && first.height==1440 &&
            first.refreshMilliHz>=59000 && first.refreshMilliHz<=61000 &&
            !first.interlaced && dpModeFitsLink(first,kDpRateHbrKbps,4,24)) {
            for (uint8_t i=0;i<n;++i) {
                if (dpFhd60(list.modes[i])) {brokerIndex[count++]=i;break;}
            }
        }
        return true;
    }
    bool find(uint32_t id,uint8_t &idx) const {
        if (id<kExtTimingBase || id-kExtTimingBase>=count) return false;
        idx=brokerIndex[id-kExtTimingBase];return true;
    }
};

enum class RetimeResult : uint8_t { Ok, Invalid, Busy, Restored, Lost };

// Only a native BGRA session supplies a live controller. The DP worker owns
// it through stopFetch(), the framebuffer work loop serializes mode changes
// with copies, drain and disconnect. No lock is held while entering IOKit.
struct DesktopControl {
    void *ctx=nullptr;
    RetimeResult (*change)(void *,const DpDisplayMode &,const DpDisplayMode &)=nullptr;
};

// One stage and error per attempt. Keep the forward error even when an
// independent rollback succeeds. Details are step numbers, never addresses.
enum class RetimeStage : uint8_t {
    None, Validate, Drain, Idle, LinkOff, Host, Aux, Train, Prepare,
    Stream, Kick, Check, Running
};
struct RetimeAttempt {
    RetimeStage stage=RetimeStage::None;
    int32_t error=0;
    uint32_t detail=0, rate=0;
    DpIdleResult idle=DpIdleResult::NotRequested;
};
using RetimeObserve=void (*)(bool rollback,const RetimeAttempt &attempt);

class DpRetimer {
    DpDpuPipe &pipe_;
    DpStream &stream_;
    const MmioBus &bus_;
    uint32_t addr_, pitch_, rate_, gate_=0, failed_=0;
    uint8_t lanes_;
    bool (*current_)();
    bool (*healthy_)();
    DpLinkHardware *link_=nullptr;
    DpAux *aux_=nullptr;
    const DpDpcdInfo *caps_=nullptr;
    DpLinkConfig cfg_{};
    RetimeObserve observe_=nullptr;
    RetimeAttempt forward_{},restore_{};
    bool rollback_=false;
    RetimeAttempt &attempt() {return rollback_ ? restore_ : forward_;}
    void mark(RetimeStage stage) {
        attempt().stage=stage;
        if (observe_) observe_(rollback_,attempt());
    }
    bool fail(int32_t rc,uint32_t detail=0) {
        attempt().error=rc;
        attempt().detail=detail;
        if (observe_) observe_(rollback_,attempt());
        return false;
    }
    bool here() {return current_() || fail(-100);}
    bool sound() {return healthy_() || fail(-101);}
    bool stop() {
        // CTL2 must latch the detach while the old video clock still runs.
        // A failed drain leaves the mapping and clocks for worker cleanup.
        mark(RetimeStage::Drain);
        const auto err=pipe_.stop();
        if (err!=DpDpuError::Ok) return fail(int32_t(err),pipe_.stopStage());
        mark(RetimeStage::Idle);
        // Record only this attempt. A failed training pass can leave the
        // stream stopped and the previous drain's acknowledgement latched.
        attempt().idle=stream_.stop();
        if (link_) {
            if (!here()) return false;
            mark(RetimeStage::LinkOff);
            if (!link_->finishVideo()) return fail(-102);
        }
        return true;
    }
    bool train(uint32_t rate) {
        // The same worker retains the physical port, polarity, SBU mux,
        // EDID, mapping and service. Only the video path is reacquired.
        mark(RetimeStage::Host);
        if (!link_->prepare()) return fail(-103,link_->lastStep());
        if (!here()) return false;
        mark(RetimeStage::Aux);
        const auto init=aux_->init();
        if (init!=DpAuxStatus::Ok) return fail(int32_t(init));
        if (!here()) return false;
        mark(RetimeStage::Train);
        auto cfg=cfg_;
        cfg.desiredRateKbps=rate;
        cfg.desiredLanes=lanes_;
        cfg.clearPatternOnSuccess=true;
        cfg.singleAttempt=true;
        DpLinkTrainer trainer(*aux_,link_->phyOps(),cfg);
        DpLinkResult r{};
        const auto rc=trainer.run(*caps_,r);
        if (rc!=DpLinkError::Ok) return fail(int32_t(rc),link_->lastStep());
        if (!r.patternCleared || r.trainedRateKbps!=rate || r.trainedLanes!=lanes_)
            return fail(-104);
        return here();
    }
    bool start(const DpDisplayMode &m) {
        if (!here() || !sound()) return false;
        // Match the two native cold-start paths. rate_ remains the validated
        // maximum for the session so a return to QHD is always admissible.
        const uint32_t rate=link_ && dpFhd60(m) ? kDpRateRbrKbps : rate_;
        attempt().rate=rate;
        if (link_ && !train(rate)) return false;
        mark(RetimeStage::Prepare);
        DpDpuResult prep{};
        const auto err=dpFhd60(m)
            ? pipe_.prepareLinear(m,addr_,pitch_,&prep,false)
            : pipe_.preparePackedTrial(m,addr_,pitch_,prep,false);
        if (err!=DpDpuError::Ok) return fail(int32_t(err),pipe_.stopStage());
        if (!here()) return false;
        mark(RetimeStage::Stream);
        const auto sr=stream_.program(m,rate,lanes_);
        if (sr!=DpStreamError::Ok) return fail(int32_t(sr),stream_.lastStep());
        if (!here()) return false;
        mark(RetimeStage::Kick);
        const auto kick=pipe_.kickoff();
        if (kick!=DpDpuError::Ok) return fail(int32_t(kick),pipe_.stopStage());
        mark(RetimeStage::Check);
        if (!here() || !sound()) return false;
        mark(RetimeStage::Running);
        return true;
    }
    RetimeResult lost() {
        __atomic_store_n(&failed_,1u,__ATOMIC_RELEASE);
        return RetimeResult::Lost;
    }
    RetimeResult reprogram(const DpDisplayMode &old,const DpDisplayMode &next) {
        forward_={};restore_={};rollback_=false;
        mark(RetimeStage::Validate);
        const auto &hw=pipe_.last();
        if (!pipe_.active() || hw.width!=old.width || hw.height!=old.height ||
            hw.strideBytes!=pitch_ || hw.iova!=addr_) {
            fail(-105);return RetimeResult::Invalid;
        }
        if (!here() || !sound()) return RetimeResult::Invalid;
        if (!stop()) return lost();
        if (start(next)) return RetimeResult::Ok;
        // Only one rollback. Never re-enable video on a changed connector,
        // after a stuck drain or after the scanout mapping has faulted.
        rollback_=true;
        if (!stop() || !start(old)) return lost();
        return RetimeResult::Restored;
    }
public:
    DpRetimer(DpDpuPipe &pipe,DpStream &stream,const MmioBus &bus,
              uint32_t addr,uint32_t pitch,uint32_t rate,uint8_t lanes,
              bool (*current)(), bool (*healthy)())
        :pipe_(pipe),stream_(stream),bus_(bus),addr_(addr),pitch_(pitch),rate_(rate),
         lanes_(lanes),current_(current),healthy_(healthy) {}
    // Bind before publishing control(); each reference lives until stopFetch.
    void bindLink(DpLinkHardware &hw,DpAux &aux,const DpDpcdInfo &caps,
                  const DpLinkConfig &cfg,RetimeObserve observe=nullptr) {
        link_=&hw;aux_=&aux;caps_=&caps;cfg_=cfg;observe_=observe;
    }
    const RetimeAttempt &forward() const {return forward_;}
    const RetimeAttempt &restore() const {return restore_;}
    bool failed() const { return __atomic_load_n(&failed_,__ATOMIC_ACQUIRE)!=0; }
    bool sample(uint32_t &fc) {
        uint32_t idle=0;
        if (!__atomic_compare_exchange_n(&gate_,&idle,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))
            return false;
        if (!failed()) fc=bus_.read32(bus_.ctx,bus_.port->dpuIntfBase+0xacu);
        __atomic_store_n(&gate_,0u,__ATOMIC_RELEASE);
        return !failed() && fc!=kMmioReadInvalid;
    }
    RetimeResult change(const DpDisplayMode &old,const DpDisplayMode &next) {
        auto valid=[&](const DpDisplayMode &m) {
            return (dpFhd60(m) || (m.width==2560 && m.height==1440 && !m.interlaced &&
                   m.refreshMilliHz>=59000 && m.refreshMilliHz<=61000)) &&
                   dpModeFitsLink(m,rate_,lanes_,24);
        };
        if (failed() || !current_ || !healthy_ || !addr_ || pitch_!=10240 ||
            rate_!=kDpRateHbrKbps || lanes_!=4 || !valid(old) || !valid(next) ||
            old.width==next.width) return RetimeResult::Invalid;
        // The other user holds this gate for a single frame-counter read,
        // never across a work-loop action or a sleep.
        for (unsigned i=0;i<20u;++i) {
            uint32_t idle=0;
            if (__atomic_compare_exchange_n(&gate_,&idle,2u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
                const auto rc=reprogram(old,next);
                __atomic_store_n(&gate_,0u,__ATOMIC_RELEASE);
                return rc;
            }
            if (idle==2u) break;
            bus_.delayUs(bus_.ctx,10u);
        }
        return RetimeResult::Busy;
    }
    DesktopControl control() {
        return {this,[](void *ctx,const DpDisplayMode &old,const DpDisplayMode &next) {
            return static_cast<DpRetimer *>(ctx)->change(old,next);
        }};
    }
};
} // namespace GaokunDp
