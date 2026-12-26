#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""
Offline builder and independent Mesa-XML/a690_protect validator for NativeMetal pm4-a690.

Stages read-only upstream `.local/refs/NativeMetal-latest/cpp/pm4-a740/` into
`.build/pm4_a690/staged/`, applies deterministic verified A690 (A6XX_GEN4, 0x06090000,
SYSMEM-first) transformations backed by `gpu/pm4_a690/a690_compat.hpp`, builds
`.build/pm4_a690/libpm4_a690.a`, runs ASan/UBSan C ABI host tests (`tests/pm4_a690_host.cpp`),
and validates EVERY emitted DWORD against pinned Mesa `a6xx.xml`, `adreno_pm4.xml`, and
Linux SC8280XP `a6xx_catalog.c::a690_protect_regs`.

NEVER modifies `.local/refs/`, kernel sources, p5, or `.build/build/adreno-metal-plugin-macos27/`.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import os
import re
import shutil
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

from paths import ROOT, upstream_repo

UPSTREAM_NM = upstream_repo("NativeMetal-latest")
UPSTREAM_PM4 = UPSTREAM_NM / "cpp/pm4-a740"
UPSTREAM_SCHEMA = UPSTREAM_NM / "schema/include"
COMPAT_DIR = ROOT / "gpu/pm4_a690"
TEST_SRC = ROOT / "tests/pm4_a690_host.cpp"
MESA_XML_DIR = ROOT / ".build/.cache/mesa-work/src/freedreno/registers/adreno"
LINUX_CATALOG = upstream_repo("gaokun3-linux") / "drivers/gpu/drm/msm/adreno/a6xx_catalog.c"

PM4_SOURCES = [
    "descriptors_a740.cpp",
    "ib_writer.cpp",
    "sysmem_3d.cpp",
    "gmem_a740.cpp",
    "ubwc_a740.cpp",
    "emitter.cpp",
]


def must_replace(text: str, old: str, new: str, label: str, count: int = 1) -> str:
    found = text.count(old)
    if found != count:
        raise RuntimeError(
            f"[pm4-a690] patch anchor mismatch for '{label}': expected {count}, found {found}"
        )
    return text.replace(old, new)


def load_a7xx_only_pack_macros(pack_hdr: Path) -> set[str]:
    """Return every Mesa a6xx-pack.xml.h macro whose template rejects A6XX (`invalid variant`)."""
    hdr = pack_hdr.read_text(encoding="utf-8")

    def extract_if_conds(body: str) -> list[str]:
        out: list[str] = []
        idx = 0
        while True:
            m = re.search(r"\bif\s*\(", body[idx:])
            if not m:
                break
            p = idx + m.end() - 1
            depth = 0
            for j in range(p, len(body)):
                if body[j] == "(":
                    depth += 1
                elif body[j] == ")":
                    depth -= 1
                    if depth == 0:
                        c = body[p + 1 : j]
                        if "CHIP" in c:
                            out.append(c)
                        idx = j + 1
                        break
            else:
                break
        return out

    a7_only: set[str] = set()
    for blk in hdr.split("template <chip CHIP>")[1:]:
        m = re.search(r"struct fd_reg_pair\s+(__[A-Z0-9_]+)\s*\(", blk[:250])
        if not m:
            continue
        fn = m.group(1)[2:]
        end = blk.find("\n}")
        body = blk[:end] if end != -1 else blk[:2500]
        if "invalid variant" not in body:
            continue
        ok = False
        for c in extract_if_conds(body):
            c2 = re.sub(r"\bCHIP\b", "6", c)
            c2 = re.sub(r"\bA5XX\b", "5", c2)
            c2 = re.sub(r"\bA6XX\b", "6", c2)
            c2 = re.sub(r"\bA7XX\b", "7", c2)
            c2 = re.sub(r"\bA8XX\b", "8", c2)
            c2 = c2.replace("&&", " and ").replace("||", " or ")
            if eval(c2):
                ok = True
                break
        if not ok:
            a7_only.add(fn)
    return a7_only


def replace_a7xx_tokens(text: str, a7_only_macros: set[str]) -> tuple[str, int, int]:
    """Replace Mesa chip tag `A7XX` -> `A6XX` except on A7XX-only pack macros (which IbWriter remaps/drops)."""
    kept = 0
    replaced = 0
    # Match `IDENT(\s*A7XX\b` or `__IDENT<\s*A7XX\s*>` so we can preserve A7XX on A7XX-only macros.
    call_pat = re.compile(r"\b(__)?([A-Z0-9_]+)(\s*(?:\(\s*|<\s*))(A7XX)\b")

    def _call_sub(m: re.Match[str]) -> str:
        nonlocal kept, replaced
        prefix, name, sep, _ = m.groups()
        if name in a7_only_macros:
            kept += 1
            return m.group(0)
        replaced += 1
        return f"{prefix or ''}{name}{sep}A6XX"

    text = call_pat.sub(_call_sub, text)
    # Catch any remaining standalone A7XX tokens (e.g. multi-line `MACRO(\n    A7XX,` or comments/types).
    # First handle multi-line `IDENT(\n ... A7XX` where IDENT is A7XX-only.
    multiline_pat = re.compile(r"\b(__)?([A-Z0-9_]+)(\s*\(\s*\n\s*)(A7XX)\b")
    text = multiline_pat.sub(_call_sub, text)

    # Finally replace remaining `\bA7XX\b` only where not preceded by an A7XX-only macro call.
    # Use a temporary sentinel for preserved A7XX calls.
    sentinel = "__NM_KEEP_A7XX_SENTINEL__"
    def _protect(m: re.Match[str]) -> str:
        prefix, name, sep, _ = m.groups()
        if name in a7_only_macros:
            return f"{prefix or ''}{name}{sep}{sentinel}"
        return m.group(0)

    text = re.sub(r"\b(__)?([A-Z0-9_]+)(\s*(?:\(\s*|<\s*))(A7XX)\b", _protect, text)
    text, rem = re.subn(r"\bA7XX\b", "A6XX", text)
    replaced += rem
    text = text.replace(sentinel, "A7XX")
    return text, replaced, kept


