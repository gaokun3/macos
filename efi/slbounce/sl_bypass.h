// SPDX-License-Identifier: BSD-3-Clause
// Opt-in one-shot, image-path-bound volatile UEFI variable bypass for
// dual-booting an EL1 OS (such as Windows 11) from the same UniXNU menu when
// Gaokun3SlBounce.efi is resident.
//
// Security & scoping invariants:
// - GaokunSlDisable MUST be volatile (EFI_VARIABLE_NON_VOLATILE is rejected)
//   and MUST carry the intended absolute EFI image path (ASCII or UCS-2, e.g.
//   "/EFI/Microsoft/Boot/bootmgfw.efi").
// - At StartImage() entry, the target image's EFI_LOADED_IMAGE_PROTOCOL
//   FilePath (MEDIA_FILEPATH_DP) must match the normalized GaokunSlDisable
//   path; mismatches clear the stale volatile variable and run normal EL2.
// - If deleting GaokunSlDisable fails, bypass is refused and clear_failed is
//   latched so the next boot attempt clears the stale variable and runs EL2.
// - Hooks and Secure Launch buffers remain intact across returning EFI apps
//   and ExitBootServices() retries.
#ifndef GAOKUN3_SL_BYPASS_H
#define GAOKUN3_SL_BYPASS_H

#include "efi_min.h"
#include "sl_map.h"

#define SL_BYPASS_MAX_PATH  256U

// Vendor GUID 6a0c8280-2730-4c62-9a69-474b33534c01 for volatile boot-entry
// control variable "GaokunSlDisable" (normalized target EFI file path).
static const EFI_GUID kGaokunSlVarGuid = {
    0x6a0c8280U, 0x2730U, 0x4c62U, {0x9a, 0x69, 0x47, 0x4b, 0x33, 0x53, 0x4c, 0x01}
};

typedef struct {
    UINTN bypass_depth;
    bool  clear_failed;
} sl_bypass_state_t;

typedef EFI_STATUS (*sl_launch_fn)(void *ctx, EFI_HANDLE image_handle, UINTN map_key);

static inline uint8_t sl_ascii_lower(uint8_t c) {
    return (c >= (uint8_t)'A' && c <= (uint8_t)'Z') ? (uint8_t)(c - 'A' + 'a') : c;
}

static inline bool sl_path_segment_valid(const char *seg, UINTN len) {
    if (len == 0) return false;
    if (len == 1 && seg[0] == '.') return false;
    if (len == 2 && seg[0] == '.' && seg[1] == '.') return false;
    return true;
}

// Normalize an ASCII or UTF-16LE path into canonical lowercase '\\'-separated
// form ("\efi\microsoft\boot\bootmgfw.efi"). Rejects empty paths, bare "\\",
// non-ASCII/control characters, "."/".." components, and overflow.
static inline bool sl_normalize_path_units(
    const uint8_t *raw,
    UINTN raw_bytes,
    bool utf16le,
    bool require_leading_sep,
    char out[SL_BYPASS_MAX_PATH],
    UINTN *out_len
) {
    if (!raw || !out || !out_len || raw_bytes == 0) {
        return false;
    }
    if (utf16le && (raw_bytes & 1U) != 0U) {
        return false;
    }
    UINTN step = utf16le ? 2U : 1U;
    UINTN count = raw_bytes / step;
    // Strip optional trailing NUL terminator(s).
    while (count > 0) {
        UINTN off = (count - 1U) * step;
        uint16_t ch = utf16le
            ? (uint16_t)((uint16_t)raw[off] | ((uint16_t)raw[off + 1U] << 8))
            : (uint16_t)raw[off];
        if (ch != 0U) break;
        --count;
    }
    if (count == 0) {
        return false;
    }

    UINTN o = 0;
    UINTN seg_start = 1;
    bool saw_first = false;
    for (UINTN i = 0; i < count; ++i) {
        UINTN off = i * step;
        uint16_t ch = utf16le
            ? (uint16_t)((uint16_t)raw[off] | ((uint16_t)raw[off + 1U] << 8))
            : (uint16_t)raw[off];
        if (ch < 0x20U || ch >= 0x7FU) {
            return false;
        }
        char c = (ch == (uint16_t)'/') ? '\\' : (char)sl_ascii_lower((uint8_t)ch);
        if (!saw_first) {
            saw_first = true;
            if (require_leading_sep && c != '\\') {
                return false;
            }
            if (c != '\\') {
                if (o + 1U >= SL_BYPASS_MAX_PATH) return false;
                out[o++] = '\\';
                seg_start = o;
            }
        }
        if (c == '\\') {
            if (o > 0 && out[o - 1U] == '\\') {
                continue;
            }
            if (o > 0 && !sl_path_segment_valid(out + seg_start, o - seg_start)) {
                return false;
            }
            if (o + 1U >= SL_BYPASS_MAX_PATH) return false;
            out[o++] = '\\';
            seg_start = o;
        } else {
            if (o + 1U >= SL_BYPASS_MAX_PATH) return false;
            out[o++] = c;
        }
    }

    // Reject trailing separator (e.g. directory path or bare "\\").
    if (o <= 1U || out[o - 1U] == '\\') {
        return false;
    }
    if (!sl_path_segment_valid(out + seg_start, o - seg_start)) {
        return false;
    }
    out[o] = '\0';
    *out_len = o;
    return true;
}

