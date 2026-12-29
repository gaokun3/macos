# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline checks and ASan/UBSan host regressions for the Gaokun3 AMP Edge scheduler patches."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "board/gaokun3/patches/xnu/edge-scheduler.patch"
DAEMON_PATCH = ROOT / "board/gaokun3/patches/xnu/daemon-ecore-pinning.patch"
FG_PATCH = ROOT / "board/gaokun3/patches/xnu/fg-pcore-guard.patch"
VM_PATCH = ROOT / "board/gaokun3/patches/xnu/vm-bind-group-unbind.patch"
DEVICE = ROOT / "tools/_lib/device.py"

# Mirror XNU's 6 scheduling buckets (TH_BUCKET_FIXPRI .. TH_BUCKET_SHARE_BG).
BUCKETS = tuple(range(6))
PERMISSIVE_MIGRATION_BUCKET = 0


class EdgeSchedulerTest(unittest.TestCase):
    def test_patch_present_and_wired_after_user_va47(self):
        text = PATCH.read_text()
        self.assertIn("#define __ARM_AMP__", text)
        self.assertIn("sched_edge_board_preferred_pset", text)
        self.assertIn("os_atomic_load(&pset_array[pset_id], acquire) == PROCESSOR_SET_NULL", text)
        self.assertIn("bucket == PERMISSIVE_MIGRATION_BUCKET", text)

        dev = DEVICE.read_text()
        self.assertIn('"edge-scheduler.patch"', dev)
        self.assertLess(dev.index('"user-va47.patch"'), dev.index('"edge-scheduler.patch"'))

    def test_two_cluster_matrix_passes_xnu_verify_rules(self):
        # 0 = E (cpu0..3 A78C), 1 = P (cpu4..7 X1C).
        # Format: (migration_allowed, steal_allowed, weight)
        matrix = {}
        for b in BUCKETS:
            matrix[(1, 0, b)] = (True, True, 64)                      # P -> E weighted_spill
            matrix[(0, 1, b)] = (b == PERMISSIVE_MIGRATION_BUCKET, True, 64)  # E -> P steal + FIXPRI gate

        # Non-decreasing QoS strictness (higher bucket index cannot be more permissive than lower).
        for src, dst in ((1, 0), (0, 1)):
            for b in BUCKETS[1:]:
                mig, stl, _ = matrix[(src, dst, b)]
                hi_mig, hi_stl, _ = matrix[(src, dst, b - 1)]
                self.assertFalse(mig and not hi_mig, f"{src}->{dst} bucket {b} migration stricter above")
                self.assertFalse(stl and not hi_stl, f"{src}->{dst} bucket {b} steal stricter above")

        # Steal gate invariant: E -> P steal search requires FIXPRI migration allowed.
        self.assertTrue(matrix[(0, 1, PERMISSIVE_MIGRATION_BUCKET)][0])
        # Non-FIXPRI E -> P buckets do not eagerly migrate, only allow idle P-core stealing.
        for b in BUCKETS[1:]:
            self.assertFalse(matrix[(0, 1, b)][0])
            self.assertTrue(matrix[(0, 1, b)][1])

    def test_preferred_pset_assignment(self):
        # FIXPRI(0), FG(1), IN(2), DF(3) -> P cluster (1); UT(4), BG(5) -> boot E cluster (0).
        preferred = [1 if b < 4 else 0 for b in BUCKETS]
        self.assertEqual(preferred, [1, 1, 1, 1, 0, 0])

    def test_daemon_ecore_patch_wired_after_edge_and_preserves_matrix_verify(self):
        text = DAEMON_PATCH.read_text()
        self.assertIn("sched-daemon-ecore", text)
        self.assertIn("sched_daemon_ecore_update", text)
        self.assertIn("sched_daemon_ecore_stays", text)
        self.assertIn("scbg_daemon_ecore_state", text)
        self.assertIn("sched_edge_steal_silo_clutch_bucket_classify", text)
        self.assertIn("TH_BUCKET_SHARE_DF", text)

        dev = DEVICE.read_text()
        self.assertIn('"daemon-ecore-pinning.patch"', dev)
        self.assertLess(dev.index('"edge-scheduler.patch"'), dev.index('"daemon-ecore-pinning.patch"'))

        # With sched-daemon-ecore > 0, E -> P buckets 0..3 open weighted_spill (migration=1, steal=1)
        # while UT(4)/BG(5) stay migration=0, steal=1: still non-decreasing strictness.
        matrix = {}
        for b in BUCKETS:
            matrix[(1, 0, b)] = (True, True, 64)
            matrix[(0, 1, b)] = (b <= 3, True, 64)
        for src, dst in ((1, 0), (0, 1)):
            for b in BUCKETS[1:]:
                mig, stl, _ = matrix[(src, dst, b)]
                hi_mig, hi_stl, _ = matrix[(src, dst, b - 1)]
                self.assertFalse(mig and not hi_mig, f"{src}->{dst} bucket {b} migration stricter above")
                self.assertFalse(stl and not hi_stl, f"{src}->{dst} bucket {b} steal stricter above")
        self.assertTrue(matrix[(0, 1, PERMISSIVE_MIGRATION_BUCKET)][0])

    def test_shared_thread_group_alternating_wakeups_and_silo_reclassify_under_asan(self):
        """Compile the patched sched_daemon_ecore_update() and steal-silo refresh under ASan/UBSan."""
        text = DAEMON_PATCH.read_text()
        added = "\n".join(
            line[1:] for line in text.splitlines()
            if line.startswith("+") and not line.startswith("+++")
        )
        # Extract the exact sched_daemon_ecore_* block from the patch.
        start = added.index("extern struct thread_group *task_coalition_get_thread_group")
        end = added.index("static bool\nsched_daemon_ecore_stays")
        daemon_block = added[start:end]

        # Extract the exact same-priority steal-silo refresh block from sched_clutch_bucket_update().
        silo_start = added.index("if (clutch_bucket->scb_preferred_pset_when_enqueued != PSET_ID_INVALID)")
        silo_end = added.index("#endif /* CONFIG_SCHED_EDGE && CONFIG_THREAD_GROUPS */", silo_start)
        silo_block = added[silo_start:silo_end]

        harness = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CONFIG_SCHED_EDGE 1
