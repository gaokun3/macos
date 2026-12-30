// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile against the Wi-Fi module's own pinned Linux headers and shim.
// Only the wireless dispatcher calls this, between full nw_wifi_step passes.
#include "lx_pci.h"
#include "lx_plat.h"
#include <net/mac80211.h>
#include "core.h"
#include "mac.h"
#include "dp_rx.h"
#include "pci.h"
#include "pcic.h"
#include "nw_qrtr.h"
#include <linux/mhi.h>
#include "../mhi-src/internal.h"
#include "nw_cfg80211_control.h"

unsigned nw_wifi_gaokun_state(void);
static inline __attribute__((always_inline)) unsigned gaokun_ath_snapshot(struct ath11k **device)
{
    struct net_device *dev = nw_cfg80211_primary();
    if (!dev || !dev->registered || !dev->ieee80211_ptr || !dev->ieee80211_ptr->wiphy)
        return 0;
    struct ieee80211_hw *hw = wiphy_to_ieee80211_hw(dev->ieee80211_ptr->wiphy);
    if (!hw || !hw->priv || hw->wiphy != dev->ieee80211_ptr->wiphy)
        return 0;
    struct ath11k *ar = hw->priv;
    if (ar->hw != hw || !ar->ab || ar->pdev != &ar->ab->pdevs[0] || ar->pdev->ar != ar)
        return 0;

    unsigned status = 1;
    if (netif_running(dev)) status |= 2;
    if (ar->state == ATH11K_STATE_ON) status |= 4;
    if (ar->state == ATH11K_STATE_OFF) status |= 8;
    if (ar->scan.state != ATH11K_SCAN_IDLE) status |= 16;
    if (dev->tx_backlog) status |= 32;
    if (atomic_read(&ar->dp.num_tx_pending)) status |= 64;
    if (atomic_read(&ar->num_pending_mgmt_tx)) status |= 128;
    if (!skb_queue_empty(&ar->wmi_mgmt_tx_queue)) status |= 256;
    if (test_bit(ATH11K_FLAG_CRASH_FLUSH, &ar->ab->dev_flags)) status |= 512;
    if (device)
        *device = ar;
    return status;
}

unsigned nw_wifi_gaokun_state(void)
{
    return gaokun_ath_snapshot(NULL);
}

// Called only after three matching OFF observations on the sole dispatcher.
// The Linux helper cancels management work and purges the queue before
// waiting. Never use it to discard pending frames on a live interface.
int nw_wifi_gaokun_flush(void);
int nw_wifi_gaokun_flush(void)
{
    struct ath11k *ar = NULL;
    if (gaokun_ath_snapshot(&ar) != 9)
        return -EBUSY;
    struct ath11k_base *ab = ar->ab;
    if (!ab->hw_params.supports_suspend || !ab->hw_params.single_pdev_only ||
        ab->actual_pm_policy != ATH11K_PM_DEFAULT || ar->state != ATH11K_STATE_OFF)
        return -EOPNOTSUPP;
    return ath11k_mac_wait_tx_complete(ar);
}

// Dispatcher-owned. Pair ordinary PM callbacks and the QRTR client.
// Only pause the radio handlers. No PCI power change or MHI restart.
static struct ath11k_base *gaokun_pm_owner;
static unsigned gaokun_pm_status;

unsigned nw_wifi_gaokun_pm_status(void);
unsigned nw_wifi_gaokun_pm_status(void)
{
    return gaokun_pm_status;
}

static bool gaokun_pm_valid(struct ath11k_base *ab)
{
    return ab->hw_params.supports_suspend && ab->hw_params.single_pdev_only &&
        ab->actual_pm_policy == ATH11K_PM_DEFAULT && !ab->hw_params.rxdma1_enable &&
        !test_bit(ATH11K_FLAG_RECOVERY, &ab->dev_flags) &&
        !test_bit(ATH11K_FLAG_UNREGISTERING, &ab->dev_flags);
}

// Older Linux objects delete these timers without clearing started.
// Let the dispatcher service them naturally before stopping the core.
static bool gaokun_shadow_busy(struct ath11k_hp_update_timer *t)
{
    return t->started || timer_pending(&t->timer);
}