def stage_and_patch(stage_dir: Path) -> None:
    if not UPSTREAM_PM4.is_dir():
        raise FileNotFoundError(f"Missing read-only upstream: {UPSTREAM_PM4}")
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    shutil.copytree(UPSTREAM_PM4 / "include", stage_dir / "include")
    shutil.copytree(UPSTREAM_PM4 / "src", stage_dir / "src")
    shutil.copytree(UPSTREAM_PM4 / "third_party", stage_dir / "third_party")

    # 1. Replace Mesa chip tag A7XX -> A6XX across headers and sources so all 26 offset-shifted
    #    registers (SP_CS_NDRANGE_0, SP_CS_WGE_CNTL, SP_UPDATE_CNTL, SP_WINDOW_OFFSET,
    #    SP_GFX_BINDLESS_BASE, TPL1_A2D_SRC_TEXTURE_*, SP_A2D_OUTPUT_INFO, SP_*_CONST_CONFIG,
    #    SP_REG_PROG_ID_*, SP_LB_PARAM_LIMIT, SP_PS_WAVE_CNTL, VPC/PC_RAST_STREAM_CNTL, etc.)
    #    automatically pack to exact A6XX hardware offsets and bit layouts.
    pack_hdr = stage_dir / "third_party/mesa-registers/generated/a6xx-pack.xml.h"
    a7_only_macros = load_a7xx_only_pack_macros(pack_hdr)
    total_subs = 0
    total_kept = 0
    for p in list((stage_dir / "include/pm4_a740").glob("*")) + list((stage_dir / "src").glob("*.cpp")):
        if p.is_file():
            raw = p.read_text(encoding="utf-8")
            updated, n, k = replace_a7xx_tokens(raw, a7_only_macros)
            if n or k:
                p.write_text(updated, encoding="utf-8")
                total_subs += n
                total_kept += k
    if total_subs < 200:
        raise RuntimeError(f"Unexpectedly low A7XX->A6XX substitution count: {total_subs}")

    # 2. Patch `include/pm4_a740/ib_writer.hpp`
    ib_hpp_path = stage_dir / "include/pm4_a740/ib_writer.hpp"
    ib_hpp = ib_hpp_path.read_text(encoding="utf-8")

    ib_hpp = must_replace(
        ib_hpp,
        '#include "pm4_a740/mesa_a740_regs.hpp"\n',
        '#include "pm4_a740/mesa_a740_regs.hpp"\n#include "a690_compat.hpp"\n',
        "ib_writer.hpp include a690_compat",
    )

    ib_hpp = must_replace(
        ib_hpp,
        "    uint32_t chip_id = NM_ADRENO740_CHIP_ID;\n",
        "    uint32_t chip_id = nm::pm4::a690::kChipIdA690;\n",
        "ib_writer.hpp default chip_id",
    )

    # Disable A750 paths unconditionally on A690 build and reserve headroom for 4-dword A6XX TS events.
    ib_hpp = must_replace(
        ib_hpp,
        "    [[nodiscard]] bool is_a750() const { return limits_.chip_id == NM_ADRENO750_CHIP_ID; }\n",
        "    [[nodiscard]] bool is_a750() const { return false; }\n"
        "    [[nodiscard]] uint64_t a690_event_scratch_va() const {\n"
        "        const uint64_t g = nm::pm4::a690::g_event_scratch_va.load(std::memory_order_relaxed);\n"
        "        if (g != 0ULL) return g;\n"
        "        if (limits_.lrz_scratch_va != 0ULL) return limits_.lrz_scratch_va;\n"
        "        if (limits_.oq_scratch_va != 0ULL) return limits_.oq_scratch_va;\n"
        "        if (limits_.vsc_bo_va != 0ULL) return limits_.vsc_bo_va;\n"
        "        return nm::pm4::a690::kDefaultOfflineEventScratchVa;\n"
        "    }\n"
        "    NmEmitStatus emit_a690_ccu_for_cache_cntl(uint32_t a7xx_cache_cntl_val);\n"
        "    void set_a690_rb_render_flag_mrts(uint8_t mask) { a690_rb_render_flag_mrts_ = mask; }\n"
        "    [[nodiscard]] uint8_t a690_rb_render_flag_mrts() const { return a690_rb_render_flag_mrts_; }\n",
        "ib_writer.hpp is_a750 + a690 helpers",
    )

    ib_hpp = must_replace(
        ib_hpp,
        "    bool ccu_cntl_emitted_ = false;\n",
        "    bool ccu_cntl_emitted_ = false;\n"
        "    uint8_t a690_ccu_mode_ = 0u; // 0=unknown, 1=sysmem, 2=gmem\n"
        "    uint8_t a690_rb_render_flag_mrts_ = 0u;\n",
        "ib_writer.hpp a690 ccu/ubwc state fields",
    )

    ib_hpp = must_replace(
        ib_hpp,
        "    static constexpr uint32_t kPostBarrierReserveDwordsA740 = 24;\n",
        "    static constexpr uint32_t kPostBarrierReserveDwordsA740 = 64;\n",
        "ib_writer.hpp post barrier reserve",
    )
    ib_hpp = must_replace(
        ib_hpp,
        "    static constexpr uint32_t kIb1PreambleDwordsA740 = 338;\n",
        "    static constexpr uint32_t kIb1PreambleDwordsA740 = 384;\n",
        "ib_writer.hpp preamble reserve",
    )

    # Route emit_pkt4, emit_reg32, emit_reg64 through A690 filter/remap/HLSQ-mirror.
    old_pkt4_reg32_reg64 = """    NM_PM4_ALWAYS_INLINE NmEmitStatus emit_pkt4(uint32_t reg, const uint32_t *values, uint32_t count) {
        // pm4_pkt4_hdr takes uint16_t reg offset; reject reg > 0xFFFFu instead of silently truncating.
        if (__builtin_expect(reg == 0 || reg > 0xFFFFu || count == 0 || count >= 0x7Fu || !values, 0)) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        break_sds_coalesce();
        const NmEmitStatus st = claim_ib1_words(1u + count);
        if (__builtin_expect(st != NM_EMIT_OK, 0)) return st;
        const size_t need = batch_.words.size() + 1u + static_cast<size_t>(count);
        if (__builtin_expect(need > batch_.words.capacity(), 0)) {
            grow_words_slow(need);
        }
        batch_.words.push_back(pm4_pkt4_hdr(static_cast<uint16_t>(reg), static_cast<uint16_t>(count)));
        batch_.words.insert(batch_.words.end(), values, values + count);
        return NM_EMIT_OK;
    }
    NM_PM4_ALWAYS_INLINE NmEmitStatus emit_reg32(struct fd_reg_pair reg) {
        if (__builtin_expect(reg.reg == 0 || reg.reg > 0xFFFFu, 0)) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        break_sds_coalesce();
        const NmEmitStatus st = claim_ib1_words(2u);
        if (__builtin_expect(st != NM_EMIT_OK, 0)) return st;
        const size_t need = batch_.words.size() + 2u;
        if (__builtin_expect(need > batch_.words.capacity(), 0)) {
            grow_words_slow(need);
        }
        batch_.words.push_back(pm4_pkt4_hdr(static_cast<uint16_t>(reg.reg), 1u));
        batch_.words.push_back(static_cast<uint32_t>(reg.value & 0xFFFFFFFFu));
        return NM_EMIT_OK;
    }
    NM_PM4_ALWAYS_INLINE NmEmitStatus emit_reg64(struct fd_reg_pair reg_lo, uint64_t value) {
        if (__builtin_expect(reg_lo.reg == 0 || reg_lo.reg > 0xFFFFu, 0)) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        break_sds_coalesce();
        const uint64_t combined = value | reg_lo.value;
        const NmEmitStatus st = claim_ib1_words(3u);
        if (__builtin_expect(st != NM_EMIT_OK, 0)) return st;
        const size_t need = batch_.words.size() + 3u;
        if (__builtin_expect(need > batch_.words.capacity(), 0)) {
            grow_words_slow(need);
        }
        batch_.words.push_back(pm4_pkt4_hdr(static_cast<uint16_t>(reg_lo.reg), 2u));
        batch_.words.push_back(static_cast<uint32_t>(combined & 0xFFFFFFFFu));
        batch_.words.push_back(static_cast<uint32_t>((combined >> 32) & 0xFFFFFFFFu));
        return NM_EMIT_OK;
    }"""

    new_pkt4_reg32_reg64 = """    NM_PM4_ALWAYS_INLINE NmEmitStatus emit_pkt4_raw_a690(uint32_t reg, const uint32_t *values, uint32_t count) {
        if (__builtin_expect(reg == 0 || reg > 0xFFFFu || count == 0 || count >= 0x7Fu || !values, 0)) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        break_sds_coalesce();
        const NmEmitStatus st = claim_ib1_words(1u + count);
        if (__builtin_expect(st != NM_EMIT_OK, 0)) return st;
        const size_t need = batch_.words.size() + 1u + static_cast<size_t>(count);
        if (__builtin_expect(need > batch_.words.capacity(), 0)) {
            grow_words_slow(need);
        }
        batch_.words.push_back(pm4_pkt4_hdr(static_cast<uint16_t>(reg), static_cast<uint16_t>(count)));
        batch_.words.insert(batch_.words.end(), values, values + count);
        return NM_EMIT_OK;
    }
    NM_PM4_ALWAYS_INLINE NmEmitStatus emit_pkt4(uint32_t reg, const uint32_t *values, uint32_t count) {
        if (__builtin_expect(reg == 0 || reg > 0xFFFFu || count == 0 || count >= 0x7Fu || !values, 0)) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        bool simple = true;
        for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t r = reg + i;
            if (r == nm::pm4::a690::kRegA7xxRbCcuCacheCntl ||
                r == nm::pm4::a690::kRegA6xxRbRenderCntl ||
                nm::pm4::a690::should_drop_reg(r) ||
                nm::pm4::a690::bindless_hlsq_mirror(r) != 0u) {
                simple = false;
                break;
            }
        }
        if (__builtin_expect(simple, 1)) {
            return emit_pkt4_raw_a690(reg, values, count);
        }
        uint32_t i = 0u;
        while (i < count) {
            const uint32_t r = reg + i;
            if (r == nm::pm4::a690::kRegA7xxRbCcuCacheCntl) {
                const NmEmitStatus st = emit_a690_ccu_for_cache_cntl(values[i]);
                if (st != NM_EMIT_OK) return st;
                ++i;
                continue;
            }
            if (r == nm::pm4::a690::kRegA6xxRbRenderCntl) {
                const uint32_t pv = nm::pm4::a690::patch_rb_render_cntl(values[i], a690_rb_render_flag_mrts_);
                const NmEmitStatus st = emit_pkt4_raw_a690(r, &pv, 1u);
                if (st != NM_EMIT_OK) return st;
                ++i;
                continue;
            }
            if (nm::pm4::a690::should_drop_reg(r)) {
                ++i;
                continue;
            }
            const uint32_t mirror = nm::pm4::a690::bindless_hlsq_mirror(r);
            if (mirror != 0u) {
                NmEmitStatus st = emit_pkt4_raw_a690(r, &values[i], 1u);
                if (st != NM_EMIT_OK) return st;
                st = emit_pkt4_raw_a690(mirror, &values[i], 1u);
                if (st != NM_EMIT_OK) return st;
                ++i;
                continue;
            }
            uint32_t run = 1u;
            while (i + run < count) {
                const uint32_t nr = reg + i + run;
                if (nr == nm::pm4::a690::kRegA7xxRbCcuCacheCntl ||
                    nr == nm::pm4::a690::kRegA6xxRbRenderCntl ||
                    nm::pm4::a690::should_drop_reg(nr) ||
                    nm::pm4::a690::bindless_hlsq_mirror(nr) != 0u) {
                    break;
                }
                ++run;
            }
            const NmEmitStatus st = emit_pkt4_raw_a690(r, &values[i], run);
            if (st != NM_EMIT_OK) return st;
            i += run;
        }
        return NM_EMIT_OK;
    }
    NM_PM4_ALWAYS_INLINE NmEmitStatus emit_reg32(struct fd_reg_pair reg) {
        if (__builtin_expect(reg.reg == 0 || reg.reg > 0xFFFFu, 0)) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        if (__builtin_expect(reg.reg == nm::pm4::a690::kRegA7xxRbCcuCacheCntl, 0)) {
            return emit_a690_ccu_for_cache_cntl(static_cast<uint32_t>(reg.value & 0xFFFFFFFFu));
        }
        if (__builtin_expect(nm::pm4::a690::should_drop_reg(reg.reg), 0)) {
            return NM_EMIT_OK;
        }
        uint32_t v = static_cast<uint32_t>(reg.value & 0xFFFFFFFFu);
        if (__builtin_expect(reg.reg == nm::pm4::a690::kRegA6xxRbRenderCntl, 0)) {
            v = nm::pm4::a690::patch_rb_render_cntl(v, a690_rb_render_flag_mrts_);
        }
        NmEmitStatus st = emit_pkt4_raw_a690(reg.reg, &v, 1u);
        if (st != NM_EMIT_OK) return st;
        const uint32_t mirror = nm::pm4::a690::bindless_hlsq_mirror(reg.reg);
        if (__builtin_expect(mirror != 0u, 0)) {
            st = emit_pkt4_raw_a690(mirror, &v, 1u);
        }
        return st;
    }
    NM_PM4_ALWAYS_INLINE NmEmitStatus emit_reg64(struct fd_reg_pair reg_lo, uint64_t value) {
        if (__builtin_expect(reg_lo.reg == 0 || reg_lo.reg > 0xFFFFu, 0)) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        if (__builtin_expect(nm::pm4::a690::should_drop_reg(reg_lo.reg) ||
                             nm::pm4::a690::should_drop_reg(reg_lo.reg + 1u), 0)) {
            return NM_EMIT_OK;
        }
        const uint64_t combined = value | reg_lo.value;
        const uint32_t pair[2] = {
            static_cast<uint32_t>(combined & 0xFFFFFFFFu),
            static_cast<uint32_t>((combined >> 32) & 0xFFFFFFFFu),
        };
        NmEmitStatus st = emit_pkt4_raw_a690(reg_lo.reg, pair, 2u);
        if (st != NM_EMIT_OK) return st;
        const uint32_t mirror = nm::pm4::a690::bindless_hlsq_mirror(reg_lo.reg);
        if (__builtin_expect(mirror != 0u, 0)) {
            st = emit_pkt4_raw_a690(mirror, pair, 2u);
        }
        return st;
    }"""

    ib_hpp = must_replace(ib_hpp, old_pkt4_reg32_reg64, new_pkt4_reg32_reg64, "ib_writer.hpp pkt4/reg32/reg64")

    # Route emit_pkt7: drop A7XX-only opcodes and translate CP_EVENT_WRITE7 -> A6XX CP_EVENT_WRITE.
    old_pkt7_emit = """        const NmEmitStatus st = claim_ib1_words(1u + count);
        if (__builtin_expect(st != NM_EMIT_OK, 0)) return st;
        const size_t need = batch_.words.size() + 1u + static_cast<size_t>(count);
        if (__builtin_expect(need > batch_.words.capacity(), 0)) {
            grow_words_slow(need);
        }
        batch_.words.push_back(pm4_pkt7_hdr(static_cast<uint8_t>(opcode), static_cast<uint16_t>(count)));
        if (count > 0u) batch_.words.insert(batch_.words.end(), payload, payload + count);
        last_pkt_was_wfi_ = (opcode == CP_WAIT_FOR_IDLE && count == 0u);
        return NM_EMIT_OK;"""

    new_pkt7_emit = """        if (__builtin_expect(nm::pm4::a690::should_drop_pkt7(static_cast<uint32_t>(opcode)), 0)) {
            return NM_EMIT_OK;
        }
        uint32_t emit_count = count;
        const uint32_t *emit_payload = payload;
        nm::pm4::a690::TranslatedEvent tev{};
        if (opcode == CP_EVENT_WRITE7) {
            tev = nm::pm4::a690::translate_event_write7(payload, count, a690_event_scratch_va());
            if (!tev.emit) {
                return NM_EMIT_OK;
            }
            emit_count = tev.count;
            emit_payload = tev.words;
        }
        const NmEmitStatus st = claim_ib1_words(1u + emit_count);
        if (__builtin_expect(st != NM_EMIT_OK, 0)) return st;
        const size_t need = batch_.words.size() + 1u + static_cast<size_t>(emit_count);
        if (__builtin_expect(need > batch_.words.capacity(), 0)) {
            grow_words_slow(need);
        }
        batch_.words.push_back(pm4_pkt7_hdr(static_cast<uint8_t>(opcode), static_cast<uint16_t>(emit_count)));
        if (emit_count > 0u) batch_.words.insert(batch_.words.end(), emit_payload, emit_payload + emit_count);
        last_pkt_was_wfi_ = (opcode == CP_WAIT_FOR_IDLE && emit_count == 0u);
        return NM_EMIT_OK;"""

    ib_hpp = must_replace(ib_hpp, old_pkt7_emit, new_pkt7_emit, "ib_writer.hpp emit_pkt7 translation")
    ib_hpp_path.write_text(ib_hpp, encoding="utf-8")

    # 3. Patch `src/ib_writer.cpp`
    ib_cpp_path = stage_dir / "src/ib_writer.cpp"
    ib_cpp = ib_cpp_path.read_text(encoding="utf-8")

    # Cap bindless restore loops at 5 slots (A6XX hardware limit) and mask SP_UPDATE_CNTL to 0x1Fu.
    ib_cpp = must_replace(
        ib_cpp,
        "            for (uint32_t s = 0; s < 8u; ++s) {\n"
        "                if (compute_state_.bindless_va[s] != 0ULL) {",
        "            for (uint32_t s = 0; s < nm::pm4::a690::kMaxBindlessSlots; ++s) {\n"
        "                if (compute_state_.bindless_va[s] != 0ULL) {",
        "ib_writer.cpp cs bindless restore cap 5",
    )
    ib_cpp = must_replace(
        ib_cpp,
        "        for (uint32_t s = 0; s < 8u; ++s) {\n"
        "            if (gfx_bindless_va_[s] != 0ULL) {",
        "        for (uint32_t s = 0; s < nm::pm4::a690::kMaxBindlessSlots; ++s) {\n"
        "            if (gfx_bindless_va_[s] != 0ULL) {",
        "ib_writer.cpp gfx bindless restore cap 5",
    )

    # Patch emit_context_reg_bunch to filter A7XX-only/protected regs, route A6XX non-context regs
    # (such as SP_WINDOW_OFFSET 0xb4d1) to PKT4, mirror bindless regs to HLSQ, and handle 0x88e5 -> 0x8e07.
    old_crb = """NmEmitStatus IbWriter::emit_context_reg_bunch(const std::pair<uint32_t, uint32_t> *reg_vals, size_t count) {
    if (!reg_vals || count == 0 || count * 2 > 0x3FFFu) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    if (!segment_open_ || batch_.segments.empty()) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const uint32_t total_dwords = 1u + static_cast<uint32_t>(count * 2u);
    auto &seg = batch_.segments.back();
    if (segment_bo_dwords(static_cast<uint64_t>(seg.word_count) + total_dwords,
                          current_segment_ib2_dwords_) > limits_.max_dwords_per_ib) {
        return NM_EMIT_ERR_OUT_OF_CAPACITY;
    }
    for (size_t i = 0; i < count; ++i) {
        const uint32_t reg = reg_vals[i].first;
        // A6xx/A7xx CP_CONTEXT_REG_BUNCH strictly forbids non-context & A2D registers:
        // hardware context register banks are exclusively 0x8000..0xBFFF with bit 10 (0x0400) == 0.
        if (reg < 0x8000u || reg >= 0xC000u || (reg & 0x0400u) != 0u) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
    }
    const uint32_t hdr = pm4_pkt7_hdr(static_cast<uint8_t>(CP_CONTEXT_REG_BUNCH),
                                      static_cast<uint16_t>(count * 2u));
    break_sds_coalesce();
    const size_t base = batch_.words.size();
    batch_.words.resize(base + total_dwords);
    uint32_t *dst = batch_.words.data() + base;
    *dst++ = hdr;
    for (size_t i = 0; i < count; ++i) {
        *dst++ = reg_vals[i].first;
        *dst++ = reg_vals[i].second;
    }
    seg.word_count += total_dwords;
    last_pkt_was_wfi_ = false;
    return NM_EMIT_OK;
}"""

    new_crb = """NmEmitStatus IbWriter::emit_a690_ccu_for_cache_cntl(uint32_t a7xx_cache_cntl_val) {
    const bool want_gmem = nm::pm4::a690::ccu_cache_cntl_is_gmem(a7xx_cache_cntl_val);
    const uint8_t target_mode = want_gmem ? 2u : 1u;
    if (a690_ccu_mode_ == target_mode) {
        return NM_EMIT_OK;
    }
    NmEmitStatus st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
    if (st != NM_EMIT_OK) return st;
    const uint32_t ccu_val = want_gmem ? nm::pm4::a690::kGmemCcuCntl : nm::pm4::a690::kSysmemCcuCntl;
    st = emit_pkt4_raw_a690(nm::pm4::a690::kRegA6xxRbCcuCntl, &ccu_val, 1u);
    if (st != NM_EMIT_OK) return st;
    a690_ccu_mode_ = target_mode;
    ccu_cntl_emitted_ = true;
    return NM_EMIT_OK;
}

NmEmitStatus IbWriter::emit_context_reg_bunch(const std::pair<uint32_t, uint32_t> *reg_vals, size_t count) {
    if (!reg_vals || count == 0 || count * 2 > 0x3FFFu) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    if (!segment_open_ || batch_.segments.empty()) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    std::pair<uint32_t, uint32_t> stack_ctx[256];
    std::vector<std::pair<uint32_t, uint32_t>> heap_ctx;
    std::pair<uint32_t, uint32_t> *ctx_buf = stack_ctx;
    if (count > 256u) {
        heap_ctx.resize(count);
        ctx_buf = heap_ctx.data();
    }
    size_t ctx_n = 0u;
    std::pair<uint32_t, uint32_t> stack_pkt4[64];
    std::vector<std::pair<uint32_t, uint32_t>> heap_pkt4;
    size_t pkt4_n = 0u;
    bool need_a690_ccu = false;
    uint32_t a690_ccu_raw_val = 0u;

    auto push_pkt4 = [&](uint32_t r, uint32_t v) {
        if (pkt4_n < 64u) {
            stack_pkt4[pkt4_n++] = {r, v};
        } else {
            if (heap_pkt4.empty()) heap_pkt4.assign(stack_pkt4, stack_pkt4 + 64u);
            heap_pkt4.emplace_back(r, v);
            ++pkt4_n;
        }
    };

    for (size_t i = 0; i < count; ++i) {
        const uint32_t reg = reg_vals[i].first;
        uint32_t val = reg_vals[i].second;
        if (reg == nm::pm4::a690::kRegA7xxRbCcuCacheCntl) {
            need_a690_ccu = true;
            a690_ccu_raw_val = val;
            continue;
        }
        if (nm::pm4::a690::should_drop_reg(reg)) {
            continue;
        }
        if (reg == nm::pm4::a690::kRegA6xxRbRenderCntl) {
            val = nm::pm4::a690::patch_rb_render_cntl(val, a690_rb_render_flag_mrts_);
        }
        // On A6XX some shifted registers (e.g. SP_WINDOW_OFFSET 0xb4d1) sit in non-context banks
        // (bit 10 set); route those cleanly to Type-4 PKT4 rather than failing CP_CONTEXT_REG_BUNCH.
        if (reg < 0x8000u || reg >= 0xC000u || (reg & 0x0400u) != 0u) {
            push_pkt4(reg, val);
            continue;
        }
        ctx_buf[ctx_n++] = {reg, val};
        const uint32_t mirror = nm::pm4::a690::bindless_hlsq_mirror(reg);
        if (mirror != 0u) {
            push_pkt4(mirror, val);
        }
    }

    if (ctx_n > 0u) {
        const uint32_t total_dwords = 1u + static_cast<uint32_t>(ctx_n * 2u);
        auto &seg = batch_.segments.back();
        if (segment_bo_dwords(static_cast<uint64_t>(seg.word_count) + total_dwords,
                              current_segment_ib2_dwords_) > limits_.max_dwords_per_ib) {
            return NM_EMIT_ERR_OUT_OF_CAPACITY;
        }
        const uint32_t hdr = pm4_pkt7_hdr(static_cast<uint8_t>(CP_CONTEXT_REG_BUNCH),
                                          static_cast<uint16_t>(ctx_n * 2u));
        break_sds_coalesce();
        const size_t base = batch_.words.size();
        batch_.words.resize(base + total_dwords);
        uint32_t *dst = batch_.words.data() + base;
        *dst++ = hdr;
        for (size_t i = 0; i < ctx_n; ++i) {
            *dst++ = ctx_buf[i].first;
            *dst++ = ctx_buf[i].second;
        }
        seg.word_count += total_dwords;
        last_pkt_was_wfi_ = false;
    }

    const std::pair<uint32_t, uint32_t> *p4 = heap_pkt4.empty() ? stack_pkt4 : heap_pkt4.data();
    for (size_t i = 0; i < pkt4_n; ++i) {
        const NmEmitStatus st = emit_pkt4_raw_a690(p4[i].first, &p4[i].second, 1u);
        if (st != NM_EMIT_OK) return st;
    }
    if (need_a690_ccu) {
        const NmEmitStatus st = emit_a690_ccu_for_cache_cntl(a690_ccu_raw_val);
        if (st != NM_EMIT_OK) return st;
    }
    return NM_EMIT_OK;
}"""

    ib_cpp = must_replace(ib_cpp, old_crb, new_crb, "ib_writer.cpp emit_context_reg_bunch")
    ib_cpp = must_replace(
        ib_cpp,
        "    ccu_cntl_emitted_ = false;\n",
        "    ccu_cntl_emitted_ = false;\n"
        "    a690_ccu_mode_ = 0u;\n"
        "    a690_rb_render_flag_mrts_ = 0u;\n",
        "ib_writer.cpp reset a690_ccu_mode_ on reset/begin_segment",
        count=2,
    )

    # Replace emit_a740_3d_init body with clean A690 static init (zero A7XX regs, zero protected regs).
    init_start_anchor = "    const bool fast_prologue =\n"
    init_end_anchor = "    hw_3d_init_emitted_ = true;\n    ccu_cntl_emitted_ = true;\n    return NM_EMIT_OK;\n}"
    s_idx = ib_cpp.find(init_start_anchor)
    e_idx = ib_cpp.find(init_end_anchor, s_idx)
    if s_idx < 0 or e_idx < 0:
        raise RuntimeError("Could not locate emit_a740_3d_init body in ib_writer.cpp")

    a690_init_body = """    // Adreno 690 (A6XX_GEN4, 0x06090000) clean IB1 prologue & static 3D initialization.
    // Every register is verified unprotected against Linux a6xx_catalog.c::a690_protect_regs
    // and valid in pinned Mesa a6xx.xml (A6XX).
    (void)&fast_static_init_disabled;
    (void)&a750_concurrent_bin_enabled;
    NmEmitStatus st = emit_ev7(CCU_INVALIDATE_COLOR);
    if (st != NM_EMIT_OK) return st;
    st = emit_ev7(CCU_INVALIDATE_DEPTH);
    if (st != NM_EMIT_OK) return st;
    st = emit_ev7(LRZ_FLUSH_INVALIDATE);
    if (st != NM_EMIT_OK) return st;
    st = emit_ev7(CACHE_INVALIDATE7);
    if (st != NM_EMIT_OK) return st;
    st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
    if (st != NM_EMIT_OK) return st;

    dirty_domains_ = 0u;
    ccu_color_multi_mrt_or_layered_ = false;
    seg_had_cp_reg_to_mem_ = false;
    seg_had_lrz_flush_ = false;
    barrier_color_ccu_invalidated_ = true;
    barrier_depth_ccu_invalidated_ = true;
    barrier_ccu_invalidated_ = true;
    barrier_uche_invalidated_ = true;
    barrier_cche_invalidated_ = true;
    barrier_wfi_done_ = true;

    if (present_only_) {
        return NM_EMIT_OK;
    }

    st = emit_reg32(SP_UPDATE_CNTL(
        A6XX,
        .vs_state = true,
        .hs_state = true,
        .ds_state = true,
        .gs_state = true,
        .fs_state = true,
        .cs_state = true,
        .cs_uav = true,
        .gfx_uav = true,
        .cs_shared_const = true,
        .gfx_shared_const = true,
        .cs_bindless = 0x1Fu,
        .gfx_bindless = 0x1Fu,
    ));
    if (st != NM_EMIT_OK) return st;
    st = emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
    if (st != NM_EMIT_OK) return st;

    // Pinned Mesa FD690 unprotected static restore registers + SYSMEM RB_CCU_CNTL (0x8e07).
    for (const auto &rv : nm::pm4::a690::kA690RestoreRegs) {
        st = emit_pkt4_raw_a690(rv.reg, &rv.val, 1u);
        if (st != NM_EMIT_OK) return st;
    }
    const uint32_t ccu_val = nm::pm4::a690::kSysmemCcuCntl;
    st = emit_pkt4_raw_a690(nm::pm4::a690::kRegA6xxRbCcuCntl, &ccu_val, 1u);
    if (st != NM_EMIT_OK) return st;

    // A690 static pipeline/mode defaults (strictly A6XX-valid, zero CP-protected registers).
    const struct fd_reg_pair static_a690[] = {
        A6XX_SP_MODE_CNTL(.constant_demotion_enable = true, .isammode = ISAMMODE_GL),
        A6XX_VFD_MODE_CNTL(.vertex = true, .instance = true),
        A6XX_VFD_RENDER_MODE(.render_mode = RENDERING_PASS),
        TPL1_MODE_CNTL(
            A6XX,
            .isammode = ISAMMODE_GL,
            .texcoordroundmode = COORD_TRUNCATE,
            .arraycoordroundmode = COORD_TRUNCATE,
            .nearestmipsnap = CLAMP_ROUND_TRUNCATE,
            .destdatatypeoverride = true,
        ),
        A6XX_TPL1_PS_ROTATION_CNTL(.dword = 0u),
        A6XX_TPL1_PS_SWIZZLE_CNTL(.dword = 0u),
        A6XX_RB_MODE_CNTL(.dword = 0x00000010u),
        GRAS_MODE_CNTL(A6XX, .dword = 0x2u),
        A6XX_RB_ALPHA_TEST_CNTL(.dword = 0u),
        GRAS_SU_CONSERVATIVE_RAS_CNTL(A6XX, .dword = 0u),
        GRAS_SU_VS_SIV_CNTL(A6XX, .dword = 0u),
        GRAS_CL_VS_CLIP_CULL_DISTANCE(A6XX, .dword = 0u),
        VPC_REPLACE_MODE_CNTL(A6XX, .dword = 0u),
        VPC_ROTATION_CNTL(A6XX, .dword = 0u),
        VPC_SO_OVERRIDE(A6XX, .disable = true),
        VPC_SO_CNTL(A6XX, .dword = 0u),
        VPC_SO_MAPPING_WPTR(A6XX, .dword = 0u),
        VPC_RAST_STREAM_CNTL(A6XX, .dword = 0u),
        PC_CNTL(A6XX, .dword = 0u),
        PC_DS_PARAM(A6XX, .dword = 0u),
        PC_PS_CNTL(A6XX, .dword = 0u),
        SP_HS_CONST_CONFIG(A6XX, .dword = 0u),
        SP_DS_CONST_CONFIG(A6XX, .dword = 0u),
        SP_GS_CONST_CONFIG(A6XX, .dword = 0u),
        A6XX_RB_PS_OUTPUT_CNTL(.dword = 0u),
        A6XX_SP_PS_CNTL_0(.dword = 0u),
        SP_VS_CONST_CONFIG(A6XX, .constlen = 8u, .enabled = true),
        A6XX_RB_DEPTH_BOUND_MIN(.dword = 0u),
        A6XX_RB_DEPTH_BOUND_MAX(.dword = 0u),
        GRAS_SU_POLY_OFFSET_SCALE(A6XX, .dword = 0u),
        GRAS_SU_POLY_OFFSET_OFFSET(A6XX, .dword = 0u),
        GRAS_SU_POLY_OFFSET_OFFSET_CLAMP(A6XX, .dword = 0u),
    };
    for (const auto &r : static_a690) {
        st = emit_reg32(r);
        if (st != NM_EMIT_OK) return st;
    }
    const uint32_t hlsq_shared_zero = 0u;
    st = emit_pkt4_raw_a690(0xbb11u, &hlsq_shared_zero, 1u); // HLSQ_SHARED_CONSTS
    if (st != NM_EMIT_OK) return st;

    for (uint32_t i = 0; i < 32u; ++i) {
        st = emit_reg32(A6XX_VFD_VERTEX_BUFFER_SIZE(i, .dword = 0u));
        if (st != NM_EMIT_OK) return st;
    }

    const uint32_t dis_ds[3] = {
        static_cast<uint32_t>(CP_SET_DRAW_STATE__0(0, .count = 0, .disable_all_groups = true, .group_id = 0).value),
        0u,
        0u,
    };
    st = emit_pkt7(CP_SET_DRAW_STATE, dis_ds, 3);
    if (st != NM_EMIT_OK) return st;

    const uint32_t skip_ib2_off = 0u;
    st = emit_pkt7(CP_SKIP_IB2_ENABLE_GLOBAL, &skip_ib2_off, 1);
    if (st != NM_EMIT_OK) return st;
    st = emit_pkt7(CP_SKIP_IB2_ENABLE_LOCAL, &skip_ib2_off, 1);
    if (st != NM_EMIT_OK) return st;

    const uint32_t vis_override_on = 1u;
    st = emit_pkt7(CP_SET_VISIBILITY_OVERRIDE, &vis_override_on, 1);
    if (st != NM_EMIT_OK) return st;

    concurrent_bin_active_ = false;
    hw_3d_init_emitted_ = true;
    ccu_cntl_emitted_ = true;
    a690_ccu_mode_ = 1u;
    return NM_EMIT_OK;
}"""

    ib_cpp = ib_cpp[:s_idx] + a690_init_body + ib_cpp[e_idx + len(init_end_anchor) :]

    # Export A690 scratch VA setter/getter from ib_writer.cpp.
    ib_cpp += """
extern "C" {
void nm_pm4_a690_set_event_scratch_va(uint64_t scratch_va) {
    nm::pm4::a690::g_event_scratch_va.store(scratch_va, std::memory_order_relaxed);
}
uint64_t nm_pm4_a690_get_event_scratch_va(void) {
    return nm::pm4::a690::g_event_scratch_va.load(std::memory_order_relaxed);
}
}
"""
    ib_cpp = must_replace(
        ib_cpp,
        "st = emit_reg32(SP_UPDATE_CNTL(A6XX, .cs_bindless = 0xFFu));",
        "st = emit_reg32(SP_UPDATE_CNTL(A6XX, .cs_bindless = 0x1Fu));",
        "ib_writer.cpp cs_bindless 5-bit mask",
    )
    ib_cpp = must_replace(
        ib_cpp,
        "st = emit_reg32(SP_UPDATE_CNTL(A6XX, .gfx_bindless = 0xFFu));",
        "st = emit_reg32(SP_UPDATE_CNTL(A6XX, .gfx_bindless = 0x1Fu));",
        "ib_writer.cpp gfx_bindless 5-bit mask",
    )
    ib_cpp_path.write_text(ib_cpp, encoding="utf-8")

    # 4. Patch `src/sysmem_3d.cpp`: enforce 5 bindless slots max on A690.
    sys3d_path = stage_dir / "src/sysmem_3d.cpp"
    sys3d = sys3d_path.read_text(encoding="utf-8")
    sys3d = must_replace(
        sys3d,
        "    if (slot >= 8 || bindless_va == 0 || (bindless_va & 0x3Fu) != 0) {\n"
        "        return NM_EMIT_ERR_INVALID_ALIGNMENT;\n"
        "    }\n"
        "    const auto bl = __SP_GFX_BINDLESS_BASE_DESCRIPTOR<A6XX>(",
        "    if (slot >= nm::pm4::a690::kMaxBindlessSlots || bindless_va == 0 || (bindless_va & 0x3Fu) != 0) {\n"
        "        return NM_EMIT_ERR_INVALID_ALIGNMENT;\n"
        "    }\n"
        "    const auto bl = __SP_GFX_BINDLESS_BASE_DESCRIPTOR<A6XX>(",
        "sysmem_3d.cpp gfx bindless cap 5",
    )
    sys3d = must_replace(
        sys3d,
        "    if (slot >= 8 || bindless_va == 0 || (bindless_va & 0x3Fu) != 0) {\n"
        "        return NM_EMIT_ERR_INVALID_ALIGNMENT;\n"
        "    }\n"
        "    const auto bl = __SP_CS_BINDLESS_BASE_DESCRIPTOR<A6XX>(",
        "    if (slot >= nm::pm4::a690::kMaxBindlessSlots || bindless_va == 0 || (bindless_va & 0x3Fu) != 0) {\n"
        "        return NM_EMIT_ERR_INVALID_ALIGNMENT;\n"
        "    }\n"
        "    const auto bl = __SP_CS_BINDLESS_BASE_DESCRIPTOR<A6XX>(",
        "sysmem_3d.cpp cs bindless cap 5",
    )
    sys3d = must_replace(
        sys3d,
        "    const uint32_t eff_mask = (sBindlessUpdAll || slot_mask == 0u) ? 0xFFu : static_cast<uint32_t>(slot_mask);",
        "    const uint32_t eff_mask = (sBindlessUpdAll || slot_mask == 0u) ? 0x1Fu : (static_cast<uint32_t>(slot_mask) & 0x1Fu);",
        "sysmem_3d.cpp gfx_bindless 5-bit mask",
    )
    sys3d = must_replace(
        sys3d,
        "    return writer.emit_reg32(SP_UPDATE_CNTL(A6XX, .cs_bindless = 0xFFu));",
        "    return writer.emit_reg32(SP_UPDATE_CNTL(A6XX, .cs_bindless = 0x1Fu));",
        "sysmem_3d.cpp cs_bindless 5-bit mask",
    )
    # Track active UBWC4 color attachments in IbWriter so A6XX RB_RENDER_CNTL (0x8801)
    # sets FLAG_MRTS [23:16] & CCUSINGLECACHELINESIZE(2) [5:3] across pass begin + PSO binds.
    sys3d = must_replace(
        sys3d,
        "    const auto rb_render = RB_RENDER_CNTL(\n"
        "        A6XX,\n"
        "        .fs_disable = false,\n"
        "        .raster_mode = TYPE_TILED,\n"
        "        .raster_direction = LR_TB,\n"
        "    );",
        "    uint8_t a690_flag_mrts = 0u;\n"
        "    for (uint32_t i = 0; i < pl.color_count && i < 8u; ++i) {\n"
        "        if (color_is_ubwc[i]) a690_flag_mrts |= static_cast<uint8_t>(1u << i);\n"
        "    }\n"
        "    writer.set_a690_rb_render_flag_mrts(a690_flag_mrts);\n"
        "    const auto rb_render = RB_RENDER_CNTL(\n"
        "        A6XX,\n"
        "        .fs_disable = false,\n"
        "        .raster_mode = TYPE_TILED,\n"
        "        .raster_direction = LR_TB,\n"
        "    );",
        "sysmem_3d.cpp set A690 RB_RENDER_CNTL FLAG_MRTS",
    )
    sys3d_path.write_text(sys3d, encoding="utf-8")

    # 4b. Patch `src/gmem_a740.cpp`: exact A690 4 MiB GMEM geometry (64x32 align, 1024x1024 max,
    #     0x3E0000 usable below 128 KiB color CCU), gmem_base=0, A6XX RB_CCU_CNTL via 0x88e5 hook,
    #     RB_RENDER_CNTL FLAG_MRTS tracking, and A6XX PKT4 VSC base registers.
    gmem_path = stage_dir / "src/gmem_a740.cpp"
    gmem = gmem_path.read_text(encoding="utf-8")
    gmem = must_replace(
        gmem,
        "    const uint64_t gmem_va = NM_ADRENO740_GMEM_BASE + static_cast<uint64_t>(gmem_offset);",
        "    const uint64_t gmem_va = nm::pm4::a690::kA690GmemBase + static_cast<uint64_t>(gmem_offset);",
        "gmem_a740.cpp A690 gmem_base=0",
    )
    gmem = must_replace(
        gmem,
        "    uint32_t tile_align_w = NM_A740_TILE_ALIGN_W;\n"
        "    uint32_t block_align_shift = 3u;\n"
        "    if (min_cpp == 1u && (tile_align_w % 64u) != 0u) {\n"
        "        tile_align_w *= 2u;\n"
        "        block_align_shift -= 1u;\n"
        "    }\n"
        "    const uint32_t tile_align_h = NM_A740_TILE_ALIGN_H;\n"
        "    const uint32_t gmem_align = (1u << block_align_shift) * tile_align_w * tile_align_h;\n"
        "    const uint32_t usable_gmem_bytes =\n"
        "        (chip_id == NM_ADRENO750_CHIP_ID) ? NM_A750_GMEM_USABLE_BYTES : NM_A740_GMEM_USABLE_BYTES;",
        "    const bool is_a690 = (chip_id == nm::pm4::a690::kChipIdA690);\n"
        "    uint32_t tile_align_w = is_a690 ? nm::pm4::a690::kA690TileAlignW : NM_A740_TILE_ALIGN_W;\n"
        "    uint32_t block_align_shift = 3u;\n"
        "    if (min_cpp == 1u && (tile_align_w % 64u) != 0u) {\n"
        "        tile_align_w *= 2u;\n"
        "        block_align_shift -= 1u;\n"
        "    }\n"
        "    const uint32_t tile_align_h = is_a690 ? nm::pm4::a690::kA690TileAlignH : NM_A740_TILE_ALIGN_H;\n"
        "    const uint32_t gmem_align = (1u << block_align_shift) * tile_align_w * tile_align_h;\n"
        "    const uint32_t usable_gmem_bytes = is_a690\n"
        "        ? nm::pm4::a690::kA690GmemUsableBytes\n"
        "        : ((chip_id == NM_ADRENO750_CHIP_ID) ? NM_A750_GMEM_USABLE_BYTES : NM_A740_GMEM_USABLE_BYTES);",
        "gmem_a740.cpp A690 4MiB GMEM align & usable bytes",
    )
    gmem = must_replace(
        gmem,
        "    const uint32_t max_w =\n"
        "        (std::min(NM_A740_TILE_MAX_W, align_up_u32(rp->render_width, tile_align_w)) / tile_align_w) *\n"
        "        tile_align_w;\n"
        "    const uint32_t max_h =\n"
        "        (std::min(NM_A740_TILE_MAX_H, align_up_u32(rp->render_height, tile_align_h)) / tile_align_h) *\n"
        "        tile_align_h;",
        "    const uint32_t hw_tile_max_w = is_a690 ? nm::pm4::a690::kA690TileMaxW : NM_A740_TILE_MAX_W;\n"
        "    const uint32_t hw_tile_max_h = is_a690 ? nm::pm4::a690::kA690TileMaxH : NM_A740_TILE_MAX_H;\n"
        "    const uint32_t max_w =\n"
        "        (std::min(hw_tile_max_w, align_up_u32(rp->render_width, tile_align_w)) / tile_align_w) *\n"
        "        tile_align_w;\n"
        "    const uint32_t max_h =\n"
        "        (std::min(hw_tile_max_h, align_up_u32(rp->render_height, tile_align_h)) / tile_align_h) *\n"
        "        tile_align_h;",
        "gmem_a740.cpp A690 1024x1024 tile max",
    )
    # Remove A7XX-only RB_CCU_CNTL(A7XX, .concurrent_resolve_mode...) block in emit_gmem_pass_preamble:
    # A690 programs RB_CCU_CNTL (0x8e07) cleanly when RB_CCU_CACHE_CNTL (0x88e5) is intercepted.
    gmem = must_replace(
        gmem,
        "    if (!skip_ccu_setup) {\n"
        "        if (!writer.ccu_cntl_emitted()) {\n"
        "            const auto ccu_cntl = RB_CCU_CNTL(\n"
        "                A6XX,\n"
        "                .concurrent_resolve_mode = CONCURRENT_RESOLVE_MODE_2,\n"
        "                .concurrent_unresolve_mode = CONCURRENT_UNRESOLVE_MODE_FULL,\n"
        "            );\n"
        "            // A6XX RB_CCU_CNTL (0x8e07) is a non-context static reg requiring WFI + PKT4, NEVER CRB\n"
        "            // (Mesa tu_cmd_buffer.cc:2169-2189, golden sub1.txt:500, #214.1).\n"
        "            st = writer.emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            st = writer.emit_reg32(ccu_cntl);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            writer.mark_ccu_cntl_emitted();\n"
        "        }\n",
        "    if (!skip_ccu_setup) {\n"
        "        // On A690, RB_CCU_CNTL (0x8e07) is programmed via RB_CCU_CACHE_CNTL (0x88e5) translation\n"
        "        // to exact A6XX kGmemCcuCntl (0xF0400200) with mandatory WFI.\n",
        "gmem_a740.cpp skip A7XX RB_CCU_CNTL in preamble",
    )
    gmem = must_replace(
        gmem,
        "    const auto rb_render = RB_RENDER_CNTL(\n"
        "        A6XX,\n"
        "        .fs_disable = false,\n"
        "        .raster_mode = TYPE_TILED,\n"
        "        .raster_direction = LR_TB,\n"
        "    );",
        "    uint8_t a690_flag_mrts = 0u;\n"
        "    for (uint32_t i = 0; i < rp.color_count && i < 8u; ++i) {\n"
        "        if (rp.colors[i].pixel_format != NM_FMT_NONE && rp.colors[i].layout == NM_LAYOUT_UBWC_4) {\n"
        "            a690_flag_mrts |= static_cast<uint8_t>(1u << i);\n"
        "        }\n"
        "    }\n"
        "    writer.set_a690_rb_render_flag_mrts(a690_flag_mrts);\n"
        "    const auto rb_render = RB_RENDER_CNTL(\n"
        "        A6XX,\n"
        "        .fs_disable = false,\n"
        "        .raster_mode = TYPE_TILED,\n"
        "        .raster_direction = LR_TB,\n"
        "    );",
        "gmem_a740.cpp set A690 RB_RENDER_CNTL FLAG_MRTS",
    )
    # Mesa tu_cmd_buffer.cc:292-298: A6XX programs VSC bases via PKT4 (0x0c03, 0x0c30, 0x0c34),
    # not A7XX CP_SET_PSEUDO_REG.
    gmem = must_replace(
        gmem,
        "    const uint32_t pseudo_pkt[9] = {\n"
        "        A6XX_CP_SET_PSEUDO_REG__0_PSEUDO_REG(VSC_PIPE_DATA_DRAW_BASE),\n"
        "        static_cast<uint32_t>(draw_base & 0xFFFFFFFFu),\n"
        "        static_cast<uint32_t>((draw_base >> 32u) & 0xFFFFFFFFu),\n"
        "        A6XX_CP_SET_PSEUDO_REG__0_PSEUDO_REG(VSC_SIZE_BASE),\n"
        "        static_cast<uint32_t>(size_base & 0xFFFFFFFFu),\n"
        "        static_cast<uint32_t>((size_base >> 32u) & 0xFFFFFFFFu),\n"
        "        A6XX_CP_SET_PSEUDO_REG__0_PSEUDO_REG(VSC_PIPE_DATA_PRIM_BASE),\n"
        "        static_cast<uint32_t>(prim_base & 0xFFFFFFFFu),\n"
        "        static_cast<uint32_t>((prim_base >> 32u) & 0xFFFFFFFFu),\n"
        "    };\n"
        "    return writer.emit_pkt7(CP_SET_PSEUDO_REG, pseudo_pkt, 9);",
        "    NmEmitStatus st = writer.emit_reg64(pack_A6XX_VSC_SIZE_BASE({.qword = 0u}), size_base);\n"
        "    if (st != NM_EMIT_OK) return st;\n"
        "    st = writer.emit_reg64(pack_A6XX_VSC_PIPE_DATA_PRIM_BASE({.qword = 0u}), prim_base);\n"
        "    if (st != NM_EMIT_OK) return st;\n"
        "    return writer.emit_reg64(pack_A6XX_VSC_PIPE_DATA_DRAW_BASE({.qword = 0u}), draw_base);",
        "gmem_a740.cpp A6XX PKT4 VSC bases",
    )
    gmem = must_replace(
        gmem,
        "NmEmitStatus emit_gmem_pass_epilogue(IbWriter &writer) {\n",
        "NmEmitStatus emit_gmem_pass_epilogue(IbWriter &writer) {\n"
        "    writer.set_a690_rb_render_flag_mrts(0u);\n",
        "gmem_a740.cpp clear FLAG_MRTS on epilogue",
    )
    gmem_path.write_text(gmem, encoding="utf-8")

    # 5. Patch `src/emitter.cpp`: SYSMEM-first for A690, disable A740 cs_instrlen_wa, default chip_id A690.
    em_path = stage_dir / "src/emitter.cpp"
    em = em_path.read_text(encoding="utf-8")

    em = must_replace(
        em,
        "std::atomic<int> g_a740_3d_sysmem_1x_override{-1};\n"
        "std::atomic<int> g_a740_prefer_sysmem_1x_override{-1};\n",
        "std::atomic<int> g_a740_3d_sysmem_1x_override{1};\n"
        "std::atomic<int> g_a740_prefer_sysmem_1x_override{1};\n",
        "emitter.cpp SYSMEM-first overrides",
    )
    # Keep SYSMEM-first by default on A690; when NM_PM4_EMIT_FLAG_PREFER_GMEM_1X or
    # NATIVE_METAL_PREFER_GMEM_1X=1 is explicitly enabled (M9 opt-in), keep A690-safe
    # high-value passes in 4 MiB on-chip GMEM (1x, no depth/stencil, no indirect, no cp_blit
    # store, <=16 tiles, and either multi-draw >=256K px or cleared >=1M px).
    em = must_replace(
        em,
        "                    const bool preferGmem1x = limits.prefer_gmem_1x || envPreferGmemTiled1x;\n",
        "                    const bool preferGmem1x = limits.prefer_gmem_1x || envPreferGmemTiled1x;\n"
        "                    if (!preferGmem1x && rp.render_mode == NM_RENDER_MODE_GMEM && can_fallback_to_sysmem(rp)) {\n"
        "                        rp.render_mode = NM_RENDER_MODE_SYSMEM;\n"
        "                    }\n",
        "emitter.cpp SYSMEM-first unless opt-in A690 GMEM",
    )
    em = must_replace(
        em,
        "                            a740_prefer_sysmem_1x_active(limits.lrz_tracker != nullptr);\n"
        "                        if (!preferGmem1x &&\n"
        "                            (rp.sample_count ? rp.sample_count : 1u) == 1u &&\n",
        "                            a740_prefer_sysmem_1x_active(limits.lrz_tracker != nullptr);\n"
        "                        if ((!preferGmem1x || limits.chip_id == nm::pm4::a690::kChipIdA690) &&\n"
        "                            (rp.sample_count ? rp.sample_count : 1u) == 1u &&\n",
        "emitter.cpp run A690 selective GMEM policy when preferGmem1x",
    )
    em = must_replace(
        em,
        "                                if (((is_a750_chip &&\n"
        "                                      (has_tiled_or_ubwc || plan.total_tiles > 1u || small_1tile_linear_2d)) ||\n"
        "                                     (a740_prefer_sysmem_1x &&\n"
        "                                      (has_tiled_or_ubwc || plan.total_tiles > 1u))) &&\n"
        "                                    !keep_a750_vsc_transient) {\n"
        "                                    rp.render_mode = NM_RENDER_MODE_SYSMEM;\n"
        "                                } else if (!keep_a750_vsc_transient &&\n"
        "                                           (all_persistent_tiled63 || multi_tile_heavy ||\n"
        "                                            heavy_3d_transient_ds || a740_hdr_or_heavy_depth ||\n"
        "                                            a740_high_tile_color_early ||\n"
        "                                            a740_zero_draw_linear_multi_tile ||\n"
        "                                            a740_3d_sysmem_1x)) {\n",
        "                                const bool is_a690_chip = (limits.chip_id == nm::pm4::a690::kChipIdA690);\n"
        "                                const bool a690_keep_gmem = is_a690_chip && preferGmem1x &&\n"
        "                                    !rp.has_depth_stencil && !has_indirect_draw &&\n"
        "                                    !any_color_uses_cp_blit_store &&\n"
        "                                    ((rp.sample_count ? rp.sample_count : 1u) == 1u) &&\n"
        "                                    (plan.total_tiles >= 1u && plan.total_tiles <= 16u) &&\n"
        "                                    (((early_draw_count >= 2u && early_draw_count <= 48u &&\n"
        "                                       early_rp_pixels >= 262144ULL)) ||\n"
        "                                     (early_rp_pixels >= 1000000ULL && any_clear && !any_load &&\n"
        "                                      early_draw_count >= 1u && early_draw_count <= 48u));\n"
        "                                if (is_a690_chip) {\n"
        "                                    if (!a690_keep_gmem) {\n"
        "                                        rp.render_mode = NM_RENDER_MODE_SYSMEM;\n"
        "                                    }\n"
        "                                } else if (((is_a750_chip &&\n"
        "                                      (has_tiled_or_ubwc || plan.total_tiles > 1u || small_1tile_linear_2d)) ||\n"
        "                                     (a740_prefer_sysmem_1x &&\n"
        "                                      (has_tiled_or_ubwc || plan.total_tiles > 1u))) &&\n"
        "                                    !keep_a750_vsc_transient) {\n"
        "                                    rp.render_mode = NM_RENDER_MODE_SYSMEM;\n"
        "                                } else if (!keep_a750_vsc_transient &&\n"
        "                                           (all_persistent_tiled63 || multi_tile_heavy ||\n"
        "                                            heavy_3d_transient_ds || a740_hdr_or_heavy_depth ||\n"
        "                                            a740_high_tile_color_early ||\n"
        "                                            a740_zero_draw_linear_multi_tile ||\n"
        "                                            a740_3d_sysmem_1x)) {\n",
        "emitter.cpp A690 selective 4MiB GMEM policy",
    )
    # Propagate A690 UBWC4 FLAG_MRTS into GMEM body_scratch so per-draw PSO binds preserve it.
    em = must_replace(
        em,
        "                            body_scratch.clear_dirty_domains();\n",
        "                            body_scratch.clear_dirty_domains();\n"
        "                            {\n"
        "                                uint8_t a690_gm_mrts = 0u;\n"
        "                                for (uint32_t k = 0; k < rp.color_count && k < 8u; ++k) {\n"
        "                                    if (rp.colors[k].pixel_format != NM_FMT_NONE &&\n"
        "                                        rp.colors[k].layout == NM_LAYOUT_UBWC_4) {\n"
        "                                        a690_gm_mrts |= static_cast<uint8_t>(1u << k);\n"
        "                                    }\n"
        "                                }\n"
        "                                body_scratch.set_a690_rb_render_flag_mrts(a690_gm_mrts);\n"
        "                            }\n",
        "emitter.cpp propagate FLAG_MRTS into GMEM body_scratch",
    )
    # Disable A740 instr_cache_size=127 errata workaround on A690 (2 sites: direct & indirect CS).
    em = must_replace(
        em,
        "const bool cs_instrlen_wa = (writer.compute_state().instrlen > 127u);",
        "const bool cs_instrlen_wa = false; /* A740-only errata disabled on A690 */",
        "emitter.cpp disable A740 cs_instrlen_wa",
        count=2,
    )
    # Default chip_id to A690 and preserve explicit NM_PM4_EMIT_FLAG_PREFER_GMEM_1X opt-in.
    em = must_replace(
        em,
        "    const uint64_t chip_id = NM_ADRENO740_CHIP_ID;\n",
        "    const uint64_t chip_id = nm::pm4::a690::kChipIdA690;\n",
        "emitter.cpp rd chip_id",
    )
    em = must_replace(
        em,
        "            if (config->chip_id != 0) limits.chip_id = config->chip_id;\n"
        "            limits.prefer_gmem_1x = (config->flags & NM_PM4_EMIT_FLAG_PREFER_GMEM_1X) != 0u;\n",
        "            limits.chip_id = (config->chip_id != 0) ? config->chip_id : nm::pm4::a690::kChipIdA690;\n"
        "            limits.prefer_gmem_1x = (config->flags & NM_PM4_EMIT_FLAG_PREFER_GMEM_1X) != 0u;\n",
        "emitter.cpp C ABI chip_id + prefer_gmem_1x opt-in",
    )
    em = must_replace(
        em,
        "SP_UPDATE_CNTL(A6XX, .cs_bindless = 0xFFu)",
        "SP_UPDATE_CNTL(A6XX, .cs_bindless = 0x1Fu)",
        "emitter.cpp cs_bindless 5-bit mask",
        count=2,
    )
    # A690 (A6XX) lacks A7XX_TPL1_A2D_BLT_CNTL (0xB2D2) TEX_IMG_BUFFER / start_offset_texels;
    # default sDisableB2tUnalignedA2d=true so non-64B B2T uses 4B CP_MEMCPY instead of truncated 64B pitch.
    em = must_replace(
        em,
        '    static const bool sDisableB2tUnalignedA2d = []() {\n'
        '        const char *v = getenv("NATIVE_METAL_DISABLE_B2T_UNALIGNED_A2D");\n'
        "        return v && v[0] && v[0] != '0';\n"
        '    }();\n',
        '    static const bool sDisableB2tUnalignedA2d = []() {\n'
        '        // A690 (A6XX) lacks A7XX_TPL1_A2D_BLT_CNTL (0xB2D2) TEX_IMG_BUFFER / start_offset_texels.\n'
        '        const char *v = getenv("NATIVE_METAL_DISABLE_B2T_UNALIGNED_A2D");\n'
        "        return !(v && v[0] == '0' && v[1] == '\\0');\n"
        '    }();\n',
        "emitter.cpp disable A7XX unaligned B2T A2D on A690",
    )
    em_path.write_text(em, encoding="utf-8")

    print(
        f"[stage] Staged pm4-a690 into {stage_dir} "
        f"(A7XX->A6XX: {total_subs} replaced, {total_kept} A7XX-only preserved for IbWriter filter)"
    )


