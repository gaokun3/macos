// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>

// Private post-submit query. The wire does not change either
// Method 21 or its 64-bit fence. No CPU or device addresses in replies.
namespace gkproof {
// Method 21 is submit-flex. The A690 publish layer rejects all handoff
// and export methods starting at 0x7000, before core dispatch (#95611).
constexpr uint32_t method=22U;
constexpr uint32_t granted=0x474b5941U;
constexpr uint32_t rgbaHalf=0x52476841U;
constexpr uint64_t bytes=2560ULL*1600*8;
constexpr uint64_t lifetimeUs=250000;

// Slot 0 shares CB0 with legacy clients. With separate application page
// tables it can also use the next 512 MiB, up to the live rotation guard.
constexpr uint64_t frameBase=0x20000000ULL;
constexpr uint64_t sharedEnd=0x60000000ULL;
constexpr uint64_t isolatedEnd=0x80000000ULL;
constexpr uint64_t windowEnd(bool isolated) {
    return isolated ? isolatedEnd : sharedEnd;
}
#if defined(GK3_MAIN) && GK3_MAIN
extern uint64_t activeEnd;
inline uint64_t frameEnd() {return __atomic_load_n(&activeEnd,__ATOMIC_ACQUIRE);}
#else
// User space can nominate a target. The kernel rechecks the live scope,
// mapping, page identity, ownership and completed producer before use.
constexpr uint64_t frameEnd() {return isolatedEnd;}
#endif
inline bool frameAddress(uint64_t va,uint64_t size,uint64_t end=frameEnd()) {
    return size && va>=frameBase && va<end && size<=end-va && !(va&4095);
}
struct Request { uint64_t fence,va; };
static_assert(sizeof(Request)==16 && offsetof(Request,va)==8);

// Accumulated under the Metal command buffer's existing lock. A second
// target or an unknown/partial write permanently excludes this buffer.
struct Writes {
    uint64_t va;
    bool blocked;
    uint64_t update;
    void note(uint64_t target,uint64_t start=0) {
        if (!target || (va && (va!=target || update!=start))) blocked=true;
        else { va=target; update=start; }
    }
    uint64_t target() const { return blocked?0:va; }
    // External updates begin on the compositor thread. Their submissions
    // can run on the RT executor while finishExternalUpdate drains it.
    static bool current(uint64_t stamp,uint64_t start,uint64_t now) {
        return stamp && stamp==start && now>=start && now-start<150000000ULL;
    }
};
inline bool exact(uint32_t fourcc,uint64_t width,uint64_t height,uint64_t stride,
                  uint64_t va,uint64_t size) {
    return fourcc==rgbaHalf && width==2560 && height==1600 && stride==20480 &&
        size==bytes && frameAddress(va,size);
}
inline bool recent(uint64_t now,uint64_t proof) {
    return proof && now>=proof && now-proof<=lifetimeUs;
}

// One real WindowServer capture may overlap preparation of the next frame.
// The *next submit* must leave the timeline alone until rotation has queued
// its read. State transitions run under the existing A690 submit lock. Only
// the ticket is observed while sleeping. No Mapping, task or request pointer
// survives an unlock. Timeout is a failed experiment, never a fence signal.
struct Handoff {
    static constexpr uint32_t budget=32000;
    // Less than one 120 Hz period. The first queued rotation wakes it.
    static constexpr uint32_t maxGuardUs=6000;
    uint32_t ticket=0;
    // Under the submit lock. Nonzero only for a synchronous producer.
    uint32_t guardUs=0;
    uint64_t handle=0,va=0,since=0;
    enum Outcome { Empty, Queued, Different, Expired };
    uint32_t active() const {return __atomic_load_n(&ticket,__ATOMIC_ACQUIRE);}
    bool begin(Request q,uint64_t h,uint64_t now,unsigned guard=0) {
        if(active() || !q.fence || q.fence>=UINT32_MAX || !h || !q.va || !now ||
           guard>maxGuardUs)return false;
        guardUs=guard;
        handle=h;va=q.va;since=now;
        __atomic_store_n(&ticket,uint32_t(q.fence),__ATOMIC_RELEASE);
        return true;
    }
    unsigned remaining(uint64_t now) const {
        if(!active() || now<since || now-since>=budget)return 0;
        return budget-unsigned(now-since);
    }
    // A lock drop can hand the submitter a different ticket. A fresh
    // reservation must not extend the original submitter's wait.
    unsigned waitLeft(uint64_t arrival,uint64_t now) const {
        if(!arrival || now<arrival || now-arrival>=budget)return 0;
        const auto cap=budget-unsigned(now-arrival),left=remaining(now);
        return cap<left?cap:left;
    }
    // The optional wait starts on arrival of the next submit. It cannot
    // extend either the captured deadline or a shorter live limit.
    unsigned guardLeft(uint64_t start,uint64_t now,unsigned limit) const {
        const auto cap=guardUs<limit?guardUs:limit;
        if(!start || now<start || now-start>=cap)return 0;
        const auto gap=cap-unsigned(now-start),left=remaining(now);
        return gap<left?gap:left;
    }
    Outcome end(uint32_t producer,uint64_t h,uint64_t address) {
        const auto captured=active();
        if(!captured)return Empty;
        const auto result=!producer ? Expired :
            (producer==captured && h==handle && address==va ? Queued : Different);
        handle=va=since=0;
        guardUs=0;
        __atomic_store_n(&ticket,0u,__ATOMIC_RELEASE);
        return result;
    }
};

// The validated swap gets the next turn on the single CP ring. The ticket
// orders submissions only. Completion still requires the CP's DMA timestamp.
// Begin and read the deadline under the submit lock. The display work loop
// can cancel a matching ticket without taking that lock.
struct ScanFence {
    static constexpr unsigned budgetUs=Handoff::budget;
    // Both checks and reservation happen under the submit lock.
    static bool eligible(bool ordered,bool handoffPending) {
        return ordered && !handoffPending;
    }
    uint32_t ticket=0;
    uint64_t since=0;
    uint32_t active() const {return __atomic_load_n(&ticket,__ATOMIC_ACQUIRE);}
    bool reserve(uint32_t producer,uint64_t now) {
        if(!producer || producer==UINT32_MAX || !now || active())return false;
        since=now;
        __atomic_store_n(&ticket,producer,__ATOMIC_RELEASE);
        return true;
    }
    bool release(uint32_t producer) {
        return producer && __atomic_compare_exchange_n(&ticket,&producer,0u,false,
                                                       __ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
    }
    unsigned remaining(uint64_t now) const {
        if(!active() || now<since || now-since>=budgetUs)return 0;
        return budgetUs-unsigned(now-since);
    }
    // poll checks the ring and reads its DMA timestamp under the lock.
    // pause drops the lock, waits for a hint, then reacquires it. Neither
    // the interrupt nor the passage of time is a completion.
    template<class Clock,class Poll,class Pause>
    bool follow(uint32_t &producer,uint32_t tail,Clock now,Poll poll,Pause pause) {
        if(!producer || tail<=producer || tail==UINT32_MAX)return false;
        // A page-table switch can append a NOP after capture. Keep the
        // original ticket and deadline while following this one fixed tail.
        uint32_t token=active();
        if(token && token!=producer)return false;
        uint32_t previous=producer;
        for(;;) {
            if(token && active()!=token)break;
            uint32_t seen=0;
            if(!poll(seen) || seen<previous || seen>tail)break;
            if(seen==tail) {
                producer=tail;
                break;
            }
            previous=seen;
            if(!token) {
                if(!reserve(tail,now()))break;
                token=tail;
            }
            const unsigned left=remaining(now());
            if(!left || !pause(left))break;
        }
        release(token);
        return producer==tail;
    }
};

// Under the submit lock only. A display update may be coalesced without a
// GPU fault. In that case keep the owner synchronous while it proves new
// ordered WB scanouts. Never signal the timed-out producer or re-use a tag.
struct Recovery {
    static constexpr unsigned proofs=4;
    static constexpr uint64_t cooldown=125000,window=10000000;
    uint64_t windowStart=0,failedAt=0;
    unsigned strikes=0,remaining=0;
    bool timeout(uint64_t now) {
        if(!now || now<windowStart || remaining)return false;
        if(!windowStart || now-windowStart>=window) {
            windowStart=now;
            strikes=0;
        }
        if(++strikes>=3)return false;
        failedAt=now;
        remaining=proofs;
        return true;
    }
    bool completed(uint64_t now) {
        if(!remaining || now<=failedAt || now-failedAt<cooldown)return false;
        return !--remaining;
    }
    bool permits(uint64_t previous,uint64_t next,uint64_t proof) const {
        return next && previous!=next && !remaining && proof>failedAt;
    }
};

// #99763: clock updates on the lock screen coincide with short bursts of
// new VM handles and non-display submits.  This is an extra veto, never a
// source of eligibility.  Observe the existing VM high-water mark (as in
// NativeAdrenoSubmit::submit) and the serial CP sequence under g.lock.
// A regular capture contributes one producer and one packed rotation.
// When target != 0 (gk-post-resize=1), narrow the NewHandle veto from the
// global VM watermark to the verified 2560x1600 scanout target set (4-slot
// ring) so per-frame child IOSurface creation during resize does not veto
// GK_POST, while preserving RingGap (producer-last==2) and unseen-scanout vetoes.
struct Stream {
    static constexpr unsigned targetCap=4;
    uint64_t last=0,water=0,changed=0;
    uint64_t targets[targetCap]{};
    unsigned targetPos=0;
    unsigned run=0;
    bool hasTarget(uint64_t handle) const {
        if(!handle)return false;
        for(uint64_t t : targets)if(t==handle)return true;
        return false;
    }
    void noteTarget(uint64_t handle) {
        if(!handle || hasTarget(handle))return;
        targets[targetPos]=handle;
        targetPos=(targetPos+1u)%targetCap;
    }
    bool regular(uint64_t now,uint64_t producer,uint64_t next,bool eligible,uint64_t target=0) {
        const bool handleSteady=target ? hasTarget(target) : (water && next==water);
        const bool stable=eligible && now && now>=changed && last && producer>last &&
            producer-last==2 && handleSteady;
        last=eligible && producer<=UINT32_MAX ? producer:0;
        water=next;
        if(eligible && last && target)noteTarget(target);
        if(!stable || !last) {
            changed=now;
            run=0;
            return false;
        }
        if(run<Recovery::proofs)++run;
        return run==Recovery::proofs && now-changed>=Recovery::cooldown;
    }
};

// One display reader under LivePanel::held. Register before rechecking
// the try-lock, just as for the display fence IRQ. A wake (or timeout)
// permits one last try-lock only. No blocking lock or presumed completion.
template<class Take,class Wait>
bool retake(uint32_t *word,Take take,Wait wait) {
    __atomic_store_n(word,1u,__ATOMIC_RELEASE);
    bool acquired=take();
    if(!acquired && wait(word,1u,1000u))acquired=take();
    __atomic_store_n(word,0u,__ATOMIC_RELEASE);
    return acquired;
}

enum Result : unsigned { Off, Order, Access, Stale, Eligible, Grant, Total };
// Access flags and 4 KiB units are NativeMetal 24d15979 access_flags.
// resolved.handles corresponds 1:1 to the successful complete manifest.
template<class Manifest,class Plan,class Match>
inline Result qualify(Request q,uint64_t last,uint64_t submitted,uint64_t sequence,
                      const Manifest &manifest,const Plan &resolved,Match match) {
    if(!q.fence || q.fence>UINT32_MAX || q.fence!=last || q.fence!=submitted ||
       !sequence || sequence!=manifest.sequence || manifest.flags!=3) return Order;
    if(!q.va || !manifest.count || manifest.count!=resolved.count ||
       manifest.count>sizeof(manifest.entries)/sizeof(manifest.entries[0]) ||
       manifest.count>sizeof(resolved.handles)/sizeof(resolved.handles[0]))return Access;
    for(unsigned i=0;i<manifest.count;i++) {
        const auto &a=manifest.entries[i];
        if(!(a.pagesAndFlags&0x80000000u) || a.offsetPages ||
           (a.pagesAndFlags&0x3fffffffu)!=bytes/4096 || !resolved.handles[i])continue;
        if(match(resolved.handles[i],q.va))return Eligible;
    }
    return Stale;
}
// Production defaults to synchronous waits. Only the privileged sysctl
// changes the bound. A dropped SSH session cannot extend the trial.
// gkp=1 (persistent) removes the 90 s bound after the desktop qualifies.
// Every abort parks it: synchronous for coolUs, and permanently after
// maxParks aborts in one boot. Writing 0 through the sysctl turns it off.
struct Lease {
    static constexpr uint64_t coolUs=30000000;
    static constexpr unsigned maxParks=8;
    uint64_t endUs=0, parkedUntil=0;
    unsigned persistent=0, parks=0;
    bool arm(uint64_t now,unsigned seconds) {
        const uint64_t length=uint64_t(seconds)*1000000;
        if (seconds>90 || now>UINT64_MAX-length) return false;
        __atomic_store_n(&endUs,seconds?now+length:0,__ATOMIC_RELEASE);
        if (!seconds) __atomic_store_n(&persistent,0u,__ATOMIC_RELEASE);
        return true;
    }
    unsigned left(uint64_t now) const {
        const auto end=__atomic_load_n(&endUs,__ATOMIC_ACQUIRE);
        if (now>=end || end-now>90000000) return 0;
        return unsigned((end-now+999999)/1000000);
    }
    void keep() {__atomic_store_n(&persistent,1u,__ATOMIC_RELEASE);}
    bool open(uint64_t now) const {
        if (left(now)) return true;
        return __atomic_load_n(&persistent,__ATOMIC_ACQUIRE) &&
               now>=__atomic_load_n(&parkedUntil,__ATOMIC_ACQUIRE);
    }
    // A failed or expired handoff. Never extends a manual trial.
    void abort(uint64_t now) {
        __atomic_store_n(&endUs,0,__ATOMIC_RELEASE);
        if (!__atomic_load_n(&persistent,__ATOMIC_ACQUIRE)) return;
        const unsigned n=__atomic_add_fetch(&parks,1u,__ATOMIC_ACQ_REL);
        const uint64_t until=(n>=maxParks || now>UINT64_MAX-coolUs) ? UINT64_MAX : now+coolUs;
        __atomic_store_n(&parkedUntil,until,__ATOMIC_RELEASE);
    }
};
}
