// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

#define noinline
#define test_bit(n, p) (!!(*(p) & (n)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof(*(a)))
#define list_empty(p) (!*(p))
enum { ATH11K_FLAG_DEVICE_INIT_DONE = 1, ATH11K_FLAG_CE_IRQ_ENABLED = 2,
       ATH11K_FLAG_EXT_IRQ_ENABLED = 4 };
struct ath11k_ext_irq_grp {
    struct ath11k_base *ab;
    bool napi_ndev, napi_enabled;
    struct { int enabled, scheduled, polling, rx_list; } napi;
};
struct ath11k_base {
    unsigned dev_flags;
    struct { unsigned ce_count; } hw_params;
    struct { struct { struct { bool pending; } intr_tq; } ce_pipe[2]; } ce;
    struct ath11k_ext_irq_grp ext_irq_grp[2];
};
static unsigned gaokun_pm_status, calls;
static void set_ext(struct ath11k_base *ab, bool on)
{
    for (unsigned i = 0; i < 2; ++i) {
        ab->ext_irq_grp[i].napi_enabled = on;
        ab->ext_irq_grp[i].napi.enabled = on;
    }
    if (on) ab->dev_flags |= 4;
    else ab->dev_flags &= ~4u;
}
static void ath11k_pcic_ext_irq_disable(struct ath11k_base *ab)
{
    assert(calls++ == 0);
    set_ext(ab, false);
}
static void ath11k_pcic_ce_irq_disable_sync(struct ath11k_base *ab)
{
    assert(calls++ == 1);
    ab->dev_flags &= ~2u;
}
static void ath11k_pcic_ce_irqs_enable(struct ath11k_base *ab)
{
    assert(calls++ == 2);
    ab->dev_flags |= 2;
}
static void ath11k_pcic_ext_irq_enable(struct ath11k_base *ab)
{
    assert(calls++ == 3);
    set_ext(ab, true);
}

/* IRQ_HELPER */

int main(void)
{
    struct ath11k_base a = { .dev_flags = 3, .hw_params = { 2 } }, b = {0};
    for (unsigned i = 0; i < 2; ++i) {
        a.ext_irq_grp[i].ab = &a;
        a.ext_irq_grp[i].napi_ndev = true;
    }
    set_ext(&a, true);
#define REJECT(field, value) do { \
    int saved = a.field; a.field = (value); \
    assert(gaokun_irq_stop(&a) == -EBUSY && gaokun_pm_status == 16 && !calls); \
    a.field = saved; \
} while (0)
    REJECT(dev_flags, 3);
    REJECT(dev_flags, 5);
    REJECT(dev_flags, 6);
    REJECT(hw_params.ce_count, 3);
    REJECT(ce.ce_pipe[1].intr_tq.pending, 1);
    REJECT(ext_irq_grp[1].napi.enabled, 0);
    REJECT(ext_irq_grp[1].napi.scheduled, 1);
    REJECT(ext_irq_grp[1].napi.polling, 1);
    REJECT(ext_irq_grp[1].napi.rx_list, 1);
    assert(!gaokun_irq_start(&a) && !calls);
    for (int i = 0; i < 2; ++i) {
        calls = 0;
        assert(!gaokun_irq_stop(&a) && gaokun_pm_status == 17 && calls == 2);
        assert(gaokun_irq_stop(&a) == -EBUSY);
        assert(gaokun_irq_start(&b) == -EIO && gaokun_pm_status == 18);
        a.dev_flags |= 2;
        assert(gaokun_irq_start(&a) == -EIO && calls == 2);
        a.dev_flags &= ~2u;
        assert(!gaokun_irq_start(&a) && calls == 4);
        assert(!gaokun_irq_start(&a) && calls == 4);
    }
}
