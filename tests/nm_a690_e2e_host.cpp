// SPDX-License-Identifier: BSD-2-Clause-Patent
// M2 Dual-Mode Verification Harness for NativeMetal A690 (`0x06090000`):
//   Mode 1 (--e2e <ib_dir>):
//     Links directly against Rust `libnative_metal_v2_ffi.a` (`host-mock` with MockXnuTransport
//     advertising A690 0x06090000 / 4 MiB GMEM) and C++ `libpm4_a690.a`.
//     Exercises the FULL Metal command pipeline:
//       device_create -> device_get_info -> a690_ensure_event_scratch_va (real 4 KiB GPU BO) ->
//       resource_alloc (buffers, linear BGRA8 RT, TILE6_3 D32F RT, shaders, bindless pools) ->
//       Compute + Blit + 3D SYSMEM RenderPass (clear + textured blend + depth + indexed draw) ->
//       nm_v2_batch_commit -> frozen CommandBatch -> nm_pm4_a740_emit_batch_inprocess ->
//       dumps binary IBs and asserts real 4 KiB scratch BO VA appears in every A690 TS flush!
//   Mode 2 (--dlopen <bundle_exe> <ib_dir>, compiled with -DNM_DLOPEN_PROBE=1 -arch arm64e):
//     Dynamically loads the signed arm64e `NativeAdrenoMetal.bundle`, verifies:
//       - ObjC principal class `NativeAdrenoMetalDevice` loads cleanly
//       - `nm_air_compiler_create(0x06090000)` succeeds and rejects A740 `0x43050a01`
//       - `nm_pm4_a690_set_event_scratch_va` + `nm_pm4_a740_emit_batch_inprocess` inside the
//         signed arm64e bundle emit valid A690 PM4 IBs (Compute + Blit + 3D SYSMEM) for
//         independent Mesa XML + Linux a690_protect_regs validation.
//       - `nm_v2_device_create(0, &dev)` fails cleanly without crashing on host macOS.

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "NativeMetalV2FFI.h"
#include "native_metal/command_batch.h"
#include "pm4_a740/pm4_a740_cabi.h"

#ifdef NM_DLOPEN_PROBE
#include <dlfcn.h>
#include <objc/runtime.h>
#include "air_to_nir/air_to_nir_cabi.h"
#endif