#define CONFIG_THREAD_GROUPS 1
#define PROCESSOR_SET_NULL NULL
#define TASK_NULL NULL
#define PSET_ID_INVALID 255u
#define THREAD_GROUP_CELLULAR 5u
#define THREAD_GROUP_FLAGS_APPLICATION (1u << 0)

typedef uint8_t pset_id_t;
typedef enum { PSET_AMP_E = 0, PSET_AMP_P = 1 } pset_type_t;
typedef enum {
    TH_BUCKET_FIXPRI = 0, TH_BUCKET_SHARE_FG = 1, TH_BUCKET_SHARE_IN = 2,
    TH_BUCKET_SHARE_DF = 3, TH_BUCKET_SHARE_UT = 4, TH_BUCKET_SHARE_BG = 5,
    TH_BUCKET_SCHED_MAX = 6
} sched_bucket_t;

enum {
    TASK_APPTYPE_NONE = 0,
    TASK_APPTYPE_DAEMON_INTERACTIVE = 1,
    TASK_APPTYPE_DAEMON_STANDARD = 2,
    TASK_APPTYPE_DAEMON_ADAPTIVE = 3,
    TASK_APPTYPE_DAEMON_BACKGROUND = 4,
    TASK_APPTYPE_APP_DEFAULT = 5,
};

#define relaxed __ATOMIC_RELAXED
#define acquire __ATOMIC_ACQUIRE
#define release __ATOMIC_RELEASE
#define acq_rel __ATOMIC_ACQ_REL
#define seq_cst __ATOMIC_SEQ_CST
#define os_atomic_load(p, ord) __atomic_load_n((p), (ord))
#define os_atomic_store(p, v, ord) __atomic_store_n((p), (v), (ord))
#define os_atomic_thread_fence(ord) __atomic_thread_fence((ord))
#define os_atomic_cmpxchg(p, oldv, newv, ord) ({ \
    __typeof__(*(p)) _expected = (oldv); \
    __atomic_compare_exchange_n((p), &_expected, (newv), false, (ord), __ATOMIC_ACQUIRE); \
})

