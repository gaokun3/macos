// SPDX-License-Identifier: BSD-3-Clause
// Qualcomm Secure Launch (EL1 -> EL2) definitions, ported from TravMurav/slbounce.

#ifndef GAOKUN3_SL_H
#define GAOKUN3_SL_H

#include "efi_min.h"

#define SL_SMC_FAST_CALL      0xC3000001ULL
#define SL_CMD_IS_AVAILABLE   1U
#define SL_CMD_PREPARE        2U
#define SL_CMD_LAUNCH         4U

#define SL_TCB_MAX_BYTES      0x200000U  // 2 MiB upper bound for tcblaunch.exe
#define SL_CERT_OFFSET        0x19000U   // Certificate offset inside tz_data
#define SL_TCG_DATA_SIZE      0x2000U    // 8 KiB TCG block inside tz_data
#define SL_TCG_BUF_PAGES      3U         // 12 KiB (0x3000) TCG scratch buffer
#define SL_TCG_BUF_BYTES      0x3000U
#define SL_TB_SIZE            0x2000U

// Saved EL1 CPU state restored in EL2 via sl_longjmp_el2 (0xA8 = 168 bytes).
typedef struct __attribute__((aligned(8))) {
    uint64_t x19, x20;        // 0x00
    uint64_t x21, x22;        // 0x10
    uint64_t x23, x24;        // 0x20
    uint64_t x25, x26;        // 0x30
    uint64_t x27, x28;        // 0x40
    uint64_t x29, x30;        // 0x50
    uint64_t sp;              // 0x60
    uint64_t vbar_el1;        // 0x68
    uint64_t tpidr_el0;       // 0x70
    uint64_t cpacr_el1;       // 0x78
    uint64_t ttbr0_el1;       // 0x80
    uint64_t tcr_el1;         // 0x88
    uint64_t mair_el1;        // 0x90
    uint64_t sctlr_el1;       // 0x98
    uint64_t daif;            // 0xA0
} sl_jmp_buf_t;

_Static_assert(sizeof(sl_jmp_buf_t) == 0xA8, "sl_jmp_buf_t layout mismatch");

// Context passed in x0 to sl_el2_entry.
typedef struct __attribute__((aligned(16))) {
    sl_jmp_buf_t *jmp_buf;    // 0x00
    uint64_t      fb_addr;    // 0x08 (0 in driver mode; non-zero only for visual test)
    uint64_t      fb_stride;  // 0x10
} sl_el2_ctx_t;

// 4 KiB SMC parameter page passed to QHEE (SMC 0xC3000001).
typedef struct __attribute__((packed)) {
    uint32_t version;         // 0x00: 1
    uint32_t param_size;      // 0x04: 0x10
    uint32_t cmd;             // 0x08: SL_CMD_*
    uint32_t reserved;        // 0x0C: 0
    uint64_t tcb_phys;        // 0x10: tcblaunch.exe physical address
    uint64_t tcb_size;        // 0x18: SL_TCB_MAX_BYTES when loaded, else 0
    uint64_t tz_data_phys;    // 0x20: tz_data physical address
    uint64_t tz_data_size;    // 0x28: tz_data->this_size
} sl_smc_buf_t;

// Secure Launch descriptor passed to Qualcomm QHEE / mssecapp.
typedef struct __attribute__((packed)) {
    uint32_t version;         // 0x00: 1
    uint32_t cert_offt;       // 0x04: SL_CERT_OFFSET (0x19000)
    uint32_t cert_size;       // 0x08: WIN_CERTIFICATE size from PE Security Directory
    uint32_t tcg_offt;        // 0x0C: cert_offt + cert_size
    uint32_t tcg_size;        // 0x10: SL_TCG_DATA_SIZE (0x2000)
    uint32_t tcg_reserved;    // 0x14: 0
    uint32_t num_entries;     // 0x18: 2
    uint32_t pad_1c;          // 0x1C: 0
    uint64_t this_size;       // 0x20: (cert_size & ~0xFFF) + 0x1C000
    uint64_t this_phys;       // 0x28: physical address of this struct
    uint32_t page_size;       // 0x30: 0x1000
    uint32_t unk_18;          // 0x34: 0x18
    uint64_t tcg_buf_phys;    // 0x38: 3-page 0xFF-filled buffer
    uint32_t tcg_buf_size;    // 0x40: 0x3000
    uint32_t pad_44;          // 0x44: 0
    uint64_t entry_point;     // 0x48: &sl_el2_entry
    uint64_t tb_virt;         // 0x50: page-aligned base of .text.Sl
    uint64_t tb_phys;         // 0x58: identity-mapped (== tb_virt)
    uint64_t tb_size;         // 0x60: SL_TB_SIZE (0x2000)
    uint64_t ctx_ptr;         // 0x68: &g_sl_el2_ctx
} sl_tz_data_t;

_Static_assert(offsetof(sl_tz_data_t, this_size) == 0x20, "tz_data::this_size offset");
_Static_assert(offsetof(sl_tz_data_t, entry_point) == 0x48, "tz_data::entry_point offset");
_Static_assert(offsetof(sl_tz_data_t, ctx_ptr) == 0x68, "tz_data::ctx_ptr offset");

typedef struct {
    bool                 ready;
    EFI_PHYSICAL_ADDRESS alloc_base;
    UINTN                alloc_pages;
    EFI_PHYSICAL_ADDRESS tcg_buf;
    sl_smc_buf_t        *smc_buf;
    sl_tz_data_t        *tz_data;
    uint64_t             tz_data_size;
    void                *tcb_buf;
    UINTN                tcb_size;
} sl_state_t;

// Assembly routines in .text.Sl (page-aligned, identity-mapped).
uint64_t sl_smc_call(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3);
void     sl_el2_entry(sl_el2_ctx_t *ctx);
int      sl_setjmp(sl_jmp_buf_t *env);
void     sl_longjmp_el2(sl_jmp_buf_t *env, int val) __attribute__((noreturn));

// C helpers in sl.c.
void       sl_dcache_clean_invalidate(const void *addr, UINTN size);
uint64_t   sl_smc(sl_state_t *st, uint32_t cmd);
EFI_STATUS sl_create_data(EFI_BOOT_SERVICES *bs, void *tcb_pe, UINTN tcb_size, sl_state_t *out);

extern sl_jmp_buf_t g_sl_jmp_buf;
extern sl_el2_ctx_t g_sl_el2_ctx;

#endif // GAOKUN3_SL_H
