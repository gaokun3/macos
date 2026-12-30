// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunAlarm.h"

namespace GaokunAlarm {
// Only the button worker calls these methods. Never use SPMI in the IRQ
// handler or CPU sleep loop. The comparator uses raw seconds, not UTC.
struct Trial {
    uint32_t target=0, evidence=0, retained=0;
    bool backstop=false, cancelled=false;
    bool edge=false, programmed=false, enabled=false, forwarded=false;
    static bool baseline(State s,uint32_t expected=0) {
        if (s.target!=expected) return false;
        s.target=0;
        return s.idle() && !s.type && s.high==Bit && !s.low;
    }
    // Comparator RT is level-sensitive and can stay high after all
    // writable state has been restored. Never acknowledge a second time.
    static unsigned residue(State s,uint32_t expected=0) {
        if (baseline(s,expected)) return 0;
        if (s.rt!=Bit) return 21;
        s.rt=0;
        return baseline(s,expected) ? 22u : 21u;
    }
    template<class IO> unsigned start(IO &io,bool wake,bool borrow=false,uint32_t previous=0,bool allowKey=false) {
        State s{};
        uint32_t now=0;
        if (!io.route() || !snapshot(io,s) ||
            !io.counter(now) || !now || now>0xffffff00u) return 1;
        // The explicit desktop check may borrow a disabled, expired target.
        // A subsequent wake must observe the exact value verified on desktop.
        // Reject future, recent and ambiguous (possibly wrapped) timestamps.
        if (borrow) {
            if (!s.target || s.target>=now || now-s.target<60u ||
                now-s.target>=0x80000000u ||
                (wake && previous!=s.target) || (!wake && previous)) return 1;
        } else if (s.target || previous) return 1;
        if (!baseline(s,s.target)) return 1;
        retained=s.target;
        if (allowKey && !wake) return 1;
        backstop=allowKey;
        target=now+(allowKey ? 90u : wake ? 15u : 4u);
        if (retained && (!io.route() || !snapshot(io,s) || !baseline(s,retained))) return 1;
        if (!io.write(0x11,Bit)) return 2;
        edge=true;
        if (!snapshot(io,s) || s.type!=Bit) return 3;
        s.type=0;
        if (!baseline(s,retained)) return 3;
        if (!io.write(0x40,target)) return 4;
        programmed=true;
        if (!io.target(s.target) || s.target!=target) return 5;
        // Linux qpnpint_irq_unmask pairs LATCHED_CLR and EN_SET. A
        // disabled edge can reappear at enable even after an idle read.
        if (!snapshot(io,s) || s.enable || s.latch || s.pending || s.rt ||
            s.ctrl || s.status || s.gate || s.type!=Bit || s.high!=Bit || s.low ||
            s.target!=target || !io.write(0x14,Bit|(Bit<<8))) return 6;
        enabled=true;
        if (!snapshot(io,s) || s.enable!=Bit || s.latch || s.rt || s.pending ||
            s.status || s.ctrl || s.gate || s.target!=target || s.type!=Bit) return 7;
        if (!io.write(0x46,0x80)) return 8;
        if (!snapshot(io,s) || s.ctrl!=0x80 || s.target!=target || s.pending ||
            s.rt || s.latch || s.status || s.gate || s.enable!=Bit ||
            !io.counter(now) || now>=target-1) return 9;
        if (wake) {
            forwarded=true;
            if (!io.forward(true)) return 10;
        }
        return 0;
    }
    template<class IO> unsigned stop(IO &io,bool &fired) {
        fired=false;
        cancelled=false;
        if (!(edge || programmed || enabled || forwarded)) return 0;
        if (forwarded && !io.forward(false)) return 11;
        State s{};
        uint32_t now=0;
        if (!io.route() || !snapshot(io,s) || s.gate ||
            s.target!=(programmed ? target : retained) ||
            (s.ctrl && (s.ctrl!=0x80 || !programmed || s.target!=target)) ||
            (s.enable && (!enabled || s.enable!=Bit))) return 12;
        const bool sampled=programmed && io.counter(now);
        evidence=(s.pending==Bit?1u:0u)|(s.latch==Bit?2u:0u)|
                 ((s.rt&Bit)?4u:0u)|((s.status&1u)?8u:0u)|
                 (sampled && now>=target && now-target<=2?16u:0u);
        // A shared IRQ alone cannot identify the key. Record early cancellation
        // only with the timer still running, well before its deadline. The
        // separate PON latch and key counts establish the actual wake source.
        const bool early=backstop && enabled && forwarded && s.ctrl==0x80 &&
            s.enable==Bit && !s.status && !s.rt && !s.pending && !s.latch &&
            sampled && now>=target-90u && now<target-2u;
        if (s.ctrl && !io.write(0x46,0)) return 13;
        if (enabled && !io.write(0x16,Bit)) return 14;
        State after{};
        if (!snapshot(io,after) || after.enable || after.ctrl || after.gate ||
            (after.pending&~Bit) || (after.latch&~Bit) || (after.status&~1u)) return 15;
        const bool quiet=!after.pending && !after.latch && !after.status && !after.rt;
        if (after.status && (!programmed || !io.write(0x48,0))) return 16;
        if (after.pending && (!enabled || !io.ack())) return 17;
        if ((after.latch || after.pending) && (!enabled || !io.write(0x14,Bit))) return 18;
        if (programmed && (after.target!=target || !io.write(0x40,retained))) return 19;
        if (edge && (after.type!=Bit || !io.write(0x11,0))) return 20;
        if (!snapshot(io,after)) return 21;
        const unsigned rc=residue(after,retained);
        if (rc==21) return rc;
        cancelled=early && quiet && !rc;
        fired=enabled && s.target==target && (evidence&19u)==19u;
        return rc;
    }
};
}