def compile_object(cmd: list[str]) -> None:
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"Compile failed ({' '.join(cmd)}):\n{res.stdout}\n{res.stderr}"
        )


def build_library(stage_dir: Path, out_dir: Path, arm64e: bool = False) -> Path:
    obj_dir = out_dir / ("obj_arm64e" if arm64e else "obj")
    obj_dir.mkdir(parents=True, exist_ok=True)
    lib_path = out_dir / ("libpm4_a690_arm64e.a" if arm64e else "libpm4_a690.a")

    inc_flags = [
        f"-I{stage_dir / 'include'}",
        f"-I{COMPAT_DIR}",
        f"-I{UPSTREAM_SCHEMA}",
        f"-I{stage_dir / 'third_party/mesa-registers'}",
        f"-I{stage_dir / 'third_party/mesa-registers/generated'}",
    ]
    base_flags = [
        "clang++",
        "-std=c++20",
        "-O2",
        "-Wall",
        "-Wextra",
        "-Wno-missing-field-initializers",
        "-Werror",
        "-DNM_TARGET_A690=1",
    ]
    if arm64e:
        base_flags += ["-arch", "arm64e", "-mmacosx-version-min=15.0"]

    objs: list[Path] = []
    jobs: list[list[str]] = []
    for src in PM4_SOURCES:
        obj = obj_dir / (Path(src).stem + ".o")
        objs.append(obj)
        jobs.append(base_flags + inc_flags + ["-c", str(stage_dir / "src" / src), "-o", str(obj)])

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(6, os.cpu_count() or 4)) as ex:
        futs = [ex.submit(compile_object, j) for j in jobs]
        for f in futs:
            f.result()

    if lib_path.exists():
        lib_path.unlink()
    subprocess.run(["ar", "rcs", str(lib_path)] + [str(o) for o in objs], check=True)
    print(f"[build] Built {lib_path} ({lib_path.stat().st_size} bytes)")
    return lib_path


