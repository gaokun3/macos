// Offline A690 PM4 tests for LRZ direction, GMEM state and compute dispatch.
// LRZ boundary cases
// 1. A6XX 512 B fast-clear bitmap cap (exact 512 B pass vs 513/516/528 B fallback)
// 2. StdZ (clear 1.0f + LESS) and RevZ (clear 0.0f + GREATER) emit fc_enable=1
// 3. Mismatched direction (clear 1.0f + GREATER, clear 0.0f + LESS) disables fc_enable
// 4. Cross-pass reuse (is_reuse=true) guards fc_enable when direction mismatches
// 5. Full-batch end-to-end GMEM regression (gmem_emitted=1, sysmem_emitted=0):
//    - Clear 1.0f + LESS -> GRAS_LRZ_CNTL 0x0b5b
//    - Clear 0.0f + GREATER -> GRAS_LRZ_CNTL 0x239f
//    - Clear 1.0f + GREATER (mismatch) -> LRZ disabled on draws, slot invalidated
//    - Cross-pass GMEM reuse (LOAD) preserves saved clear depth & eligibility
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <tuple>
#include <utility>
#include <vector>

#include "native_metal/command_batch.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

namespace {

constexpr uint32_t kRegGrasLrzCntl = 0x8100u;
constexpr uint32_t kLrzBitEnable   = 1u << 0;
constexpr uint32_t kLrzBitGreater  = 1u << 2;
constexpr uint32_t kLrzBitFcEnable = 1u << 3;
constexpr uint32_t kClearOne       = 0x3F800000u; // 1.0f
constexpr uint32_t kClearZero      = 0x00000000u; // 0.0f

struct RegWrite {
    uint32_t reg;
    uint32_t val;
};

static std::vector<RegWrite> scan_reg_writes_words(const uint32_t *w, size_t n) {
    std::vector<RegWrite> out;
    size_t i = 0;
    while (i < n) {
        const uint32_t hdr = w[i];
        const uint32_t type = (hdr >> 28) & 0xFu;
        if (type == 4u) {
            const uint32_t cnt = hdr & 0x7Fu;
            const uint32_t base = (hdr >> 8) & 0x3FFFFu;
            for (uint32_t k = 0; k < cnt && (i + 1 + k) < n; ++k) {
                out.push_back({base + k, w[i + 1 + k]});
            }
            i += 1u + cnt;
        } else if (type == 7u) {
            const uint32_t cnt = hdr & 0x7FFFu;
            const uint32_t op = (hdr >> 16) & 0x7Fu;
            if (op == 0x5Cu /* CP_CONTEXT_REG_BUNCH */) {
                for (uint32_t k = 0; k + 1 < cnt && (i + 2 + k) < n; k += 2u) {
                    out.push_back({w[i + 1 + k], w[i + 2 + k]});
                }
            }
            i += 1u + cnt;
        } else {
            ++i;
        }
    }
    return out;
}

static bool last_lrz_cntl(const nm::pm4::SegmentedBatch &batch, uint32_t &out_val) {
    auto writes = scan_reg_writes_words(batch.words.data(), batch.words.size());
    bool found = false;
    for (const auto &rw : writes) {
        if (rw.reg == kRegGrasLrzCntl) {
            out_val = rw.val;
            found = true;
        }
    }
    return found;
}

static NmRenderPassBeginPayload make_depth_rp(uint32_t w, uint32_t h, uint32_t clear_bits, bool is_reuse = false) {
    NmRenderPassBeginPayload rp{};
    rp.has_depth_stencil = 1u;
    rp.sample_count = 1u;
    rp.render_width = w;
    rp.render_height = h;
    rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
    rp.depth_stencil.load_action = is_reuse ? NM_LOAD_ACTION_LOAD : NM_LOAD_ACTION_CLEAR;
    rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
    rp.depth_stencil.clear_value[0] = clear_bits;
    return rp;
}

static NmDepthStencilPayload make_ds(uint8_t cmp_func) {
    NmDepthStencilPayload ds{};
    ds.depth_test_enable = 1u;
    ds.depth_write_enable = 1u;
    ds.depth_compare_func = cmp_func;
    return ds;
}

static nm::pm4::IbLimits make_limits() {
    nm::pm4::IbLimits lim{};
    lim.chip_id = 0x06090000u;
    lim.lrz_scratch_va = 0x20000000ULL;
    lim.lrz_scratch_bytes = 8u * 1024u * 1024u;
    return lim;
}

static void test_fc_cap_512_boundary() {
    const auto lim = make_limits();
    // Exact 512 B: 4096x4096 -> blk=512x512, nbx=32, nby=128 -> (32*128+7)/8 = 512 B (PASS)
    {
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, 0) == NM_EMIT_OK);
        nm::pm4::NmSysmemLrzState st{};
        auto rp = make_depth_rp(4096u, 4096u, kClearOne);
        assert(nm::pm4::emit_sysmem_lrz_begin(w, lim.lrz_scratch_va, lim.lrz_scratch_bytes,
                                              rp, st, false, kClearOne) == NM_EMIT_OK);
        assert(st.active && st.valid);
    }
    // > 512 B: 513 B (5248x3200), 516 B (4096x4104), 528 B (4104x4096) -> FALLBACK
    for (const auto &[tw, th, expected_fc] : std::vector<std::tuple<uint32_t, uint32_t, uint32_t>>{
             {5248u, 3200u, 513u},
             {4096u, 4104u, 516u},
             {4104u, 4096u, 528u},
         }) {
        const uint32_t blk_w = (tw + 7u) / 8u;
        const uint32_t blk_h = (th + 7u) / 8u;
        const uint32_t fc = (((blk_w + 15u) / 16u) * ((blk_h + 3u) / 4u) + 7u) / 8u;
        assert(fc == expected_fc);
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64, 0, 0, 0) == NM_EMIT_OK);
        nm::pm4::NmSysmemLrzState st{};
        auto rp = make_depth_rp(tw, th, kClearOne);
        assert(nm::pm4::emit_sysmem_lrz_begin(w, lim.lrz_scratch_va, lim.lrz_scratch_bytes,
                                              rp, st, false, kClearOne) == NM_EMIT_OK);
        assert(!st.active && !st.valid);
    }
    std::printf("PASS test_fc_cap_512_boundary (512B enable vs 513B/516B/528B fallback)\n");
}

