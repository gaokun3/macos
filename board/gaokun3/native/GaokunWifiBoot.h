// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

namespace gaokun_wifi_boot {
// Never run the legacy PCIe experiments early. Keep all other desktop
// probes at their normal start point, even when loginwindow is missing.
struct Start {
    bool issued=false;
    bool take(unsigned mode,bool early,bool displaying,bool login,bool desktop) {
        if(issued || !mode || mode>5 || !(desktop || (early && mode==5 && displaying && login)))
            return false;
        issued=true;
        return true;
    }
};

// Called by the sole ath11k worker. Announce the now usable radio after
// en0 and the control client exist. Give airportd first choice of channels.
// No password, BSSID, connect, power-setting or disconnect operation here.
struct Discovery {
    enum Action { None, Ready, Scan };
    bool announced=false,done=false;
    unsigned long long since=0;
    Action step(unsigned long long now,bool net,bool control,bool idle,unsigned scans) {
        if(done || !net)return None;
        if(scans || (announced && !control))done=true;
        if(done || !control)return None;
        if(!idle) {done=true;return None;}
        if(!announced) {announced=true;since=now;return Ready;}
        if(now-since<4000)return None;
        done=true;
        return Scan;
    }
};
}