static bool gaokun_shadow_quiet(struct ath11k_base *ab)
{
    if (!ab->hw_params.supports_shadow_regs)
        return true;
    if (!ab->hw_params.hal_params ||
        ab->hw_params.ce_count > ARRAY_SIZE(ab->ce.hp_timer) ||
        ab->hw_params.hal_params->num_tx_rings > ARRAY_SIZE(ab->dp.tx_ring_timer))
        return false;
    if (gaokun_shadow_busy(&ab->ce.hp_timer[4]) ||
        gaokun_shadow_busy(&ab->dp.reo_cmd_timer))
        return false;
    for (unsigned i = 0; i < ab->hw_params.hal_params->num_tx_rings; ++i)
        if (gaokun_shadow_busy(&ab->dp.tx_ring_timer[i]))
            return false;
    return true;
}

static unsigned gaokun_restart_count(struct ath11k_base *ab)
{
    return __atomic_load_n(&ab->restart_completed.done, __ATOMIC_ACQUIRE);
}

// The Linux QRTR client has its own late/early callbacks. Inspect its
// two WCN6855 IPCR channels on the dispatcher without touching MMIO or DMA.
static unsigned gaokun_ipcr[3];

unsigned nw_wifi_gaokun_ipcr(unsigned index);
unsigned nw_wifi_gaokun_ipcr(unsigned index)
{
    return index < ARRAY_SIZE(gaokun_ipcr) ? gaokun_ipcr[index] : 0;
}

static bool gaokun_ipcr_ring(struct mhi_ring *ring)
{
    if (!ring->base || ring->elements != 64 ||
        ring->el_size != sizeof(struct mhi_ring_element) ||
        ring->len != ring->elements * ring->el_size)
        return false;
    const unsigned long r = (unsigned long)ring->rp - (unsigned long)ring->base;
    const unsigned long w = (unsigned long)ring->wp - (unsigned long)ring->base;
    return r < ring->len && w < ring->len &&
        !(r % ring->el_size) && !(w % ring->el_size);
}

static noinline unsigned gaokun_ipcr_sample(struct ath11k_base *ab)
{
    struct ath11k_pci *pci = ath11k_pci_priv(ab);
    struct mhi_controller *c = pci->mhi_ctrl;
    if (pci->ab != ab || !c || c->cntrl_dev != ab->dev || !c->mhi_ctxt ||
        c->max_chan <= 21 || !c->mhi_chan)
        return 0;
    unsigned v = 1;
    if (c->ee == MHI_EE_AMSS) v |= 2;
    if (c->pm_state == MHI_PM_M0 && c->dev_state == MHI_STATE_M0) v |= 4;
    if (c->pm_state == MHI_PM_M2 && c->dev_state == MHI_STATE_M2) v |= 8;
    if (!atomic_read(&c->dev_wake)) v |= 16;
    if (!atomic_read(&c->pending_pkts)) v |= 32;

    struct mhi_chan *ul = &c->mhi_chan[20], *dl = &c->mhi_chan[21];
    struct mhi_device *dev = ul->mhi_dev;
    if (!dev || dev != dl->mhi_dev || dev->mhi_cntrl != c ||
        dev->ul_chan != ul || dev->dl_chan != dl ||
        ul->chan != 20 || dl->chan != 21 ||
        ul->dir != DMA_TO_DEVICE || dl->dir != DMA_FROM_DEVICE)
        return v;
    v |= 64;
    if (ul->ch_state == MHI_CH_STATE_ENABLED && dl->ch_state == MHI_CH_STATE_ENABLED &&
        !ul->offload_ch && !dl->offload_ch && ul->xfer_cb && dl->xfer_cb)
        v |= 128;
    if (!gaokun_ipcr_ring(&ul->tre_ring) || !gaokun_ipcr_ring(&dl->tre_ring))
        return v;
    v |= 256;
    if (mhi_get_free_desc_count(dev, DMA_TO_DEVICE) == 63) v |= 512;
    if (mhi_get_free_desc_count(dev, DMA_FROM_DEVICE) == 0) v |= 1024;
    return v;
}

// Only the WCN6855 IPCR client on the pinned single dispatcher. The
// controller, command/event rings, IRQ delivery and PCIe stay live.
static struct mhi_device *gaokun_ipcr_owner;
static bool gaokun_ipcr_stopped;

static bool gaokun_cmd_idle(struct mhi_controller *c)
{
    if (!c->mhi_cmd || !c->mhi_dev || !c->mhi_ctxt || !c->mhi_ctxt->chan_ctxt)
        return false;
    struct mhi_ring *r = &c->mhi_cmd[PRIMARY_CMD_RING].ring;
    return r->base && r->rp && r->rp == r->wp;
}