static uint32_t run_draw_case(uint32_t clear_bits, uint8_t cmp_func, bool is_reuse) {
    const auto lim = make_limits();
    nm::pm4::IbWriter w(lim);
    assert(w.ensure_budget(128, 0, 0, 0) == NM_EMIT_OK);
    nm::pm4::NmSysmemLrzState st{};
    auto rp = make_depth_rp(1920u, 1080u, clear_bits, is_reuse);
    assert(nm::pm4::emit_sysmem_lrz_begin(w, lim.lrz_scratch_va, lim.lrz_scratch_bytes,
                                          rp, st, is_reuse, clear_bits) == NM_EMIT_OK);
    assert(st.active && st.valid);
    st.is_reuse = is_reuse;
    auto ds = make_ds(cmp_func);
    assert(nm::pm4::emit_sysmem_lrz_update_for_draw(w, st, ds, true) == NM_EMIT_OK);
    nm::pm4::SegmentedBatch batch{};
    assert(w.finish(batch) == NM_EMIT_OK);
    uint32_t cntl = 0u;
    assert(last_lrz_cntl(batch, cntl));
    return cntl;
}

static void test_clear_depth_direction_guard() {
    const uint32_t stdz = run_draw_case(kClearOne, NM_COMPARE_LESS, false);
    assert((stdz & kLrzBitEnable) != 0u);
    assert((stdz & kLrzBitGreater) == 0u);
    assert((stdz & kLrzBitFcEnable) != 0u);

    const uint32_t revz = run_draw_case(kClearZero, NM_COMPARE_GREATER, false);
    assert((revz & kLrzBitEnable) != 0u);
    assert((revz & kLrzBitGreater) != 0u);
    assert((revz & kLrzBitFcEnable) != 0u);

    const uint32_t bad_std = run_draw_case(kClearOne, NM_COMPARE_GREATER, false);
    assert((bad_std & kLrzBitFcEnable) == 0u);
    assert((bad_std & kLrzBitEnable) == 0u);

    const uint32_t bad_rev = run_draw_case(kClearZero, NM_COMPARE_LESS, false);
    assert((bad_rev & kLrzBitFcEnable) == 0u);
    assert((bad_rev & kLrzBitEnable) == 0u);

    const uint32_t reuse_bad = run_draw_case(kClearOne, NM_COMPARE_GREATER, true);
    assert((reuse_bad & kLrzBitEnable) != 0u);
    assert((reuse_bad & kLrzBitFcEnable) == 0u);

    std::printf("PASS test_clear_depth_direction_guard (StdZ/RevZ/mismatch/reuse)\n");
}

static NmResourceDescriptor make_res(uint64_t id, uint16_t kind, uint64_t va, uint64_t size,
                                     uint64_t as_gen, uint16_t fmt = NM_FMT_NONE,
                                     uint32_t w = 0, uint32_t h = 0, uint32_t stride = 0,
                                     uint16_t layout = NM_LAYOUT_LINEAR) {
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
    d.layout = layout;
    d.pixel_format = fmt;
    d.width = w;
    d.height = h;
    d.stride_bytes = stride;
    return d;
}

static std::vector<uint8_t> build_batch(uint64_t as_gen,
                                        const std::vector<NmCommandRecord> &cmds,
                                        const std::vector<NmResourceDescriptor> &ress,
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
    hdr.batch_id = 56;
    hdr.command_count = static_cast<uint32_t>(cmds.size());
    hdr.resource_count = static_cast<uint32_t>(ress.size());

    uint32_t off = sizeof(NmCommandBatchHeader);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;

    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;

    hdr.relocs_offset = off;
    hdr.fences_offset = off;
    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;

    std::vector<uint8_t> out(off, 0);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!cmds.empty()) std::memcpy(out.data() + hdr.commands_offset, cmds.data(), hdr.commands_bytes);
    if (!ress.empty()) std::memcpy(out.data() + hdr.resources_offset, ress.data(), hdr.resources_bytes);
    if (!payload.empty()) std::memcpy(out.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);

    const uint32_t crc = nm_command_batch_compute_checksum(out.data(), out.size());
    std::memcpy(out.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
    return out;
}

