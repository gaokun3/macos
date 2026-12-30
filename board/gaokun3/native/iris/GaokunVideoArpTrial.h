// SPDX-License-Identifier: GPL-2.0-only
// The optional CB15 check happens strictly between grants and reclaims.
// Do not release either page span while a walk might still be possible.
#pragma once
#include "GaokunVideoArp.h"
namespace gaokun::video::arp {
struct Reply {
    int64_t status;
    uint64_t result;
    uint64_t handle=0;
    bool ok() const {return !status && !result;}
    // An interrupted/sleeping call may still own its command page.
    bool pending() const {return status>0;}
};
struct Outcome {
    unsigned grants=0,returns=0,held=0;
    bool created=false,deleted=false;
    int step=0;
    Reply error{};
};
enum : unsigned { kControl=1, kTable=2, kPayload=4 };
enum class Mapping { passed, rejected, retain };
template<class Bus>
struct Grant {
    Bus &bus;
    Outcome &out;
    Reply bridge{};
    void mark(int step,Reply reply) {
        if (!out.step) {out.step=step;out.error=reply;}
    }
    bool change(Region kind,Direction op,int step) {
        const auto ctl=bus.control(), table=bus.tables(), data=bus.payload();
        auto *cpu=bus.commands();
        u64 args[4]{};
        const bool share=kind==Region::table;
        const auto bit=share ? kTable : kPayload;
        if (!prepare(cpu,ctl,share ? table : data,kind,op,args)) {
            mark(step,{-1,0});
            return false;
        }
        const Reply reply=bus.assign(args,kAssignInfo);
        if (!reply.ok()) {
            mark(step,reply);
            // A nonzero target status does not prove the transaction never
            // began. Quarantine even a rejected grant until reboot.
            out.held|=bit;
            if (reply.pending()) out.held|=kControl;
            return false;
        }
        if (op==Direction::grant) {out.grants|=bit;out.held|=bit;}
        else {out.returns|=bit;out.held&=~bit;}
        return true;
    }
    bool begin() {
        out={};
        const auto ctl=bus.control(), table=bus.tables(), data=bus.payload();
        u64 args[4]{};
        auto *cpu=bus.commands();
        if (!cpu || (uintptr_t(cpu)&63) || !ctl.valid(page) || !table.valid(page) ||
            !data.valid(arpBytes) || ctl.base==table.base ||
            (ctl.base>=data.base && ctl.base<data.base+data.size) ||
            (table.base>=data.base && table.base<data.base+data.size) ||
            !prepare_bridge(ctl.base,ctl.size,args)) {out.step=1; return false;}
        bridge=bus.create(args);
        if (!bridge.ok()) {
            mark(2,bridge);
            if (bridge.pending()) out.held=kControl;
            return false;
        }
        out.created=true;
        return change(Region::table,Direction::grant,3) &&
               change(Region::buffer,Direction::grant,4);
    }
    bool end(Mapping how) {
        if (!out.created || out.deleted) return false;
        if (how!=Mapping::passed) mark(8,{-1,0});
        if (how!=Mapping::retain && !(out.held&kControl)) {
            if (out.grants&kPayload) change(Region::buffer,Direction::reclaim,5);
            if ((out.grants&kTable) && !(out.held&kControl)) change(Region::table,Direction::reclaim,6);
        }
        if (!(out.held&kControl)) {
            const Reply drop=bus.remove(bridge.handle);
            if (drop.ok()) out.deleted=true;
            else {mark(7,drop);out.held|=kControl;}
        }
        return !out.step && out.deleted && !out.held && out.grants==6 && out.returns==6;

    }
};
template<class Bus, class Check>
bool trial(Bus &bus,Outcome &out,Check check) {
    Grant<Bus> grant{bus,out};
    const bool ready=grant.begin();
    return grant.end(ready ? check() : Mapping::rejected);
}
template<class Bus>
bool trial(Bus &bus,Outcome &out) {
    return trial(bus,out,[]{return Mapping::passed;});
}
}
