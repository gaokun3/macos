// SPDX-License-Identifier: BSD-2-Clause-Patent
// PMK8280 PON test. The existing button thread owns this state.
// Mode 3 observes the masked parent. Mode 4 dispatches one pending IRQ.
// No PDC changes. Always mask again, even if peripheral delivery is late.
template<class IO> static unsigned ponDeliver(IO &io) {
    if (!io.deliveryReady()) return 0;
    unsigned flags=0;
    if (io.setMasked(false)) {
        flags|=64;
        for (unsigned i=0;i<20 && !io.irqCount();++i) io.settle();
    }
    if (!io.setMasked(true)) flags|=32;
    if (io.irqCount()==1) flags|=128;
    if (io.irqCount()>1) flags|=32;
    return flags;
}
// Gate results: attempted, open, parent pending, closed, idle, unsafe.
template<class IO> static unsigned ponGateSample(IO &io, bool deliver=false) {
    if (!io.gateReady()) return 0;
    unsigned flags=1;
    io.gateWrite(1);
    if (io.gateRead()==1) {
        flags|=2;
        for (unsigned i=0;i<4;i++) {
            unsigned parent=io.parentState();
            if (parent & ~2u) { flags|=32; break; }
            if (parent==2) {
                flags|=4;
                if (deliver) flags|=ponDeliver(io);
                break;
            }
            if (i!=3) io.settle();
        }
    }
    io.gateWrite(0);
    if (io.gateRead()==0) flags|=8;
    for (unsigned i=0;i<4;i++) {
        unsigned parent=io.parentState();
        if (!parent) { flags|=16; break; }
        if (parent & ~2u) { flags|=32; break; }
        if (i!=3) io.settle();
    }
    return flags;
}
// Mode 5 opens forwarding before the key press. The IRQ masks itself.
// The worker owns the gate from open to close, including on timeout.
template<class IO> static unsigned ponDirectClose(IO &io, unsigned flags) {
    if (!io.setMasked(true)) flags|=32;
    io.directWrite(0);
    if (!io.gateRead()) flags|=8;
    for (unsigned i=0;i<8;i++) {
        if (!io.parentState()) { flags|=16; break; }
        if (i!=7) io.settle();
    }
    const unsigned calls=io.irqCount();
    if (calls==1) flags|=128;
    if (calls>1 || !io.configured() || (flags&24u)!=24u) flags|=32;
    io.recordGate(flags);
    return flags;
}
template<class IO> static bool ponDirectOpen(IO &io) {
    if (!io.directReady()) return false;
    unsigned flags=1;
    io.directWrite(1);
    if (io.gateRead()==1) {
        flags|=2;
        if (!io.parentState() && !io.pending() && io.setMasked(false)) {
            flags|=64;
            if (io.parentState()==1 && !io.irqCount()) {
                io.recordGate(flags);
                return true;
            }
        }
    }
    ponDirectClose(io,flags|32u);
    return false;
}
// Only mode 5 replaces the normal button delay. Enqueue before the second
// check so an IRQ arriving before thread_block cannot be lost.
enum PonWait { PonTick, PonWoken, PonRace, PonWaitError };
template<class Wait> static PonWait ponWaitOnce(Wait &wait) {
    if (wait.signaled()) return PonRace;
    if (!wait.beginWait()) return PonWaitError;
    if (wait.signaled()) {
        wait.cancel();
        return PonRace;
    }
    return wait.block();
}
struct PonProbe {
    enum : unsigned { Idle, Check, Listen, Armed, Checked, Hit, Expired, Failed, GateListen, IrqListen, DirectListen, Recycling, TimerClosed, AlarmClosed };
    enum : unsigned { Route=1, Parent, Map, Busy, Config, Enable, Verify, Read,
                      Disable, Clear, Restore, Unexpected, AckRejected, LatchRead,
                      LatchStuck, GateChanged, Sibling, PicStuck };
    unsigned status = Idle;
    bool gateTest = false, irqTest = false, direct = false;
    unsigned ticks = 0;
    uint64_t started = 0;