static std::vector<uint32_t> emit_gmem_single_tile_lrz(NmPm4LrzTracker &tracker,
                                                       uint32_t clear_bits,
                                                       uint8_t cmp_func,
                                                       bool is_reuse,
                                                       NmPm4PassEmitStats &out_stats) {
    constexpr uint64_t as_gen = 1ULL;
    constexpr uint32_t W = 256u, H = 192u;
    NmA740Tiled63Layout d_t63{};
    assert(nm_a740_compute_tiled63_layout(W, H, NM_FMT_DEPTH32_FLOAT, 1u, 1u, &d_t63) == NM_EMIT_OK);

    std::vector<NmResourceDescriptor> ress;
    ress.push_back(make_res(1, NM_RES_TEXTURE_2D, 0x0000000101000000ULL, d_t63.total_bo_bytes,
                            as_gen, NM_FMT_DEPTH32_FLOAT, W, H, d_t63.pixel_pitch, NM_LAYOUT_TILED_6_3));
    ress.push_back(make_res(2, NM_RES_SHADER_BINARY, 0x0000000102000000ULL, 4096u, as_gen));
    ress.push_back(make_res(3, NM_RES_SHADER_BINARY, 0x0000000102010000ULL, 4096u, as_gen));

    std::vector<uint8_t> pay;
    auto push_pod = [&](const auto &v) {
        while (pay.size() % 8u != 0u) pay.push_back(0u);
        const uint32_t off = static_cast<uint32_t>(pay.size());
        pay.resize(off + sizeof(v));
        std::memcpy(pay.data() + off, &v, sizeof(v));
        return std::pair<uint32_t, uint32_t>{off, static_cast<uint32_t>(sizeof(v))};
    };

    NmRenderPassBeginPayload rp{};
    rp.render_width = W;
    rp.render_height = H;
    rp.color_count = 1u;
    rp.has_depth_stencil = 1u;
    rp.sample_count = 1u;
    rp.render_mode = NM_RENDER_MODE_GMEM;
    // Memoryless BGRA8 color with DONT_CARE store guarantees single-tile GMEM path on A690.
    rp.colors[0].va = 0ULL;
    rp.colors[0].width = W;
    rp.colors[0].height = H;
    rp.colors[0].stride_bytes = W * 4u;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = NM_STORE_ACTION_DONT_CARE;
    // Backed D32F depth with STORE so cross-pass reuse can be tested.
    rp.depth_stencil.va = ress[0].gpu_addr.va;
    rp.depth_stencil.size_bytes = ress[0].gpu_addr.size_bytes;
    rp.depth_stencil.width = W;
    rp.depth_stencil.height = H;
    rp.depth_stencil.stride_bytes = d_t63.pixel_pitch;
    rp.depth_stencil.array_pitch_bytes = d_t63.layer_size;
    rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
    rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
    rp.depth_stencil.load_action = is_reuse ? NM_LOAD_ACTION_LOAD : NM_LOAD_ACTION_CLEAR;
    rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
    rp.depth_stencil.clear_value[0] = clear_bits;
    auto [rp_off, rp_sz] = push_pod(rp);

    NmRenderPipelinePayload pso{};
    pso.vs_va = ress[1].gpu_addr.va;
    pso.fs_va = ress[2].gpu_addr.va;
    pso.vs_instrlen = 1u;
    pso.fs_instrlen = 1u;
    pso.vs_constlen_vec4s = 4u;
    pso.fs_constlen_vec4s = 4u;
    pso.vs_full_regs = 4u;
    pso.fs_full_regs = 4u;
    pso.vpc_stride = 4u;
    pso.pos_loc = 0u;
    pso.psize_loc = 255u;
    pso.vs_out_count = 1u;
    pso.vfd_vertex_regid = 0xFCu;
    pso.vfd_instance_regid = 0xFCu;
    pso.ps_ij_persp_pixel_regid = 0xFCu;
    pso.ps_output_regid = 0u;
    pso.color_write_mask = 0xFu;
    pso.sample_count = 1u;
    pso.mrt0_format = NM_FMT_BGRA8_UNORM;
    auto [pso_off, pso_sz] = push_pod(pso);

    auto ds = make_ds(cmp_func);
    auto [ds_off, ds_sz] = push_pod(ds);

    std::vector<NmCommandRecord> cmds;
    NmCommandRecord bp{};
    bp.opcode = NM_CMD_BEGIN_PASS;
    bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
    bp.pass_id = 1u;
    bp.resource_start = 0u;
    bp.resource_count = 1u;
    bp.payload_offset = rp_off;
    bp.payload_bytes = rp_sz;
    bp.inline_args[0] = 1u;
    bp.inline_args[1] = 1u;
    cmds.push_back(bp);

    NmCommandRecord bind{};
    bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
    bind.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
    bind.pass_id = 1u;
    bind.resource_start = 1u;
    bind.resource_count = 2u;
    bind.payload_offset = pso_off;
    bind.payload_bytes = pso_sz;
    cmds.push_back(bind);

    NmCommandRecord set_ds{};
    set_ds.opcode = NM_CMD_SET_DEPTH_STENCIL_STATE;
    set_ds.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
    set_ds.pass_id = 1u;
    set_ds.payload_offset = ds_off;
    set_ds.payload_bytes = ds_sz;
    cmds.push_back(set_ds);

    for (uint32_t d = 0u; d < 8u; ++d) {
        NmCommandRecord drw{};
        drw.opcode = NM_CMD_DRAW_PRIMITIVES;
        drw.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        drw.pass_id = 1u;
        drw.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        drw.inline_args[1] = (3ULL << 32u);
        drw.inline_args[2] = 1ULL;
        cmds.push_back(drw);
    }

    NmCommandRecord ep{};
    ep.opcode = NM_CMD_END_PASS;
    ep.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
    ep.pass_id = 1u;
    ep.inline_args[0] = 1u;
    cmds.push_back(ep);

    auto blob = build_batch(as_gen, cmds, ress, pay);

    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 65536u;
    cfg.max_bo_refs_per_ib = 256u;
    cfg.max_relocs_per_ib = 1024u;
    cfg.max_segments = 128u;
    cfg.chip_id = 0x06090000u;
    cfg.flags = NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;
    cfg.lrz_scratch_va = 0x00000001B0000000ULL;
    cfg.lrz_scratch_bytes = NM_PM4_LRZ_MAX_SLOTS * 512u * 1024u;
    cfg.lrz_tracker = &tracker;
    cfg.vsc_bo_va = 0x00000001C0000000ULL;
    cfg.vsc_bo_bytes = 4u * 1024u * 1024u;

    nm_pm4_a740_reset_pass_emit_stats();
    NmPm4SegmentedResult res{};
    assert(nm_pm4_a740_emit_batch(blob.data(), blob.size(), as_gen, &cfg, &res) == NM_EMIT_OK);
    nm_pm4_a740_get_pass_emit_stats(&out_stats);

    std::vector<uint32_t> lrz_vals;
    for (const auto &rw : scan_reg_writes_words(res.words, res.word_count)) {
        if (rw.reg == kRegGrasLrzCntl) {
            lrz_vals.push_back(rw.val);
        }
    }
    nm_pm4_a740_result_free(&res);
    return lrz_vals;
}

static NmPm4LrzTracker make_tracker() {
    NmPm4LrzTracker t{};
    t.slot_bytes = 512u * 1024u;
    for (uint32_t si = 0u; si < NM_PM4_LRZ_MAX_SLOTS; ++si) {
        t.slots[si].lrz_buf_va = 0x00000001B0000000ULL + static_cast<uint64_t>(si) * 512ULL * 1024ULL;
    }
    return t;
}

static bool contains_val(const std::vector<uint32_t> &v, uint32_t needle) {
    for (uint32_t x : v) {
        if (x == needle) return true;
    }
    return false;
}

