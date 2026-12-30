// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// One instance per wake. A short reply, stall, disconnect, or resumed input
// cancels recovery. A successful GET_STATUS may carry any valid status bits.
class GaokunCoverWake {
    bool retry=false, done=false;
public:
    enum Action { Skip, Healthy, Retry, Reset };
    Action observe(bool current,unsigned rc,unsigned bytes) {
        if(done)return Skip;
        done=true;
        if(!current)return Skip;
        if(!rc && bytes==2)return Healthy;
        // The interface and device user client report the same stalled
        // receiver as kIOReturnTimeout and kIOUSBTransactionTimeout.
        if(bytes || (rc!=0xe00002d6u && rc!=0xe0004051u))return Skip;
        if(retry)return Reset;
        retry=true;
        done=false;
        return Retry;
    }
};
