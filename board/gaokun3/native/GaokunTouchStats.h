// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// One session producer, one SPI worker. Never park either thread waiting for
// the other. The worker may claim once, strictly between checked idle frames.
struct GaokunPanelHandoff {
    enum : uint32_t { Idle, Requested, Switching, Complete };
    uint32_t phase;
    char result[96];
    bool verified;
    bool request(bool allow) {
        uint32_t from = allow ? Idle : Requested;
        return __atomic_compare_exchange_n(&phase, &from, allow ? Requested : Idle,
                                           false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    }
    bool claim(int contacts, bool pending) {
        if (contacts || pending || __atomic_load_n(&phase, __ATOMIC_RELAXED) != Requested)
            return false;
        uint32_t from = Requested;
        return __atomic_compare_exchange_n(&phase, &from, Switching, false,
                                           __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    }
    void finish(bool ok) {
        verified = ok;
        __atomic_store_n(&phase, Complete, __ATOMIC_RELEASE);
    }
    bool done() const { return __atomic_load_n(&phase, __ATOMIC_ACQUIRE) == Complete; }
};

// The sysctl only posts a request. The SPI worker is the single consumer
// and owns the four-register receipt until a verified restoration.
struct GaokunRuntimeRate {
    enum : unsigned { Pending=256, Switching=512, Unknown=1024 };
    unsigned state=0, epoch=0, last=0;
    unsigned load() const {return __atomic_load_n(&state,__ATOMIC_ACQUIRE);}
    unsigned hz() const {return load()&255u;}
    unsigned changes() const {return __atomic_load_n(&epoch,__ATOMIC_ACQUIRE);}
    void enable() {
        unsigned from=0;
        __atomic_compare_exchange_n(&state,&from,60u,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
    }
    bool request(unsigned target) {
        unsigned from=load();
        if((target!=60 && target!=120) || (from!=60 && from!=120))return false;
        return from==target || __atomic_compare_exchange_n(&state,&from,from|Pending,false,
                                                           __ATOMIC_ACQ_REL,__ATOMIC_RELAXED);
    }
    bool pending() const {return load()&Pending;}
    unsigned claim(bool loss=false) {
        unsigned from=load();
        if(!(from&Pending) && !(loss && from==120))return 0;
        const unsigned current=from&255u;
        if(!__atomic_compare_exchange_n(&state,&from,current|Switching,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return 0;
        return 180-current;
    }
    void complete(unsigned rate,unsigned code) {
        __atomic_store_n(&last,code,__ATOMIC_RELAXED);
        __atomic_add_fetch(&epoch,1u,__ATOMIC_RELEASE);
        __atomic_store_n(&state,rate?rate:unsigned(Unknown),__ATOMIC_RELEASE);
    }
};
#if GK3_MAIN
extern GaokunRuntimeRate gRuntimeRate;
extern GaokunPanelHandoff gPanelHandoff;
void gaokun_refresh_idle(bool (*postScan)(void *), void *context);
bool gaokun_refresh_lost_touch();
#endif

// Counts only. No contact positions, raw HID reports or key data in boot logs.
struct GaokunTouchStats {
    uint32_t polls, low, packets, ioErrors, badLength, otherId, contacts;
    uint32_t direct, taps, drags, cancel, two, heldMs;
    uint32_t ready, matched, reports, down, up, hidErrors, lastError;
#if GK3_NATIVE_TOUCH
    uint32_t bound,peak,palms,bus,checksum,rawOk,rawUs,fwReset;
    uint32_t missingHeader,torn,realigned,guardReads,recoveries,dupes,irqLatch;
    uint32_t offlineRecoveries,prio;
    uint32_t idleEnabled,idleState,idleCmds,idleFrames,idleCmdErrors,idleMisses,idleFallbacks;
    uint32_t idleExitCmds,resetDrained;
    uint32_t stylusNoiseHits,stylusNoisePeak;
    uint32_t scanFreq,chargerNoiseFrames,noisePeak;
    uint32_t fhopEnabled,fhopCmds,fhopAcks,fhopErrors;
    uint32_t filterHz,timedScans;
    uint32_t noHdrZero,noHdrOnes,noHdrShifted,noHdrOther,lastBadHdr,lastShiftOff;
    uint32_t rateCmd,rateOk,rateZero,rateHeader,rateTorn,rateError;
    uint32_t rateRecovery,ratePending,rateProbe,rateArm,rateAttempts,rateBlank;
    uint32_t rateWindowUs,rateLeft,rateRight,rateFetch;
    uint32_t panelPitch,palmFullRej,palmFanRej;
    uint32_t spiHz,spiClkMode,spiSclkHz,spiClkCfg;
    uint32_t irqMode,irqFired,irqSpurious,irqStorm,irqForeignPin;
#endif
    static void bump(uint32_t &n) { __atomic_fetch_add(&n, 1U, __ATOMIC_RELAXED); }
    static uint32_t get(const uint32_t &n) { return __atomic_load_n(&n, __ATOMIC_RELAXED); }
    static void set(uint32_t &n, uint32_t value) { __atomic_store_n(&n, value, __ATOMIC_RELAXED); }
};
extern GaokunTouchStats gTouch;
