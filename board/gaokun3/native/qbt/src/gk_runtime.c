// SPDX-License-Identifier: GPL-2.0-only
// Single executor. Firmware, power sequencing and the FIFO stay board-owned.
#include "qbt_internal.h"
#include "gk_runtime.h"
static struct qbt session;
static unsigned busy;
struct qbt *gk_runtime_attach(const struct qbt_platform *ops) {
    if (!ops || !ops->now_ns || !ops->receive || !ops->uart_write ||
        !ops->uart_drained || !ops->clock || __atomic_exchange_n(&busy,1,__ATOMIC_ACQUIRE))
        return NULL;
    struct qbt *q=&session;
    memset(q,0,sizeof(*q));
    q->ops=*ops;
    // Firmware upload, reset and board version checks completed before handoff.
    q->info.state=2;
    q->info.baud=3000000;
    q->clock_on=true;
    q->ibs=true;
    q->tx_state=QBT_AWAKE;
    qbt_set_service(q,true);
    return q;
}
void gk_runtime_track(struct qbt *q) {q->check_replies=true;}
void gk_runtime_detach(struct qbt *q) {
    if (!q || q!=&session)return;
    qbt_set_service(q,false);
    memset(q,0,sizeof(*q));
    __atomic_store_n(&busy,0,__ATOMIC_RELEASE);
}
bool gk_runtime_boundary(const struct qbt *q) {
    return !q->outstanding_count && !q->in_frame.type && !q->in_cmd_len && !q->tx_frame.type && !q->tx_length &&
           !q->header_need && !q->body && !q->forward_length &&
           !q->command_length && !q->coex_pending_len;
}
bool gk_runtime_idle(const struct qbt *q) {
    return !q->control_length && gk_runtime_boundary(q);
}
bool gk_runtime_failed(const struct qbt *q) {
    return q->info.state!=2 || !q->service || q->stats.malformed || q->stats.hardware_errors;
}
void gk_runtime_counts(const struct qbt *q,unsigned *wake,unsigned *sleep,unsigned *ack) {
    *wake=(unsigned)q->stats.wake_ind;
    *sleep=(unsigned)q->stats.sleep_ind;
    *ack=(unsigned)q->stats.wake_ack;
}