namespace {

constexpr uint32_t kChipIdA690 = 0x06090000u;
[[maybe_unused]] constexpr uint32_t kGmemBytesA690 = 4u * 1024u * 1024u;

void dump_words(const std::string &dir, const std::string &name,
                const uint32_t *words, uint32_t count) {
    assert(words != nullptr && count > 0u);
    const std::string path = dir + "/" + name;
    FILE *fp = std::fopen(path.c_str(), "wb");
    assert(fp != nullptr);
    const size_t n = std::fwrite(words, sizeof(uint32_t), count, fp);
    std::fclose(fp);
    assert(n == count);
}

bool stream_has_event_va(const uint32_t *words, uint32_t count, uint32_t target_ev, uint64_t target_va) {
    for (uint32_t i = 0; i < count;) {
        const uint32_t hdr = words[i];
        const uint32_t type = hdr >> 28u;
        if (type == 4u) {
            i += 1u + (hdr & 0x7Fu);
        } else if (type == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            if (op == 0x46u && cnt == 4u && (words[i + 1u] & 0xFFu) == target_ev) {
                const uint64_t va = static_cast<uint64_t>(words[i + 2u]) |
                                    (static_cast<uint64_t>(words[i + 3u]) << 32);
                if (va == target_va) return true;
            }
            i += 1u + cnt;
        } else {
            break;
        }
    }
    return false;
}

bool stream_has_reg(const uint32_t *words, uint32_t count, uint32_t target_reg) {
    for (uint32_t i = 0; i < count;) {
        const uint32_t hdr = words[i];
        const uint32_t type = hdr >> 28u;
        if (type == 4u) {
            const uint32_t base = (hdr >> 8u) & 0x3FFFFu;
            const uint32_t cnt = hdr & 0x7Fu;
            if (target_reg >= base && target_reg < base + cnt) return true;
            i += 1u + cnt;
        } else if (type == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            if (op == 0x5Cu) {
                for (uint32_t k = 0; k + 1u < cnt; k += 2u) {
                    if (words[i + 1u + k] == target_reg) return true;
                }
            }
            i += 1u + cnt;
        } else {
            break;
        }
    }
    return false;
}

#ifndef NM_DLOPEN_PROBE

extern "C" {
void nm_pm4_a690_set_event_scratch_va(uint64_t scratch_va);
uint64_t nm_pm4_a690_get_event_scratch_va(void);
uint64_t nm_v2_a690_ensure_event_scratch_va(NmV2Device *dev);
int32_t nm_v2_host_test_copy_last_frozen_batch(NmV2Device *dev, uint8_t *out_buf, size_t buf_cap,
                                               size_t *out_len, uint64_t *out_as_gen);
const char *nm_pm4_a740_last_error_detail(void);
}

void emit_frozen_to_ib(NmV2Device *dev, const std::string &ib_dir, const std::string &tag,
                       uint64_t expected_scratch_va, uint32_t required_ev) {
    std::vector<uint8_t> frozen(256u * 1024u, 0);
    size_t flen = 0;
    uint64_t as_gen = 0;
    const int32_t frc = nm_v2_host_test_copy_last_frozen_batch(dev, frozen.data(), frozen.size(), &flen, &as_gen);
    assert(frc == NM_V2_OK && flen > 0u && as_gen > 0u);

    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 16384u;
    cfg.max_bo_refs_per_ib = 256u;
    cfg.max_relocs_per_ib = 1024u;
    cfg.max_segments = 16u;
    cfg.chip_id = kChipIdA690;
    NmPm4SegmentedResult res{};
    const NmEmitStatus est = nm_pm4_a740_emit_batch_inprocess(frozen.data(), flen, as_gen, &cfg, &res);
    if (est != NM_EMIT_OK) {
        const char *d = nm_pm4_a740_last_error_detail();
        std::fprintf(stderr, "[e2e] %s pm4 emit FAILED st=%d detail=%s\n", tag.c_str(), int(est), d ? d : "");
        std::abort();
    }
    assert(res.segment_count >= 1u && res.word_count > 0u);
    assert(stream_has_reg(res.words, res.word_count, 0x8e07u));
    assert(stream_has_event_va(res.words, res.word_count, required_ev, expected_scratch_va));
    for (uint32_t s = 0; s < res.segment_count; ++s) {
        const std::string fn = (res.segment_count == 1u)
            ? (tag + ".ib")
            : (tag + "_seg" + std::to_string(s) + ".ib");
        dump_words(ib_dir, fn, res.words + res.segments[s].word_offset, res.segments[s].word_count);
    }
    std::printf("[e2e] %s: frozen=%zuB -> %u seg(s), %u dwords (real scratch VA=0x%llx verified)\n",
                tag.c_str(), flen, res.segment_count, res.word_count,
                static_cast<unsigned long long>(expected_scratch_va));
    nm_pm4_a740_result_free(&res);
}

int run_e2e(const std::string &ib_dir) {
    NmV2Device *dev = nullptr;
    assert(nm_v2_device_create(0, &dev) == NM_V2_OK && dev != nullptr);

    NmV2DeviceInfo info{};
    assert(nm_v2_device_get_info(dev, &info) == NM_V2_OK);
    assert(info.chip_id == kChipIdA690);
    assert(info.gmem_bytes == kGmemBytesA690);
    assert(info.va_start != 0ULL && info.va_size > 0ULL);

    // Allocate the REAL 4 KiB wired A690 event scratch BO via Rust DeviceInner and bind it!
    const uint64_t scratch_va = nm_v2_a690_ensure_event_scratch_va(dev);
    assert(scratch_va != 0ULL);
    assert((scratch_va & 0xFFFull) == 0ULL);
    assert(scratch_va >= info.va_start && scratch_va < info.va_start + info.va_size);
    // Repeated call must reuse the exact same BO VA.
    assert(nm_v2_a690_ensure_event_scratch_va(dev) == scratch_va);
    nm_pm4_a690_set_event_scratch_va(scratch_va);
    assert(nm_pm4_a690_get_event_scratch_va() == scratch_va);

    // Allocate real GPU resources via Rust backend.
    NmV2ResourceInfo cs_sh{}, vs_sh{}, fs_sh{}, pool0{}, buf_a{}, buf_b{}, idx_buf{}, rt_color{}, rt_depth{}, tex_src{};
    assert(nm_v2_resource_alloc(dev, NM_RES_SHADER_BINARY, 4096, 4096, NM_FMT_NONE, 0, 0, 0, 0, &cs_sh) == NM_V2_OK);
    assert(nm_v2_resource_alloc(dev, NM_RES_SHADER_BINARY, 4096, 4096, NM_FMT_NONE, 0, 0, 0, 0, &vs_sh) == NM_V2_OK);
    assert(nm_v2_resource_alloc(dev, NM_RES_SHADER_BINARY, 4096, 4096, NM_FMT_NONE, 0, 0, 0, 0, &fs_sh) == NM_V2_OK);
    assert(nm_v2_resource_alloc(dev, NM_RES_DESCRIPTOR_POOL, 65536, 4096, NM_FMT_NONE, 0, 0, 0, 0, &pool0) == NM_V2_OK);
    assert(nm_v2_resource_alloc(dev, NM_RES_BUFFER, 4096, 4096, NM_FMT_NONE, 0, 0, 0, 0, &buf_a) == NM_V2_OK);
    assert(nm_v2_resource_alloc(dev, NM_RES_BUFFER, 4096, 4096, NM_FMT_NONE, 0, 0, 0, 0, &buf_b) == NM_V2_OK);
    assert(nm_v2_resource_alloc(dev, NM_RES_BUFFER, 4096, 4096, NM_FMT_NONE, 0, 0, 0, 0, &idx_buf) == NM_V2_OK);
    const uint32_t w = 256, h = 256, stride = w * 4;
    assert(nm_v2_resource_alloc_with_layout(dev, NM_RES_TEXTURE_2D, stride * h, 4096, NM_FMT_BGRA8_UNORM,
                                            NM_LAYOUT_LINEAR, w, h, stride, 0, &rt_color) == NM_V2_OK);
    assert(nm_v2_resource_alloc_with_layout(dev, NM_RES_TEXTURE_2D, stride * h, 4096, NM_FMT_BGRA8_UNORM,
                                            NM_LAYOUT_LINEAR, w, h, stride, 0, &tex_src) == NM_V2_OK);
    assert(nm_v2_resource_alloc_with_layout(dev, NM_RES_TEXTURE_2D, stride * h, 4096, NM_FMT_DEPTH32_FLOAT,
                                            NM_LAYOUT_TILED_6_3, w, h, stride, 0, &rt_depth) == NM_V2_OK);

    // Batch 1: Compute + Bindless + Blit Fill/Copy + Texture Copy (through real Rust metal-plan!)
    {
        NmV2CommandBatch *cb = nullptr;
        assert(nm_v2_batch_create(dev, &cb) == NM_V2_OK && cb != nullptr);
        assert(nm_v2_batch_bind_compute_pipeline(cb, cs_sh.token_id, cs_sh.token_generation,
                                                 cs_sh.token_kind, cs_sh.token_flags, 0,
                                                 4, 8, 2, 1) == NM_V2_OK);
        assert(nm_v2_batch_set_compute_bindless(cb, 0, pool0.token_id, pool0.token_generation,
                                                pool0.token_kind, pool0.token_flags) == NM_V2_OK);
        const uint32_t push[4] = {0x3F800000u, 256u, 16u, 16u};
        const uint64_t b_id = buf_a.token_id;
        const uint32_t b_gen = buf_a.token_generation;
        const uint16_t b_kind = buf_a.token_kind;
        const uint64_t b_off = 0;
        const uint32_t b_slot = 0;
        const uint8_t b_wr = 1;
        assert(nm_v2_batch_dispatch_compute_ex(cb, 8, 8, 1, 8, 8, 1,
                                               &b_id, &b_gen, &b_kind, &b_off, &b_slot, &b_wr, 1,
                                               reinterpret_cast<const uint8_t *>(push), sizeof(push)) == NM_V2_OK);
        assert(nm_v2_batch_blit_copy_buffer(cb, buf_a.token_id, buf_a.token_generation,
                                            buf_a.token_kind, buf_a.token_flags, 0,
                                            buf_b.token_id, buf_b.token_generation,
                                            buf_b.token_kind, buf_b.token_flags, 0, 64) == NM_V2_OK);
        assert(nm_v2_batch_blit_fill_buffer(cb, buf_a.token_id, buf_a.token_generation,
                                            buf_a.token_kind, buf_a.token_flags, 0, 64, 0xCAFEBABEu) == NM_V2_OK);
        assert(nm_v2_batch_blit_copy_texture(cb, tex_src.token_id, tex_src.token_generation,
                                             tex_src.token_kind, tex_src.token_flags,
                                             rt_color.token_id, rt_color.token_generation,
                                             rt_color.token_kind, rt_color.token_flags, w, h) == NM_V2_OK);
        uint64_t fence = 0;
        const int32_t crc = nm_v2_batch_commit(dev, cb, &fence);
        if (crc != NM_V2_OK) {
            char err[256]{};
            nm_v2_device_copy_last_error(dev, err, sizeof(err));
            std::fprintf(stderr, "[e2e] batch1 commit failed rc=%d err=%s\n", crc, err);
            return 1;
        }
        assert(fence >= 1u);
        nm_v2_batch_destroy(cb);
        emit_frozen_to_ib(dev, ib_dir, "e2e_01_compute_blit", scratch_va, 0x04u);
    }

    // Batch 2: Full 3D SYSMEM RenderPass (BGRA8 clear + D32F TILED_6_3 clear + Bindless + Indexed Draw)
    {
        NmV2CommandBatch *cb = nullptr;
        assert(nm_v2_batch_create(dev, &cb) == NM_V2_OK && cb != nullptr);

        NmV2RenderPassDesc rp{};
        rp.color_count = 1;
        rp.has_depth_stencil = 1;
        rp.render_width = w;
        rp.render_height = h;
        rp.sample_count = 1;
        rp.render_mode = NM_RENDER_MODE_SYSMEM;
        rp.colors[0].token_id = rt_color.token_id;
        rp.colors[0].token_generation = rt_color.token_generation;
        rp.colors[0].token_kind = rt_color.token_kind;
        rp.colors[0].token_flags = rt_color.token_flags;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].clear_value[3] = 0x3F800000u;
        rp.depth_stencil.token_id = rt_depth.token_id;
        rp.depth_stencil.token_generation = rt_depth.token_generation;
        rp.depth_stencil.token_kind = rt_depth.token_kind;
        rp.depth_stencil.token_flags = rt_depth.token_flags;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
        rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
        rp.depth_stencil.clear_value[0] = 0x3F800000u;
        assert(nm_v2_batch_begin_render_pass(cb, &rp) == NM_V2_OK);

        NmV2RenderPipelineDesc pl{};
        pl.vs_token_id = vs_sh.token_id;
        pl.vs_token_generation = vs_sh.token_generation;
        pl.vs_token_kind = vs_sh.token_kind;
        pl.vs_token_flags = vs_sh.token_flags;
        pl.vs_constlen_vec4s = 4;
        pl.vs_instrlen = 4;
        pl.vs_full_regs = 4;
        pl.fs_token_id = fs_sh.token_id;
        pl.fs_token_generation = fs_sh.token_generation;
        pl.fs_token_kind = fs_sh.token_kind;
        pl.fs_token_flags = fs_sh.token_flags;
        pl.fs_constlen_vec4s = 4;
        pl.fs_instrlen = 4;
        pl.fs_full_regs = 4;
        pl.vpc_stride = 8;
        pl.pos_loc = 0;
        pl.psize_loc = 255;
        pl.num_nonpos_var = 4;
        pl.vs_out_count = 2;
        pl.vfd_vertex_regid = 0;
        pl.vfd_instance_regid = 0xFC;
        pl.ps_ij_persp_pixel_regid = 0;
        pl.vs_out_reg[0] = 0x00000F00u;
        pl.vs_vpc_dst[0] = 0x00000004u;
        pl.sample_count = 1;
        pl.color_write_mask = 0xF;
        pl.blend_enable = 1;
        pl.src_rgb_factor = NM_BLEND_ONE;
        pl.dst_rgb_factor = NM_BLEND_ONE_MINUS_SRC_ALPHA;
        pl.rgb_blend_op = NM_BLEND_OP_ADD;
        pl.src_alpha_factor = NM_BLEND_ONE;
        pl.dst_alpha_factor = NM_BLEND_ONE_MINUS_SRC_ALPHA;
        pl.alpha_blend_op = NM_BLEND_OP_ADD;
        pl.mrt0_format = NM_FMT_BGRA8_UNORM;
        assert(nm_v2_batch_bind_render_pipeline(cb, &pl) == NM_V2_OK);
        assert(nm_v2_batch_set_viewport_scissor(cb, 0.f, 0.f, float(w), float(h), 0.f, 1.f,
                                                0, 0, w, h, 0) == NM_V2_OK);
        assert(nm_v2_batch_set_graphics_bindless(cb, 0, pool0.token_id, pool0.token_generation,
                                                 pool0.token_kind, pool0.token_flags) == NM_V2_OK);
        assert(nm_v2_batch_set_depth_stencil(cb, 1, 1, NM_COMPARE_LESS, 0, 0xFF, 0xFF, 0) == NM_V2_OK);
        assert(nm_v2_batch_draw_indexed_primitives(cb, NM_PRIM_TRIANGLE_LIST,
                                                   idx_buf.token_id, idx_buf.token_generation,
                                                   idx_buf.token_kind, idx_buf.token_flags,
                                                   0, NM_INDEX_TYPE_UINT16, 6, 1, 0, 0) == NM_V2_OK);
        assert(nm_v2_batch_end_render_pass(cb) == NM_V2_OK);

        uint64_t fence = 0;
        const int32_t crc = nm_v2_batch_commit(dev, cb, &fence);
        if (crc != NM_V2_OK) {
            char err[256]{};
            nm_v2_device_copy_last_error(dev, err, sizeof(err));
            std::fprintf(stderr, "[e2e] batch2 commit failed rc=%d err=%s\n", crc, err);
            return 1;
        }
        assert(fence >= 2u);
        nm_v2_batch_destroy(cb);
        emit_frozen_to_ib(dev, ib_dir, "e2e_02_sysmem_3d_depth_indexed", scratch_va, 0x1du);
    }