static void test_gmem_full_batch_lrz() {
    // 1. Fresh single-tile GMEM: clear 1.0f + LESS -> must emit 0x0b5b during draws
    {
        auto tr = make_tracker();
        NmPm4PassEmitStats st{};
        auto vals = emit_gmem_single_tile_lrz(tr, kClearOne, NM_COMPARE_LESS, false, st);
        assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
        assert(contains_val(vals, 0x00000b5bu));

        // 4. Cross-pass GMEM reuse (LOAD) matching direction -> preserves saved clear_depth_bits & emits 0x0b5b
        NmPm4PassEmitStats st_reuse{};
        auto vals_reuse = emit_gmem_single_tile_lrz(tr, 0u, NM_COMPARE_LESS, true, st_reuse);
        assert(st_reuse.gmem_emitted == 1u && st_reuse.sysmem_emitted == 0u);
        assert(contains_val(vals_reuse, 0x00000b5bu));

        // 5. Cross-pass GMEM reuse (LOAD) reversing direction (LESS -> GREATER) -> LRZ disabled & slot invalidated
        NmPm4PassEmitStats st_reuse_bad{};
        auto vals_reuse_bad = emit_gmem_single_tile_lrz(tr, 0u, NM_COMPARE_GREATER, true, st_reuse_bad);
        assert(st_reuse_bad.gmem_emitted == 1u && st_reuse_bad.sysmem_emitted == 0u);
        for (uint32_t x : vals_reuse_bad) {
            assert((x & kLrzBitEnable) == 0u);
        }
        for (uint32_t si = 0u; si < NM_PM4_LRZ_MAX_SLOTS; ++si) {
            assert(tr.slots[si].valid == 0u);
        }
    }

    // 2. Fresh single-tile GMEM: clear 0.0f + GREATER -> must emit 0x239f during draws
    {
        auto tr = make_tracker();
        NmPm4PassEmitStats st{};
        auto vals = emit_gmem_single_tile_lrz(tr, kClearZero, NM_COMPARE_GREATER, false, st);
        assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
        assert(contains_val(vals, 0x0000239fu));
    }

    // 3. Fresh single-tile GMEM: clear 1.0f + GREATER (mismatch) -> draws disable LRZ & invalidate tracker slot
    {
        auto tr = make_tracker();
        NmPm4PassEmitStats st{};
        auto vals = emit_gmem_single_tile_lrz(tr, kClearOne, NM_COMPARE_GREATER, false, st);
        assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
        assert(!contains_val(vals, 0x0000239fu));
        assert(!contains_val(vals, 0x00000b5bu));
        // Tracker slot must not remain valid after a mismatched non-reuse depth-writing pass.
        for (uint32_t si = 0u; si < NM_PM4_LRZ_MAX_SLOTS; ++si) {
            assert(tr.slots[si].valid == 0u);
        }
    }

    std::printf("PASS test_gmem_full_batch_lrz (GMEM clear 1+LESS=0xb5b, 0+GREATER=0x239f, mismatch, reuse)\n");
}

// A690 LPAC, based on NativeMetal's pm4_a740_test.cpp indirect dispatch fixture.
// Exercise explicit Metal bindings, inline direct/indirect VAs and segment restore.
static void test_compute_bindless(uint32_t blocks, bool split) {
    const std::vector<NmResourceDescriptor> resources = {
        make_res(1, NM_RES_SHADER_BINARY, 0x20000000, blocks * 128u, 1),
        make_res(2, NM_RES_BUFFER, 0x20010000, 4096, 1),
    };
    NmCommandRecord pipe{};
    pipe.opcode = NM_CMD_BIND_COMPUTE_PIPELINE;
    pipe.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
    pipe.resource_count = 1;
    pipe.inline_args[0] = resources[0].gpu_addr.va;
    pipe.inline_args[1] = 4;
    pipe.inline_args[2] = 4;
    pipe.inline_args[3] = 2;
    pipe.inline_args[4] = 1;
    NmCommandRecord bind{};
    bind.opcode = NM_CMD_SET_COMPUTE_BINDLESS;
    bind.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
    bind.inline_args[1] = 0x20020040u;
    NmCommandRecord direct{};
    direct.opcode = NM_CMD_DISPATCH_COMPUTE;
    direct.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
    direct.inline_args[0] = 1ull | (1ull << 32);
    direct.inline_args[1] = 1;
    direct.inline_args[2] = 8ull | (8ull << 32);
    direct.inline_args[3] = 1;
    direct.inline_args[4] = 0x20030040u;
    NmCommandRecord indirect{};
    indirect.opcode = NM_CMD_DISPATCH_COMPUTE_INDIRECT;
    indirect.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
    indirect.resource_start = 1;
    indirect.resource_count = 1;
    indirect.inline_args[0] = resources[1].gpu_addr.va;
    indirect.inline_args[1] = direct.inline_args[2];
    indirect.inline_args[2] = 1ull | (0xFCull << 32);
    indirect.inline_args[3] = 0x20040040u;

    std::vector<NmCommandRecord> cmds{pipe, bind};
    const unsigned pairs = split ? 16 : 1;
    for (unsigned i = 0; i < pairs; ++i) {
        cmds.push_back(direct);
        cmds.push_back(indirect);
    }
    auto blob = build_batch(1, cmds, resources, {});
    NmPm4EmitConfig cfg{};
    cfg.flags = NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;
    cfg.chip_id = 0x06090000u;
    cfg.max_dwords_per_ib = split ? 640 : 4096;
    NmPm4SegmentedResult out{};
    assert(nm_pm4_a740_emit_batch(blob.data(), blob.size(), 1, &cfg, &out) == NM_EMIT_OK);
    assert((out.segment_count > 1) == split);
    const auto writes = scan_reg_writes_words(out.words, out.word_count);
    unsigned bases = 0, updates = 0, invalidations = 0, lpac = 0, wg = 0, wa = 0;
    for (const auto &w : writes) {
        if (w.reg == 0xa9e8) ++bases; // SP_CS_BINDLESS_BASE[0]
        if (w.reg == 0xbb08 && w.val == 0x3e00) { // SP_UPDATE_CNTL.cs_bindless
            ++updates;
            assert(updates == bases);
            assert(invalidations + 1 == updates);
        }
        if (w.reg == 0xa9c0) {
            assert(w.val == 1);
            ++invalidations;
            assert(invalidations == updates);
        }
        if (w.reg == 0xb9d0 && w.val == 1) ++lpac;
        if (w.reg == 0xb997 && w.val == 0xfcfcfcfc) ++wg;
        if (w.reg == 0xab05 && w.val == blocks) ++wa;
    }
    assert(bases == 2 * pairs + out.segment_count);
    assert(invalidations == bases);
    assert(lpac == out.segment_count && wg == lpac);
    assert(wa == (blocks > 127 ? 2 * pairs : 0));
    std::printf("PASS compute blocks=%u segments=%u updates=%u invalidations=%u wa=%u\n",
                blocks, unsigned(out.segment_count), updates, invalidations, wa);
    nm_pm4_a740_result_free(&out);
}