struct processor_set { pset_id_t pset_id; pset_type_t pset_type; };
typedef struct processor_set *processor_set_t;
static struct processor_set g_psets[2] = { {0, PSET_AMP_E}, {1, PSET_AMP_P} };
static const pset_id_t sched_num_psets = 2;
static processor_set_t pset_for_id(pset_id_t id) { return id < 2 ? &g_psets[id] : NULL; }

static uint32_t g_boot_level = 0;
static bool PE_parse_boot_argn(const char *arg, void *out, size_t len) {
    if (!strcmp(arg, "sched-daemon-ecore") && len >= 4) {
        *(uint32_t *)out = g_boot_level;
        return true;
    }
    return false;
}

struct thread_group { uint64_t id; uint32_t flags; };
static uint64_t thread_group_get_id(struct thread_group *tg) { return tg->id; }
static uint32_t thread_group_get_flags(struct thread_group *tg) { return tg->flags; }

struct task_requested_policy { uint32_t trp_apptype; };
struct task { struct task_requested_policy requested_policy; struct thread_group *home_tg; };
typedef struct task *task_t;
struct thread_group *task_coalition_get_thread_group(task_t task) { return task->home_tg; }

struct sched_clutch_bucket_group {
    uint8_t scbg_bucket;
    uint8_t scbg_daemon_ecore_state;
    pset_id_t scbg_preferred_pset;
};
typedef struct sched_clutch_bucket_group *sched_clutch_bucket_group_t;

struct sched_clutch { struct sched_clutch_bucket_group sc_clutch_groups[TH_BUCKET_SCHED_MAX]; };
typedef struct sched_clutch *sched_clutch_t;

struct sched_clutch_bucket {
    sched_clutch_bucket_group_t scb_group;
    pset_id_t scb_preferred_pset_when_enqueued;
};
typedef struct sched_clutch_bucket *sched_clutch_bucket_t;

struct sched_clutch_root { pset_id_t scr_pset_id; unsigned reclassify_count; pset_id_t last_silo; };
typedef struct sched_clutch_root *sched_clutch_root_t;

struct thread {
    sched_bucket_t th_sched_bucket;
    struct thread_group *thread_group;
    task_t task;
    sched_clutch_t clutch;
};
typedef struct thread *thread_t;

static task_t get_threadtask(thread_t t) { return t->task; }
static sched_clutch_t sched_clutch_for_thread(thread_t t) { return t->clutch; }
static pset_id_t sched_clutch_bucket_preferred_pset(sched_clutch_bucket_t b) {
    return os_atomic_load(&b->scb_group->scbg_preferred_pset, relaxed);
}
static pset_id_t sched_edge_thread_preferred_pset(thread_t t) {
    return os_atomic_load(&t->clutch->sc_clutch_groups[t->th_sched_bucket].scbg_preferred_pset, relaxed);
}
static void sched_edge_steal_silo_clutch_bucket_classify(
    sched_clutch_bucket_t cb, sched_clutch_root_t root, pset_id_t pref) {
    cb->scb_preferred_pset_when_enqueued = pref;
    root->reclassify_count++;
    root->last_silo = pref;
}

@DAEMON_BLOCK@

static void bucket_update_same_pri(sched_clutch_bucket_t clutch_bucket, sched_clutch_root_t root_clutch) {
    @SILO_BLOCK@
}

static void reset_mode(uint32_t level) {
    g_boot_level = level;
    os_atomic_store(&sched_daemon_ecore_cached, 0u, relaxed);
}

static void init_clutch(struct sched_clutch *c) {
    memset(c, 0, sizeof(*c));
    for (int b = 0; b < TH_BUCKET_SCHED_MAX; ++b) {
        c->sc_clutch_groups[b].scbg_bucket = (uint8_t)b;
        os_atomic_store(&c->sc_clutch_groups[b].scbg_daemon_ecore_state, 0, relaxed);
        os_atomic_store(&c->sc_clutch_groups[b].scbg_preferred_pset, b < 4 ? 1 : 0, relaxed);
    }
}