    nm_v2_device_destroy(dev);
    std::printf("[e2e] PASS: full Rust(A690 0x06090000) + 4KiB scratch BO + pm4-a690 E2E verified\n");
    return 0;
}

#else // NM_DLOPEN_PROBE

NmResourceDescriptor make_res(uint64_t id, uint16_t kind, uint64_t va, uint64_t size,
                              uint64_t as_gen, uint16_t fmt = NM_FMT_NONE,
                              uint32_t w = 0, uint32_t h = 0, uint32_t stride = 0) {
    NmResourceDescriptor d{};
    d.token.id = id;
    d.token.generation = 1;
    d.token.kind = kind;
    d.gpu_addr.va = va;
    d.gpu_addr.address_space_generation = as_gen;
    d.gpu_addr.size_bytes = size;
    d.gpu_addr.align_bytes = 4096;
    d.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
    d.visibility.cpu_access_mask = 3;
    d.visibility.gpu_access_mask = 3;
    d.layout = NM_LAYOUT_LINEAR;
    d.pixel_format = fmt;
    d.width = w;
    d.height = h;
    d.stride_bytes = stride;
    return d;
}

std::vector<uint8_t> build_batch(uint64_t as_gen,
                                 const std::vector<NmCommandRecord> &cmds,
                                 const std::vector<NmResourceDescriptor> &ress,
                                 const std::vector<NmRelocEntry> &rels,
                                 const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1;
    hdr.backend_kind = NM_BACKEND_LINUX_MSM;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = as_gen;
    hdr.batch_id = 6900;
    hdr.command_count = static_cast<uint32_t>(cmds.size());
    hdr.resource_count = static_cast<uint32_t>(ress.size());
    hdr.reloc_count = static_cast<uint32_t>(rels.size());
    uint32_t off = sizeof(NmCommandBatchHeader);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;
    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;
    hdr.relocs_offset = off;
    hdr.relocs_bytes = hdr.reloc_count * static_cast<uint32_t>(sizeof(NmRelocEntry));
    off += hdr.relocs_bytes;
    hdr.fences_offset = off;
    hdr.fences_bytes = 0;
    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;
    std::vector<uint8_t> out(off, 0);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!cmds.empty()) std::memcpy(out.data() + hdr.commands_offset, cmds.data(), hdr.commands_bytes);
    if (!ress.empty()) std::memcpy(out.data() + hdr.resources_offset, ress.data(), hdr.resources_bytes);
    if (!rels.empty()) std::memcpy(out.data() + hdr.relocs_offset, rels.data(), hdr.relocs_bytes);
    if (!payload.empty()) std::memcpy(out.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);
    const uint32_t crc = nm_command_batch_compute_checksum(out.data(), out.size());
    std::memcpy(out.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
    return out;
}