void test_unaligned_linear_rows_a2d() {
    auto count_pkt7 = [](const uint32_t *words, uint32_t count, uint32_t opcode) {
        unsigned n = 0;
        for (uint32_t i = 0; i < count;) {
            const uint32_t hdr = words[i];
            const uint32_t type = hdr >> 28;
            if (type == 7u) {
                const uint32_t op = (hdr >> 16) & 0x7Fu;
                const uint32_t body = hdr & 0x7FFFu;
                if (op == opcode) ++n;
                i += 1u + body;
            } else if (type == 4u) {
                i += 1u + (hdr & 0x7Fu);
            } else {
                ++i;
            }
        }
        return n;
    };

    auto run_copy = [&](bool b2t, uint64_t buf_va, uint32_t buf_bpr,
                        uint64_t tex_va, uint32_t tex_bpr, uint32_t w, uint32_t h) {
        NmBufferTextureCopyPayload cp{};
        cp.buf_va = buf_va;
        cp.tex_va = tex_va;
        cp.buf_bytes_per_row = buf_bpr;
        cp.tex_bytes_per_row = tex_bpr;
        cp.tex_width = w;
        cp.tex_height = h;
        cp.copy_width = w;
        cp.copy_height = h;
        cp.pixel_format = NM_FMT_BGRA8_UNORM;
        cp.tex_layout = NM_LAYOUT_LINEAR;

        std::vector<uint8_t> payload(sizeof(cp));
        std::memcpy(payload.data(), &cp, sizeof(cp));

        std::vector<NmResourceDescriptor> resources{
            make_res(1, NM_RES_BUFFER, buf_va & ~0xFFFULL, 32ULL << 20, 1),
            make_res(2, NM_RES_TEXTURE_2D, tex_va & ~0xFFFULL, 32ULL << 20, 1,
                     NM_FMT_BGRA8_UNORM, w, h, tex_bpr, NM_LAYOUT_LINEAR),
        };
        NmCommandRecord cmd{};
        cmd.opcode = b2t ? NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE : NM_CMD_BLIT_COPY_TEXTURE_TO_BUFFER;
        cmd.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        cmd.resource_start = 0;
        cmd.resource_count = 2;
        cmd.payload_offset = 0;
        cmd.payload_bytes = static_cast<uint32_t>(payload.size());

        auto blob = build_batch(1, {cmd}, resources, payload);
        NmPm4EmitConfig cfg{};
        cfg.flags = NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        cfg.chip_id = 0x06090000u;
        cfg.max_dwords_per_ib = 4096;
        NmPm4SegmentedResult out{};
        assert(nm_pm4_a740_emit_batch(blob.data(), blob.size(), 1, &cfg, &out) == NM_EMIT_OK);
        return out;
    };

    // 1. 2808x1580 BGRA8 (11232 B/row -> 11232 & 63 == 32 -> phase=2, 2 interleaved A2D blits, 0 CP_MEMCPY).
    {
        auto out = run_copy(true, 0x20000000ULL, 11232u, 0x30000000ULL, 11264u, 2808u, 1580u);
        const unsigned blits = count_pkt7(out.words, out.word_count, 0x2Cu);     // CP_BLIT
        const unsigned cp_copies = count_pkt7(out.words, out.word_count, 0x75u); // CP_MEMCPY
        const unsigned m2m = count_pkt7(out.words, out.word_count, 0x73u);       // CP_MEM_TO_MEM
        assert(blits == 2u && cp_copies == 0u && m2m == 0u);
        unsigned pitch_checks = 0;
        for (const auto &wr : scan_reg_writes_words(out.words, out.word_count)) {
            assert(wr.reg != 0xB2D2u); // Never emit A7XX-only TPL1_A2D_BLT_CNTL on A690.
            if (wr.reg == 0xB4C2u || wr.reg == 0x8C18u) { // TPL1_A2D_SRC_TEXTURE_BASE_LO / RB_A2D_DEST_BUFFER_BASE_LO
                assert((wr.val & 63u) == 0u);
            }
            if (wr.reg == 0xB4C4u) { // TPL1_A2D_SRC_TEXTURE_PITCH (A6XX: (pitch >> 6) << 9)
                assert(wr.val == ((22464u >> 6) << 9));
                ++pitch_checks;
            }
            if (wr.reg == 0x8C1Au) { // RB_A2D_DEST_BUFFER_PITCH (units of 64 B: 11264*2 >> 6 = 352)
                assert(wr.val == (22528u >> 6));
                ++pitch_checks;
            }
        }
        assert(pitch_checks == 4u); // 2 blits * (src_pitch + dst_pitch)
        nm_pm4_a740_result_free(&out);
    }

    // 2. 101x20 BGRA8 T2B (404 B/row -> 404 & 63 == 20 -> lsb=4 -> phase=16 interleaved A2D blits).
    {
        auto out = run_copy(false, 0x20000004ULL, 404u, 0x30000000ULL, 448u, 101u, 20u);
        const unsigned blits = count_pkt7(out.words, out.word_count, 0x2Cu);
        const unsigned cp_copies = count_pkt7(out.words, out.word_count, 0x75u);
        assert(blits == 16u && cp_copies == 0u);
        nm_pm4_a740_result_free(&out);
    }

    // 3. Narrow 64B-pitch with 60B-unaligned base (sx=15, width=16 -> 124 B > 64 B -> groups bumped to 2).
    {
        auto out = run_copy(true, 0x2000003CULL, 64u, 0x30000000ULL, 64u, 16u, 12u);
        const unsigned blits = count_pkt7(out.words, out.word_count, 0x2Cu);
        const unsigned cp_copies = count_pkt7(out.words, out.word_count, 0x75u);
        assert(blits == 2u && cp_copies == 0u);
        nm_pm4_a740_result_free(&out);
    }

    // 4. Tiny copy <= 512 B (16x4 BGRA8 = 256 B) stays on CP path (0 A2D CP_BLIT).
    {
        auto out = run_copy(true, 0x20000004ULL, 64u, 0x30000000ULL, 64u, 16u, 4u);
        const unsigned blits = count_pkt7(out.words, out.word_count, 0x2Cu);
        assert(blits == 0u);
        nm_pm4_a740_result_free(&out);
    }

    // 5. Wide strip split (> 32 KiB/row: 9000 px = 36000 B/row -> 2 strips * 4 groups = 8 blits).
    {
        auto out = run_copy(true, 0x20000000ULL, 36000u, 0x30000000ULL, 36032u, 9000u, 8u);
        const unsigned blits = count_pkt7(out.words, out.word_count, 0x2Cu);
        const unsigned cp_copies = count_pkt7(out.words, out.word_count, 0x75u);
        // 36000 & 63 == 32 (phase=2), 36032 & 63 == 0 (phase=1) -> groups=2, 2 strips -> 4 blits
        assert(blits == 4u && cp_copies == 0u);
        nm_pm4_a740_result_free(&out);
    }

    // 6. Opt-out env NATIVE_METAL_DISABLE_A690_LINEAR_A2D=1 reverts to CP_MEMCPY.
    {
        setenv("NATIVE_METAL_DISABLE_A690_LINEAR_A2D", "1", 1);
        auto out = run_copy(true, 0x20000000ULL, 11232u, 0x30000000ULL, 11264u, 2808u, 16u);
        unsetenv("NATIVE_METAL_DISABLE_A690_LINEAR_A2D");
        const unsigned blits = count_pkt7(out.words, out.word_count, 0x2Cu);
        const unsigned cp_copies = count_pkt7(out.words, out.word_count, 0x75u);
        assert(blits == 0u && cp_copies > 0u);
        nm_pm4_a740_result_free(&out);
    }

    std::printf("PASS unaligned_linear_rows_a2d (B2T, T2B, narrow-unaligned, tiny-CP, wide-strip, opt-out)\n");
}

} // namespace


