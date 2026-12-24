// SPDX-License-Identifier: BSD-3-Clause
// Qualcomm Secure Launch descriptor construction & SMC transport.
// Derived from TravMurav/slbounce (3-Clause BSD).

#include "sl.h"

sl_jmp_buf_t g_sl_jmp_buf;
sl_el2_ctx_t g_sl_el2_ctx = {
    .jmp_buf   = &g_sl_jmp_buf,
    .fb_addr   = 0,
    .fb_stride = 0,
};

static uint64_t dcache_line_size(void) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t dminline = (ctr >> 16) & 0xFULL;
    return 4ULL << dminline;
}

void sl_dcache_clean_invalidate(const void *addr, UINTN size) {
    if (!addr || size == 0) {
        return;
    }
    uint64_t line = dcache_line_size();
    uint64_t start = (uint64_t)(uintptr_t)addr & ~(line - 1ULL);
    uint64_t end = ((uint64_t)(uintptr_t)addr + size + line - 1ULL) & ~(line - 1ULL);
    for (uint64_t p = start; p < end; p += line) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy\nisb" ::: "memory");
}

uint64_t sl_smc(sl_state_t *st, uint32_t cmd) {
    sl_smc_buf_t *buf = st->smc_buf;
    buf->version      = 1U;
    buf->param_size   = 0x10U;
    buf->cmd          = cmd;
    buf->reserved     = 0U;
    buf->tcb_phys     = (uint64_t)(uintptr_t)st->tcb_buf;
    buf->tcb_size     = st->ready ? SL_TCB_MAX_BYTES : 0ULL;
    buf->tz_data_phys = (uint64_t)(uintptr_t)st->tz_data;
    buf->tz_data_size = st->tz_data_size;

    sl_dcache_clean_invalidate(buf, 0x1000U);
    return sl_smc_call(SL_SMC_FAST_CALL, (uint64_t)(uintptr_t)buf, (uint64_t)cmd, 0ULL);
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

EFI_STATUS sl_create_data(EFI_BOOT_SERVICES *bs, void *tcb_pe, UINTN tcb_size, sl_state_t *out) {
    if (!bs || !tcb_pe || !out || tcb_size < 0x200 || tcb_size > SL_TCB_MAX_BYTES) {
        return EFI_INVALID_PARAMETER;
    }

    const uint8_t *pe = (const uint8_t *)tcb_pe;
    if (rd16(pe) != 0x5A4D) { // "MZ"
        return EFI_LOAD_ERROR;
    }
    uint32_t lfanew = rd32(pe + 0x3C);
    if ((uint64_t)lfanew + 0xB0 > tcb_size) {
        return EFI_LOAD_ERROR;
    }
    const uint8_t *nt = pe + lfanew;
    if (rd32(nt) != 0x00004550U || rd16(nt + 0x18) != 0x020BU) { // "PE\0\0" + PE32+
        return EFI_LOAD_ERROR;
    }

    // DataDirectory[4] = IMAGE_DIRECTORY_ENTRY_SECURITY (offset 0xA8 from NT header in PE32+).
    uint32_t cert_offt = rd32(nt + 0xA8);
    uint32_t cert_size = rd32(nt + 0xAC);
    if (cert_size < 8U || (uint64_t)cert_offt + (uint64_t)cert_size > tcb_size) {
        return EFI_LOAD_ERROR;
    }

    // Validate WIN_CERTIFICATE header: wRevision == 0x0200, wCertificateType == 0x0002 (PKCS#7).
    const uint8_t *cert = pe + cert_offt;
    if (rd16(cert + 4) != 0x0200U || rd16(cert + 6) != 0x0002U) {
        return EFI_LOAD_ERROR;
    }

    UINTN pages = (cert_size >> 12) + 0x1FU;
    EFI_PHYSICAL_ADDRESS base = 0;
    EFI_STATUS status = bs->AllocatePages(AllocateAnyPages, EfiRuntimeServicesData, pages, &base);
    if (EFI_ERROR(status)) {
        return status;
    }
    bs->SetMem((void *)(uintptr_t)base, pages * 0x1000ULL, 0);

    EFI_PHYSICAL_ADDRESS tcg_buf = 0;
    status = bs->AllocatePages(AllocateAnyPages, EfiRuntimeServicesData, SL_TCG_BUF_PAGES, &tcg_buf);
    if (EFI_ERROR(status)) {
        bs->FreePages(base, pages);
        return status;
    }
    bs->SetMem((void *)(uintptr_t)tcg_buf, SL_TCG_BUF_BYTES, 0xFF);

    sl_smc_buf_t *smc_buf = (sl_smc_buf_t *)(uintptr_t)(base + 0x1000ULL);
    sl_tz_data_t *tz_data = (sl_tz_data_t *)(uintptr_t)(base + 0x2000ULL);
    uint8_t *cert_dst     = (uint8_t *)(uintptr_t)(base + 0x2000ULL + SL_CERT_OFFSET);
    bs->CopyMem(cert_dst, cert, cert_size);

    uint64_t entry = (uint64_t)(uintptr_t)&sl_el2_entry;
    uint64_t tb_base = entry & ~0xFFFULL;
    uint64_t this_size = ((uint64_t)cert_size & ~0xFFFULL) + 0x1C000ULL;

    tz_data->version      = 1U;
    tz_data->cert_offt    = SL_CERT_OFFSET;
    tz_data->cert_size    = cert_size;
    tz_data->tcg_offt     = SL_CERT_OFFSET + cert_size;
    tz_data->tcg_size     = SL_TCG_DATA_SIZE;
    tz_data->tcg_reserved = 0U;
    tz_data->num_entries  = 2U;
    tz_data->pad_1c       = 0U;
    tz_data->this_size    = this_size;
    tz_data->this_phys    = (uint64_t)(uintptr_t)tz_data;
    tz_data->page_size    = 0x1000U;
    tz_data->unk_18       = 0x18U;
    tz_data->tcg_buf_phys = (uint64_t)tcg_buf;
    tz_data->tcg_buf_size = SL_TCG_BUF_BYTES;
    tz_data->pad_44       = 0U;
    tz_data->entry_point  = entry;
    tz_data->tb_virt      = tb_base;
    tz_data->tb_phys      = tb_base;
    tz_data->tb_size      = SL_TB_SIZE;
    tz_data->ctx_ptr      = (uint64_t)(uintptr_t)&g_sl_el2_ctx;

    // Self-check invariants expected by QHEE.
    if (tz_data->this_size <= tz_data->cert_offt ||
        tz_data->this_size - tz_data->cert_offt < tz_data->cert_size ||
        tz_data->this_size <= tz_data->tcg_offt ||
        tz_data->this_size - tz_data->tcg_offt < tz_data->tcg_size ||
        tz_data->tb_virt != tz_data->tb_phys) {
        bs->FreePages(tcg_buf, SL_TCG_BUF_PAGES);
        bs->FreePages(base, pages);
        return EFI_LOAD_ERROR;
    }

    sl_dcache_clean_invalidate(tcb_pe, SL_TCB_MAX_BYTES);
    sl_dcache_clean_invalidate((void *)(uintptr_t)base, pages * 0x1000ULL);
    sl_dcache_clean_invalidate((void *)(uintptr_t)tcg_buf, SL_TCG_BUF_BYTES);

    out->ready        = true;
    out->alloc_base   = base;
    out->alloc_pages  = pages;
    out->tcg_buf      = tcg_buf;
    out->smc_buf      = smc_buf;
    out->tz_data      = tz_data;
    out->tz_data_size = this_size;
    out->tcb_buf      = tcb_pe;
    out->tcb_size     = tcb_size;
    return EFI_SUCCESS;
}