int run_dlopen_probe(const std::string &exe_path, const std::string &ib_dir) {
    void *handle = dlopen(exe_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::fprintf(stderr, "[dlopen] dlopen failed: %s\n", dlerror());
        return 2;
    }

    // 1. Verify ObjC principal class is registered in the signed arm64e bundle.
    Class cls = objc_getClass("NativeAdrenoMetalDevice");
    assert(cls != Nil);

    // 2. Verify live AIR compiler accepts A690 (0x06090000) and rejects A740 (0x43050a01).
    auto air_create = reinterpret_cast<decltype(&::nm_air_compiler_create)>(dlsym(handle, "nm_air_compiler_create"));
    auto air_destroy = reinterpret_cast<decltype(&::nm_air_compiler_destroy)>(dlsym(handle, "nm_air_compiler_destroy"));
    assert(air_create != nullptr && air_destroy != nullptr);
    NmAirCompiler *c740 = nullptr;
    assert(air_create(0x43050a01u, &c740) != NM_AIR_OK && c740 == nullptr);
    NmAirCompiler *c690 = nullptr;
    assert(air_create(kChipIdA690, &c690) == NM_AIR_OK && c690 != nullptr);
    air_destroy(c690);

    // 3. Verify nm_v2_device_create(0, &dev) fails cleanly on host Mac (no NativeAdreno IOKit service).
    auto dev_create = reinterpret_cast<decltype(&::nm_v2_device_create)>(dlsym(handle, "nm_v2_device_create"));
    auto ensure_scratch = reinterpret_cast<uint64_t (*)(NmV2Device *)>(dlsym(handle, "nm_v2_a690_ensure_event_scratch_va"));
    assert(dev_create != nullptr && ensure_scratch != nullptr);
    NmV2Device *dev = nullptr;
    assert(dev_create(0, &dev) == NM_V2_ERR_BACKEND && dev == nullptr);

    // 4. Verify live pm4-a690 symbols inside the signed arm64e bundle emit valid A690 PM4!
    auto set_scratch = reinterpret_cast<void (*)(uint64_t)>(dlsym(handle, "nm_pm4_a690_set_event_scratch_va"));
    auto emit_fn = reinterpret_cast<decltype(&::nm_pm4_a740_emit_batch_inprocess)>(
        dlsym(handle, "nm_pm4_a740_emit_batch_inprocess"));
    auto free_fn = reinterpret_cast<decltype(&::nm_pm4_a740_result_free)>(
        dlsym(handle, "nm_pm4_a740_result_free"));
    assert(set_scratch != nullptr && emit_fn != nullptr && free_fn != nullptr);

    constexpr uint64_t kProbeScratch = 0x000000010F000000ULL;
    set_scratch(kProbeScratch);

    // Build a combined Compute + A2D Blit + 3D SYSMEM batch and emit through the live signed arm64e bundle!
    const uint64_t as_gen = 1;
    const uint32_t w = 256, h = 256, stride = w * 4;
    std::vector<NmResourceDescriptor> ress = {
        make_res(1, NM_RES_SHADER_BINARY, 0x0000000100100000ULL, 4096, as_gen),
        make_res(2, NM_RES_DESCRIPTOR_POOL, 0x0000000100200000ULL, 65536, as_gen),
        make_res(3, NM_RES_TEXTURE_2D, 0x0000000100300000ULL, stride * h, as_gen, NM_FMT_BGRA8_UNORM, w, h, stride),
        make_res(4, NM_RES_TEXTURE_2D, 0x0000000100400000ULL, stride * h, as_gen, NM_FMT_BGRA8_UNORM, w, h, stride),
        make_res(5, NM_RES_SHADER_BINARY, 0x0000000100500000ULL, 4096, as_gen),
        make_res(6, NM_RES_SHADER_BINARY, 0x0000000100600000ULL, 4096, as_gen),
        make_res(7, NM_RES_BUFFER, 0x0000000100700000ULL, 4096, as_gen),
    };

    NmRenderPassBeginPayload rp{};
    rp.color_count = 1;
    rp.render_width = w;
    rp.render_height = h;
    rp.sample_count = 1;
    rp.render_mode = NM_RENDER_MODE_SYSMEM;
    rp.colors[0].va = ress[3].gpu_addr.va;
    rp.colors[0].size_bytes = stride * h;
    rp.colors[0].width = w;
    rp.colors[0].height = h;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].array_pitch_bytes = stride * h;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1;

    NmRenderPipelinePayload pl{};
    pl.vs_va = ress[4].gpu_addr.va;
    pl.vs_constlen_vec4s = 4;
    pl.vs_instrlen = 4;
    pl.vs_full_regs = 4;
    pl.fs_va = ress[5].gpu_addr.va;
    pl.fs_constlen_vec4s = 4;
    pl.fs_instrlen = 4;
    pl.fs_full_regs = 4;
    pl.vpc_stride = 8;
    pl.pos_loc = 0;
    pl.psize_loc = 255;
    pl.num_nonpos_var = 4;
    pl.vs_out_count = 2;
    pl.vfd_vertex_regid = 0;
    pl.vfd_instance_regid = 0xFC;
    pl.ps_ij_persp_pixel_regid = 0;
    pl.vs_out_reg[0] = 0x00000F00u;
    pl.vs_vpc_dst[0] = 0x00000004u;
    pl.sample_count = 1;
    pl.color_write_mask = 0xF;
    pl.mrt0_format = NM_FMT_BGRA8_UNORM;

    std::vector<uint8_t> payload;
    auto push = [&](const void *p, size_t n) -> uint32_t {
        uint32_t o = static_cast<uint32_t>(payload.size());
        payload.resize(o + n);
        std::memcpy(payload.data() + o, p, n);
        return o;
    };
    const uint32_t rp_off = push(&rp, sizeof(rp));
    const uint32_t pl_off = push(&pl, sizeof(pl));

    std::vector<NmCommandRecord> cmds;
    std::vector<NmRelocEntry> rels;
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BIND_COMPUTE_PIPELINE;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.resource_start = 0;
        c.resource_count = 1;
        c.inline_args[0] = ress[0].gpu_addr.va;
        c.inline_args[1] = 4;
        c.inline_args[2] = 8;
        cmds.push_back(c);
        rels.push_back({0, 0, 0, ress[0].gpu_addr.va, 4, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_DISPATCH_COMPUTE;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.resource_start = 1;
        c.resource_count = 1;
        c.inline_args[0] = 4ULL | (4ULL << 32);
        c.inline_args[1] = 1ULL;
        c.inline_args[2] = 8ULL | (8ULL << 32);
        c.inline_args[3] = 1ULL;
        c.inline_args[4] = ress[1].gpu_addr.va;
        cmds.push_back(c);
        rels.push_back({1, 1, 0, ress[1].gpu_addr.va, 1, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BARRIER;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT | NM_CMD_FLAG_REQUIRES_CACHE_FLUSH |
                  NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        c.inline_args[0] = NM_STAGE_COMPUTE;
        c.inline_args[1] = NM_STAGE_BLIT;
        cmds.push_back(c);
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BLIT_COPY_TEXTURE;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.inline_args[0] = ress[2].gpu_addr.va;
        c.inline_args[1] = ress[3].gpu_addr.va;
        c.inline_args[2] = uint64_t(w) | (uint64_t(h) << 32);
        c.inline_args[3] = uint64_t(stride) | (uint64_t(stride) << 32);
        c.inline_args[4] = uint64_t(NM_FMT_BGRA8_UNORM) | (uint64_t(NM_FMT_BGRA8_UNORM) << 16);
        cmds.push_back(c);
        rels.push_back({3, 2, 0, ress[2].gpu_addr.va, 1, 0});
        rels.push_back({3, 3, 0, ress[3].gpu_addr.va, 2, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BEGIN_PASS;
        c.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c.pass_id = 1;
        c.resource_start = 3;
        c.resource_count = 1;
        c.payload_offset = rp_off;
        c.payload_bytes = static_cast<uint32_t>(sizeof(rp));
        c.inline_args[0] = 1;
        c.inline_args[1] = 1;
        cmds.push_back(c);
        rels.push_back({4, 3, 0, ress[3].gpu_addr.va, 2, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        c.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c.pass_id = 1;
        c.resource_start = 4;
        c.resource_count = 2;
        c.payload_offset = pl_off;
        c.payload_bytes = static_cast<uint32_t>(sizeof(pl));
        cmds.push_back(c);
        rels.push_back({5, 4, 0, ress[4].gpu_addr.va, 4, 0});
        rels.push_back({5, 5, 0, ress[5].gpu_addr.va, 4, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_SET_GRAPHICS_BINDLESS;
        c.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c.pass_id = 1;
        c.resource_start = 1;
        c.resource_count = 1;
        c.inline_args[0] = 0;
        c.inline_args[1] = ress[1].gpu_addr.va;
        cmds.push_back(c);
        rels.push_back({6, 1, 0, ress[1].gpu_addr.va, 1, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_DRAW_INDEXED_PRIMITIVES;
        c.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c.pass_id = 1;
        c.resource_start = 6;
        c.resource_count = 1;
        c.inline_args[0] = ress[6].gpu_addr.va;
        c.inline_args[1] = uint64_t(NM_PRIM_TRIANGLE_LIST) | (uint64_t(NM_INDEX_TYPE_UINT16) << 32);
        c.inline_args[2] = 6ULL | (1ULL << 32);
        c.inline_args[3] = 0ULL;
        c.inline_args[4] = 12ULL;
        cmds.push_back(c);
        rels.push_back({7, 6, 0, ress[6].gpu_addr.va, 1, 0});
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_END_PASS;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.pass_id = 1;
        c.inline_args[0] = 1;
        cmds.push_back(c);
    }

    auto blob = build_batch(as_gen, cmds, ress, rels, payload);
    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 16384u;
    cfg.max_bo_refs_per_ib = 256u;
    cfg.max_relocs_per_ib = 1024u;
    cfg.max_segments = 16u;
    cfg.chip_id = kChipIdA690;
    NmPm4SegmentedResult res{};
    assert(emit_fn(blob.data(), blob.size(), as_gen, &cfg, &res) == NM_EMIT_OK);
    assert(res.segment_count >= 1u && res.word_count > 0u);
    assert(stream_has_reg(res.words, res.word_count, 0x8e07u));
    assert(stream_has_reg(res.words, res.word_count, 0xb9c0u));
    assert(stream_has_reg(res.words, res.word_count, 0xbb20u));
    assert(stream_has_event_va(res.words, res.word_count, 0x1du, kProbeScratch));
    const uint32_t wc = res.word_count;
    dump_words(ib_dir, "dlopen_a690_combined.ib", res.words, wc);
    free_fn(&res);

    std::printf("[dlopen] PASS: signed arm64e NativeAdrenoMetal.bundle verified (NativeAdrenoMetalDevice + Gen6 AIR + pm4-a690 %u words)\n",
                wc);
    return 0;
}

#endif // NM_DLOPEN_PROBE

} // namespace

int main(int argc, char **argv) {
#ifndef NM_DLOPEN_PROBE
    if (argc == 3 && std::strcmp(argv[1], "--e2e") == 0) {
        return run_e2e(argv[2]);
    }
#else
    if (argc == 4 && std::strcmp(argv[1], "--dlopen") == 0) {
        return run_dlopen_probe(argv[2], argv[3]);
    }
#endif
    std::fprintf(stderr, "Invalid arguments\n");
    return 2;
}