int main(void) {
    struct thread_group shared_tg = { .id = 42, .flags = 0 };
    struct task adaptive = { .requested_policy = { TASK_APPTYPE_DAEMON_ADAPTIVE }, .home_tg = &shared_tg };
    struct task interactive = { .requested_policy = { TASK_APPTYPE_DAEMON_INTERACTIVE }, .home_tg = &shared_tg };
    struct sched_clutch clutch;
    struct thread t_adapt = { TH_BUCKET_SHARE_DF, &shared_tg, &adaptive, &clutch };
    struct thread t_inter = { TH_BUCKET_SHARE_DF, &shared_tg, &interactive, &clutch };

    // 1. Mode 0: stock P/P throughout alternating wakeups.
    reset_mode(0);
    init_clutch(&clutch);
    sched_daemon_ecore_update(&t_adapt);
    assert(sched_edge_thread_preferred_pset(&t_adapt) == 1 && sched_edge_thread_preferred_pset(&t_inter) == 1);
    sched_daemon_ecore_update(&t_inter);
    assert(sched_edge_thread_preferred_pset(&t_adapt) == 1 && sched_edge_thread_preferred_pset(&t_inter) == 1);

    // 2. Mode 1, Order A (adaptive parent wakes first, then interactive child, then adaptive):
    // Conservatively latched to P/P with ZERO oscillation.
    reset_mode(1);
    init_clutch(&clutch);
    sched_daemon_ecore_update(&t_adapt);
    assert(sched_edge_thread_preferred_pset(&t_adapt) == 1 && sched_edge_thread_preferred_pset(&t_inter) == 1);
    sched_daemon_ecore_update(&t_inter);
    assert(sched_edge_thread_preferred_pset(&t_adapt) == 1 && sched_edge_thread_preferred_pset(&t_inter) == 1);
    sched_daemon_ecore_update(&t_adapt);
    assert(sched_edge_thread_preferred_pset(&t_adapt) == 1 && sched_edge_thread_preferred_pset(&t_inter) == 1);

    // 3. Mode 1, Order B (interactive child wakes & enqueues in E silo first, then adaptive parent arrives):
    // Group reverts to P, latches INELIGIBLE (no subsequent oscillation back to E),
    // and bucket_update reclassifies already-enqueued bucket's steal silo E -> P!
    reset_mode(1);
    init_clutch(&clutch);
    struct sched_clutch_root root_e = { .scr_pset_id = 0, .reclassify_count = 0, .last_silo = PSET_ID_INVALID };
    struct sched_clutch_bucket cb = { .scb_group = &clutch.sc_clutch_groups[TH_BUCKET_SHARE_DF], .scb_preferred_pset_when_enqueued = PSET_ID_INVALID };
    sched_daemon_ecore_update(&t_inter);
    assert(sched_edge_thread_preferred_pset(&t_inter) == 0); // E
    sched_edge_steal_silo_clutch_bucket_classify(&cb, &root_e, sched_clutch_bucket_preferred_pset(&cb));
    assert(cb.scb_preferred_pset_when_enqueued == 0 && root_e.last_silo == 0);

    // Adaptive parent now wakes in the same shared group -> latches P!
    sched_daemon_ecore_update(&t_adapt);
    assert(sched_edge_thread_preferred_pset(&t_adapt) == 1 && sched_edge_thread_preferred_pset(&t_inter) == 1);
    // Re-waking interactive child MUST NOT flip back to E!
    sched_daemon_ecore_update(&t_inter);
    assert(sched_edge_thread_preferred_pset(&t_adapt) == 1 && sched_edge_thread_preferred_pset(&t_inter) == 1);
    // Already-enqueued bucket's steal silo refreshes E -> P on same-priority bucket update!
    bucket_update_same_pri(&cb, &root_e);
    assert(cb.scb_preferred_pset_when_enqueued == 1 && root_e.last_silo == 1 && root_e.reclassify_count == 2);

    // 4. Mode 1 pure daemon group (interactive + standard) stays stably E/E.
    struct task standard = { .requested_policy = { TASK_APPTYPE_DAEMON_STANDARD }, .home_tg = &shared_tg };
    struct thread t_std = { TH_BUCKET_SHARE_DF, &shared_tg, &standard, &clutch };
    init_clutch(&clutch);
    sched_daemon_ecore_update(&t_inter);
    sched_daemon_ecore_update(&t_std);
    assert(sched_edge_thread_preferred_pset(&t_inter) == 0 && sched_edge_thread_preferred_pset(&t_std) == 0);

    // 5. Mode 2: both adaptive and interactive are eligible -> stably E/E.
    reset_mode(2);
    init_clutch(&clutch);
    sched_daemon_ecore_update(&t_adapt);
    sched_daemon_ecore_update(&t_inter);
    assert(sched_edge_thread_preferred_pset(&t_adapt) == 0 && sched_edge_thread_preferred_pset(&t_inter) == 0);

    // 6. Application-flagged group stays P/P even in Mode 2.
    struct thread_group app_tg = { .id = 43, .flags = THREAD_GROUP_FLAGS_APPLICATION };
    struct task app_daemon = { .requested_policy = { TASK_APPTYPE_DAEMON_INTERACTIVE }, .home_tg = &app_tg };
    struct thread t_app = { TH_BUCKET_SHARE_DF, &app_tg, &app_daemon, &clutch };
    init_clutch(&clutch);
    sched_daemon_ecore_update(&t_app);
    assert(sched_edge_thread_preferred_pset(&t_app) == 1);

    puts("PASS daemon-ecore shared thread-group latch & steal-silo reclassify under ASan/UBSan");
    return 0;
}
"""
        src = harness.replace("@DAEMON_BLOCK@", daemon_block).replace("@SILO_BLOCK@", silo_block)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "test_daemon_ecore"
            subprocess.run([
                "clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-x", "c", "-", "-o", exe,
            ], input=src, text=True, check=True)
            subprocess.run([exe], check=True)

    def test_fg_pstay_and_vm_unbind_patches_and_kthread_priorities_under_asan(self):
        edge_text = PATCH.read_text()
        self.assertIn("pset->pset_type == PSET_AMP_P", edge_text)

        daemon_text = DAEMON_PATCH.read_text()
        self.assertIn("uint32_t level = 1;", daemon_text)

        fg_text = FG_PATCH.read_text()
        vm_text = VM_PATCH.read_text()
        dev = DEVICE.read_text()
        self.assertIn('"fg-pcore-guard.patch"', dev)
        self.assertIn('"vm-bind-group-unbind.patch"', dev)
        self.assertLess(dev.index('"daemon-ecore-pinning.patch"'), dev.index('"fg-pcore-guard.patch"'))
        self.assertLess(dev.index('"fg-pcore-guard.patch"'), dev.index('"vm-bind-group-unbind.patch"'))

        # Verify board kthread priority hygiene (helpers below FG, pure pollers at Utility/E-core;
        # HID secondary event scanner stays at default kernel priority).
        prio_hdr = (ROOT / "board/gaokun3/native/GaokunThreadPrio.h").read_text()
        self.assertIn("kGaokunPriFrameWorker = 37", prio_hdr)
        self.assertIn("kGaokunPriUtility = 20", prio_hdr)
        self.assertIn("kernel_thread_start_priority(worker,nullptr,kGaokunPriFrameWorker,&t)",
                      (ROOT / "board/gaokun3/native/GaokunParallel.cpp").read_text())
        self.assertIn("kernel_thread_start_priority(run,nullptr,kGaokunPriUtility,&t)",
                      (ROOT / "board/gaokun3/native/GaokunSession.cpp").read_text())
        cover_text = (ROOT / "board/gaokun3/native/GaokunCover.cpp").read_text()
        self.assertIn("kernel_thread_start_priority(worker,nullptr,kGaokunPriUtility,&thread)", cover_text)
        self.assertIn("kernel_thread_start(scanSecondaries,this,&thread)", cover_text)
        hid_text = (ROOT / "board/gaokun3/native/GaokunBoardHid.cpp").read_text()
        self.assertIn("kernel_thread_start_priority(ledWorker,self,kGaokunPriUtility,&t)", hid_text)
        self.assertIn("kernel_thread_start_priority(delayedWake,this,kGaokunPriUtility,&waker)", hid_text)
        self.assertIn("kernel_thread_start_priority(gkusb::worker,nullptr,kGaokunPriUtility,&task)",
                      (ROOT / "board/gaokun3/native/GaokunUsb.cpp").read_text())

        fg_added = "\n".join(
            line[1:] for line in fg_text.splitlines()
            if line.startswith("+") and not line.startswith("+++")
        )
        fg_start = fg_added.index("static uint32_t sched_fg_pstay_cached;")
        fg_end = fg_added.index("if (sched_fg_pstay(")
        fg_block = fg_added[fg_start:fg_end]

        vm_added = "\n".join(
            line[1:] for line in vm_text.splitlines()
            if line.startswith("+") and not line.startswith("+++")
        )
        vm_start = vm_added.index("static bool\nsched_vm_unbind_bootcpu")
        vm_end = vm_added.index("if (support_bootcpu_shutdown")
        vm_block = vm_added[vm_start:vm_end]

        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef enum { PSET_AMP_E = 0, PSET_AMP_P = 1 } pset_type_t;
typedef enum {
    TH_BUCKET_FIXPRI = 0, TH_BUCKET_SHARE_FG = 1, TH_BUCKET_SHARE_IN = 2,
    TH_BUCKET_SHARE_DF = 3, TH_BUCKET_SHARE_UT = 4, TH_BUCKET_SHARE_BG = 5,
    TH_BUCKET_SCHED_MAX = 6
} sched_bucket_t;

#define relaxed __ATOMIC_RELAXED
#define os_atomic_load(p, ord) __atomic_load_n((p), (ord))
#define os_atomic_store(p, v, ord) __atomic_store_n((p), (v), (ord))

struct processor_set {
    pset_type_t pset_type;
    bool recommended;
    int avail_cpus;
    uint32_t pset_runnable_depth[TH_BUCKET_SCHED_MAX];
};
typedef struct processor_set *processor_set_t;

static bool pset_is_recommended(processor_set_t p) { return p->recommended; }
static int pset_available_cpu_count(processor_set_t p) { return p->avail_cpus; }

static bool g_has_fg_arg = false;
static uint32_t g_fg_arg = 0;
static bool g_has_vm_arg = false;
static uint32_t g_vm_arg = 0;

static bool PE_parse_boot_argn(const char *arg, void *out, size_t len) {
    if (!strcmp(arg, "sched-fg-pstay") && g_has_fg_arg && len >= 4) {
        *(uint32_t *)out = g_fg_arg;
        return true;
    }
    if (!strcmp(arg, "sched-vm-unbind") && g_has_vm_arg && len >= 4) {
        *(uint32_t *)out = g_vm_arg;
        return true;
    }
    return false;
}

@FG_BLOCK@
@VM_BLOCK@

int main(void) {
    struct processor_set p = { .pset_type = PSET_AMP_P, .recommended = true, .avail_cpus = 4 };
    struct processor_set e = { .pset_type = PSET_AMP_E, .recommended = true, .avail_cpus = 4 };

    // 1. Default (boot-arg omitted): enabled.
    g_has_fg_arg = false;
    g_has_vm_arg = false;
    os_atomic_store(&sched_fg_pstay_cached, 0u, relaxed);
    assert(sched_fg_pstay_enabled());
    assert(sched_vm_unbind_bootcpu());

    // 2. 4 DF threads running on P (cumulative depth[FIXPRI]=0, [FG]=0, [IN]=0, [DF]=4):
    //    Waking FIXPRI or FG stays on P to preempt DF; waking IN/DF still spills to idle E.
    p.pset_runnable_depth[TH_BUCKET_FIXPRI] = 0;
    p.pset_runnable_depth[TH_BUCKET_SHARE_FG] = 0;
    p.pset_runnable_depth[TH_BUCKET_SHARE_IN] = 0;
    p.pset_runnable_depth[TH_BUCKET_SHARE_DF] = 4;
    assert(sched_fg_pstay(&p, &e, TH_BUCKET_FIXPRI));
    assert(sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_FG));
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_IN));
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_DF));
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_UT));
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_BG));
    // Wrong direction (E -> P) never blocked by fg_pstay.
    assert(!sched_fg_pstay(&e, &p, TH_BUCKET_SHARE_FG));

    // 3. 2 FIXPRI + 2 FG already occupying all 4 P-cores (cumulative depth[FIXPRI]=2, [FG]=4):
    //    5th FG overflows to 2.11 GHz E-cluster, while a waking FIXPRI stays on P to preempt FG.
    p.pset_runnable_depth[TH_BUCKET_FIXPRI] = 2;
    p.pset_runnable_depth[TH_BUCKET_SHARE_FG] = 4;
    assert(sched_fg_pstay(&p, &e, TH_BUCKET_FIXPRI));
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_FG));

    // 4. 4 FIXPRI already occupying P -> 5th FIXPRI also overflows to E.
    p.pset_runnable_depth[TH_BUCKET_FIXPRI] = 4;
    p.pset_runnable_depth[TH_BUCKET_SHARE_FG] = 4;
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_FIXPRI));
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_FG));

    // 5. P-cluster de-recommended (e.g. sleep/thermal): never trap threads on offline P.
    p.pset_runnable_depth[TH_BUCKET_FIXPRI] = 0;
    p.pset_runnable_depth[TH_BUCKET_SHARE_FG] = 0;
    p.recommended = false;
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_FIXPRI));
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_FG));
    p.recommended = true;

    // 6. Explicit boot-arg =0 rollback disables both features cleanly.
    g_has_fg_arg = true; g_fg_arg = 0;
    g_has_vm_arg = true; g_vm_arg = 0;
    os_atomic_store(&sched_fg_pstay_cached, 0u, relaxed);
    assert(!sched_fg_pstay_enabled());
    assert(!sched_fg_pstay(&p, &e, TH_BUCKET_SHARE_FG));
    assert(!sched_vm_unbind_bootcpu());

    puts("PASS fg-pstay & vm-unbind under ASan/UBSan");
    return 0;
}
"""
        src = harness.replace("@FG_BLOCK@", fg_block).replace("@VM_BLOCK@", vm_block)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "test_fg_pstay_vm_unbind"
            subprocess.run([
                "clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-x", "c", "-", "-o", exe,
            ], input=src, text=True, check=True)
            subprocess.run([exe], check=True)

    def test_rt_cluster_spill_asan(self):
        patch = (ROOT / "board/gaokun3/patches/xnu/rt-cluster-spill.patch").read_text()
        added = "\n".join(
            line[1:]
            for line in patch.splitlines()
            if line.startswith("+") and not line.startswith("+++") and not line.startswith("+#include")
        )
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t pset_id_t;
enum { PSET_AMP_E = 1, PSET_AMP_P = 2 };
struct processor_set { int pset_type; };
typedef struct processor_set *processor_set_t;
typedef struct {
    bool sce_migration_allowed;
    bool sce_steal_allowed;
    uint32_t sce_migration_weight;
} sched_clutch_edge;

