// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP PCIe4 Wi-Fi worker loop with DesignWare MSI IRQ (SPI 141) and instant TX wakeup.
    nw_wifi_set_platform(&platform);
    int err = serviceStart();
    if (!err && gaokun_ath_healthy()) err = nw_wifi_start(&platform, &board);
    if (err || !gaokun_ath_healthy()) { gaokun_ath_fail(err ? err : EIO); return; }
    // Raise the DMA buffer recycle pool from Ath12kWifi's 1 MiB default to 4 MiB
    // so ath11k's RXDMA refill and TX bursts recycle in O(1) without letting
    // cached small TX blocks push gMem.count near Gts8WifiStack's 16384 kBlocks cap.
    nw_wifi_buffer_pool_configure(4U * 1024U * 1024U);
    uint32_t wifiIrq = 1;
    PE_parse_boot_argn("gaokun-wifi-irq", &wifiIrq, sizeof wifiIrq);
    int msiRc = 0;
    if (wifiIrq) {
        msiRc = msiAttach();
        const auto snap = gMsi.snapshot();
        IOLog("GK3WIFI-MSI spi=%u st=%u rc=%d\n", kMsiSpi, snap.state, msiRc);
    }
    uint64_t slice = nowNs(), next = 0, nextDiag = 0;
    bool net = false;
    unsigned gw = 0;
    const bool early = PE_parse_boot_argn("gw", &gw, sizeof gw) && gw == 1;
    gaokun_wifi_boot::Discovery discovery{};
    gaokun_wifi_boot::Reopen reopen{};
    uint64_t releaseAt=0;
    unsigned fallback=0;
    int scanError=0;
    while (gaokun_ath_healthy()) {
        auto &drain=GaokunWifiDrain::gate;
        const auto ticket=drain.load();
        // No Linux timers, pollers or queued control requests while MHI has
        // no rings. The mailbox and the release deadline remain live.
        int busy = nw_wifi_gaokun_parked() ? 0 : nw_wifi_step();
        if (drain.stage(ticket)==GaokunWifiDrain::Held ||
            drain.stage(ticket)==GaokunWifiDrain::Release) {
            GaokunRadioCycle radio;
            if (drain.resume(nowMs()>=releaseAt,radio.off(),[&radio](){
                    return GaokunWifiDrain::restoreInterface(radio);
                })) {
                if (radio.healthy()) gaokun_wifi_pm_lost();
                busy=1;
            }
        } else if (drain.active(drain.stage(ticket))) {
            bool lost=false;
            drain.after(ticket,net && !gaokun_ath_stopping() && gaokun_ath_healthy(),
                [](unsigned &state,bool &pending,unsigned &flags) {
                    flags=nw_wifi_gaokun_state();
                    nw_wifi_status st{};
                    nw_wifi_status_get(&st);
                    state=st.state;
                    pending=nwk_nw_mainline_pending() || nw_wifi_control_pending();
                    return state==NW_STA_UP || state==NW_STA_IDLE || state==NW_STA_OFF;
                },[]() {
                    return gaokun_ath_healthy() && !gaokun_ath_stopping() &&
                        !nwk_nw_mainline_pending() && !nw_wifi_control_pending() &&
                        nw_wifi_gaokun_flush()==0;
                },[&lost,&releaseAt,ticket]() {
                    GaokunRadioCycle radio;
                    const bool pause=ticket&GaokunWifiDrain::Gate::hold;
                    const auto result=GaokunWifiDrain::cycleInterface(radio,pause);
                    if (result==GaokunWifiDrain::Held) releaseAt=nowMs()+60000;
                    else lost=result!=GaokunWifiDrain::Aborted && result!=GaokunWifiDrain::Stopped;
                    return result;
                });
            // Re-open the control path before asking macOS to reassociate.
            if (lost) gaokun_wifi_pm_lost();
            busy=1;
        }
        auto stage = nw_wifi_stats.stage;
        if (stage >= 4 && !net && sheng_ethernet_ifnet()) {
            nw_wifi_status status{};
            nw_wifi_status_get(&status);
            if (!gaokun_ath_bind(status.mac)) {
                msiQuiesce();
                gaokun_ath_fail(ENXIO);
                return;
            }
            publishAddress(status.mac);
            sheng_wifi_net_start(status.mac);
            net = true;
        }
        if (net) gaokun_wifi_ps_sync_property();
        const uint64_t now = nowMs();
        if (now >= next) {
            next = now + 500;
            bool service;
            IOLockLock(gClientLock);
            service = gClient != nullptr;
            IOLockUnlock(gClientLock);
            if (early && net && !discovery.done && !drain.cycling()) {
                nw_wifi_status state{};
                nw_wifi_status_get(&state);
                const auto action = discovery.step(now, net, service, state.state == NW_STA_IDLE,
                                                   nw_wifi_stats.scans);
                if (action == gaokun_wifi_boot::Discovery::Ready) {
                    gaokun_wifi_power_ready();
                    printf("GK3WIFI ready event\n");
                } else if (action == gaokun_wifi_boot::Discovery::Scan) {
                    GaokunWifiDrain::Producer submitting;
                    const int rc = nw_wifi_scan(nullptr, 0);
                    printf("GK3WIFI discovery rc=%d\n", rc);
                }
            }
            if (early && net && !drain.cycling() && !gaokun_ath_stopping()) {
                nw_wifi_status st{};
                nw_wifi_status_get(&st);
                if (st.state==NW_STA_OFF || reopen.closed) {
                    const auto action=reopen.step(now,st.state==NW_STA_OFF,st.state==NW_STA_IDLE,
                        nw_wifi_gaokun_state(),nw_wifi_stats.scans,
                        nwk_nw_mainline_pending() || nw_wifi_control_pending());
                    if (reopen.closed) discovery.done=true;
                    if (action==gaokun_wifi_boot::Discovery::Ready) {
                        gaokun_wifi_power_ready();
                    } else if (action==gaokun_wifi_boot::Discovery::Scan) {
                        GaokunWifiDrain::Producer submitting;
                        ++fallback;
                        scanError=nw_wifi_scan(nullptr,0);
                    }
                }
            }
            // The regular report reads the BHI execution environment from BAR0.
            if (!nw_wifi_gaokun_parked())
                gaokun_ath_report(stage, nw_wifi_stats.last_err, nw_wifi_stats.scans,
                    nw_wifi_stats.bss_seen, nw_wifi_stats.frames, gMem.peak,
                    unsigned(net) | (unsigned(service) << 1));
            if (now >= nextDiag) {
                nextDiag = now + 5000;
                nw_wifi_status st{};
                nw_wifi_status_get(&st);
                const auto snap = gMsi.snapshot();
                char msiInfo[128];
                snprintf(msiInfo, sizeof msiInfo,
                         "irq=%u live=%u rc=%d cnt=%u bits=%x fb=%u tx=%u00k rssi=%d",
                         unsigned(snap.state == gaokun_wifi_msi::Active), unsigned(snap.live),
                         msiRc, snap.count, snap.bits, snap.fallbackPolls,
                         unsigned(st.tx_rate_100kbps), int(st.signal_dbm));
                if (auto *plat = IOService::getPlatform()) {
                    unsigned scanRequests=0,joinRequests=0;
                    gaokun_wifi_request_counts(&scanRequests,&joinRequests);
                    char reopenInfo[176];
                    snprintf(reopenInfo,sizeof reopenInfo,
                             "ready=%u fallback=%u rc=%d scans=%u asks=%u joins=%u state=%u pm=%u ipcr=%x/%x/%x pci=%u",
                             reopen.ready,fallback,scanError,nw_wifi_stats.scans,scanRequests,
                             joinRequests,unsigned(st.state),nw_wifi_gaokun_pm_status(),
                             nw_wifi_gaokun_ipcr(0),nw_wifi_gaokun_ipcr(1),nw_wifi_gaokun_ipcr(2),pciTrial);
                    if (auto *s = OSString::withCString(reopenInfo)) {
                        plat->setProperty("GaokunWifiReopen",s);
                        s->release();
                    }
                    if (auto *s = OSString::withCString(msiInfo)) {
                        plat->setProperty("GaokunWifiMsi", s);
                        s->release();
                    }
                    nw_buffer_stats bs{};
                    nw_wifi_buffer_stats_get(&bs);
                    char rxState[128]{};
                    nw_wifi_rx_state(rxState, sizeof rxState);
                    char rxDiag[256];
                    snprintf(rxDiag, sizeof rxDiag,
                             "pool=%llu/%llu dma=%llu/%llu fail=%llu cache=%lluK "
                             "mem=%uK/%u/f%u | %s",
                             static_cast<unsigned long long>(bs.pool_hits),
                             static_cast<unsigned long long>(bs.pool_misses),
                             static_cast<unsigned long long>(bs.dma_allocations),
                             static_cast<unsigned long long>(bs.dma_frees),
                             static_cast<unsigned long long>(bs.allocation_failures),
                             static_cast<unsigned long long>(bs.pool_cached_bytes >> 10),
                             gMem.used >> 10, gMem.count, gMem.failures, rxState);
                    if (auto *s = OSString::withCString(rxDiag)) {
                        plat->setProperty("GaokunWifiRxDiag", s);
                        s->release();
                    }
                }
            }
        }
        if (nw_wifi_gaokun_parked()) {
            msiWait(100);
            slice = nowNs();
        } else if (!busy) {
            const unsigned fbMs = gaokun::power_p0::wifiFallbackMs(gaokun_pm_p0_mask());
            const unsigned maxWait = fbMs > 1000u ? fbMs : 1000u;
            const unsigned requested = gMsi.live() ? nw_wifi_wait_ms(maxWait) : 1;
            const unsigned wait = gMsi.waitBudget(nowMs(), requested, fbMs);
            if (wait) msiWait(wait);
            slice = nowNs();
        } else if (nowNs() - slice >= 2000000) {
            thread_yield_to_preemption();
            slice = nowNs();
        }
    }
    msiQuiesce();
