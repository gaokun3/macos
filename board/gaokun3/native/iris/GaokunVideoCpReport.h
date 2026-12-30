// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
namespace gaokun::video::cp {
struct Report {
    unsigned step=0,code=0,leaves=0,seen=0,attached=0,fsr=0,ctl=0,attr2=0,ttbr=0;
    bool held=false,restored=false;
};
// Per-attempt ownership record. No frame addresses cross the sysctl.
constexpr unsigned maxJobs=3;
struct Job {
    unsigned index=0;
    Report bank{};
    uint64_t *cpu=nullptr;
    uint64_t table=0,data=0;
    unsigned grants=0,returned=0,held=0;
    bool ready=false,drained=false;
};
#ifdef GK3_IRIS_AVC
struct Allocation;
Allocation *acquire(Job &);
bool relinquish(Allocation *,Job &);
bool releaseAfterReset(bool stopped);
#endif
int withGrant(Job &,int (*start)(Job &));
int duringBoot(Job &,void *,int (*run)(void *,bool));
bool exercise(Report &status,bool inspect,uint64_t *cpu,uint64_t pt,uint64_t data);
}
