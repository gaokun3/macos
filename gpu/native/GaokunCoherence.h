// SPDX-License-Identifier: BSD-2-Clause-Patent
// Data test adapted from sheng 358df51 GpuPowerProbe::coherenceProbe and
// gts8wifi 61fc580 Gts8GpuProbe. No CPU mapping with conflicting attributes:
// an adjacent NC control witnesses both stale reads and stale cached loads.
// Use only before publication, with a drained CP, never on a client buffer.
#pragma once
#include <stdint.h>
#include "AdrenoPM4.h"

namespace gaokun::coh {
constexpr unsigned page=4096, words=page/4, bytes=4*page;
constexpr uint64_t base=0x18000000, step=2*bytes;
constexpr unsigned packetWords=4*6+1;
enum Outcome : unsigned { Off, Setup, Control, Mismatch, Data, Shader, Enabled, Unsafe };
struct Result {
    unsigned status=Off, attempts=0, staleRead=0, staleWrite=0, read=0, write=0;
    unsigned cp=0, shader=0;
};
inline bool requested(unsigned flag, unsigned nm, bool timed, bool scoped, bool irq) {
    return flag==1 && nm==6 && timed && scoped && irq;
}
// BO5 scanout never changes its GOP attributes or defers the source flush.
// The temporary CP/graphics probes have already retired here. Activate only
// for future client imports after the packed pair and cache index are ready.
inline bool importsQualified(const Result &r,bool scanout,bool flex,bool walk) {
    return scanout && flex && !walk && r.status==Shader && r.attempts>=1 &&
        r.attempts<=8 && r.cp==r.attempts && r.shader==2 && r.read==words &&
        r.write==words && r.staleRead>=48 && r.staleRead<=64 &&
        r.staleWrite>=48 && r.staleWrite<=64;
}
inline bool packet(uint32_t (&batch)[packetWords]) {
    // Linux adreno_pm4.xml CP_MEMCPY (A6XX+), DWORDS, src lo/hi, dst lo/hi.
    uint32_t copy=0,wait=0;
    if(AdrenoPM4Type7(0x75,5,&copy) || AdrenoPM4Type7(0x12,0,&wait))return false;
    auto *w=batch;
    for(unsigned k=0;k<4;k++) {
        const uint64_t src=base+(k/2)*step+(k%2)*2*page, dst=src+page;
        *w++=copy; *w++=words; *w++=uint32_t(src); *w++=uint32_t(src>>32);
        *w++=uint32_t(dst); *w++=uint32_t(dst>>32);
    }
    *w=wait;
    return true;
}
inline void order() {
#if defined(__aarch64__)
    __asm__ volatile("dsb sy":::"memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
// The second copy's source is clean. Its destination is prefetched with
// the *old* value. Never invalidate either destination before the CPU reads.
template<class Memory> struct Probe {
    Memory mem[2];
    uint64_t handles[2]{};
    Result result{};
    bool started=false;
    static constexpr uint32_t pattern(unsigned lane,unsigned attempt,unsigned section,unsigned i) {
        return (0x11000000u*(section+1)) | (lane<<20) | (attempt<<16) | i;
    }
    bool seed(unsigned round) {
        for(unsigned lane=0;lane<2;lane++) {
            auto *p=static_cast<volatile uint32_t *>(mem[lane].mapping());
            for(unsigned j=0;j<4;j++)
                for(unsigned i=0;i<words;i++)p[j*words+i]=pattern(lane,round,j,i);
            if(mem[lane].publishForDevice(0,bytes,true))return false;
        }
        auto *a=static_cast<volatile uint32_t *>(mem[0].mapping());
        auto *b=static_cast<volatile uint32_t *>(mem[1].mapping());
        // Interleave stores and loads so the two lanes see the same pressure.
        for(unsigned i=0;i<words;i++) {
            a[i]=pattern(0,round,4,i); b[i]=pattern(1,round,4,i);
            if(a[3*words+i]!=pattern(0,round,3,i) || b[3*words+i]!=pattern(1,round,3,i))return false;
        }
        order();
        return true;
    }
    Outcome check(unsigned round) {
        auto &r=result;
        auto *a=static_cast<volatile uint32_t *>(mem[0].mapping());
        auto *b=static_cast<volatile uint32_t *>(mem[1].mapping());
        r.staleRead=r.staleWrite=r.read=r.write=0;
        order();
        for(unsigned i=0;i<words;i++) {
            const auto w=b[3*words+i], old=a[3*words+i];
            r.write+=w==pattern(1,round,2,i);
            if(old!=pattern(0,round,3,i) && old!=pattern(0,round,2,i))return Mismatch;
            if(!(i%16))r.staleWrite+=old==pattern(0,round,3,i);
        }
        for(unsigned i=0;i<words;i++) {
            const auto d=a[words+i];
            if(d!=pattern(0,round,0,i) && d!=pattern(0,round,4,i))return Mismatch;
            if(!(i%16))r.staleRead+=d==pattern(0,round,0,i);
            r.read+=b[words+i]==pattern(1,round,4,i);
        }
        if(r.read!=words || r.write!=words)return Mismatch;
        // After the unassisted comparison, confirm the NC copy really ran.
        for(unsigned lane=0;lane<2;lane++) {
            auto *p=static_cast<volatile uint32_t *>(mem[lane].mapping());
            if(mem[lane].acquireDeviceWrites(3*page,page))return Mismatch;
            for(unsigned i=0;i<words;i++)
                if(p[3*words+i]!=pattern(lane,round,2,i) || p[i]!=pattern(lane,round,4,i) ||
                   p[2*words+i]!=pattern(lane,round,2,i))return Mismatch;
        }
        return r.staleRead>=48 && r.staleWrite>=48 ? Data : Control;
    }
    template<class Port> Outcome run(Port &port,unsigned trial) {
        if(started || !trial || trial>UINT32_MAX-10 || !port.ready() ||
           port.ring.completedFence()!=trial || port.ring.lastSubmitted()!=trial)return Unsafe;
        started=true;
        auto &r=result;
        uint32_t batch[packetWords]{};
        if(!packet(batch))return Setup;
        for(unsigned i=0;i<2;i++) {
            auto &m=mem[i];
            if(m.allocate(bytes,36,true,bytes) || !m.mapping() || m.bytes()!=bytes ||
               uintptr_t(m.mapping())%bytes || !port.normal(m))return Setup;
            if(port.vm.map(&m,0,base+step*i,3,i,2+i,&handles[i]) ||
               !handles[i] || !port.ready())return Unsafe;
        }
        if(handles[0]==handles[1] || mem[0].mapping()==mem[1].mapping())return Unsafe;
        for(unsigned round=1;round<=8;round++) {
            r.attempts=round;
            if(!seed(round))return Mismatch;
            uint32_t seq=0,seen=0;
            if(!port.ready() || port.ring.submit(batch,packetWords,&seq) || seq!=trial+round ||
               port.ring.wait(seq,&port.clock,200000,&seen)!=NativeAdrenoRingFenceComplete ||
               seen!=seq || port.ring.completedFence()!=seq || !port.ready())return Unsafe;
            ++r.cp;
            const auto verdict=check(round);
            if(verdict!=Control)return verdict;
        }
        return Control;
    }
    template<class Port> Outcome execute(Port &port,unsigned trial) {
        auto rc=run(port,trial);
        // Don't touch memory or reuse addresses after an ambiguous completion.
        if(rc!=Unsafe)for(unsigned i=0;i<2;i++) {
            if(!port.ready() || (handles[i] && (mem[i].publishForDevice(0,bytes,true) || port.vm.unmap(handles[i]))) ||
               !port.ready() || (mem[i].mapping() && mem[i].release())) {
                rc=Unsafe;
                break;
            }
        }
        result.status=rc;
        return rc;
    }
};
} // namespace gaokun::coh
