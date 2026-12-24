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
struct Request { uint64_t fence,va; };
static_assert(sizeof(Request)==16 && offsetof(Request,va)==8);

// Accumulated under the Metal command buffer's existing lock. A second
// target or an unknown/partial write permanently excludes this buffer.
struct Writes {
    uint64_t va;
    bool blocked;
    void note(uint64_t target) {
        if (!target || (va && va!=target)) blocked=true;
        else va=target;
    }
    uint64_t target() const { return blocked?0:va; }
};
inline bool exact(uint32_t fourcc,uint64_t width,uint64_t height,uint64_t stride,
                  uint64_t va,uint64_t size) {
    return fourcc==rgbaHalf && width==2560 && height==1600 && stride==20480 &&
        va>=0x20000000ULL && va<=0x60000000ULL-bytes && !(va&4095) && size==bytes;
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
    uint32_t ticket=0;
    uint64_t handle=0,va=0,since=0;
    enum Outcome { Empty, Queued, Different, Expired };
    uint32_t active() const {return __atomic_load_n(&ticket,__ATOMIC_ACQUIRE);}
    bool begin(Request q,uint64_t h,uint64_t now) {
        if(active() || !q.fence || q.fence>=UINT32_MAX || !h || !q.va || !now)return false;
        handle=h;va=q.va;since=now;
        __atomic_store_n(&ticket,uint32_t(q.fence),__ATOMIC_RELEASE);
        return true;
    }
    unsigned remaining(uint64_t now) const {
        if(!active() || now<since || now-since>=budget)return 0;
        return budget-unsigned(now-since);
    }
    Outcome end(uint32_t producer,uint64_t h,uint64_t address) {
        const auto captured=active();
        if(!captured)return Empty;
        const auto result=!producer ? Expired :
            (producer==captured && h==handle && address==va ? Queued : Different);
        handle=va=since=0;
        __atomic_store_n(&ticket,0u,__ATOMIC_RELEASE);
        return result;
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
struct Stream {
    uint64_t last=0,water=0,changed=0;
    unsigned run=0;
    bool regular(uint64_t now,uint64_t producer,uint64_t next,bool eligible) {
        const bool stable=eligible && now && now>=changed && last && producer>last &&
            producer-last==2 && water && next==water;
        last=eligible && producer<=UINT32_MAX ? producer:0;
        water=next;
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
    if(!acquired && wait(word,1u,350u))acquired=take();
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
