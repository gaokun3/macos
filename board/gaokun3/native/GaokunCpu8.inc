// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by osfmk/arm64/machine_routines.c on Gaokun3 only. Bootstrap
// translation is live here but pmap and the scheduler do not exist yet.
// Linux fc0dc32e1 arch/arm64/kernel/{head.S,smp_spin_table.c}: holding
// pen, PoC clean and SEV. Board adaptation: one PSCI CPU_ON, no spin-table
// firmware property. Never send a PE without a cpu_data entry to XNU.
// One indivisible atom. ld can reorder a separate end symbol arbitrarily.
extern char gaokun_cpu8_pen[256];
extern unsigned int LowResetVectorBase, LowExceptionVectorBase;
extern char gaokun_cpu8_resume[];
static volatile uint64_t gk8_box[64] __asm__("_gaokun_cpu8_box") __attribute__((aligned(256)));
static uint64_t gk8_box_pa, gk8_reset_pa;
static int gk8_released;
static uint32_t gk8_wait_ticks;
static uint64_t gk8_observed;

// CPU_ON enters the same LowResetVectorBase as ArmCpu, not this function.
// Its EL1 path diverts only the target before loading CPU_DATA_ENTRIES.
// x14 holds the original context, x0 the affinity, x19 ResetHandlerData.
// Preserve x0/x15/x19 through the wait. GO continues the interrupted lookup
// exactly once by direct branch. Never re-enter the reset vector from here.
__asm__(
    ".text\n.p2align 12\n.globl _gaokun_cpu8_pen\n_gaokun_cpu8_pen:\n0:\n"
    "mrs x9, CurrentEL\n cmp x9, #4\n b.ne 3f\n"
    "msr daifset,#15\n"
    "mrs x9, mpidr_el1\n ubfx x10,x9,#32,#8\n cbnz x10,3f\n"
    "and x9,x9,#0xffffff\n cmp x9,#0x100\n b.ne 3f\n"
    "mrs x10,sctlr_el1\n tbnz x10,#0,3f\n tbnz x10,#2,3f\n tbnz x10,#25,3f\n"
    "adrp x11,_gaokun_cpu8_box@PAGE\n add x11,x11,_gaokun_cpu8_box@PAGEOFF\n"
    "ldr x12,[x11,#8]\n cmp x12,x11\n b.ne 3f\n"
    "adr x13,0b\n ldr x12,[x11,#16]\n cmp x12,x13\n b.ne 3f\n"
    "cmp x14,#0\n cinc x9,x9,eq\n str x9,[x11,#256]\n dsb sy\n sev\n"
    "1: ldr x10,[x11]\n cbnz x10,2f\n wfe\n b 1b\n"
    "2: dsb sy\n cmp x10,#2\n b.ne 5f\n isb\n b _gaokun_cpu8_resume\n"
    "5: cmp x10,#1\n b.ne 3f\n orr x9,x9,#2\n str x9,[x11,#256]\n dsb sy\n"
    "3: mov w0,#2\n movk w0,#0x8400,lsl #16\n"
    "mov x1,xzr\n mov x2,xzr\n mov x3,xzr\n smc #0\n"
    "4: wfi\n b 4b\n.space 256 - (. - _gaokun_cpu8_pen), 0\n");

// Same SMCCC clobber set as ArmCpu 7620b6517 psciCall. SMC conduit only.
static int
gk8_smc(uint64_t fn, uint64_t a, uint64_t b, uint64_t c)
{
    register uint64_t x0 __asm__("x0") = fn, x1 __asm__("x1") = a;
    register uint64_t x2 __asm__("x2") = b, x3 __asm__("x3") = c;
    __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
        : : "x4","x5","x6","x7","x8","x9","x10","x11","x12","x13","x14","x15","x16","x17","memory","cc");
    return (int32_t)x0;
}

static void
gk8_clean(uintptr_t start, uintptr_t len)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0,ctr_el0" : "=r"(ctr));
    uintptr_t line = (uintptr_t)4 << ((ctr >> 16) & 15);
    for (uintptr_t p = start & ~(line - 1); p < start + len; p += line) {
        __asm__ volatile("dc civac,%0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy\n isb" ::: "memory");
}

static int
gk8_prepare(uint64_t *entry, uint64_t *box)
{
    uintptr_t start = (uintptr_t)gaokun_cpu8_pen;
    uintptr_t end = start + sizeof(gaokun_cpu8_pen);
    uintptr_t reset = (uintptr_t)&LowResetVectorBase;
    uintptr_t resume = (uintptr_t)gaokun_cpu8_resume;
    uintptr_t vectors = (uintptr_t)&LowExceptionVectorBase;
    uint64_t pen = mmu_kvtop(start);
    *entry = mmu_kvtop(reset);
    *box = mmu_kvtop((uintptr_t)gk8_box);
    // Verify the cold reset and exception vector pages as well as both
    // branches at the EL1 detour before the one permitted CPU_ON.
    if (!*entry || !*box || !pen || (*entry & 4095) ||
        resume <= reset || resume - reset >= 4096 || (resume & 3) ||
        mmu_kvtop(resume) != *entry + (resume - reset) ||
        mmu_kvtop(reset + 4095) != *entry + 4095 ||
        mmu_kvtop(vectors) != *entry + (vectors - reset) ||
        mmu_kvtop(vectors + 4095) != *entry + (vectors - reset) + 4095 ||
        (pen - *entry) != (start - reset) ||
        (*box - pen) != ((uintptr_t)gk8_box - start) ||
        mmu_kvtop(end - 1) != pen + sizeof(gaokun_cpu8_pen) - 1 ||
        mmu_kvtop((uintptr_t)&gk8_box[63]) != *box + 504) return 0;
    gk8_reset_pa = *entry;
    gk8_box_pa = *box;
    gk8_box[0] = gk8_box[32] = 0;
    gk8_box[1] = *box;
    gk8_box[2] = pen;
    gk8_clean((uintptr_t)gk8_box, sizeof(gk8_box));
    gk8_clean(start, end - start);
    gk8_clean(reset, 4096);
    gk8_clean(vectors, 4096);
    return 1;
}

