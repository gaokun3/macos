// SPDX-License-Identifier: BSD-3-Clause
// Structural test data only. No signed executable, firmware or platform calls.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../efi/slbounce/sl_bypass.h"
#include "../efi/slbounce/sl_image.h"
#include "../efi/slbounce/sl_map.h"

enum { nt = 0x80, opt = nt + 24, table = opt + 240, cert = 0x600, size = cert + 24 };
static void put32(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i) p[i] = (uint8_t)(value >> (8 * i));
}
static void image_test(void) {
    uint8_t data[size] = {0};
    put32(data, 0x5a4d);
    put32(data + 0x3c, nt);
    put32(data + nt, 0x4550);
    put32(data + nt + 4, 0x2aa64);
    put32(data + nt + 20, 240);
    put32(data + opt, 0x20b);
    put32(data + opt + 56, 0x3000);
    put32(data + opt + 60, 0x200);
    put32(data + opt + 68, 16);
    put32(data + opt + 108, 16);
    put32(data + opt + 144, cert);
    put32(data + opt + 148, size - cert);
    put32(data + cert, 21);
    put32(data + cert + 4, 0x20200);
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t *sec = data + table + 40 * i;
        put32(sec + 8, 0x180);
        put32(sec + 12, 0x1000 * (i + 1));
        put32(sec + 16, 0x200);
        put32(sec + 20, 0x200 * (i + 1));
    }
    sl_image_t image;
    assert(sl_validate_image(data, size, &image));
    assert(image.sections == data + table && image.count == 2 && image.headers == 0x200);
    assert(image.cert_size == 24 && image.cert_offset == cert);
    assert(!sl_validate_image(data, SL_TCB_MAX_BYTES + 1, &image));
    for (unsigned n = 1; n < size; ++n) {
        uint8_t *short_file = malloc(n);
        assert(short_file);
        memcpy(short_file, data, n);
        assert(!sl_validate_image(short_file, n, &image));
        free(short_file);
    }
    const uint32_t bad[][2] = {
        {0, 0}, {0x3c, UINT32_MAX}, {nt + 4, 0x28664}, {nt + 4, 0xaa64},
        {nt + 4, 0x61aa64}, {nt + 20, 80}, {opt, 0x10b}, {opt + 68, 10},
        {opt + 56, 0x200001}, {opt + 56, 0x2180}, {opt + 60, table + 79},
        {opt + 108, 4}, {opt + 108, 17}, {opt + 144, 0x100}, {opt + 144, cert - 8},
        {opt + 144, 0xfffffffc}, {opt + 148, 20}, {opt + 148, 32},
        {cert, 8}, {cert, 25}, {cert, 16}, {cert + 4, 0x10200},
        {table + 8, UINT32_MAX}, {table + 12, 0}, {table + 16, UINT32_MAX},
        {table + 20, 4}, {table + 20, UINT32_MAX}, {table + 40 + 12, 0x11ff},
        {table + 40 + 20, 0x3ff}, {table + 40 + 12, 0x2e01}
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        uint8_t *field = data + bad[i][0];
        uint32_t old = rd32(field);
        put32(field, bad[i][1]);
        assert(!sl_validate_image(data, size, &image));
        put32(field, old);
    }
    put32(data + table + 40 + 16, 0);
    assert(sl_validate_image(data, size, &image)); // zero-filled section
    put32(data + table + 40 + 12, 0x1100);
    assert(!sl_validate_image(data, size, &image));
}

static void copy_mem(void *dst, const void *src, UINTN n) { memcpy(dst, src, n); }

static void map_test(void) {
    EFI_BOOT_SERVICES bs = {.CopyMem = copy_mem};
    EFI_MEMORY_DESCRIPTOR desc = {.PhysicalStart=0x1000, .NumberOfPages=2}, saved;
    sl_map_t map = {.data=(uint8_t *)&saved, .capacity=sizeof(saved)};
    assert(sl_snapshot(&map, &bs, &desc, sizeof(desc), sizeof(desc), 123));
    desc.NumberOfPages = 0;
    assert(saved.NumberOfPages == 2 && map.key == 123);
    uint64_t end;
    assert(sl_region_end(&saved, &end) && end == 0x3000);
    assert(sl_live_stack(0x1ff0, 0x2038, end) == 96); // x29 at SP+72 in a 96-byte frame
    assert(sl_live_stack(0x1fc0, 0x1ff0, 0x2000) == 64);
    assert(!sl_live_stack(0x1ff0, 0x2038, 0x2000));
    assert(!sl_live_stack(0x1ff0, 0x1fe0, end));
    assert(!sl_live_stack(0x1ff0, 0x1ff2, end));
    assert(!sl_live_stack(0x1000, 0x5000, 0x8000));
    assert(!sl_region_end(&desc, &end));
    desc.NumberOfPages = UINT64_MAX;
    assert(!sl_region_end(&desc, &end));
    assert(!sl_snapshot(&map, &bs, &desc, sizeof(desc) + 1, sizeof(desc), 124));
    assert(!map.bytes);
    assert(!sl_snapshot(&map, &bs, &desc, sizeof(desc), 0, 125));
    assert(!sl_snapshot(&map, &bs, &desc, sizeof(desc) - 1, sizeof(desc), 126));
}

