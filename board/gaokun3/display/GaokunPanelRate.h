// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunDsiProbe.h"
#include "GaokunPanelMode.h"

// gaokun3-dev/linux-patches 023f5d79fe81, flavors/android/patches/drm/0040.
// UEFI's E2=10 can preserve the picture but stop TDDI scanning at 120 Hz.
// The takeover sequence was measured on BOE. CSOT's DSC init uses the
// same E2=00. Do not touch E7, the CABC mode, DSC, reset or panel power.
namespace GaokunPanelRate {
enum Status : unsigned { Idle, Sent, UnlockError, E2Error, RelockError, NotEligible };
struct Report {
    unsigned status=Idle, attempts=0, done=0;
};

struct Packet {
    uint32_t words[4]{};
    unsigned bytes=0;
};
inline Packet command(unsigned index) {
    using namespace GaokunDsiProbe;
    Packet packet{};
    uint8_t data[12]{};
    const uint8_t unlock[]={kHxRegSetExtc,0x83,0x12,0x1a,0x55,0x00};
    const uint8_t lock[]={kHxRegSetExtc,0,0,0};
    if(index==0)packet.bytes=encodeLongCmd(data,sizeof(data),kDsiDcsLongWrite,unlock,sizeof(unlock));
    if(index==1)packet.bytes=encodeShortCmd(data,sizeof(data),kDsiDcsShortWrite1,kHxRegModeE2,0,false);
    if(index==2)packet.bytes=encodeLongCmd(data,sizeof(data),kDsiDcsLongWrite,lock,sizeof(lock));
    // As in Sm8750Dpu/DpuPanel.h 190aa67, the FIFO consumes pairs
    // of words. Keep the zero pad OUT of the packet length.
    for(unsigned i=0;i<packet.bytes;++i)packet.words[i/4]|=uint32_t(data[i])<<(8*(i%4));
    return packet;
}

// All transfers use the existing bonded brightness transport. Success
// means both hosts completed each transfer, not panel or touch success.
template<class Tx, class Sleep>
inline bool adopt(Report &report,Tx tx,Sleep sleep) {
    if(report.status!=Idle)return report.status==Sent;
    for(unsigned i=0;i<2;++i) {
        ++report.attempts;
        report.done=0;
        if(tx(command(0))) {
            report.done|=1u;
            if(tx(command(1)))report.done|=2u;
        }
        // Even a missing DONE can mean that one half already unlocked.
        // Never resend the unlock until both hosts completed a lock.
        if(!tx(command(2)) && !tx(command(2))) {
            report.status=RelockError;
            return false;
        }
        report.done|=4u;
        sleep(50U);
        if(report.done==7u){report.status=Sent;return true;}
    }
    report.status=report.done&1U?E2Error:UnlockError;
    return false;
}
} // namespace GaokunPanelRate