def run_host_tests(stage_dir: Path, out_dir: Path) -> Path:
    # 1. Pure C11 header check for pm4_a740_cabi.h (verifies zero C++ leakage in C ABI).
    c11_check = out_dir / "cabi_c11_check.c"
    c11_check.write_text('#include "pm4_a740/pm4_a740_cabi.h"\nint nm_c11_ok(void) { return 0; }\n')
    c11_obj = out_dir / "cabi_c11_check.o"
    subprocess.run(
        [
            "clang",
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{stage_dir / 'include'}",
            f"-I{UPSTREAM_SCHEMA}",
            "-c",
            str(c11_check),
            "-o",
            str(c11_obj),
        ],
        check=True,
    )
    print("[c11] Pure C11 inclusion check of pm4_a740_cabi.h: PASS")
    if not TEST_SRC.is_file():
        print("[host-test] skipped (optional tests/pm4_a690_host.cpp not present)")
        return

    # 2. Build ASan/UBSan test binary directly from staged sources + tests/pm4_a690_host.cpp.
    asan_dir = out_dir / "obj_asan"
    asan_dir.mkdir(parents=True, exist_ok=True)
    inc_flags = [
        f"-I{stage_dir / 'include'}",
        f"-I{COMPAT_DIR}",
        f"-I{UPSTREAM_SCHEMA}",
        f"-I{stage_dir / 'third_party/mesa-registers'}",
        f"-I{stage_dir / 'third_party/mesa-registers/generated'}",
    ]
    san_flags = [
        "clang++",
        "-std=c++20",
        "-O1",
        "-g",
        "-fsanitize=address,undefined",
        "-fno-omit-frame-pointer",
        "-Wall",
        "-Wextra",
        "-Wno-missing-field-initializers",
        "-Werror",
        "-DNM_TARGET_A690=1",
    ]

    all_srcs = [(stage_dir / "src" / s, asan_dir / (Path(s).stem + ".o")) for s in PM4_SOURCES]
    all_srcs.append((TEST_SRC, asan_dir / "pm4_a690_host.o"))

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(7, os.cpu_count() or 4)) as ex:
        futs = [
            ex.submit(compile_object, san_flags + inc_flags + ["-c", str(src), "-o", str(obj)])
            for src, obj in all_srcs
        ]
        for f in futs:
            f.result()

    test_bin = out_dir / "pm4_a690_host_asan"
    subprocess.run(
        san_flags + [str(obj) for _, obj in all_srcs] + ["-o", str(test_bin)],
        check=True,
    )

    ib_dir = out_dir / "test_ibs"
    if ib_dir.exists():
        shutil.rmtree(ib_dir)
    ib_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    subprocess.run([str(test_bin), str(ib_dir)], check=True, env=env)
    return ib_dir