static void
gk8_signal(uint64_t value)
{
    gk8_box[0] = value;
    gk8_clean((uintptr_t)gk8_box, 8);
    __asm__ volatile("sev" ::: "memory");
}

static uint64_t
gk8_ticks(void)
{
    uint64_t t;
    __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(t) :: "memory");
    return t;
}

static uint64_t
gk8_read_ack(void)
{
    // Invalidate only our private ACK line, cleaned before CPU_ON.
    __asm__ volatile("dc ivac,%0\n dsb sy" :: "r"(&gk8_box[32]) : "memory");
    return gk8_box[32];
}

static int gk8_wait_ack(void);
static int gk8_wait_off(void);
#define GK8_IMPLEMENTATION 1
#include "GaokunCpu8.h"
static struct gk8_report gk8;

static int
gk8_wait_ack(void)
{
    const uint64_t t = gk8_ticks();
    for (unsigned i = 0; i < 500000 && gk8_ticks() - t < 1200000; i++) {
        gk8_observed = gk8_read_ack();
        if (gk8_observed) break;
    }
    gk8_wait_ticks = (uint32_t)(gk8_ticks() - t);
    return gk8_ack_valid(gk8_observed);
}

static int
gk8_wait_off(void)
{
    int state = 0;
    const uint64_t t = gk8_ticks();
    for (unsigned i = 0; i < 4096 && gk8_ticks() - t < 1200000; i++) {
        state = gk8_smc(GK8_AFFINITY, GK8_TARGET, 0, 0);
        if (state == GK8_OFF || state < 0) break;
    }
    return state;
}

static void
gk8_check(DTEntry cpus, uint32_t limit, int exact)
{
    unsigned mode = 0, smp = 0, edge = 0, ipi = 0;
    if (!PE_parse_boot_argn("gk8", &mode, sizeof(mode))) {
        if (limit == 8) mode = GK8_FULL;
        else return;
    }
    if (!mode || mode > GK8_FULL) return;
    DTEntry psci, child;
    OpaqueDTEntryIterator it;
    void const *method;
    unsigned len;
    unsigned count = 0, expected = mode == GK8_FULL ? 8 : 7;
    uint64_t bsp, el;
    __asm__ volatile("mrs %0,mpidr_el1\n mrs %1,CurrentEL" : "=r"(bsp), "=r"(el));
    int good = el == 4 && !(bsp & 0xff00ffffffULL) && exact && limit == expected &&
        PE_parse_boot_argn("smp", &smp, sizeof(smp)) && smp == 1 &&
        PE_parse_boot_argn("armcpu-edge", &edge, sizeof(edge)) && edge == 1 &&
        PE_parse_boot_argn("armcpu-self-ipi", &ipi, sizeof(ipi)) && ipi == 1 &&
        SecureDTLookupEntry(NULL, "/psci", &psci) == kSuccess &&
        SecureDTGetProperty(psci, "method", &method, &len) == kSuccess &&
        len == 4 && memcmp(method, "smc", 4) == 0 &&
        SecureDTInitEntryIterator(cpus, &it) == kSuccess;
    while (good && SecureDTIterateEntries(&it, &child) == kSuccess) {
        unsigned phys = (expected == 7 && count ? count + 1 : count) << 8;
        good = count < expected && ml_readprop(child, "reg", 0xffffffffU) == phys &&
            ml_readprop(child, "cluster-type", 0) == (phys < 0x400 ? 'E' : 'P') &&
            !!ml_is_boot_cpu(child) == (count == 0);
        ++count;
    }
    gk8_run(&gk8, mode, good && count == expected);
    if (gk8.issued && gk8.rc == 0 && !gk8.admit) {
        // A late arrival must never turn a failed admission into success.
        gk8_observed = gk8_read_ack();
    }
}

// Called by ArmCpu after console init. Do not log physical addresses.
void gaokun_cpu8_report(void);
void
gaokun_cpu8_report(void)
{
    if (gk8.mode) {
        printf("GK3C8: mode=%d mpidr=100 pre=%d issued=%d rc=%d ack=%d post=%d admit=%d why=%s\n",
            gk8.mode, gk8.before, gk8.issued, gk8.rc, gk8.ack, gk8.after, gk8.admit, gk8.reason);
        if (gk8.issued && gk8.rc == 0) {
            int seen = gk8_ack_valid(gk8_observed & ~(uint64_t)2);
            printf("GK3C8: vector=1 startAff=%d\n", gk8.at_return);
            printf("GK3C8: waitAff=%d ticks=%u seen=%d ctx0=%d park=%d\n",
                gk8.at_wait, gk8_wait_ticks, seen, seen ? (int)(gk8_observed & 1) : -1,
                seen && (gk8_observed & 2));
        }
    }
}

// Entry and reset state were cleaned by the normal ArmCpu::startCPU path.
// The physical destination must agree across the bootstrap and final pmap.
int gaokun_cpu8_release(uint64_t entry);
int
gaokun_cpu8_release(uint64_t entry)
{
    if (!gk8.admit || entry != gk8_reset_pa ||
        mmu_kvtop((uintptr_t)gk8_box) != gk8_box_pa ||
        __atomic_exchange_n(&gk8_released, 1, __ATOMIC_ACQ_REL)) return -1;
    gk8_signal(GK8_GO);
    return 0;
}
