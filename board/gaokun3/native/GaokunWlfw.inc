// SPDX-License-Identifier: BSD-2-Clause-Patent
// Appended to the pinned nw_qrtr.c. The dispatcher is the sole owner.
// A retained endpoint must keep deduplicating NEW_SERVER. Only a stopped
// firmware instance loses its old WLFW entry, without a synthetic DEL.
int nw_wifi_gaokun_wlfw(unsigned node, unsigned port, int forget);
int nw_wifi_gaokun_wlfw(unsigned node, unsigned port, int forget)
{
    struct srv *match = NULL;
    if (g_xmit || !node || node == LOCAL_NODE || !port)
        return 0;
    for (unsigned i = 0; i < MAX_SRV; ++i) {
        struct srv *s = &g_srv[i];
        if (!s->used || s->service != 0x45 || s->instance != 0x101)
            continue;
        if (match || s->node != node || s->port != port)
            return 0;
        match = s;
    }
    if (!match)
        return 0;
    if (forget)
        match->used = 0;
    return 1;
}