// mhi_unprepare_from_transfer() returns void and reclaims DMA buffers
// even after a failed RESET. Require a fresh acknowledgement and an
// empty command ring before returning any buffers to the allocator.
static noinline int gaokun_reset_channel(struct mhi_controller *c, struct mhi_chan *ch)
{
    int rc = -EBUSY;
    mutex_lock(&ch->mutex);
    if (ch->ch_state != MHI_CH_STATE_ENABLED || !gaokun_cmd_idle(c) ||
        c->ee != MHI_EE_AMSS || !(ch->ee_mask & BIT(MHI_EE_AMSS)) ||
        atomic_read(&c->pending_pkts))
        goto out;
    rc = mhi_device_get_sync(c->mhi_dev);
    if (rc)
        goto out;
    rc = c->runtime_get(c);
    if (rc < 0)
        goto put;
    write_lock_irq(&ch->lock);
    ch->ch_state = MHI_CH_STATE_DISABLED;
    ch->ccs = MHI_EV_CC_INVALID;
    reinit_completion(&ch->completion);
    write_unlock_irq(&ch->lock);
    rc = mhi_send_cmd(c, ch, MHI_CMD_RESET_CHAN);
    if (!rc && (!wait_for_completion_timeout(&ch->completion, msecs_to_jiffies(1000)) ||
                ch->ccs != MHI_EV_CC_SUCCESS || !gaokun_cmd_idle(c) ||
                c->ee != MHI_EE_AMSS))
        rc = -EIO;
    if (!rc) {
        mhi_reset_chan(c, ch);
        mhi_deinit_chan_ctxt(c, ch);
        if (ch->tre_ring.base || ch->buf_ring.base)
            rc = -EIO;
    }
    c->runtime_put(c);
put:
    mhi_device_put(c->mhi_dev);
out:
    mutex_unlock(&ch->mutex);
    return rc;
}

static const struct mhi_driver *gaokun_client(struct mhi_device *dev)
{
    if (!dev || !dev->dev.driver || !dev->id || !dev->name ||
        strcmp(dev->name, "IPCR") || !dev->dev.driver->name ||
        strcmp(dev->dev.driver->name, "nw_qrtr_mhi"))
        return NULL;
    const struct mhi_driver *drv = to_mhi_driver(dev->dev.driver);
    if (!drv->probe || drv->id_table != dev->id ||
        drv->ul_xfer_cb != dev->ul_chan->xfer_cb || drv->dl_xfer_cb != dev->dl_chan->xfer_cb)
        return NULL;
    return drv;
}

static noinline int gaokun_ipcr_stop(struct ath11k_base *ab)
{
    gaokun_pm_status = 10;
    if (gaokun_ipcr[0] != 0x7f7 || gaokun_ipcr[1] != 0x7f7 || gaokun_ipcr_owner)
        return -EBUSY;
    struct mhi_controller *c = ath11k_pci_priv(ab)->mhi_ctrl;
    struct mhi_device *dev = c->mhi_chan[20].mhi_dev;
    if (!gaokun_client(dev) || !gaokun_cmd_idle(c))
        return -EBUSY;
    // Stop new sends without unregistering services. On an uncertain
    // completion leave the client parked and prohibit a second reset.
    gaokun_ipcr_owner = dev;
    gaokun_ipcr_stopped = false;
    nw_qrtr_set_endpoint(NULL, NULL);
    gaokun_pm_status = 11;
    if (gaokun_reset_channel(c, dev->dl_chan))
        return -EIO;
    gaokun_pm_status = 12;
    if (gaokun_reset_channel(c, dev->ul_chan))
        return -EIO;
    gaokun_pm_status = 13;
    gaokun_ipcr[1] = gaokun_ipcr_sample(ab);
    if (gaokun_ipcr[1] != 0x77 && gaokun_ipcr[1] != 0x7b)
        return -EIO;
    gaokun_ipcr_stopped = true;
    return 0;
}

