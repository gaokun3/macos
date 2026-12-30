// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compiled with the pinned R35 clock reader, sharing its SPMI observer lock.
#include "GaokunAlarm.h"

namespace GaokunAlarm {
static Route inspect() {
    using namespace gaokun_spmi;
    Route r;
    if (!lockEnter()) return r;
    if (g_arb.ok && g_arb.version>=kVerV5Min && g_arb.version<kVerV7Min &&
        g_arb.apids>Apid && g_arb.apids<=512) {
        for (unsigned i=0; i<g_arb.apids; ++i) {
            const uint32_t entry=g_arb.core[kApidMapV5/4+i];
            if (((entry>>8)&0xfffu)==Ppid) r.observe(i,entry,g_arb.cnfg[kOwnerV5/4+i]);
        }
    }
    lockLeave();
    return r;
}
struct Observer {
    bool channel(uint32_t &gate,uint32_t &pending) const {
        constexpr uint64_t base=0x0c600000ULL+Apid*0x10000ULL;
        auto *mem=IODeviceMemory::withRange(base,0x4000);
        if (!mem) return false;
        auto *map=mem->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
        mem->release();
        if (!map) return false;
        const auto *p=reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress());
        const bool valid=p && map->getPhysicalAddress()==base && map->getLength()==0x4000 &&
            (map->getMapOptions()&(kIOMapCacheMask|kIOMapReadOnly))==(kIOMapInhibitCache|kIOMapReadOnly);
        if (valid) {
            gate=p[0x100/4];
            pending=p[0x104/4];
            __asm__ volatile("dsb oshld" ::: "memory");
        }
        map->release();
        return valid;
    }
    bool byte(uint8_t off,uint8_t &v) const {
        return !gaokun_spmi::readObs8(Apid,off,&v);
    }
    bool target(uint32_t &v) const {
        return !gaokun_spmi::readObsStable(Apid,0x40,4,&v);
    }
};
}
extern "C" int gaokun_alarm_snapshot(char *,size_t);
extern "C" int gaokun_alarm_snapshot(char *text,size_t cap) {
    using namespace GaokunAlarm;
    if (!g_rtcEnabled || g_rtcRc || g_rtcApid<0) return 0;
    const Route r=inspect();
    State s{};
    Observer b;
    uint32_t start=0,end=0;
    const bool ok=r.valid() && !readCounter(g_rtcApid,&start) && snapshot(b,s) &&
                  !readCounter(g_rtcApid,&end) && end-start<=1u;
    const int n=snprintf(text,cap,"v=1 ok=%u rtc=%d raw=%u target_raw=%u apid=%u matches=%u local=%u flags=%u"
        " gate=%u pending=%u ctrl=%u status=%u rt=%u type=%u high=%u low=%u en=%u latch=%u target_set=%u idle=%u",
        unsigned(ok),g_rtcApid,end,ok ? s.target : 0u,r.apid,r.matches,r.local,r.flagged,s.gate,s.pending,
        s.ctrl,s.status,s.rt,s.type,s.high,s.low,s.enable,s.latch,unsigned(s.target!=0),unsigned(ok && s.idle()));
    return n>0 && size_t(n)<cap ? n+1 : 0;
}