#define MOCK_VOLATILE_ATTR   (EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)
#define MOCK_PERSISTENT_ATTR (EFI_VARIABLE_NON_VOLATILE | MOCK_VOLATILE_ATTR)
#define MOCK_EFI_DEVICE_ERROR ((EFI_STATUS)(0x8000000000000000ULL | 7ULL))
#define MOCK_EFI_ABORTED      ((EFI_STATUS)(0x8000000000000000ULL | 21ULL))

static bool mock_var_present;
static uint32_t mock_var_attr;
static uint8_t mock_var_data[SL_BYPASS_MAX_PATH * 2U + 16U];
static UINTN mock_var_len;
static EFI_STATUS mock_get_var_status;
static bool mock_get_var_fail_once;
static EFI_STATUS mock_set_var_status;
static bool mock_set_var_fail_once;
static unsigned mock_get_var_calls;
static unsigned mock_set_var_calls;

static void mock_var_set(uint32_t attr, const uint8_t *data, UINTN len) {
    assert(len <= sizeof(mock_var_data));
    mock_var_present = true;
    mock_var_attr = attr;
    mock_var_len = len;
    if (len) memcpy(mock_var_data, data, len);
    mock_get_var_status = EFI_SUCCESS;
    mock_get_var_fail_once = false;
    mock_set_var_status = EFI_SUCCESS;
    mock_set_var_fail_once = false;
}

static void mock_var_set_ascii(uint32_t attr, const char *s) {
    mock_var_set(attr, (const uint8_t *)s, strlen(s));
}

static void mock_var_set_ucs2(uint32_t attr, const char *s) {
    uint8_t buf[SL_BYPASS_MAX_PATH * 2U];
    UINTN n = strlen(s);
    assert((n + 1U) * 2U <= sizeof(buf));
    for (UINTN i = 0; i <= n; ++i) {
        buf[i * 2U] = (uint8_t)s[i];
        buf[i * 2U + 1U] = 0;
    }
    mock_var_set(attr, buf, (n + 1U) * 2U);
}

static void mock_var_reset(void) {
    mock_var_present = false;
    mock_var_attr = 0;
    mock_var_len = 0;
    mock_get_var_status = EFI_SUCCESS;
    mock_get_var_fail_once = false;
    mock_set_var_status = EFI_SUCCESS;
    mock_set_var_fail_once = false;
    mock_get_var_calls = 0;
    mock_set_var_calls = 0;
}