static noinline int gaokun_ipcr_start(struct ath11k_base *ab)
{
    struct mhi_device *dev = gaokun_ipcr_owner;
    if (!dev)
        return 0;
    if (!gaokun_ipcr_stopped)
        return -EIO;
    gaokun_ipcr_stopped = false;
    gaokun_pm_status = 14;
    const unsigned state = gaokun_ipcr_sample(ab);
    if ((state != 0x77 && state != 0x7b) ||
        ath11k_pci_priv(ab)->mhi_ctrl->mhi_chan[20].mhi_dev != dev ||
        dev->ul_chan->ch_state != MHI_CH_STATE_DISABLED ||
        dev->dl_chan->ch_state != MHI_CH_STATE_DISABLED ||
        dev->ul_chan->tre_ring.base || dev->dl_chan->tre_ring.base ||
        !gaokun_cmd_idle(dev->mhi_cntrl))
        return -EBUSY;
    const struct mhi_driver *drv = gaokun_client(dev);
    // In this pinned shim probe only prepares both directions, fills
    // the RX descriptors, then publishes the endpoint and sends HELLO.
    if (!drv || drv->probe(dev, dev->id))
        return -EIO;
    gaokun_pm_status = 15;
    for (unsigned i = 0; i < 100; ++i) {
        gaokun_ipcr[2] = gaokun_ipcr_sample(ab);
        if (gaokun_ipcr[2] == 0x7f7 || gaokun_ipcr[2] == 0x7fb) {
            gaokun_ipcr_owner = NULL;
            gaokun_pm_status = 6;
            return 0;
        }
        if (!lx_pump()) lx_idle(1);
    }
    return -EIO;
}

// The pinned pcic backend gates the CE and DP handlers in software.
// Leave MSI and the MHI handlers live for the duration of this trial.
#ifndef GAOKUN_WLFW_RELOAD
static struct ath11k_base *gaokun_irq_owner;
#endif

static noinline bool gaokun_irq_idle(struct ath11k_base *ab, bool enabled)
{
    if (!test_bit(ATH11K_FLAG_DEVICE_INIT_DONE, &ab->dev_flags) ||
        !!test_bit(ATH11K_FLAG_CE_IRQ_ENABLED, &ab->dev_flags) != enabled ||
        !!test_bit(ATH11K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags) != enabled ||
        !ab->hw_params.ce_count || ab->hw_params.ce_count > ARRAY_SIZE(ab->ce.ce_pipe))
        return false;
    for (unsigned i = 0; i < ab->hw_params.ce_count; ++i)
        if (ab->ce.ce_pipe[i].intr_tq.pending)
            return false;
    for (unsigned i = 0; i < ARRAY_SIZE(ab->ext_irq_grp); ++i) {
        struct ath11k_ext_irq_grp *g = &ab->ext_irq_grp[i];
        if (g->ab != ab || !g->napi_ndev || g->napi_enabled != enabled ||
            !!g->napi.enabled != enabled || g->napi.scheduled || g->napi.polling ||
            !list_empty(&g->napi.rx_list))
            return false;
    }
    return true;
}

#ifndef GAOKUN_WLFW_RELOAD
static noinline int gaokun_irq_stop(struct ath11k_base *ab)
{
    gaokun_pm_status = 16;
    if (gaokun_irq_owner || !gaokun_irq_idle(ab, true))
        return -EBUSY;
    gaokun_irq_owner = ab;
    ath11k_pcic_ext_irq_disable(ab);
    ath11k_pcic_ce_irq_disable_sync(ab);
    gaokun_pm_status = 17;
    return gaokun_irq_idle(ab, false) ? 0 : -EIO;
}

static noinline int gaokun_irq_start(struct ath11k_base *ab)
{
    // Earlier preparation failures have nothing to undo here.
    if (!gaokun_irq_owner)
        return 0;
    gaokun_pm_status = 18;
    if (gaokun_irq_owner != ab || !gaokun_irq_idle(ab, false))
        return -EIO;
    ath11k_pcic_ce_irqs_enable(ab);
    ath11k_pcic_ext_irq_enable(ab);
    if (!gaokun_irq_idle(ab, true))
        return -EIO;
    gaokun_irq_owner = NULL;
    return 0;
}
#endif

// The pinned QMI dispatcher records one list entry per NEW_SERVER.
// Only retire a previously accepted entry after a confirmed HIF stop.
int nw_wifi_gaokun_wlfw(unsigned node, unsigned port, int forget);

