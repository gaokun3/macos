// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#define noinline
#define ATH11K_FLAG_CE_IRQ_ENABLED 0
#define ATH11K_FLAG_EXT_IRQ_ENABLED 1
#define test_bit(n,p) (*(p) & (1u << (n)))
struct mhi_controller { int transition_list, st_worker; };
struct ath11k_base { unsigned dev_flags; struct mhi_controller *mhi_ctrl; };
#define ath11k_pci_priv(a) (a)
#define list_empty(p) (!*(p))
#define work_pending(p) (*(p))

unsigned char nw_wifi_gaokun_preloaded;
static unsigned gaokun_pm_status, fail, calls, polls;
static bool gaokun_reload_ready(struct ath11k_base *ab) { return fail != 1; }
static bool gaokun_irq_idle(struct ath11k_base *ab, bool live) { return live && fail != 2; }
static int ath11k_core_suspend_late(struct ath11k_base *ab)
{
    assert(++calls == 1 && gaokun_pm_status == 22);
    ab->dev_flags = fail == 4 ? 1 : 0;
    return fail == 3;
}
static bool gaokun_wlfw_match(struct ath11k_base *ab, bool forget)
{
    assert(++calls == 2 && forget && nw_wifi_gaokun_preloaded);
    return fail != 5;
}
static int ath11k_core_resume_early(struct ath11k_base *ab)
{
    assert(++calls == 3 && !nw_wifi_gaokun_preloaded && gaokun_pm_status == 24);
    nw_wifi_gaokun_preloaded = fail != 7;
    return fail == 6;
}
static unsigned gaokun_restart_count(struct ath11k_base *ab) { return fail == 8; }
static unsigned gaokun_ipcr_sample(struct ath11k_base *ab) { return polls < 2 ? 1 : 0x77; }
static bool gaokun_cmd_idle(struct mhi_controller *c) { return fail != 9; }
static int lx_pump(void) { ++polls; return 0; }
static void lx_idle(unsigned ms) { assert(ms == 1); }

/* RELOAD_HELPER */

int main(void)
{
    struct mhi_controller c = {0};
    unsigned expected[] = {3,0,0,1,1,2,3,3,3,3,3};
    for (fail = 0; fail <= 10; ++fail) {
        struct ath11k_base a = {3, &c};
        c.st_worker = fail == 10;
        calls = polls = 0;
        gaokun_hif = GK_LIVE;
        nw_wifi_gaokun_preloaded = 1;
        assert(gaokun_reload_start(&a) == -EIO && !calls);
        int rc = gaokun_reload_stop(&a);
        if (!rc) {
            assert(gaokun_hif == GK_DOWN && calls == 2 && nw_wifi_gaokun_preloaded);
            rc = gaokun_reload_start(&a);
            assert(gaokun_reload_start(&a) == -EIO);
        }
        assert((rc == 0) == (fail == 0));
        assert((gaokun_hif == GK_TRANSITION) == (calls != 0));
        assert(calls == expected[fail]);
        assert(polls == (fail >= 9 ? 100 : fail ? 0 : 2));
    }
}