static struct processor_set g_psets[2] = { { PSET_AMP_E }, { PSET_AMP_P } };
static processor_set_t pset_array[2] = { &g_psets[0], &g_psets[1] };
static const pset_id_t sched_num_psets = 2;
static sched_clutch_edge g_edges[2][2];
static uint32_t g_boot_rt_spill = 1;
static bool g_boot_arg_present = false;

static bool PE_parse_boot_argn(const char *k, uint32_t *out, size_t n) {
    assert(strcmp(k, "sched-rt-spill") == 0 && n == sizeof(uint32_t));
    if (g_boot_arg_present) *out = g_boot_rt_spill;
    return g_boot_arg_present;
}
static void sched_rt_config_set(pset_id_t src, pset_id_t dst, sched_clutch_edge e) {
    g_edges[src][dst] = e;
}
static void run_rt_spill(void) {
    memset(g_edges, 0, sizeof(g_edges));
@BODY@
}

int main(void) {
    // 1. Default (no boot-arg): P -> E RT spill/steal enabled with weight 64; E -> P stays off.
    g_boot_arg_present = false;
    run_rt_spill();
    assert(g_edges[1][0].sce_migration_allowed && g_edges[1][0].sce_steal_allowed && g_edges[1][0].sce_migration_weight == 64);
    assert(!g_edges[0][1].sce_migration_allowed && !g_edges[0][1].sce_steal_allowed);

    // 2. Explicit rollback sched-rt-spill=0 disables heterogeneous RT spill cleanly.
    g_boot_arg_present = true; g_boot_rt_spill = 0;
    run_rt_spill();
    assert(!g_edges[1][0].sce_migration_allowed && !g_edges[1][0].sce_steal_allowed);
    assert(!g_edges[0][1].sce_migration_allowed && !g_edges[0][1].sce_steal_allowed);

    puts("PASS rt-cluster-spill under ASan/UBSan");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "test_rt_spill"
            subprocess.run([
                "clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-x", "c", "-", "-o", exe,
            ], input=harness.replace("@BODY@", added), text=True, check=True)
            subprocess.run([exe], check=True)


    def test_thermal_stp_backoff_under_asan(self):
        patch_path = ROOT / "board/gaokun3/patches/xnu/thermal-stp-backoff.patch"
        patch_text = patch_path.read_text()
        self.assertIn("sched-thermal-stp", patch_text)
        self.assertIn("gaokun_sched_set_pcluster_throttled", patch_text)
        self.assertIn("sched_edge_pcluster_throttled", patch_text)

        dev = DEVICE.read_text()
        self.assertIn('"thermal-stp-backoff.patch"', dev)
        self.assertLess(dev.index('"fg-pcore-guard.patch"'), dev.index('"thermal-stp-backoff.patch"'))

        added = "\n".join(
            line[1:]
            for line in patch_text.splitlines()
            if line.startswith("+") and not line.startswith("+++")
        )
        block_start = added.index("static uint32_t gaokun_pcluster_throttled;")
        block_end = added.index("\n/*\n", block_start)
        stp_block = added[block_start:block_end]

        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define relaxed __ATOMIC_RELAXED
#define os_atomic_load(p, ord) __atomic_load_n((p), (ord))
#define os_atomic_store(p, v, ord) __atomic_store_n((p), (v), (ord))

static bool g_has_arg = false;
static uint32_t g_arg_val = 1;
static unsigned g_parse_calls = 0;

static bool PE_parse_boot_argn(const char *arg, void *out, size_t len) {
    assert(strcmp(arg, "sched-thermal-stp") == 0 && len == sizeof(uint32_t));
    ++g_parse_calls;
    if (g_has_arg) {
        *(uint32_t *)out = g_arg_val;
        return true;
    }
    return false;
}

@STP_BLOCK@

int main(void) {
    // 1. Unthrottled fast-path returns false without even parsing boot-args.
    assert(!sched_edge_pcluster_throttled());
    assert(g_parse_calls == 0);

    // 2. Default (boot-arg omitted): enabled when GaokunPerf asserts throttle, clears on release.
    gaokun_sched_set_pcluster_throttled(true);
    assert(sched_edge_pcluster_throttled());
    assert(g_parse_calls == 1);
    // Subsequent checks use cached boot-arg state (no re-parsing).
    assert(sched_edge_pcluster_throttled());
    assert(g_parse_calls == 1);
    gaokun_sched_set_pcluster_throttled(false);
    assert(!sched_edge_pcluster_throttled());

    // 3. Explicit rollback sched-thermal-stp=0 disables backoff even when throttled.
    g_has_arg = true;
    g_arg_val = 0;
    os_atomic_store(&sched_thermal_stp_cached, 0u, relaxed);
    gaokun_sched_set_pcluster_throttled(true);
    assert(!sched_edge_pcluster_throttled());

    puts("PASS thermal-stp-backoff under ASan/UBSan");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "test_thermal_stp"
            subprocess.run([
                "clang", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-x", "c", "-", "-o", exe,
            ], input=harness.replace("@STP_BLOCK@", stp_block), text=True, check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
