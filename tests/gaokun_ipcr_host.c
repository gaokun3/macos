// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

#define noinline
#define BIT(n) (1u << (n))
#define atomic_read(p) (*(p))
#define mutex_lock(p) assert(!(*(p))++)
#define mutex_unlock(p) assert(--(*(p)) == 0)
#define write_lock_irq(p) mutex_lock(p)
#define write_unlock_irq(p) mutex_unlock(p)
#define msecs_to_jiffies(n) (n)
#define reinit_completion(p) (*(p) = 0)
enum { MHI_CH_STATE_DISABLED, MHI_CH_STATE_ENABLED, MHI_EE_AMSS,
       MHI_CMD_RESET_CHAN, MHI_EV_CC_INVALID, MHI_EV_CC_SUCCESS };
struct ring { void *base; };
struct mhi_chan {
    int mutex, lock, ch_state, ccs, completion;
    unsigned ee_mask;
    struct ring buf_ring, tre_ring;
};
struct mhi_controller {
    int ee, pending_pkts;
    void *mhi_dev;
    int (*runtime_get)(struct mhi_controller *);
    void (*runtime_put)(struct mhi_controller *);
};
static int fault, refs, runtime, issued, reclaimed;
static bool gaokun_cmd_idle(struct mhi_controller *c) {
    return fault!=1 && !(issued && fault==7);
}
static int mhi_device_get_sync(void *d) {
    if (fault==2) return -EBUSY;
    ++refs;
    return 0;
}
static void mhi_device_put(void *d) { assert(--refs==0); }
static int get(struct mhi_controller *c) {
    if (fault==3) return -EBUSY;
    ++runtime;
    return 0;
}
static void put(struct mhi_controller *c) { assert(--runtime==0); }
static int mhi_send_cmd(struct mhi_controller *c, struct mhi_chan *ch, int cmd) {
    assert(runtime && refs && !issued && ch->mutex && !ch->lock);
    assert(!ch->completion && ch->ccs==MHI_EV_CC_INVALID);
    assert(cmd==MHI_CMD_RESET_CHAN && ch->ch_state==MHI_CH_STATE_DISABLED);
    issued=1;
    if (fault==4) return -EIO;
    if (fault==8) c->ee=0;
    ch->completion=fault!=5;
    if (fault!=6) ch->ccs=MHI_EV_CC_SUCCESS;
    return 0;
}
static int wait_for_completion_timeout(int *done, int ms) {
    assert(ms==1000);
    return *done;
}
static void mhi_reset_chan(struct mhi_controller *c, struct mhi_chan *ch) {
    assert(!fault && issued && runtime && refs && !reclaimed);
    ++reclaimed;
}
static void mhi_deinit_chan_ctxt(struct mhi_controller *c, struct mhi_chan *ch) {
    assert(reclaimed==1);
    ++reclaimed;
    ch->tre_ring.base=ch->buf_ring.base=NULL;
}
/* RESET_HELPER */
int main(void) {
    for (fault=0; fault<=10; ++fault) {
        issued=reclaimed=0;
        struct mhi_controller c={MHI_EE_AMSS,fault==9,NULL,get,put};
        struct mhi_chan ch={0,0,MHI_CH_STATE_ENABLED,MHI_EV_CC_SUCCESS,1,
                            fault==10 ? 0 : BIT(MHI_EE_AMSS),{&c},{&c}};
        int rc=gaokun_reset_channel(&c,&ch);
        assert(!refs && !runtime && !ch.mutex && !ch.lock);
        assert((rc==0)==!fault && reclaimed==(fault ? 0 : 2));
        assert(issued==(!fault || (fault>=4 && fault<=8)));
        if (fault) assert(ch.tre_ring.base && ch.buf_ring.base);
    }
}