static EFI_STATUS EFIAPI mock_get_variable(
    const CHAR16 *name, const EFI_GUID *guid, uint32_t *attr, UINTN *sz, void *data
) {
    static const CHAR16 expected[] = u"GaokunSlDisable";
    ++mock_get_var_calls;
    assert(attr != NULL && name != NULL && guid != NULL && sz != NULL && data != NULL);
    assert(memcmp(name, expected, sizeof(expected)) == 0);
    assert(memcmp(guid, &kGaokunSlVarGuid, sizeof(EFI_GUID)) == 0);
    if (mock_get_var_fail_once) {
        mock_get_var_fail_once = false;
        return MOCK_EFI_DEVICE_ERROR;
    }
    if (EFI_ERROR(mock_get_var_status)) return mock_get_var_status;
    if (!mock_var_present) return EFI_NOT_FOUND;
    *attr = mock_var_attr;
    if (*sz < mock_var_len) {
        *sz = mock_var_len;
        return EFI_BUFFER_TOO_SMALL;
    }
    *sz = mock_var_len;
    if (mock_var_len) memcpy(data, mock_var_data, mock_var_len);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI mock_set_variable(
    const CHAR16 *name, const EFI_GUID *guid, uint32_t attr, UINTN sz, void *data
) {
    static const CHAR16 expected[] = u"GaokunSlDisable";
    ++mock_set_var_calls;
    assert(name != NULL && guid != NULL);
    assert(memcmp(name, expected, sizeof(expected)) == 0);
    assert(memcmp(guid, &kGaokunSlVarGuid, sizeof(EFI_GUID)) == 0);
    if (mock_set_var_fail_once) {
        mock_set_var_fail_once = false;
        return MOCK_EFI_DEVICE_ERROR;
    }
    if (EFI_ERROR(mock_set_var_status)) return mock_set_var_status;
    if (sz == 0) {
        assert(attr == 0 && data == NULL);
        if (!mock_var_present) return EFI_NOT_FOUND;
        mock_var_present = false;
        mock_var_attr = 0;
        mock_var_len = 0;
        return EFI_SUCCESS;
    }
    assert(data != NULL && sz <= sizeof(mock_var_data));
    mock_var_set(attr, (const uint8_t *)data, sz);
    return EFI_SUCCESS;
}

typedef struct {
    EFI_LOADED_IMAGE_PROTOCOL li;
    uint8_t dp_buf[512];
} mock_image_t;

static void mock_dp_init(uint8_t *buf, UINTN cap, const char *const *nodes, UINTN count) {
    UINTN off = 0;
    for (UINTN i = 0; i < count; ++i) {
        UINTN slen = strlen(nodes[i]);
        UINTN body = (slen + 1U) * 2U;
        UINTN nlen = 4U + body;
        assert(off + nlen + 4U <= cap);
        buf[off + 0] = EFI_DP_MEDIA_TYPE;
        buf[off + 1] = EFI_DP_FILEPATH_SUBTYPE;
        buf[off + 2] = (uint8_t)(nlen & 0xFFU);
        buf[off + 3] = (uint8_t)((nlen >> 8) & 0xFFU);
        for (UINTN j = 0; j <= slen; ++j) {
            buf[off + 4U + j * 2U] = (uint8_t)nodes[i][j];
            buf[off + 4U + j * 2U + 1U] = 0;
        }
        off += nlen;
    }
    buf[off + 0] = EFI_DP_END_TYPE;
    buf[off + 1] = EFI_DP_END_ENTIRE;
    buf[off + 2] = 4U;
    buf[off + 3] = 0U;
}

static void mock_image_init(mock_image_t *img, const char *path) {
    memset(img, 0, sizeof(*img));
    if (path) {
        const char *nodes[1] = {path};
        mock_dp_init(img->dp_buf, sizeof(img->dp_buf), nodes, 1);
        img->li.FilePath = img->dp_buf;
    }
}

typedef struct {
    EFI_BOOT_SERVICES bs;
    EFI_RUNTIME_SERVICES rt;
    sl_bypass_state_t bypass;
    EFI_MEMORY_DESCRIPTOR saved_desc;
    sl_map_t map;
    EFI_STATUS next_load_status;
    mock_image_t *next_load_img;
    UINTN next_map_key;
    EFI_STATUS ebs_results[4];
    unsigned ebs_idx;
    unsigned orig_gmm_calls;
    unsigned orig_ebs_calls;
    unsigned el2_launches;
    EFI_STATUS (*app_body)(void *ctx);
} mock_fw_t;

static mock_fw_t *g_fw;

static EFI_STATUS EFIAPI fw_handle_protocol(EFI_HANDLE h, const EFI_GUID *guid, void **iface) {
    if (!h || !guid || !iface) return EFI_INVALID_PARAMETER;
    if (memcmp(guid, &gEfiLoadedImageProtocolGuid, sizeof(EFI_GUID)) != 0) {
        return EFI_UNSUPPORTED;
    }
    mock_image_t *img = (mock_image_t *)h;
    *iface = &img->li;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fw_orig_load_image(
    uint8_t boot_policy, EFI_HANDLE parent, void *dp, void *buf, UINTN sz, EFI_HANDLE *img
) {
    (void)boot_policy; (void)parent; (void)dp; (void)buf; (void)sz;
    if (EFI_ERROR(g_fw->next_load_status)) {
        *img = NULL;
        return g_fw->next_load_status;
    }
    assert(g_fw->next_load_img != NULL);
    *img = (EFI_HANDLE)g_fw->next_load_img;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fw_orig_start_image(
    EFI_HANDLE img, UINTN *exit_sz, CHAR16 **exit_data
) {
    (void)img; (void)exit_sz; (void)exit_data;
    assert(g_fw->app_body != NULL);
    return g_fw->app_body(g_fw);
}

static EFI_STATUS EFIAPI fw_orig_get_memory_map(
    UINTN *sz, EFI_MEMORY_DESCRIPTOR *map, UINTN *key, UINTN *stride, uint32_t *ver
) {
    ++g_fw->orig_gmm_calls;
    if (!sz) return EFI_INVALID_PARAMETER;
    if (*sz < sizeof(EFI_MEMORY_DESCRIPTOR) || map == NULL) {
        *sz = sizeof(EFI_MEMORY_DESCRIPTOR);
        return EFI_BUFFER_TOO_SMALL;
    }
    *sz = sizeof(EFI_MEMORY_DESCRIPTOR);
    memset(map, 0, sizeof(*map));
    map->Type = EfiLoaderData;
    map->PhysicalStart = 0x10000;
    map->NumberOfPages = 4;
    *key = ++g_fw->next_map_key;
    *stride = sizeof(EFI_MEMORY_DESCRIPTOR);
    *ver = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fw_orig_exit_boot_services(EFI_HANDLE img, UINTN key) {
    (void)img; (void)key;
    ++g_fw->orig_ebs_calls;
    assert(g_fw->ebs_idx < 4);
    return g_fw->ebs_results[g_fw->ebs_idx++];
}

static EFI_STATUS fw_launch_el2(void *ctx, EFI_HANDLE img, UINTN key) {
    mock_fw_t *fw = (mock_fw_t *)ctx;
    EFI_STATUS st = fw_orig_exit_boot_services(img, key);
    if (EFI_ERROR(st)) return st;
    ++fw->el2_launches;
    return EFI_SUCCESS;
}

static void fw_init(mock_fw_t *fw) {
    memset(fw, 0, sizeof(*fw));
    fw->bs.CopyMem = copy_mem;
    fw->bs.HandleProtocol = fw_handle_protocol;
    fw->rt.GetVariable = mock_get_variable;
    fw->rt.SetVariable = mock_set_variable;
    fw->map.data = (uint8_t *)&fw->saved_desc;
    fw->map.capacity = sizeof(fw->saved_desc);
    fw->next_map_key = 100;
    g_fw = fw;
    mock_var_reset();
}

static EFI_STATUS fw_call_gmm(mock_fw_t *fw, EFI_MEMORY_DESCRIPTOR *out, UINTN *key) {
    UINTN sz = out ? sizeof(*out) : 0;
    UINTN stride = 0;
    uint32_t ver = 0;
    return sl_hook_get_memory_map(
        &fw->bypass, &fw->bs, &fw->map, fw_orig_get_memory_map,
        &sz, out, key, &stride, &ver
    );
}

static EFI_STATUS fw_call_ebs(mock_fw_t *fw, UINTN key) {
    return sl_hook_exit_boot_services(
        &fw->bypass, &fw->map, fw_orig_exit_boot_services, fw_launch_el2, fw,
        (EFI_HANDLE)(uintptr_t)0x1234, key
    );
}

static EFI_STATUS app_query_map_and_return(void *ctx) {
    mock_fw_t *fw = (mock_fw_t *)ctx;
    assert(fw->bypass.bypass_depth == 1 && !mock_var_present);
    UINTN key = 0;
    EFI_MEMORY_DESCRIPTOR desc;
    assert(fw_call_gmm(fw, NULL, &key) == EFI_BUFFER_TOO_SMALL);
    assert(fw_call_gmm(fw, &desc, &key) == EFI_SUCCESS);
    return EFI_SUCCESS;
}

static EFI_STATUS app_ebs_retry_succeed(void *ctx) {
    mock_fw_t *fw = (mock_fw_t *)ctx;
    assert(fw->bypass.bypass_depth == 1 && !mock_var_present);
    UINTN key1 = 0, key2 = 0;
    EFI_MEMORY_DESCRIPTOR desc;
    assert(fw_call_gmm(fw, &desc, &key1) == EFI_SUCCESS);
    assert(fw_call_ebs(fw, key1) == EFI_INVALID_PARAMETER);
    assert(fw->bypass.bypass_depth == 1 && fw->el2_launches == 0);
    assert(fw_call_gmm(fw, &desc, &key2) == EFI_SUCCESS && key2 != key1);
    assert(fw_call_ebs(fw, key2) == EFI_SUCCESS);
    assert(fw->el2_launches == 0);
    return EFI_SUCCESS;
}

static EFI_STATUS app_ebs_fail_and_return(void *ctx) {
    mock_fw_t *fw = (mock_fw_t *)ctx;
    assert(fw->bypass.bypass_depth == 1);
    UINTN key = 0;
    EFI_MEMORY_DESCRIPTOR desc;
    assert(fw_call_gmm(fw, &desc, &key) == EFI_SUCCESS);
    assert(fw_call_ebs(fw, key) == EFI_INVALID_PARAMETER);
    assert(fw->el2_launches == 0);
    return MOCK_EFI_ABORTED;
}

static EFI_STATUS app_nested_winload(void *ctx) {
    mock_fw_t *fw = (mock_fw_t *)ctx;
    assert(fw->bypass.bypass_depth == 1);
    return MOCK_EFI_ABORTED;
}

static EFI_STATUS app_bootmgfw_nested(void *ctx) {
    mock_fw_t *fw = (mock_fw_t *)ctx;
    mock_image_t winload;
    mock_image_init(&winload, "\\Windows\\System32\\winload.efi");
    assert(fw->bypass.bypass_depth == 1 && !mock_var_present);
    EFI_HANDLE h = NULL;
    fw->next_load_status = EFI_NOT_FOUND;
    assert(sl_hook_load_image(&fw->bypass, &fw->rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &h) == EFI_NOT_FOUND);
    assert(fw->bypass.bypass_depth == 1);
    fw->app_body = app_nested_winload;
    assert(sl_hook_start_image(&fw->bypass, &fw->bs, &fw->rt, fw_orig_start_image,
                               (EFI_HANDLE)&winload, NULL, NULL) == MOCK_EFI_ABORTED);
    assert(fw->bypass.bypass_depth == 1);
    return EFI_SUCCESS;
}

static EFI_STATUS app_el2_efi_boot(void *ctx) {
    mock_fw_t *fw = (mock_fw_t *)ctx;
    assert(fw->bypass.bypass_depth == 0);
    UINTN key = 0;
    EFI_MEMORY_DESCRIPTOR desc;
    assert(fw_call_gmm(fw, &desc, &key) == EFI_SUCCESS);
    assert(fw_call_ebs(fw, key) == EFI_SUCCESS);
    return EFI_SUCCESS;
}

static EFI_STATUS app_abort_no_ebs(void *ctx) {
    mock_fw_t *fw = (mock_fw_t *)ctx;
    assert(fw->bypass.bypass_depth == 0);
    return MOCK_EFI_ABORTED;
}

static void bypass_test(void) {
    static const char kWinPath[] = "/EFI/Microsoft/Boot/bootmgfw.efi";
    static const char kWinNorm[] = "\\efi\\microsoft\\boot\\bootmgfw.efi";
    static const char kLinuxPath[] = "\\EFI\\Linux\\vmlinuz.efi";

    // 1. Path parser & MEDIA_FILEPATH_DP normalization + rejections.
    char norm[SL_BYPASS_MAX_PATH];
    UINTN norm_len = 0;
    assert(sl_parse_bypass_path((const uint8_t *)kWinPath, strlen(kWinPath), norm, &norm_len));
    assert(sl_paths_equal(norm, norm_len, kWinNorm, strlen(kWinNorm)));
    // Duplicate slashes and mixed case normalize cleanly.
    const char *messy = "//efi\\\\Microsoft///Boot/BOOTMGFW.EFI";
    assert(sl_parse_bypass_path((const uint8_t *)messy, strlen(messy), norm, &norm_len));
    assert(sl_paths_equal(norm, norm_len, kWinNorm, strlen(kWinNorm)));
    // Reject bare booleans/relative paths/dot segments/trailing slash/control chars.
    const uint8_t one[1] = {1};
    assert(!sl_parse_bypass_path(one, 1, norm, &norm_len));
    assert(!sl_parse_bypass_path((const uint8_t *)"1", 1, norm, &norm_len));
    assert(!sl_parse_bypass_path((const uint8_t *)"EFI/Microsoft/Boot/bootmgfw.efi", 31, norm, &norm_len));
    assert(!sl_parse_bypass_path((const uint8_t *)"/", 1, norm, &norm_len));
    assert(!sl_parse_bypass_path((const uint8_t *)"/EFI/Microsoft/", 15, norm, &norm_len));
    assert(!sl_parse_bypass_path((const uint8_t *)"/EFI/../bootmgfw.efi", 20, norm, &norm_len));
    assert(!sl_parse_bypass_path((const uint8_t *)"/EFI/./bootmgfw.efi", 19, norm, &norm_len));
    assert(!sl_parse_bypass_path((const uint8_t *)"/EFI/\x01.efi", 10, norm, &norm_len));

    // Multi-node MEDIA_FILEPATH_DP without leading backslash normalizes to kWinNorm.
    uint8_t multi_dp[512];
    const char *parts[2] = {"EFI\\Microsoft", "Boot\\bootmgfw.efi"};
    mock_dp_init(multi_dp, sizeof(multi_dp), parts, 2);
    assert(sl_extract_dp_filepath(multi_dp, norm, &norm_len));
    assert(sl_paths_equal(norm, norm_len, kWinNorm, strlen(kWinNorm)));

    // Reject malformed UEFI Device Path encodings:
    // 1a. Unterminated MEDIA_FILEPATH_DP (missing UTF-16LE NUL).
    {
        uint8_t bad_dp[128];
        UINTN slen = strlen(kWinNorm);
        UINTN nlen = 4U + slen * 2U; // deliberately omits trailing 0x0000
        bad_dp[0] = EFI_DP_MEDIA_TYPE;
        bad_dp[1] = EFI_DP_FILEPATH_SUBTYPE;
        bad_dp[2] = (uint8_t)(nlen & 0xFFU);
        bad_dp[3] = (uint8_t)((nlen >> 8) & 0xFFU);
        for (UINTN j = 0; j < slen; ++j) {
            bad_dp[4U + j * 2U] = (uint8_t)kWinNorm[j];
            bad_dp[4U + j * 2U + 1U] = 0U;
        }
        bad_dp[nlen + 0] = EFI_DP_END_TYPE;
        bad_dp[nlen + 1] = EFI_DP_END_ENTIRE;
        bad_dp[nlen + 2] = 4U;
        bad_dp[nlen + 3] = 0U;
        assert(!sl_extract_dp_filepath(bad_dp, norm, &norm_len));
    }
    // 1b. Multi-instance device path (EFI_DP_END_INSTANCE 0x01) rejected.
    {
        uint8_t inst_dp[256];
        const char *one_part[1] = {kWinNorm};
        mock_dp_init(inst_dp, sizeof(inst_dp), one_part, 1);
        UINTN end_off = 4U + (strlen(kWinNorm) + 1U) * 2U;
        inst_dp[end_off + 0] = EFI_DP_END_TYPE;
        inst_dp[end_off + 1] = EFI_DP_END_INSTANCE;
        inst_dp[end_off + 2] = 4U;
        inst_dp[end_off + 3] = 0U;
        // Append a valid EndEntire after the EndInstance node.
        inst_dp[end_off + 4] = EFI_DP_END_TYPE;
        inst_dp[end_off + 5] = EFI_DP_END_ENTIRE;
        inst_dp[end_off + 6] = 4U;
        inst_dp[end_off + 7] = 0U;
        assert(!sl_extract_dp_filepath(inst_dp, norm, &norm_len));
    }
    // 1c. Unknown end subtype (0x00, 0x02, 0xFE) rejected.
    {
        static const uint8_t bad_subtypes[3] = {0x00U, 0x02U, 0xFEU};
        for (UINTN i = 0; i < 3U; ++i) {
            uint8_t unk_dp[128];
            const char *one_part[1] = {kWinNorm};
            mock_dp_init(unk_dp, sizeof(unk_dp), one_part, 1);
            UINTN end_off = 4U + (strlen(kWinNorm) + 1U) * 2U;
            unk_dp[end_off + 1] = bad_subtypes[i];
            assert(!sl_extract_dp_filepath(unk_dp, norm, &norm_len));
        }
    }
    // 1d. Invalid EndEntire length (len != 4: e.g. 6 or 3) rejected.
    {
        uint8_t bad_len_dp[128];
        const char *one_part[1] = {kWinNorm};
        mock_dp_init(bad_len_dp, sizeof(bad_len_dp), one_part, 1);
        UINTN end_off = 4U + (strlen(kWinNorm) + 1U) * 2U;
        bad_len_dp[end_off + 2] = 6U;
        bad_len_dp[end_off + 4] = 0U;
        bad_len_dp[end_off + 5] = 0U;
        assert(!sl_extract_dp_filepath(bad_len_dp, norm, &norm_len));
        bad_len_dp[end_off + 2] = 3U;
        assert(!sl_extract_dp_filepath(bad_len_dp, norm, &norm_len));
    }

    // 2. Variable attributes: same valid path accepted as volatile (ASCII & UCS-2),
    //    rejected as persistent (EFI_VARIABLE_NON_VOLATILE) and never mutated;
    //    confirmed absence (SL_VAR_NONE) is distinct from read errors (SL_VAR_ERROR).
    EFI_RUNTIME_SERVICES rt = {.GetVariable = mock_get_variable, .SetVariable = mock_set_variable};
    EFI_RUNTIME_SERVICES rt_null = {0};
    assert(sl_read_bypass_var(NULL, norm, &norm_len) == SL_VAR_ERROR);
    assert(sl_read_bypass_var(&rt_null, norm, &norm_len) == SL_VAR_ERROR);

    mock_var_reset();
    assert(sl_read_bypass_var(&rt, norm, &norm_len) == SL_VAR_NONE);

    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    mock_get_var_fail_once = true;
    assert(sl_read_bypass_var(&rt, norm, &norm_len) == SL_VAR_ERROR);
    assert(sl_read_bypass_var(&rt, norm, &norm_len) == SL_VAR_VOLATILE_PATH);
    assert(sl_paths_equal(norm, norm_len, kWinNorm, strlen(kWinNorm)));

    // Oversized variable (EFI_BUFFER_TOO_SMALL) classifies as SL_VAR_ERROR and
    // leaves persistent-or-unknown NVRAM state untouched with clear_failed latched.
    uint8_t oversized[SL_BYPASS_MAX_PATH * 2U + 4U];
    memset(oversized, 'A', sizeof(oversized));
    mock_var_set(MOCK_PERSISTENT_ATTR, oversized, sizeof(oversized));
    sl_bypass_state_t st_err = {0};
    mock_set_var_calls = 0;
    assert(sl_read_bypass_var(&rt, norm, &norm_len) == SL_VAR_ERROR);
    assert(!sl_clear_volatile_bypass(&st_err, &rt) && st_err.clear_failed &&
           mock_var_present && mock_set_var_calls == 0);

    mock_var_set_ucs2(MOCK_VOLATILE_ATTR, kWinPath);
    assert(sl_read_bypass_var(&rt, norm, &norm_len) == SL_VAR_VOLATILE_PATH);
    assert(sl_paths_equal(norm, norm_len, kWinNorm, strlen(kWinNorm)));

    // Persistent variable with exact same path is refused and preserved untouched.
    sl_bypass_state_t st_only = {0};
    mock_var_set_ascii(MOCK_PERSISTENT_ATTR, kWinPath);
    assert(sl_read_bypass_var(&rt, norm, &norm_len) == SL_VAR_PERSISTENT);
    assert(sl_clear_volatile_bypass(&st_only, &rt) && mock_var_present);

    // Missing BOOTSERVICE_ACCESS or bare {1} is rejected as invalid volatile.
    mock_var_set_ascii(EFI_VARIABLE_RUNTIME_ACCESS, kWinPath);
    assert(sl_read_bypass_var(&rt, norm, &norm_len) == SL_VAR_VOLATILE_INVALID);
    mock_var_set(MOCK_VOLATILE_ATTR, one, 1);
    assert(sl_read_bypass_var(&rt, norm, &norm_len) == SL_VAR_VOLATILE_INVALID);

    mock_image_t win_img, linux_img, test_img, no_fp_img;
    mock_image_init(&win_img, "\\EFI\\Microsoft\\Boot\\bootmgfw.efi");
    mock_image_init(&linux_img, kLinuxPath);
    mock_image_init(&test_img, "\\EFI\\Tools\\memmap.efi");
    mock_image_init(&no_fp_img, NULL);

    // 3. EFI-to-EFI pre-LoadImage exit: Entry A sets volatile GaokunSlDisable for
    //    bootmgfw.efi and returns before LoadImage (e.g. missing initrd); Entry B
    //    (vmlinuz.efi, needs EL2, sets no bypass var) loads & starts -> mismatch
    //    clears stale variable and Entry B runs normal EL2 launch.
    mock_fw_t fw;
    EFI_HANDLE img = NULL;
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    // Entry A never calls LoadImage() or StartImage().
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &linux_img;
    fw.ebs_results[0] = EFI_SUCCESS;
    fw.app_body = app_el2_efi_boot;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 1 && !mock_var_present && !fw.bypass.clear_failed);

    // 4. Delete fails once, then succeeds on next attempt (Entry B runs normal EL2):
    // 4a. Failed delete during Entry A's StartImage consume -> Entry A refused bypass
    //     and exits -> Entry B (different path AND same path) runs normal EL2 launch.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    mock_set_var_fail_once = true;
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &win_img;
    fw.app_body = app_abort_no_ebs;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == MOCK_EFI_ABORTED);
    assert(mock_var_present && fw.bypass.clear_failed && fw.bypass.bypass_depth == 0);
    // Next attempt: delete now succeeds; even an entry with the SAME path runs EL2.
    fw.next_load_img = &win_img;
    fw.ebs_results[0] = EFI_SUCCESS;
    fw.app_body = app_el2_efi_boot;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 1 && !mock_var_present && !fw.bypass.clear_failed);

    // 4b. Failed delete during Entry A's failed LoadImage -> Entry B runs EL2 when
    //     delete succeeds on the next attempt.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    mock_set_var_fail_once = true;
    fw.next_load_status = EFI_NOT_FOUND;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_NOT_FOUND);
    assert(mock_var_present && fw.bypass.clear_failed);
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &linux_img;
    fw.ebs_results[0] = EFI_SUCCESS;
    fw.app_body = app_el2_efi_boot;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 1 && !mock_var_present && !fw.bypass.clear_failed);

    // 4c. Matched volatile request in StartImage is read once and deleted
    //     exactly once BEFORE the app runs (no redundant second GetVariable).
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    mock_get_var_calls = 0;
    mock_set_var_calls = 0;
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &win_img;
    fw.ebs_results[0] = EFI_INVALID_PARAMETER;
    fw.ebs_results[1] = EFI_SUCCESS;
    fw.app_body = app_ebs_retry_succeed;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(mock_get_var_calls == 1 && mock_set_var_calls == 1 &&
           !mock_var_present && !fw.bypass.clear_failed && fw.el2_launches == 0);

    // 4d. Indeterminate EFI_DEVICE_ERROR on cleanup read keeps clear_failed
    //     latched without touching NVRAM; failed attempt takes normal EL2 path
    //     and recovery discards the leftover volatile request on retry.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    mock_get_var_fail_once = true;
    mock_set_var_calls = 0;
    fw.next_load_status = EFI_NOT_FOUND;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_NOT_FOUND);
    assert(fw.bypass.clear_failed && mock_var_present && mock_set_var_calls == 0);
    // Still failing read on StartImage keeps latch set and runs normal EL2 path.
    mock_get_var_fail_once = true;
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &win_img;
    fw.ebs_results[0] = EFI_SUCCESS;
    fw.app_body = app_el2_efi_boot;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 1 && fw.bypass.clear_failed && mock_var_present && mock_set_var_calls == 0);
    // Next attempt recovers: deletes leftover volatile var once and still runs EL2.
    fw.ebs_results[1] = EFI_SUCCESS;
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 2 && !fw.bypass.clear_failed && !mock_var_present && mock_set_var_calls == 1);

    // 4e. Indeterminate read error on StartImage with a persistent variable:
    //     takes normal EL2 path, latches clear_failed, and on recovery clears
    //     latch while leaving the persistent variable untouched.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_PERSISTENT_ATTR, kWinPath);
    mock_get_var_fail_once = true;
    mock_set_var_calls = 0;
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &win_img;
    fw.ebs_results[0] = EFI_SUCCESS;
    fw.ebs_results[1] = EFI_SUCCESS;
    fw.app_body = app_el2_efi_boot;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 1 && fw.bypass.clear_failed && mock_var_present && mock_set_var_calls == 0);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 2 && !fw.bypass.clear_failed && mock_var_present && mock_set_var_calls == 0);

    // 5. Missing Windows EFI file -> return to menu -> macOS gets EL2 bounce.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    fw.next_load_status = EFI_NOT_FOUND;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_NOT_FOUND);
    assert(!mock_var_present && fw.bypass.bypass_depth == 0);
    fw.ebs_results[0] = EFI_SUCCESS;
    UINTN key = 0;
    EFI_MEMORY_DESCRIPTOR desc;
    assert(fw_call_gmm(&fw, &desc, &key) == EFI_SUCCESS);
    assert(fw_call_ebs(&fw, key) == EFI_SUCCESS && fw.el2_launches == 1);

    // 6. Persistent GaokunSlDisable (same valid path) must NOT bypass StartImage.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_PERSISTENT_ATTR, kWinPath);
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &win_img;
    fw.ebs_results[0] = EFI_SUCCESS;
    fw.app_body = app_el2_efi_boot;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 1 && mock_var_present);

    // Image with NULL FilePath cannot match a bypass request; stale var cleared.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &no_fp_img;
    fw.ebs_results[0] = EFI_SUCCESS;
    fw.app_body = app_el2_efi_boot;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.el2_launches == 1 && !mock_var_present);

    // 7. EFI test app queries GetMemoryMap and returns -> macOS still bounces.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, "/EFI/Tools/memmap.efi");
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &test_img;
    fw.app_body = app_query_map_and_return;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.bypass.bypass_depth == 0 && !mock_var_present && fw.el2_launches == 0);
    fw.ebs_results[0] = EFI_SUCCESS;
    assert(fw_call_gmm(&fw, &desc, &key) == EFI_SUCCESS);
    assert(fw_call_ebs(&fw, key) == EFI_SUCCESS && fw.el2_launches == 1);

    // 8. Bypassed Windows ExitBootServices fails, refreshes map, retries and succeeds in EL1.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &win_img;
    fw.ebs_results[0] = EFI_INVALID_PARAMETER;
    fw.ebs_results[1] = EFI_SUCCESS;
    fw.app_body = app_ebs_retry_succeed;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.orig_ebs_calls == 2 && fw.el2_launches == 0 && fw.bypass.bypass_depth == 0);

    // 9. Bypassed app fails ExitBootServices and returns -> macOS fails first
    //    ExitBootServices, refreshes map, retries and bounces to EL2.
    fw_init(&fw);
    mock_var_set_ucs2(MOCK_VOLATILE_ATTR, kWinPath);
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &win_img;
    fw.ebs_results[0] = EFI_INVALID_PARAMETER;
    fw.ebs_results[1] = EFI_INVALID_PARAMETER;
    fw.ebs_results[2] = EFI_SUCCESS;
    fw.app_body = app_ebs_fail_and_return;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == MOCK_EFI_ABORTED);
    assert(fw.bypass.bypass_depth == 0 && fw.el2_launches == 0);
    UINTN key1 = 0, key2 = 0;
    assert(fw_call_gmm(&fw, &desc, &key1) == EFI_SUCCESS);
    assert(fw_call_ebs(&fw, key1) == EFI_INVALID_PARAMETER && fw.el2_launches == 0);
    assert(fw_call_ebs(&fw, key1 + 99) == EFI_INVALID_PARAMETER && fw.orig_ebs_calls == 2);
    assert(fw_call_gmm(&fw, &desc, &key2) == EFI_SUCCESS && key2 != key1);
    assert(fw_call_ebs(&fw, key2) == EFI_SUCCESS && fw.el2_launches == 1);

    // 10. Nested StartImage / failed LoadImage inside bootmgfw.efi preserves outer bypass.
    fw_init(&fw);
    mock_var_set_ascii(MOCK_VOLATILE_ATTR, kWinPath);
    fw.next_load_status = EFI_SUCCESS;
    fw.next_load_img = &win_img;
    fw.app_body = app_bootmgfw_nested;
    assert(sl_hook_load_image(&fw.bypass, &fw.rt, fw_orig_load_image,
                              0, NULL, NULL, NULL, 0, &img) == EFI_SUCCESS);
    assert(sl_hook_start_image(&fw.bypass, &fw.bs, &fw.rt, fw_orig_start_image, img, NULL, NULL) == EFI_SUCCESS);
    assert(fw.bypass.bypass_depth == 0 && !mock_var_present);
}

int main(void) {
    image_test();
    map_test();
    bypass_test();
    puts("PASS slbounce PE ranges, certificates, map snapshots, live stack frames and image-bound dual-boot bypass");
}