static unsigned count_pkt7_op(const uint32_t *words, uint32_t word_count, uint32_t op) {
    unsigned n = 0u;
    uint32_t i = 0u;
    while (i < word_count) {
        const uint32_t w = words[i];
        const uint32_t type = w >> 28u;
        if (type == 7u) {
            const uint32_t cnt = w & 0x7FFFu;
            const uint32_t pkt_op = (w >> 16u) & 0x7Fu;
            if (pkt_op == op) ++n;
            i += 1u + cnt;
        } else if (type == 4u) {
            const uint32_t cnt = w & 0x7Fu;
            i += 1u + cnt;
        } else {
            ++i;
        }
    }
    return n;
}

static void test_a690_msaa4x_gmem_resolve() {
    auto run_msaa = [](uint32_t sample_count, uint32_t emit_flags) {
        constexpr uint64_t as_gen = 91u;
        constexpr uint32_t W = 512u, H = 512u;
        std::vector<NmResourceDescriptor> ress = {
            make_res(1u, NM_RES_TEXTURE_2D, 0x0000000110000000ULL, W * H * 4u * sample_count, as_gen),
            make_res(2u, NM_RES_SHADER_BINARY, 0x0000000120000000ULL, 4096u, as_gen),
            make_res(3u, NM_RES_SHADER_BINARY, 0x0000000120004000ULL, 4096u, as_gen),
        };
        std::vector<uint8_t> pay;
        auto push_pod = [&](const auto &v) -> std::pair<uint32_t, uint32_t> {
            while (pay.size() % 8u != 0u) pay.push_back(0u);
            const uint32_t off = static_cast<uint32_t>(pay.size());
            const auto *b = reinterpret_cast<const uint8_t *>(&v);
            pay.insert(pay.end(), b, b + sizeof(v));
            return {off, static_cast<uint32_t>(sizeof(v))};
        };

        NmRenderPassBeginPayload rp{};
        rp.render_width = W;
        rp.render_height = H;
        rp.color_count = 1u;
        rp.has_depth_stencil = 1u;
        rp.sample_count = sample_count;
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.colors[0].va = ress[0].gpu_addr.va;
        rp.colors[0].stride_bytes = W * 4u * sample_count;
        rp.colors[0].size_bytes = W * H * 4u * sample_count;
        rp.colors[0].width = W;
        rp.colors[0].height = H;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = sample_count;

        rp.depth_stencil.va = 0ULL; // memoryless MSAA depth stays on-chip in 4 MiB GMEM
        rp.depth_stencil.stride_bytes = W * 4u * sample_count;
        rp.depth_stencil.size_bytes = W * H * 4u * sample_count;
        rp.depth_stencil.width = W;
        rp.depth_stencil.height = H;
        rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout = NM_LAYOUT_LINEAR;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
        rp.depth_stencil.store_action = NM_STORE_ACTION_DONT_CARE;
        rp.depth_stencil.sample_count = sample_count;
        rp.depth_stencil.clear_value[0] = kClearOne;
        auto [rp_off, rp_sz] = push_pod(rp);

        NmRenderPipelinePayload pso{};
        pso.vs_va = ress[1].gpu_addr.va;
        pso.fs_va = ress[2].gpu_addr.va;
        pso.vs_instrlen = 1u;
        pso.fs_instrlen = 1u;
        pso.vs_constlen_vec4s = 4u;
        pso.fs_constlen_vec4s = 4u;
        pso.vs_full_regs = 4u;
        pso.fs_full_regs = 4u;
        pso.vpc_stride = 4u;
        pso.pos_loc = 0u;
        pso.psize_loc = 255u;
        pso.vs_out_count = 1u;
        pso.vfd_vertex_regid = 0xFCu;
        pso.vfd_instance_regid = 0xFCu;
        pso.ps_ij_persp_pixel_regid = 0xFCu;
        pso.ps_output_regid = 0u;
        pso.color_write_mask = 0xFu;
        pso.sample_count = sample_count;
        pso.mrt0_format = NM_FMT_BGRA8_UNORM;
        auto [pso_off, pso_sz] = push_pod(pso);

        std::vector<NmCommandRecord> cmds;
        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bp.pass_id = 1u;
        bp.resource_start = 0u;
        bp.resource_count = 1u;
        bp.payload_offset = rp_off;
        bp.payload_bytes = rp_sz;
        bp.inline_args[0] = 1u;
        bp.inline_args[1] = 1u;
        cmds.push_back(bp);

        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bind.pass_id = 1u;
        bind.resource_start = 1u;
        bind.resource_count = 2u;
        bind.payload_offset = pso_off;
        bind.payload_bytes = pso_sz;
        cmds.push_back(bind);

        NmCommandRecord drw{};
        drw.opcode = NM_CMD_DRAW_PRIMITIVES;
        drw.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        drw.pass_id = 1u;
        drw.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        drw.inline_args[1] = (3ULL << 32u);
        drw.inline_args[2] = 1ULL;
        cmds.push_back(drw);

        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        ep.pass_id = 1u;
        ep.inline_args[0] = 1u;
        cmds.push_back(ep);

        auto blob = build_batch(as_gen, cmds, ress, pay);

        NmPm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u;
        cfg.max_bo_refs_per_ib = 256u;
        cfg.max_relocs_per_ib = 1024u;
        cfg.max_segments = 128u;
        cfg.chip_id = 0x06090000u;
        cfg.flags = NM_PM4_EMIT_FLAG_NO_RELOC_TABLES | emit_flags;

        nm_pm4_a740_reset_pass_emit_stats();
        NmPm4SegmentedResult res{};
        const NmEmitStatus est = nm_pm4_a740_emit_batch(blob.data(), blob.size(), as_gen, &cfg, &res);
        assert(est == NM_EMIT_OK);
        NmPm4PassEmitStats st{};
        nm_pm4_a740_get_pass_emit_stats(&st);
        assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
        assert(nm_pm4_a740_get_msaa_gmem_emitted() == 1u);
        nm_pm4_a740_result_free(&res);
    };

    run_msaa(2u, 0u);
    run_msaa(4u, 0u);
    run_msaa(4u, NM_PM4_EMIT_FLAG_PREFER_GMEM_1X);
    std::printf("PASS test_a690_msaa4x_gmem_resolve (MSAA 2x/4x GMEM, default & M9)\n");
}