static noinline bool gaokun_wlfw_match(struct ath11k_base *ab, bool forget)
{
    struct ath11k_qmi *q = &ab->qmi;
    struct list_head *list = &q->handle.lookup_results;
    if (q->ab != ab || q->service_ins_id != 1 || !q->handle.sock ||
        !q->handle.ops.new_server || !q->handle.ops.del_server ||
        !list_empty(&q->event_list) || work_pending(&q->event_work) ||
        work_pending(&q->handle.work) || work_pending(&ab->restart_work) ||
        !list->next || list_empty(list) || list->next != list->prev ||
        list->next->next != list || list->next->prev != list)
        return false;
    struct qmi_service *svc = list_first_entry(list, struct qmi_service, list_node);
    if (svc->priv || svc->service != ATH11K_QMI_WLFW_SERVICE_ID_V01 ||
        svc->version != ATH11K_QMI_WLFW_SERVICE_VERS_V01 ||
        svc->instance != q->service_ins_id ||
        svc->node != q->sq.sq_node || svc->port != q->sq.sq_port)
        return false;
    if (forget) {
        struct mhi_controller *c = ath11k_pci_priv(ab)->mhi_ctrl;
        if (!c || c->pm_state != MHI_PM_DISABLE || c->dev_state != MHI_STATE_RESET ||
            c->mhi_ctxt || c->bhi || c->bhie || c->fbc_image || c->rddm_image ||
            test_bit(ATH11K_FLAG_DEVICE_INIT_DONE, &ab->dev_flags))
            return false;
    }
    if (!nw_wifi_gaokun_wlfw(svc->node, svc->port, forget))
        return false;
    if (forget) {
        list_del(&svc->list_node);
        kfree(svc);
    }
    return true;
}

static noinline bool gaokun_reload_ready(struct ath11k_base *ab)
{
    struct mhi_controller *c = ath11k_pci_priv(ab)->mhi_ctrl;
    gaokun_pm_status = 19;
    if (!gaokun_ipcr_stopped || !gaokun_ipcr_owner || gaokun_ipcr_owner->mhi_cntrl != c ||
        !gaokun_cmd_idle(c) || !list_empty(&c->transition_list) ||
        work_pending(&c->st_worker) || !c->bhi || !c->bhie ||
        !test_bit(ATH11K_FLAG_REGISTERED, &ab->dev_flags) ||
        test_bit(ATH11K_FLAG_QMI_FAIL, &ab->dev_flags) || ab->is_reset)
        return false;
    gaokun_pm_status = 20;
    return gaokun_wlfw_match(ab, false);
}

#ifdef GAOKUN_WLFW_RELOAD
// The dispatcher alone owns this state. An interrupted transaction cannot
// be retried against an unknown set of rings. Keep it parked until reboot.
extern unsigned char nw_wifi_gaokun_preloaded;
static enum { GK_LIVE, GK_TRANSITION, GK_DOWN } gaokun_hif;

static noinline int gaokun_reload_stop(struct ath11k_base *ab)
{
    if (!gaokun_reload_ready(ab))
        return -EBUSY;
    gaokun_pm_status = 21;
    if (nw_wifi_gaokun_preloaded != 1 || !gaokun_irq_idle(ab, true))
        return -EBUSY;
    gaokun_hif = GK_TRANSITION;
    gaokun_pm_status = 22;
    if (ath11k_core_suspend_late(ab))
        return -EIO;
    gaokun_pm_status = 23;
    if (test_bit(ATH11K_FLAG_CE_IRQ_ENABLED, &ab->dev_flags) ||
        test_bit(ATH11K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags) ||
        !gaokun_wlfw_match(ab, true))
        return -EIO;
    gaokun_hif = GK_DOWN;
    return 0;
}

static noinline int gaokun_reload_start(struct ath11k_base *ab)
{
    if (gaokun_hif != GK_DOWN)
        return -EIO;
    gaokun_hif = GK_TRANSITION;
    // Reprogram the new MHI context addresses before the next image.
    nw_wifi_gaokun_preloaded = 0;
    gaokun_pm_status = 24;
    if (ath11k_core_resume_early(ab))
        return -EIO;
    gaokun_pm_status = 25;
    struct mhi_controller *c = ath11k_pci_priv(ab)->mhi_ctrl;
    if (!c || nw_wifi_gaokun_preloaded != 1 || gaokun_restart_count(ab))
        return -EIO;
    for (unsigned i = 0; i < 100; ++i) {
        const unsigned v = gaokun_ipcr_sample(ab);
        if ((v == 0x77 || v == 0x7b) && list_empty(&c->transition_list) &&
            !work_pending(&c->st_worker) && gaokun_cmd_idle(c))
            return 0;
        if (!lx_pump()) lx_idle(1);
    }
    return -ETIMEDOUT;
}
#endif

