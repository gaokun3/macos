// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gts8WifiStack.cpp polling path, without the SM8450 MSI handler or test client.
    nw_wifi_set_platform(&platform);
    int err = serviceStart();
    if (!err && gaokun_ath_healthy()) err = nw_wifi_start(&platform, &board);
    if (err) { gaokun_ath_fail(err); return; }
    uint64_t slice = nowNs(), next = 0;
    bool net = false;
    unsigned gw = 0;
    const bool early = PE_parse_boot_argn("gw", &gw, sizeof gw) && gw == 1;
    gaokun_wifi_boot::Discovery discovery{};
    while (gaokun_ath_healthy()) {
        int busy = nw_wifi_step();
        auto stage = nw_wifi_stats.stage;
        if (stage >= 4 && !net && sheng_ethernet_ifnet()) {
            nw_wifi_status status{};
            nw_wifi_status_get(&status);
            if (!gaokun_ath_bind(status.mac)) { gaokun_ath_fail(ENXIO); return; }
            publishAddress(status.mac);
            sheng_wifi_net_start(status.mac);
            net = true;
        }
        if (nowMs() >= next) {
            next = nowMs() + 500;
            bool service;
            IOLockLock(gClientLock);
            service = gClient != nullptr;
            IOLockUnlock(gClientLock);
            if (early && net && !discovery.done) {
                nw_wifi_status state{};
                nw_wifi_status_get(&state);
                const auto action = discovery.step(nowMs(), net, service, state.state == NW_STA_IDLE,
                                                   nw_wifi_stats.scans);
                if (action == gaokun_wifi_boot::Discovery::Ready) {
                    gaokun_wifi_power_ready();
                    printf("GK3WIFI ready event\n");
                } else if (action == gaokun_wifi_boot::Discovery::Scan) {
                    const int rc = nw_wifi_scan(nullptr, 0);
                    printf("GK3WIFI discovery rc=%d\n", rc);
                }
            }
            gaokun_ath_report(stage, nw_wifi_stats.last_err, nw_wifi_stats.scans,
                nw_wifi_stats.bss_seen, nw_wifi_stats.frames, gMem.peak,
                unsigned(net) | (unsigned(service) << 1));
        }
        if (!busy) {
            if (!__atomic_exchange_n(&gWake, 0U, __ATOMIC_ACQ_REL)) IOSleep(1);
            slice = nowNs();
        } else if (nowNs() - slice >= 2000000) {
            thread_yield_to_preemption();
            slice = nowNs();
        }
    }