# ---------------------------------------------------------------------------
# Independent Mesa XML + Linux a690_protect_regs binary IB validator
# ---------------------------------------------------------------------------

def _variant_includes_gen(v: str, target_gen: int) -> bool:
    if not v:
        return True
    for p in v.split(","):
        p = p.strip()
        m = re.fullmatch(r"A(\d)XX(?:-A(\d)XX|(-))?", p)
        if m:
            lo = int(m.group(1))
            if m.group(2) is not None:
                hi = int(m.group(2))
                if lo <= target_gen <= hi:
                    return True
            elif m.group(3) == "-":
                if target_gen >= lo:
                    return True
            else:
                if target_gen == lo:
                    return True
        elif p.startswith(f"A{target_gen}XX"):
            return True
    return False


def _variant_includes_a6xx(v: str) -> bool:
    return _variant_includes_gen(v, 6)


def _variant_includes_a7xx(v: str) -> bool:
    return _variant_includes_gen(v, 7)


def load_mesa_a6xx_tables() -> tuple[set[int], dict[int, str], set[int], dict[int, str], set[int], dict[int, str]]:
    ns = {"r": "http://nouveau.freedesktop.org/"}

    # 1. a6xx.xml registers
    a6_regs: set[int] = set()
    a7_only_regs: dict[int, str] = {}
    reg_tree = ET.parse(MESA_XML_DIR / "a6xx.xml")
    for dom in reg_tree.getroot().findall(".//r:domain[@name='A6XX']", ns):
        for elem in dom:
            tag = elem.tag.split("}")[-1]
            v = elem.attrib.get("variants", "")
            if tag in ("reg32", "reg64"):
                off = int(elem.attrib["offset"], 0)
                sz = 2 if tag == "reg64" else 1
                for k in range(sz):
                    if _variant_includes_a6xx(v):
                        a6_regs.add(off + k)
                    elif _variant_includes_a7xx(v):
                        a7_only_regs[off + k] = elem.attrib.get("name", f"0x{off+k:04x}")
            elif tag == "array":
                off = int(elem.attrib["offset"], 0)
                stride = int(elem.attrib["stride"], 0)
                length = int(elem.attrib["length"], 0)
                for i in range(length):
                    for sub in elem:
                        stag = sub.tag.split("}")[-1]
                        if stag in ("reg32", "reg64"):
                            sv = sub.attrib.get("variants", v)
                            soff = off + i * stride + int(sub.attrib["offset"], 0)
                            sz = 2 if stag == "reg64" else 1
                            for k in range(sz):
                                if _variant_includes_a6xx(sv):
                                    a6_regs.add(soff + k)
                                elif _variant_includes_a7xx(sv):
                                    a7_only_regs[soff + k] = (
                                        f"{elem.attrib.get('name','')}[{i}].{sub.attrib.get('name','')}"
                                    )
    for r in a6_regs:
        a7_only_regs.pop(r, None)

    # 2. adreno_pm4.xml opcodes & vgt_event_type
    pm4_tree = ET.parse(MESA_XML_DIR / "adreno_pm4.xml")
    pm4_root = pm4_tree.getroot()
    a6_opcodes: set[int] = set()
    a7_only_opcodes: dict[int, str] = {}
    for en in pm4_root.findall(".//r:enum[@name='adreno_pm4_type3_packets']", ns):
        for val in en.findall("r:value", ns):
            num = int(val.attrib["value"], 0)
            v = val.attrib.get("variants", "")
            if _variant_includes_a6xx(v):
                a6_opcodes.add(num)
            elif _variant_includes_a7xx(v):
                a7_only_opcodes[num] = val.attrib["name"]
    for op in a6_opcodes:
        a7_only_opcodes.pop(op, None)

    a6_events: set[int] = set()
    a7_only_events: dict[int, str] = {}
    for en in pm4_root.findall(".//r:enum[@name='vgt_event_type']", ns):
        for val in en.findall("r:value", ns):
            num = int(val.attrib["value"], 0)
            v = val.attrib.get("variants", "")
            if _variant_includes_a6xx(v):
                a6_events.add(num)
            elif _variant_includes_a7xx(v):
                a7_only_events[num] = val.attrib["name"]
    for ev in a6_events:
        a7_only_events.pop(ev, None)

    return a6_regs, a7_only_regs, a6_opcodes, a7_only_opcodes, a6_events, a7_only_events