// Parse GaokunSlDisable variable payload (ASCII or UCS-2 absolute path).
static inline bool sl_parse_bypass_path(
    const uint8_t *raw,
    UINTN raw_bytes,
    char out[SL_BYPASS_MAX_PATH],
    UINTN *out_len
) {
    if (!raw || raw_bytes < 2U) {
        return false;
    }
    bool first_is_sep = (raw[0] == (uint8_t)'/' || raw[0] == (uint8_t)'\\');
    if (!first_is_sep) {
        return false;
    }
    bool utf16le = (raw[1] == 0U);
    return sl_normalize_path_units(raw, raw_bytes, utf16le, true, out, out_len);
}

// Extract and normalize all MEDIA_FILEPATH_DP nodes from a UEFI device path.
static inline bool sl_extract_dp_filepath(
    const void *dp,
    char out[SL_BYPASS_MAX_PATH],
    UINTN *out_len
) {
    if (!dp || !out || !out_len) {
        return false;
    }
    const uint8_t *p = (const uint8_t *)dp;
    uint8_t combined[SL_BYPASS_MAX_PATH * 2U];
    UINTN used = 0;
    bool found_fp = false;
    bool saw_end = false;

    for (UINTN nodes = 0, walked = 0; nodes < 64U && walked + 4U <= 4096U; ++nodes) {
        uint8_t type = p[0];
        uint8_t subtype = p[1];
        uint16_t len = (uint16_t)((uint16_t)p[2] | ((uint16_t)p[3] << 8));
        if (len < 4U || walked + len > 4096U) {
            return false;
        }
        if (type == EFI_DP_END_TYPE) {
            if (subtype != EFI_DP_END_ENTIRE || len != 4U) {
                return false;
            }
            saw_end = true;
            break;
        }
        if (type == EFI_DP_MEDIA_TYPE && subtype == EFI_DP_FILEPATH_SUBTYPE) {
            UINTN body = (UINTN)len - 4U;
            if (body < 2U || (body & 1U) != 0U) {
                return false;
            }
            const uint8_t *str = p + 4U;
            // Per UEFI 2.11 §10.3.5.4, MEDIA_FILEPATH_DP carries a NUL-terminated
            // UTF-16LE string; reject unterminated filepath nodes.
            UINTN slen = 0;
            bool found_nul = false;
            while (slen + 2U <= body) {
                if (str[slen] == 0U && str[slen + 1U] == 0U) {
                    found_nul = true;
                    break;
                }
                slen += 2U;
            }
            if (!found_nul) {
                return false;
            }
            if (slen > 0) {
                if (used > 0) {
                    if (used + 2U > sizeof(combined)) return false;
                    combined[used++] = (uint8_t)'\\';
                    combined[used++] = 0U;
                }
                if (used + slen > sizeof(combined)) return false;
                for (UINTN i = 0; i < slen; ++i) {
                    combined[used++] = str[i];
                }
                found_fp = true;
            }
        }
        p += len;
        walked += len;
    }

    if (!saw_end || !found_fp || used == 0) {
        return false;
    }
    return sl_normalize_path_units(combined, used, true, false, out, out_len);
}

