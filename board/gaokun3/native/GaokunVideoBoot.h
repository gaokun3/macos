// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>

#if (defined(GK3_IRIS_ARP_TRIAL) || defined(GK3_IRIS_AVC)) && GK3_IRIS_VT
#include "iris/GaokunVideoCpReport.h"
#endif
namespace gaokun::video {
struct FirmwareDomain;
struct VideoShutdown;
struct FrameArena {
    static constexpr uint32_t limit=24u<<20;
    uint8_t *cpu = nullptr;
    uint32_t iova = 0, used = 0;
    void (*sync)(const volatile void *,size_t) = nullptr;
};
struct DecodeReport {
    uint32_t irqs=0, wakeups=0, waits=0, allocated=0;
    uint32_t rebound=0, changes=0, fwMin=0, width=0, height=0, bitDepth=0, property=0;
    uint32_t in=0, out=0, pic=0, references=0, flags=0, filled=0, eos=0;
    uint32_t stream=0, tag=0, code=0, digest=0, last=0;
    uint64_t pts=0;
    bool matched=false;
    uint32_t pc=0, mode=0, matches=0, copied=0, timeout=0, qrd=0, qwr=0, ctl=0, line=0;
};
struct BootReport {
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
    cp::Job *picture=nullptr;
    bool encoderProbe=false;
    unsigned encoderOpened=0,encoderClosed=0,debugSize=0,debugWords=0;
#endif
    unsigned debugEnabled=0, debugInvalid=0, debugType=0, debugHints=0, sfrHints=0;
    DecodeReport dec{};
    // Explicitly select the sc8280xp-el2-board video-firmware child.
    // Never fall back to a second boot method after a failed launch.
    bool separate = false, retained = false, restored = false;
    unsigned fwPhase = 0, fwResult = 0, fwFault = 0, fwLeaves = 0;
    unsigned phase = 0, replies = 0, debug = 0, sessions = 0, verified = 0;
    uint32_t support0 = 0, support1 = 0, dma32 = 0;
    uint32_t caps = 0, queryErrors = 0;
    uint32_t scm0 = 0, scm1 = 0, stop0 = 0, stop1 = 0;
    uint32_t status = 0, irq = 0, cmd = 0, msg = 0, error = 0;
    uint32_t read = 0, written = 0;
    bool live = false;
    int noc = 0;
    bool hwOff = false;
    uint32_t aonLpi = 0, cpuLpi = 0, debugLpi = 0;
    bool canRelease() const { return !live && !noc && !retained; }
    char version[64]{};

    // queryBootServices bits 0..4 are the PAS lifecycle. The authenticated
    // VPU2 path also requires MP_VIDEO_VAR (bit 5) after AUTH_AND_RESET.
    // Refuse before INIT_IMAGE if shutdown or protection is unavailable.
    bool canBoot() const {
        constexpr uint32_t required = 0x3f;
        return (caps & required) == required && !(queryErrors & required);
    }
};
void queryBootServices(BootReport &);
// Only the stage-1 survey asks if the firmware advertises the operation.
// This does not establish permission to transfer pages or use the encoder.
int queryAssignSupport();
constexpr int availability(int64_t rc, uint64_t value) {
    return rc || value>1 ? -1 : static_cast<int>(value);
}

// The capability query is independent of the video clocks and queue mappings.
// Stage 4 still tests allocation and teardown if the launch path is unavailable.
inline int preflightBoot(unsigned stage, BootReport &report, bool child = false) {
    report.separate = false;
    if (stage < 4) return 0;
    report.caps = report.queryErrors = 0;
    queryBootServices(report);
    if (child && stage >= 5) {
        // Only the reviewed EL2 handoff. Other firmware configurations
        // must first be surveyed. An unavailable call alone is not proof.
        if (report.caps != 0x39f || report.queryErrors) return -195;
        report.separate = true;
        return 0;
    }
    return stage >= 5 && !report.canBoot() ? -159 : 0;
}

int testBoot(unsigned stage, void *uc, uint32_t iova, BootReport &, FirmwareDomain *, const VideoShutdown &, FrameArena *);
} // namespace gaokun::video