def load_linux_a690_protect() -> list[tuple[int, int, str]]:
    text = LINUX_CATALOG.read_text(encoding="utf-8")
    m = re.search(r"static const u32 a690_protect_regs\[\]\s*=\s*\{(.*?)\};", text, re.S)
    if not m:
        raise RuntimeError(f"Could not parse a690_protect_regs from {LINUX_CATALOG}")
    ranges: list[tuple[int, int, str]] = []
    for kind, base_s, len_s in re.findall(
        r"A6XX_PROTECT_(RDONLY|NORDWR)\(\s*(0x[0-9a-fA-F]+|\d+)\s*,\s*(0x[0-9a-fA-F]+|\d+)\s*\)",
        m.group(1),
    ):
        base = int(base_s, 0)
        length = int(len_s, 0)
        hi = 0xFFFFFFFF if (base == 0x11C00 and length == 0) else (base + length)
        ranges.append((base, hi, kind))
    if len(ranges) != 35:
        raise RuntimeError(f"Expected 35 a690_protect_regs entries, parsed {len(ranges)}")
    return ranges


def odd_parity(x: int) -> int:
    return 1 ^ (bin(x).count("1") & 1)


def validate_ibs(ib_dir: Path) -> None:
    a6_regs, a7_only_regs, a6_ops, a7_only_ops, a6_evs, a7_only_evs = load_mesa_a6xx_tables()
    protect_ranges = load_linux_a690_protect()

    def check_protected(reg: int) -> str | None:
        for lo, hi, kind in protect_ranges:
            if lo <= reg <= hi:
                return f"{kind}[0x{lo:05x}..0x{hi:05x}]"
        return None

    ib_files = sorted(ib_dir.glob("*.ib"))
    if not ib_files:
        raise RuntimeError(f"No .ib dumps produced in {ib_dir}")

    # Track positive A690 evidence across all test suites.
    seen_regs: set[int] = set()
    seen_reg_vals: dict[int, set[int]] = {}
    seen_events: set[int] = set()
    seen_ops: set[int] = set()
    total_dwords = 0
    total_pkts = 0
    violations: list[str] = []

    TS_EVENTS_4DW = {0x04, 0x16, 0x1A, 0x1C, 0x1D}

    for ib_path in ib_files:
        raw = ib_path.read_bytes()
        if len(raw) == 0 or (len(raw) % 4) != 0:
            violations.append(f"{ib_path.name}: invalid byte length {len(raw)}")
            continue
        words = struct.unpack(f"<{len(raw)//4}I", raw)
        total_dwords += len(words)
        i = 0
        pkt_idx = 0
        while i < len(words):
            hdr = words[i]
            pkt_type = (hdr >> 28) & 0xF
            if pkt_type == 4:
                cnt = hdr & 0x7F
                cnt_par = (hdr >> 7) & 1
                base_reg = (hdr >> 8) & 0x3FFFF
                reg_par = (hdr >> 27) & 1
                if cnt_par != odd_parity(cnt):
                    violations.append(f"{ib_path.name}[{i}]: PKT4 count parity error hdr=0x{hdr:08x}")
                if reg_par != odd_parity(base_reg):
                    violations.append(f"{ib_path.name}[{i}]: PKT4 reg parity error hdr=0x{hdr:08x}")
                if i + 1 + cnt > len(words):
                    violations.append(f"{ib_path.name}[{i}]: truncated PKT4 cnt={cnt}")
                    break
                for k in range(cnt):
                    reg = base_reg + k
                    val = words[i + 1 + k]
                    seen_regs.add(reg)
                    seen_reg_vals.setdefault(reg, set()).add(val)
                    prot = check_protected(reg)
                    if prot:
                        violations.append(
                            f"{ib_path.name}[{i}+{k}]: CP_PROTECT violation reg=0x{reg:04x} ({prot})"
                        )
                    if reg in a7_only_regs:
                        violations.append(
                            f"{ib_path.name}[{i}+{k}]: A7XX-only reg=0x{reg:04x} ({a7_only_regs[reg]})"
                        )
                    elif reg not in a6_regs:
                        violations.append(
                            f"{ib_path.name}[{i}+{k}]: unknown non-A6XX reg=0x{reg:04x}"
                        )
                i += 1 + cnt
                pkt_idx += 1
            elif pkt_type == 7:
                cnt = hdr & 0x7FFF
                cnt_par = (hdr >> 15) & 1
                op = (hdr >> 16) & 0x7F
                op_par = (hdr >> 23) & 1
                if cnt_par != odd_parity(cnt):
                    violations.append(f"{ib_path.name}[{i}]: PKT7 count parity error hdr=0x{hdr:08x}")
                if op_par != odd_parity(op):
                    violations.append(f"{ib_path.name}[{i}]: PKT7 opcode parity error hdr=0x{hdr:08x}")
                if i + 1 + cnt > len(words):
                    violations.append(f"{ib_path.name}[{i}]: truncated PKT7 op=0x{op:02x} cnt={cnt}")
                    break
                seen_ops.add(op)
                if op in a7_only_ops:
                    violations.append(
                        f"{ib_path.name}[{i}]: A7XX-only PKT7 opcode=0x{op:02x} ({a7_only_ops[op]})"
                    )
                elif op not in a6_ops:
                    violations.append(f"{ib_path.name}[{i}]: unknown non-A6XX PKT7 opcode=0x{op:02x}")

                payload = words[i + 1 : i + 1 + cnt]
                if op == 0x5C:  # CP_CONTEXT_REG_BUNCH
                    if cnt == 0 or (cnt % 2) != 0:
                        violations.append(f"{ib_path.name}[{i}]: CP_CONTEXT_REG_BUNCH invalid cnt={cnt}")
                    else:
                        for j in range(0, cnt, 2):
                            reg = payload[j]
                            val = payload[j + 1]
                            seen_regs.add(reg)
                            seen_reg_vals.setdefault(reg, set()).add(val)
                            if reg < 0x8000 or reg >= 0xC000 or (reg & 0x0400) != 0:
                                violations.append(
                                    f"{ib_path.name}[{i}]: non-context reg=0x{reg:04x} inside CP_CONTEXT_REG_BUNCH"
                                )
                            prot = check_protected(reg)
                            if prot:
                                violations.append(
                                    f"{ib_path.name}[{i}]: CP_PROTECT violation in CRB reg=0x{reg:04x} ({prot})"
                                )
                            if reg in a7_only_regs:
                                violations.append(
                                    f"{ib_path.name}[{i}]: A7XX-only reg in CRB reg=0x{reg:04x} ({a7_only_regs[reg]})"
                                )
                            elif reg not in a6_regs:
                                violations.append(
                                    f"{ib_path.name}[{i}]: unknown non-A6XX reg in CRB reg=0x{reg:04x}"
                                )
                elif op == 0x46:  # CP_EVENT_WRITE
                    if cnt < 1:
                        violations.append(f"{ib_path.name}[{i}]: CP_EVENT_WRITE empty payload")
                    else:
                        w0 = payload[0]
                        ev = w0 & 0xFF
                        seen_events.add(ev)
                        if (w0 & 0x3FFFFF00) != 0:
                            violations.append(
                                f"{ib_path.name}[{i}]: A7XX control bits leaked in CP_EVENT_WRITE w0=0x{w0:08x}"
                            )
                        if ev in a7_only_evs:
                            violations.append(
                                f"{ib_path.name}[{i}]: A7XX-only event=0x{ev:02x} ({a7_only_evs[ev]})"
                            )
                        elif ev not in a6_evs:
                            violations.append(
                                f"{ib_path.name}[{i}]: unknown non-A6XX event=0x{ev:02x}"
                            )
                        if ev in TS_EVENTS_4DW:
                            if cnt != 4:
                                violations.append(
                                    f"{ib_path.name}[{i}]: A6XX TS event=0x{ev:02x} expected 4 words, got {cnt}"
                                )
                            else:
                                va = payload[1] | (payload[2] << 32)
                                if va == 0 or (va & 0x3) != 0:
                                    violations.append(
                                        f"{ib_path.name}[{i}]: invalid scratch/dst VA=0x{va:x} on TS event=0x{ev:02x}"
                                    )
                i += 1 + cnt
                pkt_idx += 1
            else:
                violations.append(f"{ib_path.name}[{i}]: unexpected PM4 packet type={pkt_type} hdr=0x{hdr:08x}")
                break
        total_pkts += pkt_idx

    # Positive A690 hardware assertions across the 6 test batches:
    required_regs = {
        0x8E07: "RB_CCU_CNTL (A6XX SYSMEM)",
        0xB990: "SP_CS_NDRANGE_0 (A6XX offset)",
        0xB998: "SP_CS_WGE_CNTL (A6XX offset)",
        0xBB08: "SP_UPDATE_CNTL (A6XX offset)",
        0xA9E8: "SP_CS_BINDLESS_BASE[0]",
        0xB9C0: "HLSQ_CS_BINDLESS_BASE[0] mirror",
        0xAB10: "SP_GFX_BINDLESS_BASE[0] (A6XX offset)",
        0xBB20: "HLSQ_BINDLESS_BASE[0] mirror",
        0xB4D1: "SP_WINDOW_OFFSET (A6XX non-context offset)",
        0xB4C0: "TPL1_A2D_SRC_TEXTURE_INFO (A6XX offset)",
        0xACC0: "SP_A2D_OUTPUT_INFO (A6XX offset)",
        0x9B00: "PC_CNTL (A6XX primitive restart)",
    }
    for reg, desc in required_regs.items():
        if reg not in seen_regs:
            violations.append(f"MISSING positive A690 register 0x{reg:04x} ({desc})")
    if 0x40000000 not in seen_reg_vals.get(0x8E07, set()):
        violations.append(
            f"RB_CCU_CNTL (0x8e07) missing expected A690 SYSMEM value 0x40000000; saw {seen_reg_vals.get(0x8E07)}"
        )
    for ev, desc in [
        (0x1D, "PC_CCU_FLUSH_COLOR_TS"),
        (0x31, "CACHE_INVALIDATE (A6XX)"),
        (0x04, "CACHE_FLUSH_TS"),
        (0x19, "PC_CCU_INVALIDATE_COLOR"),
    ]:
        if ev not in seen_events:
            violations.append(f"MISSING positive A690 event 0x{ev:02x} ({desc})")

    if violations:
        print(f"[validate] FAILED with {len(violations)} violation(s):", file=sys.stderr)
        for v in violations[:40]:
            print(f"  - {v}", file=sys.stderr)
        if len(violations) > 40:
            print(f"  ... and {len(violations) - 40} more", file=sys.stderr)
        sys.exit(1)

    print(
        f"[validate] PASS: {len(ib_files)} IBs, {total_pkts} PM4 packets, {total_dwords} DWORDs verified "
        f"(0 A7XX-only regs/ops/events, 0 a690_protect violations, 0 non-ctx CRB, "
        f"{len(seen_regs)} distinct A6XX regs, {len(seen_events)} distinct A6XX events)"
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Build and validate NativeMetal pm4-a690 offline.")
    ap.add_argument("--out-dir", type=Path, default=ROOT / ".build/pm4_a690")
    ap.add_argument("--arm64e", action="store_true", help="Also build arm64e static archive for M2")
    ap.add_argument("--skip-tests", action="store_true", help="Build library only without running host tests")
    args = ap.parse_args()

    out_dir: Path = args.out_dir
    stage_dir = out_dir / "staged"
    out_dir.mkdir(parents=True, exist_ok=True)

    stage_and_patch(stage_dir)
    build_library(stage_dir, out_dir, arm64e=False)
    if args.arm64e:
        build_library(stage_dir, out_dir, arm64e=True)
    if not args.skip_tests:
        ib_dir = run_host_tests(stage_dir, out_dir)
        validate_ibs(ib_dir)


if __name__ == "__main__":
    main()