static inline bool sl_extract_image_path(
    EFI_BOOT_SERVICES *bs,
    EFI_HANDLE image_handle,
    char out[SL_BYPASS_MAX_PATH],
    UINTN *out_len
) {
    if (!bs || !bs->HandleProtocol || !image_handle) {
        return false;
    }
    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    if (EFI_ERROR(bs->HandleProtocol(image_handle, &gEfiLoadedImageProtocolGuid, (void **)&li)) ||
        !li || !li->FilePath) {
        return false;
    }
    return sl_extract_dp_filepath(li->FilePath, out, out_len);
}

static inline bool sl_paths_equal(const char *a, UINTN alen, const char *b, UINTN blen) {
    if (alen != blen) return false;
    for (UINTN i = 0; i < alen; ++i) {
        if (a[i] != b[i]) return false;
    }
    return true;
}

typedef enum {
    SL_VAR_NONE = 0,
    SL_VAR_PERSISTENT = 1,
    SL_VAR_VOLATILE_INVALID = 2,
    SL_VAR_VOLATILE_PATH = 3,
    SL_VAR_ERROR = 4
} sl_var_kind_t;

// Read GaokunSlDisable and classify it. Confirmed absence (EFI_NOT_FOUND) is
// distinguished from indeterminate read errors (SL_VAR_ERROR). Persistent
// (EFI_VARIABLE_NON_VOLATILE) variables are always refused and never modified.
static inline sl_var_kind_t sl_read_bypass_var(
    const EFI_RUNTIME_SERVICES *rt,
    char out_path[SL_BYPASS_MAX_PATH],
    UINTN *out_len
) {
    if (!rt || !rt->GetVariable) {
        return SL_VAR_ERROR;
    }
    uint32_t attr = 0;
    uint8_t raw[SL_BYPASS_MAX_PATH * 2U];
    UINTN sz = sizeof(raw);
    EFI_STATUS st = rt->GetVariable(u"GaokunSlDisable", &kGaokunSlVarGuid, &attr, &sz, raw);
    if (st == EFI_NOT_FOUND) {
        return SL_VAR_NONE;
    }
    if (EFI_ERROR(st)) {
        // On EFI_DEVICE_ERROR or EFI_BUFFER_TOO_SMALL, UEFI does not guarantee
        // Attributes was populated; keep the state indeterminate without
        // mutating a possibly persistent variable.
        return SL_VAR_ERROR;
    }
    if ((attr & EFI_VARIABLE_NON_VOLATILE) != 0U) {
        return SL_VAR_PERSISTENT;
    }
    if ((attr & EFI_VARIABLE_BOOTSERVICE_ACCESS) == 0U) {
        return SL_VAR_VOLATILE_INVALID;
    }
    if (!sl_parse_bypass_path(raw, sz, out_path, out_len)) {
        return SL_VAR_VOLATILE_INVALID;
    }
    return SL_VAR_VOLATILE_PATH;
}

// Delete a GaokunSlDisable variable already confirmed volatile by the caller.
// Updates state->clear_failed if deletion fails.
static inline bool sl_delete_volatile_bypass(
    sl_bypass_state_t *state,
    const EFI_RUNTIME_SERVICES *rt
) {
    if (!rt || !rt->SetVariable) {
        state->clear_failed = true;
        return false;
    }
    EFI_STATUS st = rt->SetVariable(u"GaokunSlDisable", &kGaokunSlVarGuid, 0, 0, NULL);
    if (EFI_ERROR(st)) {
        state->clear_failed = true;
        return false;
    }
    state->clear_failed = false;
    return true;
}

// Probe and clear any volatile GaokunSlDisable variable; persistent NVRAM
// variables are left untouched. Indeterminate read errors keep
// state->clear_failed latched without mutating NVRAM.
static inline bool sl_clear_volatile_bypass(
    sl_bypass_state_t *state,
    const EFI_RUNTIME_SERVICES *rt
) {
    char dummy[SL_BYPASS_MAX_PATH];
    UINTN dummy_len = 0;
    sl_var_kind_t kind = sl_read_bypass_var(rt, dummy, &dummy_len);
    if (kind == SL_VAR_NONE || kind == SL_VAR_PERSISTENT) {
        state->clear_failed = false;
        return true;
    }
    if (kind == SL_VAR_ERROR) {
        state->clear_failed = true;
        return false;
    }
    return sl_delete_volatile_bypass(state, rt);
}