int nw_wifi_gaokun_parked(void);
int nw_wifi_gaokun_parked(void)
{
#ifdef GAOKUN_WLFW_RELOAD
    return gaokun_hif != GK_LIVE;
#else
    return 0;
#endif
}

int nw_wifi_gaokun_prepare(void);
int nw_wifi_gaokun_prepare(void)
{
    struct ath11k *ar = NULL;
    gaokun_pm_status = 1;
    if (gaokun_pm_owner || gaokun_ath_snapshot(&ar) != 9 || !gaokun_pm_valid(ar->ab))
        return -EBUSY;
    struct ath11k_base *ab = ar->ab;
    gaokun_pm_status = 2;
    if (gaokun_restart_count(ab) || !timer_pending(&ab->mon_reap_timer))
        return -EBUSY;
    gaokun_pm_status = 3;
    if (!gaokun_shadow_quiet(ab))
        return 1;

    gaokun_ipcr[0] = gaokun_ipcr_sample(ab);
    gaokun_ipcr[1] = gaokun_ipcr[2] = 0;
    gaokun_pm_status = 4;
    int rc = ath11k_core_suspend(ab);
    if (rc) {
        // The monitor timer is deleted even if the first purge fails.
        if (!timer_pending(&ab->mon_reap_timer))
            ath11k_dp_rx_pktlog_start(ab);
        return rc < 0 ? rc : -EIO;
    }
    gaokun_pm_owner = ab;
    gaokun_pm_status = 5;
    if (gaokun_restart_count(ab) != 1 || timer_pending(&ab->mon_reap_timer) ||
        !gaokun_shadow_quiet(ab) || gaokun_ath_snapshot(NULL) != 9)
        return -EIO;
    gaokun_ipcr[1] = gaokun_ipcr_sample(ab);
    if (gaokun_ipcr_stop(ab)) return -EIO;
#ifdef GAOKUN_WLFW_RELOAD
    if (gaokun_reload_stop(ab)) return -EIO;
    gaokun_pm_status = 28;
#else
    if (!gaokun_reload_ready(ab) || gaokun_irq_stop(ab)) return -EIO;
    gaokun_pm_status = 6;
#endif
    return 0;
}

int nw_wifi_gaokun_rollback(void);
int nw_wifi_gaokun_rollback(void)
{
#ifdef GAOKUN_WLFW_RELOAD
    if (gaokun_hif == GK_TRANSITION)
        return -EIO;
#endif
    if (!gaokun_pm_owner)
        return 0;
    struct ath11k *ar = NULL;
    if (gaokun_ath_snapshot(&ar) != 9 || ar->ab != gaokun_pm_owner ||
        !gaokun_pm_valid(ar->ab) || gaokun_restart_count(ar->ab) != 1) {
        gaokun_pm_status = 7;
        return -EBUSY;
    }
    struct ath11k_base *ab = ar->ab;
#ifdef GAOKUN_WLFW_RELOAD
    const bool reload = gaokun_hif == GK_DOWN;
    if (reload && (!gaokun_ipcr_stopped || gaokun_reload_start(ab)))
        return -EIO;
#else
    if (gaokun_irq_start(ab)) return -EIO;
#endif
    if (gaokun_ipcr_start(ab)) return -EIO;
    int rc = ath11k_core_resume(ab);
#ifdef GAOKUN_WLFW_RELOAD
    if (reload) {
        gaokun_pm_status = 26;
        if (rc || !gaokun_pm_valid(ab) || gaokun_restart_count(ab) ||
            !timer_pending(&ab->mon_reap_timer) || gaokun_ath_snapshot(NULL) != 9 ||
            !gaokun_irq_idle(ab, true))
            return -EIO;
        gaokun_hif = GK_LIVE;
        gaokun_pm_owner = NULL;
        gaokun_pm_status = 27;
        return 0;
    }
#endif
    gaokun_pm_owner = NULL;
    if (rc || gaokun_restart_count(ab) || !timer_pending(&ab->mon_reap_timer)) {
        if (!timer_pending(&ab->mon_reap_timer))
            ath11k_dp_rx_pktlog_start(ab);
        gaokun_pm_status = 8;
        return -EIO;
    }
    if (gaokun_pm_status == 6)
        gaokun_pm_status = 9;
    return 0;
}