static void test_a690_indirect_draw_gmem() {
    auto run_indirect = [](bool indexed) {
        constexpr uint64_t as_gen = 92u;
        constexpr uint32_t W = 512u, H = 512u;
        std::vector<NmResourceDescriptor> ress = {
            make_res(1u, NM_RES_TEXTURE_2D, 0x0000000110000000ULL, W * H * 4u, as_gen),
            make_res(2u, NM_RES_TEXTURE_2D, 0x0000000111000000ULL, W * H * 4u, as_gen),
            make_res(3u, NM_RES_SHADER_BINARY, 0x0000000120000000ULL, 4096u, as_gen),
            make_res(4u, NM_RES_SHADER_BINARY, 0x0000000120004000ULL, 4096u, as_gen),
            make_res(5u, NM_RES_BUFFER, 0x0000000130000000ULL, 4096u, as_gen),
            make_res(6u, NM_RES_BUFFER, 0x0000000130004000ULL, 4096u, as_gen),
        };
        std::vector<uint8_t> pay;
        auto push_pod = [&](const auto &v) -> std::pair<uint32_t, uint32_t> {
            while (pay.size() % 8u != 0u) pay.push_back(0u);
            const uint32_t off = static_cast<uint32_t>(pay.size());
            const auto *b = reinterpret_cast<const uint8_t *>(&v);
            pay.insert(pay.end(), b, b + sizeof(v));
            return {off, static_cast<uint32_t>(sizeof(v))};
        };

        NmRenderPassBeginPayload rp{};
        rp.render_width = W;
        rp.render_height = H;
        rp.color_count = 1u;
        rp.has_depth_stencil = 1u;
        rp.sample_count = 1u;
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.colors[0].va = ress[0].gpu_addr.va;
        rp.colors[0].stride_bytes = W * 4u;
        rp.colors[0].size_bytes = W * H * 4u;
        rp.colors[0].width = W;
        rp.colors[0].height = H;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;

        rp.depth_stencil.va = ress[1].gpu_addr.va;
        rp.depth_stencil.stride_bytes = W * 4u;
        rp.depth_stencil.size_bytes = W * H * 4u;
        rp.depth_stencil.width = W;
        rp.depth_stencil.height = H;
        rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout = NM_LAYOUT_LINEAR;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
        rp.depth_stencil.store_action = NM_STORE_ACTION_DONT_CARE;
        rp.depth_stencil.sample_count = 1u;
        rp.depth_stencil.clear_value[0] = kClearOne;
        auto [rp_off, rp_sz] = push_pod(rp);

        NmRenderPipelinePayload pso{};
        pso.vs_va = ress[2].gpu_addr.va;
        pso.fs_va = ress[3].gpu_addr.va;
        pso.vs_instrlen = 1u;
        pso.fs_instrlen = 1u;
        pso.vs_constlen_vec4s = 4u;
        pso.fs_constlen_vec4s = 4u;
        pso.vs_full_regs = 4u;
        pso.fs_full_regs = 4u;
        pso.vpc_stride = 4u;
        pso.pos_loc = 0u;
        pso.psize_loc = 255u;
        pso.vs_out_count = 1u;
        pso.vfd_vertex_regid = 0xFCu;
        pso.vfd_instance_regid = 0xFCu;
        pso.ps_ij_persp_pixel_regid = 0xFCu;
        pso.ps_output_regid = 0u;
        pso.color_write_mask = 0xFu;
        pso.sample_count = 1u;
        pso.mrt0_format = NM_FMT_BGRA8_UNORM;
        auto [pso_off, pso_sz] = push_pod(pso);

        std::vector<NmCommandRecord> cmds;
        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bp.pass_id = 1u;
        bp.resource_start = 0u;
        bp.resource_count = 2u;
        bp.payload_offset = rp_off;
        bp.payload_bytes = rp_sz;
        bp.inline_args[0] = 1u;
        bp.inline_args[1] = 1u;
        cmds.push_back(bp);

        NmCommandRecord bind{};
        bind.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        bind.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bind.pass_id = 1u;
        bind.resource_start = 2u;
        bind.resource_count = 2u;
        bind.payload_offset = pso_off;
        bind.payload_bytes = pso_sz;
        cmds.push_back(bind);

        NmCommandRecord drw{};
        drw.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        drw.pass_id = 1u;
        if (!indexed) {
            drw.opcode = NM_CMD_DRAW_PRIMITIVES_INDIRECT;
            drw.resource_start = 4u;
            drw.resource_count = 1u;
            drw.inline_args[0] = ress[4].gpu_addr.va;
            drw.inline_args[1] = uint64_t(NM_PRIM_TRIANGLE_LIST) | (1ULL << 32u);
            drw.inline_args[2] = 16ULL;
        } else {
            drw.opcode = NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT;
            drw.resource_start = 4u;
            drw.resource_count = 2u;
            drw.inline_args[0] = ress[5].gpu_addr.va;
            drw.inline_args[1] = ress[4].gpu_addr.va;
            drw.inline_args[2] = uint64_t(NM_PRIM_TRIANGLE_LIST) | (uint64_t(NM_INDEX_TYPE_UINT32) << 32u);
            drw.inline_args[3] = 1024ULL | (1ULL << 32u);
            drw.inline_args[4] = 20ULL;
        }
        cmds.push_back(drw);

        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        ep.pass_id = 1u;
        ep.inline_args[0] = 1u;
        cmds.push_back(ep);

        auto blob = build_batch(as_gen, cmds, ress, pay);

        NmPm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u;
        cfg.max_bo_refs_per_ib = 256u;
        cfg.max_relocs_per_ib = 1024u;
        cfg.max_segments = 128u;
        cfg.chip_id = 0x06090000u;
        cfg.flags = NM_PM4_EMIT_FLAG_NO_RELOC_TABLES | NM_PM4_EMIT_FLAG_PREFER_GMEM_1X;

        nm_pm4_a740_reset_pass_emit_stats();
        NmPm4SegmentedResult res{};
        const NmEmitStatus est = nm_pm4_a740_emit_batch(blob.data(), blob.size(), as_gen, &cfg, &res);
        assert(est == NM_EMIT_OK);
        NmPm4PassEmitStats st{};
        nm_pm4_a740_get_pass_emit_stats(&st);
        assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
        assert(count_pkt7_op(res.words, res.word_count, 0x13u) >= 1u); // CP_WAIT_FOR_ME in IB1
        assert(count_pkt7_op(res.words, res.word_count, 0x2Au) >= 1u); // CP_DRAW_INDIRECT_MULTI
        nm_pm4_a740_result_free(&res);
    };

    run_indirect(false);
    run_indirect(true);
    std::printf("PASS test_a690_indirect_draw_gmem (non-indexed & indexed indirect draw in 4 MiB GMEM)\n");
}


