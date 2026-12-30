// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunAlarmTrial.h"
namespace GaokunAlarm {
struct Channel : Observer {
    IOMemoryMap *map=nullptr;
    volatile uint32_t *regs=nullptr;
    bool uncertain=false;
    bool route() const {return !uncertain && inspect().valid();}
    bool open() {
        constexpr uint64_t base=0x0c600000ULL+Apid*0x10000ULL;
        if (!route() || !g_rtcEnabled || g_rtcRc || g_rtcApid!=485) return false;
        map=gaokun_spmi::mapMmio(base,0x4000);
        if (!map || !map->getVirtualAddress() || map->getPhysicalAddress()!=base ||
            map->getLength()!=0x4000) return false;
        regs=reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return true;
    }
    void close() {
        regs=nullptr;
        if (map) map->release();
        map=nullptr;
    }
    bool counter(uint32_t &v) const { return !readCounter(g_rtcApid,&v); }
    bool channel(uint32_t &gate,uint32_t &pending) const {
        gate=regs[0x100/4];
        pending=regs[0x104/4];
        __asm__ volatile("dsb oshld" ::: "memory");
        return true;
    }
    bool forward(bool on) const {
        if (!route() || (on && (regs[0x100/4] || regs[0x104/4]))) return false;
        regs[0x100/4]=unsigned(on);
        __asm__ volatile("dsb sy" ::: "memory");
        return regs[0x100/4]==unsigned(on);
    }
    bool ack() const {
        if (!route() || regs[0x100/4] || regs[0x104/4]!=Bit) return false;
        regs[0x108/4]=Bit;
        __asm__ volatile("dsb sy" ::: "memory");
        return true;
    }
    // v5 EXT_WRITEL. Only the comparator accepts a four-byte transfer.
    // Timeouts poison the writer until reboot, even for cleanup.
    __attribute__((noinline)) bool write(unsigned off,uint32_t value) {
        using namespace gaokun_spmi;
        switch (off) {
            case 0x40: break;
            case 0x46: if (value && value!=128) return false; break;
            case 0x48: if (value) return false; break;
            case 0x11: if (value && value!=Bit) return false; break;
            case 0x14: if (value!=Bit && value!=(Bit|(Bit<<8))) return false; break;
            case 0x16: if (value!=Bit) return false; break;
            default: return false;
        }
        if (!regs || uncertain || !lockEnter()) return false;
        bool ok=false;
        if ((g_arb.core[kApidMapV5/4+Apid]&0x010fff00u)==(0x01000000u|(Ppid<<8)) &&
            !(g_arb.cnfg[kOwnerV5/4+Apid]&7u) && !regs[0x100/4]) {
            regs[0x10/4]=value;
            __asm__ volatile("dsb st" ::: "memory");
            const unsigned count=off==0x40 ? 3u : unsigned(off==0x14 && value>255);
            regs[0]=(off<<4)|count;
            __asm__ volatile("dsb sy" ::: "memory");
            uncertain=true;
            for (unsigned i=0;i<1000;i++) {
                const auto st=regs[0x08/4];
                if (st&1u) { uncertain=false; ok=!(st&14u); break; }
                IODelay(1);
            }
        }
        lockLeave();
        return ok;
    }
};
}
namespace GaokunAlarm {
enum : unsigned { Off, Check, Checking, Verified, Requested, Armed, Delivered, Failed, Settling, WakeSettling, CheckExpired, Cancelled };
static constexpr unsigned Backstop=1u<<8;
static unsigned result;
static Trial trial;
static Channel channel;
static uint64_t since;
static unsigned retries;
static uint64_t ticks() {
    uint64_t now;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0":"=r"(now));
    return now;
}
static void publish(unsigned phase,unsigned start=0,unsigned stop=0) {
    __atomic_store_n(&result,phase|(start<<8)|(stop<<16)|(trial.evidence<<24),__ATOMIC_RELEASE);
}
}
extern "C" int gaokun_alarm_action(int);
extern "C" int gaokun_alarm_action(int mode) {
    using namespace GaokunAlarm;
    unsigned old=__atomic_load_n(&result,__ATOMIC_ACQUIRE);
    if (!mode) return int(old);
    if (mode==3 && old==Off)
        return __atomic_compare_exchange_n(&result,&old,CheckExpired,false,
                                           __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ? 0 : -1;
    if (mode==4 && (old&255)==Verified)
        return __atomic_compare_exchange_n(&result,&old,Requested|Backstop,false,
                                           __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ? 0 : -1;
    if ((mode==1 && old==Off) || (mode==2 && (old&255)==Verified))
        return __atomic_compare_exchange_n(&result,&old,mode==1?Check:Requested,false,
                                           __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ? 0 : -1;
    return -1;
}
// Called from buttonsThread only. Wait for PON to claim the parent before
// forwarding, and sample the alarm before retiring the PON listener.
extern "C" bool gaokun_alarm_tick(bool,bool,unsigned,bool);
extern "C" bool gaokun_alarm_tick(bool idle,bool ready,unsigned calls,bool timer) {
    using namespace GaokunAlarm;
    const unsigned current=unsigned(gaokun_alarm_action(0));
    const unsigned phase=current&255;
    if (phase==Settling || phase==WakeSettling) {
        State s{};
        if (++retries>128 || ticks()-since>3ull*19200000ull ||
            !channel.route() || !snapshot(channel,s) || Trial::residue(s,trial.retained)==21) {
            channel.close();
            publish(Failed,0,21);
        } else if (Trial::baseline(s,trial.retained)) {
            channel.close();
            publish(phase==Settling ? Verified : Delivered);
        }
        return false;
    }
    if (phase==Check || phase==CheckExpired || phase==Requested) {
        const bool wake=phase==Requested;
        if (wake && !ready) return false;
        const uint32_t previous=wake ? trial.retained : 0;
        const bool borrow=phase==CheckExpired || previous!=0;
        trial=Trial{};
        const unsigned rc=((wake || idle) && channel.open())
            ? trial.start(channel,wake,borrow,previous,wake && (current&Backstop)) : 22;
        if (rc) {
            bool ignored;
            const unsigned cleanup=trial.stop(channel,ignored);
            channel.close();
            publish(Failed,rc,cleanup);
        } else {
            since=ticks();
            publish(wake?Armed:Checking);
        }
        return false;
    }
    if (phase!=Checking && phase!=Armed) return false;
    const bool wake=phase==Armed;
    uint32_t gate=0,pending=0;
    channel.channel(gate,pending);
    if (gate==unsigned(wake) && !timer && !calls && (wake || !pending) &&
        ticks()-since<(trial.backstop?93ull:wake?18ull:6ull)*19200000ull) return false;
    bool fired=false;
    const unsigned cleanup=trial.stop(channel,fired);
    const bool matched=fired && (wake ? (calls==1 && !timer) : (!calls && idle));
    if (cleanup==22 && matched) {
        since=ticks();
        retries=0;
        publish(wake?WakeSettling:Settling);
        return wake;
    }
    channel.close();
    if (wake && !cleanup && trial.cancelled && calls==1 && !timer) {
        publish(Cancelled);
        return false;
    }
    const bool good=!cleanup && matched;
    publish(good?(wake?Delivered:Verified):Failed,0,cleanup);
    return good && wake;
}
