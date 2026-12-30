// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stddef.h>

#define LOCAL_NODE 1u
#define MAX_SRV 32
struct srv { int used; unsigned service, instance, node, port; };
static struct srv g_srv[MAX_SRV];
static int g_xmit;
#include "GaokunWlfw.inc"

int main(void)
{
    g_srv[0] = (struct srv){1, 0x45, 0x101, 2, 10};
    g_srv[1] = (struct srv){1, 0x45, 0x201, 2, 11};
    g_srv[2] = (struct srv){1, 0x46, 0x101, 2, 12};
    g_xmit = 1;
    assert(!nw_wifi_gaokun_wlfw(2, 10, 1));
    g_xmit = 0;
    assert(!nw_wifi_gaokun_wlfw(LOCAL_NODE, 10, 1));
    assert(!nw_wifi_gaokun_wlfw(2, 0, 1));
    assert(!nw_wifi_gaokun_wlfw(2, 11, 1));
    assert(!nw_wifi_gaokun_wlfw(3, 10, 1));
    assert(nw_wifi_gaokun_wlfw(2, 10, 0));
    g_srv[31] = g_srv[0];
    assert(!nw_wifi_gaokun_wlfw(2, 10, 1));
    assert(g_srv[0].used && g_srv[31].used);
    g_srv[31].used = 0;
    assert(nw_wifi_gaokun_wlfw(2, 10, 1));
    assert(!nw_wifi_gaokun_wlfw(2, 10, 1));
    assert(!g_srv[0].used && g_srv[1].used && g_srv[2].used);
}