static void test_a690_mismatched_offset_copybuf_a2d() {
    auto run_copy_buf = [](uint64_t src_va, uint64_t dst_va, uint64_t bytes) {
        constexpr uint64_t as_gen = 93u;
        const std::vector<NmResourceDescriptor> ress = {
            make_res(1u, NM_RES_BUFFER, src_va & ~4095ULL, bytes + 4096u, as_gen),
            make_res(2u, NM_RES_BUFFER, dst_va & ~4095ULL, bytes + 4096u, as_gen),
        };
        NmCommandRecord c{};
        c.opcode = NM_CMD_BLIT_COPY_BUFFER;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.resource_start = 0u;
        c.resource_count = 2u;
        c.inline_args[0] = src_va;
        c.inline_args[1] = dst_va;
        c.inline_args[2] = bytes;
        auto blob = build_batch(as_gen, {c}, ress, {});
        NmPm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u;
        cfg.max_bo_refs_per_ib = 64u;
        cfg.max_relocs_per_ib = 256u;
        cfg.max_segments = 16u;
        cfg.chip_id = 0x06090000u;
        cfg.flags = NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        NmPm4SegmentedResult out{};
        assert(nm_pm4_a740_emit_batch(blob.data(), blob.size(), as_gen, &cfg, &out) == NM_EMIT_OK);
        return out;
    };

    // Disjoint 4B-aligned buffers with mismatched mod-64 offsets (4 vs 60) -> A2D CP_BLIT (0x2C), no CP_MEMCPY (0x75)
    {
        auto out = run_copy_buf(0x20000004ULL, 0x3000003CULL, 65548ULL);
        assert(count_pkt7_op(out.words, out.word_count, 0x2Cu) >= 2u);
        assert(count_pkt7_op(out.words, out.word_count, 0x75u) == 0u);
        nm_pm4_a740_result_free(&out);
    }
    // Opt-out via NATIVE_METAL_DISABLE_A690_LINEAR_A2D=1 -> reverts to CP_MEMCPY
    {
        setenv("NATIVE_METAL_DISABLE_A690_LINEAR_A2D", "1", 1);
        auto out = run_copy_buf(0x20000004ULL, 0x3000003CULL, 65548ULL);
        unsetenv("NATIVE_METAL_DISABLE_A690_LINEAR_A2D");
        assert(count_pkt7_op(out.words, out.word_count, 0x2Cu) == 0u);
        assert(count_pkt7_op(out.words, out.word_count, 0x75u) >= 1u);
        nm_pm4_a740_result_free(&out);
    }
    std::printf("PASS test_a690_mismatched_offset_copybuf_a2d (A2D interleaved CopyBuf + opt-out)\n");
}

static void test_wave4_packets() {
    constexpr uint64_t gen = 94, va = 0x20000000;
    const auto bo = make_res(1, NM_RES_BUFFER, va, 4096, gen);
    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 65536;
    cfg.max_bo_refs_per_ib = 64;
    cfg.max_relocs_per_ib = 256;
    cfg.max_segments = 16;
    cfg.chip_id = 0x06090000;
    cfg.flags = NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;
    NmCommandRecord cmd{};
    cmd.resource_count = 1;
    cmd.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
    NmPm4SegmentedResult out{};
    auto emit = [&]() {
        auto bytes = build_batch(gen, {cmd}, {bo}, {});
        return nm_pm4_a740_emit_batch(bytes.data(), bytes.size(), gen, &cfg, &out);
    };
    cmd.opcode = NM_CMD_BLIT_FILL_BUFFER;
    cmd.inline_args[0] = va;
    cmd.inline_args[1] = 256;
    cmd.inline_args[2] = 0xbabababa;
    assert(emit() == NM_EMIT_OK);
    assert(count_pkt7_op(out.words, out.word_count, 0x2c) == 1);
    nm_pm4_a740_result_free(&out);
    cmd.inline_args[0] += 4;
    assert(emit() == NM_EMIT_OK);
    assert(!count_pkt7_op(out.words, out.word_count, 0x2c));
    nm_pm4_a740_result_free(&out);
    cmd.opcode = NM_CMD_WRITE_TIMESTAMP;
    cmd.inline_args[1] = cmd.inline_args[2] = 0;
    assert(emit() == NM_EMIT_ERR_INVALID_ALIGNMENT);
    nm_pm4_a740_result_free(&out);
    cmd.inline_args[0] = va + 8;
    assert(emit() == NM_EMIT_OK);
    assert(count_pkt7_op(out.words, out.word_count, 0x3e) == 1);
    bool found = false;
    for (size_t i = 2; i + 3 < out.word_count; ++i) {
        auto op = [&](size_t j) { return (out.words[j] >> 16) & 127; };
        if (op(i) == 0x3e && (out.words[i+1] & 0x3ffff) == 0x980 &&
            out.words[i+2] == va + 8 && out.words[i+3] == 0)
            found = op(i-2) == 0x26 && op(i-1) == 0x13;
    }
    assert(found);
    nm_pm4_a740_result_free(&out);
    std::puts("PASS A690 ordered timestamps + aligned fills");
}

int main() {
    test_wave4_packets();
    test_fc_cap_512_boundary();
    test_clear_depth_direction_guard();
    test_gmem_full_batch_lrz();
    test_compute_bindless(127, false);
    test_compute_bindless(128, false);
    test_compute_bindless(264, true);
    test_unaligned_linear_rows_a2d();
    test_a690_mismatched_offset_copybuf_a2d();
    test_a690_msaa4x_gmem_resolve();
    test_a690_indirect_draw_gmem();
    std::printf("ALL A690 PM4 TESTS PASSED!\n");
    return 0;
}
