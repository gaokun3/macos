// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <stddef.h>
class IOMemoryDescriptor;
namespace gaokun::video {
struct VideoShutdown;
namespace gen1 {struct iris_core;}
namespace runtime {
constexpr unsigned serviceStage=17;
bool published();
void record(unsigned stage, int result, unsigned verified);
int publish(); // Manual qualification via actual frame tests.
int publishAtBoot(bool vp9=false); // Only after readyForVideoHost on the pinned firmware.
int pump(gen1::iris_core &, const VideoShutdown *clocks=nullptr);
int cycle(bool &prePowerHold);
int map(IOMemoryDescriptor *,uint64_t,uint64_t,uint32_t *);
int unmap(uint32_t,uint64_t);
bool reclaim();
void confirmColdShutdown();
#ifdef GK3_IRIS_AVC
bool mayEncode();
bool closeEncoderAfterReset(bool stopped);
#endif
}
}