static inline EFI_STATUS sl_hook_load_image(
    sl_bypass_state_t *state,
    const EFI_RUNTIME_SERVICES *rt,
    EFI_IMAGE_LOAD orig_load_image,
    uint8_t boot_policy,
    EFI_HANDLE parent_image,
    void *device_path,
    void *source_buffer,
    UINTN source_size,
    EFI_HANDLE *image_handle
) {
    EFI_STATUS status = orig_load_image(
        boot_policy, parent_image, device_path, source_buffer, source_size, image_handle
    );
    if (state->bypass_depth == 0 && EFI_ERROR(status)) {
        (void)sl_clear_volatile_bypass(state, rt);
    }
    return status;
}

static inline EFI_STATUS sl_hook_start_image(
    sl_bypass_state_t *state,
    EFI_BOOT_SERVICES *bs,
    const EFI_RUNTIME_SERVICES *rt,
    EFI_IMAGE_START orig_start_image,
    EFI_HANDLE image_handle,
    UINTN *exit_data_size,
    CHAR16 **exit_data
) {
    bool entered_bypass = false;
    if (state->bypass_depth == 0) {
        if (state->clear_failed) {
            // A prior read or delete failed, so a stale volatile request may
            // still be present. Clear it now and refuse bypass on this attempt.
            (void)sl_clear_volatile_bypass(state, rt);
        } else {
            char var_path[SL_BYPASS_MAX_PATH];
            UINTN var_len = 0;
            sl_var_kind_t kind = sl_read_bypass_var(rt, var_path, &var_len);
            if (kind == SL_VAR_VOLATILE_PATH) {
                char img_path[SL_BYPASS_MAX_PATH];
                UINTN img_len = 0;
                bool matched = sl_extract_image_path(bs, image_handle, img_path, &img_len) &&
                               sl_paths_equal(img_path, img_len, var_path, var_len);
                // Consume/delete the already-classified volatile variable
                // directly (no second GetVariable read) before honoring bypass.
                bool cleared = sl_delete_volatile_bypass(state, rt);
                if (matched && cleared) {
                    entered_bypass = true;
                    state->bypass_depth = 1;
                }
            } else if (kind == SL_VAR_VOLATILE_INVALID) {
                (void)sl_delete_volatile_bypass(state, rt);
            } else if (kind == SL_VAR_ERROR) {
                state->clear_failed = true;
            }
        }
    }
    EFI_STATUS status = orig_start_image(image_handle, exit_data_size, exit_data);
    if (entered_bypass) {
        state->bypass_depth = 0;
    }
    return status;
}

static inline EFI_STATUS sl_hook_get_memory_map(
    const sl_bypass_state_t *state,
    EFI_BOOT_SERVICES *bs,
    sl_map_t *map,
    EFI_GET_MEMORY_MAP orig_get_memory_map,
    UINTN *memory_map_size,
    EFI_MEMORY_DESCRIPTOR *memory_map,
    UINTN *map_key,
    UINTN *descriptor_size,
    uint32_t *descriptor_version
) {
    if (state->bypass_depth > 0) {
        return orig_get_memory_map(
            memory_map_size, memory_map, map_key, descriptor_size, descriptor_version
        );
    }
    EFI_STATUS status = orig_get_memory_map(
        memory_map_size, memory_map, map_key, descriptor_size, descriptor_version
    );
    map->bytes = 0;
    if (EFI_ERROR(status)) return status;
    if (!memory_map_size || !descriptor_size || !map_key ||
        !sl_snapshot(map, bs, memory_map, *memory_map_size, *descriptor_size, *map_key)) {
        return EFI_OUT_OF_RESOURCES;
    }
    return status;
}

static inline bool sl_bypass_active(const sl_bypass_state_t *state) {
    return state && state->bypass_depth > 0;
}

static inline EFI_STATUS sl_hook_exit_boot_services(
    const sl_bypass_state_t *state,
    const sl_map_t *map,
    EFI_EXIT_BOOT_SERVICES orig_exit_boot_services,
    sl_launch_fn launch_el2,
    void *launch_ctx,
    EFI_HANDLE image_handle,
    UINTN map_key
) {
    if (sl_bypass_active(state)) {
        return orig_exit_boot_services(image_handle, map_key);
    }
    if (!map->bytes || map->key != map_key) {
        return EFI_INVALID_PARAMETER;
    }
    return launch_el2(launch_ctx, image_handle, map_key);
}

#endif // GAOKUN3_SL_BYPASS_H
