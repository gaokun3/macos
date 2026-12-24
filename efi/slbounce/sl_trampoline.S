// SPDX-License-Identifier: BSD-3-Clause
// ARM64 EL1 -> EL2 trampoline for Qualcomm Secure Launch.
// Derived from TravMurav/slbounce (3-Clause BSD).
// Placed in dedicated 4 KiB-aligned section ".text.Sl" so tb_virt == tb_phys.

    .section .text.Sl,"ax"
    .p2align 12

    .global sl_smc_call
sl_smc_call:
    mrs     x9, DAIF
    stp     x9, x30, [sp, #-16]!
    msr     DAIFSet, #2                 // mask IRQ during SMC
    smc     #0
    ldp     x9, x30, [sp], #16
    msr     DAIF, x9
    ret

    .global sl_el2_entry
sl_el2_entry:
    mov     x9, x0                      // x9 = sl_el2_ctx_t *
    hvc     #1                          // acknowledge Secure Launch entry
    mrs     x0, SCTLR_EL2
    and     x0, x0, #~1                 // disable EL2 MMU before restoring tables
    msr     SCTLR_EL2, x0
    isb
    msr     DAIFSet, #0xf

    ldr     x1, [x9, #8]                // fb_addr (0 in driver mode)
    ldr     x2, [x9, #16]               // fb_stride
    cbnz    x1, .Ldraw_green

    ldr     x0, [x9, #0]                // jmp_buf *
    mov     x1, #1
    bl      sl_longjmp_el2              // does not return on success

    // Fallback: PSCI SYSTEM_RESET if longjmp somehow returns.
.Lreset:
    mov     x0, #0xc4000000
    add     x0, x0, #8
    smc     #0
.Lhalt:
    wfe
    b       .Lhalt

.Ldraw_green:
    mov     x0, #64
    mov     x4, #0xff00
    mul     x0, x0, x2
.Lgreen_loop:
    str     w4, [x1, x0]
    sub     x0, x0, #4
    cbnz    x0, .Lgreen_loop
    b       .Lhalt

    .global sl_setjmp
sl_setjmp:
    mrs     x2, VBAR_EL1
    str     x2, [x0, #0x68]
    mrs     x2, TPIDR_EL0
    str     x2, [x0, #0x70]
    mrs     x2, CPACR_EL1
    str     x2, [x0, #0x78]
    mrs     x2, TTBR0_EL1
    str     x2, [x0, #0x80]
    mrs     x2, TCR_EL1
    str     x2, [x0, #0x88]
    mrs     x2, MAIR_EL1
    str     x2, [x0, #0x90]
    mrs     x2, SCTLR_EL1
    str     x2, [x0, #0x98]
    mrs     x2, DAIF
    str     x2, [x0, #0xa0]

    stp     x19, x20, [x0, #0x00]
    stp     x21, x22, [x0, #0x10]
    stp     x23, x24, [x0, #0x20]
    stp     x25, x26, [x0, #0x30]
    stp     x27, x28, [x0, #0x40]
    stp     x29, x30, [x0, #0x50]
    mov     x2, sp
    str     x2, [x0, #0x60]

    mov     x0, #0
    ret

    .global sl_longjmp_el2
sl_longjmp_el2:
    tlbi    alle2
    dsb     ish
    tlbi    alle2

    ldr     x2, [x0, #0x68]
    msr     VBAR_EL2, x2
    isb

    ldr     x2, [x0, #0x70]
    msr     TPIDR_EL0, x2
    isb

    // HCR_EL2 = E2H (bit 34) | TGE (bit 27) = 0x00000004_08000000
    mov     x2, #0
    movk    x2, #0x0800, lsl #16
    movk    x2, #0x0004, lsl #32
    msr     HCR_EL2, x2
    isb

    // Allow EL1/EL0 access to physical timer/counter.
    mov     x2, #3
    msr     CNTHCTL_EL2, x2

    ldr     x2, [x0, #0x78]
    msr     CPACR_EL1, x2
    isb

    ldr     x2, [x0, #0x80]
    msr     TTBR0_EL2, x2
    isb

    ldr     x2, [x0, #0x88]
    msr     TCR_EL2, x2
    isb

    ldr     x2, [x0, #0x90]
    msr     MAIR_EL2, x2
    isb

    dsb     ish
    isb

    // Mirror EL1 SCTLR bits valid in SCTLR_EL2 + RES1 mask.
    ldr     x2, [x0, #0x98]
    mov     x3, #0x387f
    movk    x3, #0xfaef, lsl #16
    movk    x3, #0x1000, lsl #32
    and     x2, x2, x3
    mov     x3, #0x0830
    movk    x3, #0x30c5, lsl #16
    orr     x2, x2, x3
    msr     SCTLR_EL2, x2
    isb

    ldp     x19, x20, [x0, #0x00]
    ldp     x21, x22, [x0, #0x10]
    ldp     x23, x24, [x0, #0x20]
    ldp     x25, x26, [x0, #0x30]
    ldp     x27, x28, [x0, #0x40]
    ldp     x29, x30, [x0, #0x50]
    ldr     x2, [x0, #0x60]
    mov     sp, x2
    ldr     x2, [x0, #0xa0]
    msr     DAIF, x2
    isb

    cmp     w1, #0
    csinc   w0, w1, wzr, ne
    br      x30