    // One atomic word: state, failure stage, observation flags, bus result.
    unsigned get() const { return __atomic_load_n(&status, __ATOMIC_ACQUIRE); }
    void publish(unsigned phase, unsigned error, unsigned evidence, unsigned bus) {
        __atomic_store_n(&status, phase | (error<<8) | (evidence<<16) | (bus<<24), __ATOMIC_RELEASE);
    }
    // Mode 5 is the only mode that publishes gate 67 while armed.
    // Require boot timer, level SPI 513 enabled on CPU0, priority 0xa0,
    // handler present, neither active nor pending. Ignore unrelated EC bits.
    bool napReady(unsigned gate,unsigned attached,unsigned calls,unsigned maskError,
                  uint32_t lines) const {
        return get()==(Armed|(1u<<16)) && gate==67 && attached==1 && !calls &&
               !maskError && (lines&0xff570fu)==0xa04709u;
    }
    // The route remains installed and masked. Only retire a single
    // acknowledged power event. A new isolated preflight is mandatory.
    bool recycle(unsigned gate, unsigned attached, unsigned *calls,
                 unsigned maskError, uint32_t lines) {
        unsigned old=get();
        if ((old & ~(2u<<16)) != (Hit|(125u<<16)) || gate!=219 || attached!=1 ||
            maskError || (lines&0xff570fu)!=0xa04708u ||
            !__atomic_compare_exchange_n(&status,&old,unsigned(Recycling),false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
        unsigned expected=1;
        if (!__atomic_compare_exchange_n(calls,&expected,0u,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            publish(Failed,Parent,0,0);
            return false;
        }
        publish(Idle,0,0,0);
        return true;
    }
    // A timer wake has no button event to consume. Require the worker
    // to have closed the gate, masked the parent and observed no IRQ.
    bool recycleTimer(unsigned gate, unsigned attached, unsigned *calls,
                      unsigned maskError, uint32_t lines) {
        unsigned old=TimerClosed|(25u<<16);
        return gate==91 && attached==1 && !maskError &&
               (lines&0xff570fu)==0xa04708u && !__atomic_load_n(calls,__ATOMIC_ACQUIRE) &&
               __atomic_compare_exchange_n(&status,&old,unsigned(Idle),false,
                                           __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
    bool request(unsigned mode) {
        unsigned old = get();
        if (mode==5) {
            if (old!=(Checked|(25u<<16)) && old!=(Expired|(25u<<16))) return false;
            return __atomic_compare_exchange_n(&status,&old,unsigned(DirectListen),false,
                                                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        }
        if (mode==3 || mode==4) {
            if (old != (Checked | (25u<<16))) return false;
            return __atomic_compare_exchange_n(&status,&old,unsigned(mode==4?IrqListen:GateListen),false,
                                                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        }
        if (!((mode == Check && (old == Idle ||
              // Require a fresh preflight for each complete, acknowledged event.
              (old & ~(128u<<16)) == (Hit | (127u<<16)))) ||
              (mode == Listen && ((old & 255) == Checked || (old & 255) == Expired)))) return false;
        return __atomic_compare_exchange_n(&status,&old,mode,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
    template<class IO> void stop(IO &io, unsigned error, unsigned evidence, unsigned bus, bool badRoute=false, bool releasedEdge=false, bool timer=false, bool alarm=false) {
        // CI67: a fresh latch can disappear when EN_CLR takes effect.
        // Remember a sole matching PIC bit while that latch is still known.
        const bool witnessed = !error && (evidence & 4u) &&
            io.parentMasked() && io.gateClosed() && io.pending() == kPowerBit;
        // EN_CLR is write-one-to-clear. Never restore by rewriting a whole byte.
        const unsigned disabled = io.write(0x16);
        if (disabled) { publish(Failed, Disable, evidence, disabled); return; }
        uint8_t en, latch;
        if (!io.read(0x15,en) || (en & kPowerBit) || !io.read(0x18,latch)) {
            publish(Failed, Restore, evidence, bus);
            return;
        }
        evidence |= 8;
        // Already masked at the PMIC. Only pulse on a fresh, isolated
        // debounced press with no enabled siblings. Cleanup still runs.
        if (gateTest && !direct && witnessed && (evidence & 2u) && !en &&
            !(latch & ~unsigned(kPowerBit)) && io.pending()==kPowerBit)
            io.sampleGate(irqTest);
        // The pre-mask observation alone never authorizes either clear.
        // If the latch vanished, require the same isolated IRQ after masking.
        if ((latch & kPowerBit) || witnessed) {
            evidence |= 4;
            const unsigned pending = io.pending();
            if (pending & kPowerBit) {
                evidence |= 32;
                if (pending != kPowerBit || !io.ackPower()) {
                    publish(Failed, pending != kPowerBit ? Sibling : AckRejected, evidence, bus);
                    return;
                }
                evidence |= 64;
            }
            if ((latch & kPowerBit) || (evidence & 64u)) {
                const unsigned ack = io.write(0x14);
                if (ack) { publish(Failed, Clear, evidence, ack); return; }
            }
        }
        // Allow for deassertion delay, without issuing a second clear.
        for (unsigned attempt=0; ; ++attempt) {
            if (!io.read(0x18,latch)) { publish(Failed, LatchRead, evidence, bus); return; }
            if (!io.parentMasked()) { publish(Failed, Parent, evidence, bus); return; }
            if (!io.gateClosed()) { publish(Failed, GateChanged, evidence, bus); return; }
            const unsigned pending = io.pending();
            if (pending & ~unsigned(kPowerBit)) { publish(Failed, Sibling, evidence, bus); return; }
            if (!pending && !(latch & kPowerBit)) break;
            if (attempt >= 3) {
                publish(Failed, pending ? PicStuck : LatchStuck, evidence, bus);
                return;
            }
            evidence |= 128;
            io.settle();
        }
        evidence |= 16;
        if (error) publish(Failed, error, evidence, bus);
        else if (badRoute) publish(Failed, Parent, evidence, bus);
        else if (alarm) {
            if (evidence==25u && !en && !latch && io.irqCount()==1) publish(AlarmClosed,0,evidence,0);
            else publish(Failed,Unexpected,evidence,0);
        }
        else if (timer) {
            if (evidence==25u && !en && !latch && !io.irqCount()) publish(TimerClosed,0,evidence,0);
            else publish(Failed,Unexpected,evidence,0);
        }
        else if (releasedEdge && get()==Check && witnessed &&
                 (evidence & ~128u)==125u && !en && !latch) {
            // The evidence flags mark a single retry. Only a clean
            // preflight on a later worker tick may publish Checked.
            io.recordRecheck();
            publish(Check,0,evidence,0);
        } else if ((get() & 255) == Check)
            publish((evidence & 6) ? Failed : Checked, (evidence & 6) ? Unexpected : 0, evidence, 0);
        else publish((evidence & 6) ? Hit : Expired, 0, evidence, 0);
    }
    template<class IO> void step(IO &io, bool down, bool timer=false, bool alarm=false) {
        const unsigned state = get() & 255;
        if (state == Check || state == Listen || state == GateListen ||
            state == IrqListen || state == DirectListen) {
            direct = state == DirectListen;
            irqTest = state == IrqListen || direct;
            gateTest = state == GateListen || irqTest;
            unsigned reason = io.open();
            if (reason) { publish(Failed, reason, 0, 0); return; }
            uint8_t rt,type,hi,lo,en,latch;
            if (!io.read(0x10,rt) || !io.read(0x11,type) || !io.read(0x12,hi) ||
                !io.read(0x13,lo) || !io.read(0x15,en) || !io.read(0x18,latch)) {
                publish(Failed, Read, 0, 0);
            } else if (down || ((rt | en | latch) & kPowerBit) || !io.quiet()) {
                publish(Failed, Busy, 0, 0);
            } else if (gateTest && (en || latch || !io.parentReady())) {
                publish(Failed, Parent, 0, 0);
            } else if (!(type & hi & kPowerBit) || (lo & kPowerBit)) {
                publish(Failed, Config, 0, 0);
            } else if (irqTest && !io.attachMasked()) {
                publish(Failed, Parent, 0, 0);
            } else {
                const unsigned bus = io.write(0x15);
                if (bus) publish(Failed, Enable, 0, bus);
                else if (!io.read(0x15,en) || !(en & kPowerBit))
                    stop(io, Verify, 0, 0);
                else if (state == Check) {
                    // An edge while delivery was disabled can appear only
                    // after EN_SET. EN_CLR may hide the PMIC latch while the
                    // arbiter still reports it. Observe both before masking.
                    io.settle();
                    if (!io.read(0x18,latch) || !io.read(0x10,rt)) {
                        stop(io,Read,1,0);
                    } else if (rt & kPowerBit) {
                        stop(io,Busy,1,0);
                    } else if (latch==kPowerBit && en==kPowerBit &&
                               io.parentMasked() && io.gateClosed() && io.pending()==kPowerBit) {
                        // stop() requires a second isolated observation
                        // before masking and revalidates before the ACK.
                        stop(io,0,5,0,false,true);
                    } else {
                        stop(io,(latch & kPowerBit) ? Unexpected : 0u,1,0);
                    }
                }
                else if (direct && (en!=kPowerBit || !ponDirectOpen(io)))
                    stop(io, Parent, 1, 0);
                else {
                    ticks = 0;
                    started = io.time();
                    publish(Armed, 0, 1, 0);
                    return;
                }
            }
            io.close();
        } else if (state == Armed) {
            uint8_t latch;
            const bool read=io.read(0x18,latch);
            if (direct) {
                const bool key=read && (latch & kPowerBit);
                const bool quiet=read && !down && !key && !io.irqCount() && io.directLive();
                if (!timer && quiet && ++ticks<7200 && !io.expired(started)) return;
                const unsigned flags=ponDirectClose(io,67);
                // A parent interrupt alone cannot authorize clearing another source.
                const bool event=key || down;
                const bool rtc=alarm && !event && !timer;
                const bool good=rtc ? flags==219u && !io.pending() :
                    (event ? flags==219u : (quiet && flags==91u && !io.pending()));
                stop(io, !read?Read:0u, 1u | (down?2u:0u) | (key?4u:0u), 0, !good, false, timer,rtc);
            } else if (!read) stop(io, Read, 1, 0);
            else if (down || (latch & kPowerBit) || ++ticks >= 7200 || io.expired(started))
                stop(io, 0, 1u | (down ? 2u : 0u) | ((latch & kPowerBit) ? 4u : 0u), 0);
            else return;
            io.close();
        }
    }
};
