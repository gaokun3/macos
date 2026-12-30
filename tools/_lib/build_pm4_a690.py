#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""
Offline builder and independent Mesa-XML/a690_protect validator for NativeMetal pm4-a690.

Stages read-only upstream `.local/refs/NativeMetal-latest/cpp/pm4-a740/` into
`.build/pm4_a690/staged/`, applies deterministic verified A690 (A6XX_GEN4, 0x06090000,
SYSMEM-first) transformations backed by `gpu/pm4_a690/a690_compat.hpp`, builds
`.build/pm4_a690/libpm4_a690.a`, runs LRZ/compute tests (`tests/test_a690_pm4.cpp`),
optionally runs ASan/UBSan C ABI host tests (`tests/pm4_a690_host.cpp`),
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
        "        // Never alias live LRZ, OQ or VSC scratch for cache-flush timestamps.\n"
        "        return nm::pm4::a690::kDefaultOfflineEventScratchVa;\n"
        "    }\n"
        "    NmEmitStatus emit_a690_cs_bindless_update();\n"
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
            if (tev.unsupported) return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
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
    ib_hpp = must_replace(
        ib_hpp,
        "    uint8_t prev_dir = 0u;               // 0=UNKNOWN, 1=LESS(LE), 2=GREATER(GE)\n",
        "    uint8_t prev_dir = 0u;               // 0=UNKNOWN, 1=LESS(LE), 2=GREATER(GE)\n"
        "    uint32_t clear_depth_bits = 0x3F800000u; // A6XX LRZ fast-clear depth value\n"
        "    bool clear_depth_valid = false;      // True when clear depth is 0.0f or 1.0f\n",
        "ib_writer.hpp A690 LRZ clear depth tracking",
    )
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

    new_crb = """// Gen6 updates the SP/HLSQ base pair before invalidating the CS descriptor cache.
// Use the same sequence for explicit bindings, inline dispatches and IB restores.
NmEmitStatus IbWriter::emit_a690_cs_bindless_update() {
    const NmEmitStatus st = emit_reg32(SP_UPDATE_CNTL(A6XX, .cs_bindless = 0x1Fu));
    if (st != NM_EMIT_OK) return st;
    const uint32_t invalidate = 1u;
    return emit_pkt4(0xA9C0u, &invalidate, 1u);
}

NmEmitStatus IbWriter::emit_a690_ccu_for_cache_cntl(uint32_t a7xx_cache_cntl_val) {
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
        "st = emit_a690_cs_bindless_update();",
        "ib_writer.cpp restore CS bindings after a segment split",
    )
    ib_cpp = must_replace(
        ib_cpp,
        "st = emit_reg32(SP_UPDATE_CNTL(A6XX, .gfx_bindless = 0xFFu));",
        "st = emit_reg32(SP_UPDATE_CNTL(A6XX, .gfx_bindless = 0x1Fu));",
        "ib_writer.cpp gfx_bindless 5-bit mask",
    )
    # A6XX Gen4 LPAC (Mesa tu_shader.cc:1992-2033) requires HLSQ_CS_CTRL_REG1 (0xB9D0)
    # for SHARED_SIZE/CONSTANTRAMMODE and SP_CS_CONST_CONFIG_0 (0xB997) for WGID/WGSIZE/WGOFFSET/LOCALID.
    ib_cpp = must_replace(
        ib_cpp,
        "bunch[20] = {",
        "bunch[22] = {",
        "A690 compute register count",
    )
    ib_cpp = must_replace(
        ib_cpp,
        "        {cs_cntl_1.reg, static_cast<uint32_t>(cs_cntl_1.value)},",
        "        {cs_cntl_1.reg, static_cast<uint32_t>(cs_cntl_1.value)},\n"
        "        {0xb9d0u, static_cast<uint32_t>(cs_cntl_1.value) & 0x7fu},\n"
        "        {0xb997u, static_cast<uint32_t>(cs_wie_0.value)},",
        "A690 HLSQ_CS_CTRL_REG1 (0xB9D0) and SP_CS_CONST_CONFIG_0 (0xB997)",
    )
    ib_cpp = must_replace(
        ib_cpp,
        "emit_context_reg_bunch(bunch, 20)",
        "emit_context_reg_bunch(bunch, 22)",
        "A690 compute register emission count",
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
        "    return writer.emit_a690_cs_bindless_update();",
        "sysmem_3d.cpp explicit CS bindless update",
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
    # Fast chaining changes the flag-buffer address but skips RB_RENDER_CNTL.
    # Gen6 must switch FLAG_MRTS along with a linear <-> UBWC transition.
    sys3d = must_replace(
        sys3d,
        "        (writer.sysmem_mrt_dirty_mask() == 1u) &&\n"
        "        writer.sysmem_fast_chain();",
        "        (writer.sysmem_mrt_dirty_mask() == 1u) &&\n"
        "        writer.a690_rb_render_flag_mrts() == static_cast<uint8_t>(color_is_ubwc[0]) &&\n"
        "        writer.sysmem_fast_chain();",
        "sysmem_3d.cpp reprogram Gen6 FLAG_MRTS when compression changes",
    )
    sys3d = must_replace(
        sys3d,
        """    // A740 (a7xx_gen2) has `has_implicit_fragface_fragcoord_ij_linear = True` (freedreno_devices.py:820,
    // tu_shader.cc:2426-2485): only IJ_PERSP_CENTER_RHW forces ij_linear_{pixel,sample}, NOT frag_face/fragcoord!
    const bool need_size = valid_regid(ij_regid[3]) && !sample_shading;""",
        """    // A690 needs the linear pixel plane for FragFace and FragCoord even
    // without an explicit varying (Mesa tu_shader.cc, GRAS and RB interp).
    const bool need_size = frag_face || fragcoord_compmask != 0u ||
                           (valid_regid(ij_regid[3]) && !sample_shading);""",
        "sysmem_3d.cpp Gen6 FragFace and FragCoord interpolation",
    )
    sys3d = must_replace(
        sys3d,
        "writer.is_a750() ? FLUSH_PER_OVERLAP_AND_OVERWRITE : FLUSH_PER_OVERLAP;",
        "FLUSH_PER_OVERLAP_AND_OVERWRITE;",
        "sysmem_3d.cpp Gen6 raster-order pass state",
        count=2,
    )

    # A690 (A6XX_GEN4) Hardware LRZ (Low-Resolution Z) adaptation matching Mesa tu_lrz.cc:
    # A6XX LRZ fast-clear bitmap hardware limit is 512 bytes (Mesa 85fda3b freedreno_lrz.h),
    # whereas A7XX doubles this to 1024 bytes.
    sys3d = must_replace(
        sys3d,
        "    if (lrz_fc_bytes == 0u || lrz_fc_bytes > 1024u) {\n",
        "    if (lrz_fc_bytes == 0u || lrz_fc_bytes > 512u) {\n",
        "sysmem_3d.cpp A690 LRZ 512B fast-clear cap",
    )
    # - A6XX folds fc_enable (bit 3) and disable_on_wrong_dir (bit 9) into A6XX_GRAS_LRZ_CNTL (0x8100);
    #   GRAS_LRZ_CNTL2 (0x8102), GRAS_LRZ_CB_CNTL (0x8007), GRAS_LRZ_DEPTH_CLEAR (0x8111), and
    #   GRAS_LRZ_DEPTH_BUFFER_INFO (0x8113) are A7XX-only.
    # - A6XX LRZ fast-clear supports standard depth clear values 0.0f and 1.0f.
    sys3d = must_replace(
        sys3d,
        "        st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = false));\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        st = writer.emit_reg32(GRAS_LRZ_CNTL2(A7XX, .dword = 0u));\n"
        "        if (st != NM_EMIT_OK) return st;\n",
        "        st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = false));\n"
        "        if (st != NM_EMIT_OK) return st;\n",
        "sysmem_3d.cpp A690 LRZ dynamic reset + end disable (no GRAS_LRZ_CNTL2)", count=2,
    )
    sys3d = must_replace(
        sys3d,
        "NmEmitStatus emit_sysmem_lrz_clear_event_only(IbWriter &writer) {\n"
        "    NmEmitStatus st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = true));\n"
        "    if (st != NM_EMIT_OK) return st;\n"
        "    st = writer.emit_reg32(GRAS_LRZ_CNTL2(A7XX, .disable_on_wrong_dir = true, .fc_enable = true));\n"
        "    if (st != NM_EMIT_OK) return st;\n",
        "NmEmitStatus emit_sysmem_lrz_clear_event_only(IbWriter &writer) {\n"
        "    NmEmitStatus st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = true, .fc_enable = true, .disable_on_wrong_dir = true));\n"
        "    if (st != NM_EMIT_OK) return st;\n",
        "sysmem_3d.cpp A690 emit_sysmem_lrz_clear_event_only",
    )
    sys3d = must_replace(
        sys3d,
        "    if (!is_reuse && ds.load_action != NM_LOAD_ACTION_CLEAR) {\n"
        "        return NM_EMIT_OK;\n"
        "    }\n",
        "    if (!is_reuse && ds.load_action != NM_LOAD_ACTION_CLEAR) {\n"
        "        return NM_EMIT_OK;\n"
        "    }\n"
        "    if (!is_reuse) {\n"
        "        const float clr_d = std::bit_cast<float>(ds.clear_value[0]);\n"
        "        if (clr_d != 0.0f && clr_d != 1.0f) return NM_EMIT_OK;\n"
        "    }\n",
        "sysmem_3d.cpp A690 LRZ fast-clear 0.0f/1.0f guard",
    )
    sys3d = must_replace(
        sys3d,
        "    const auto lrz_fc_base = pack_A6XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE({.qword = lrz_fc_va});\n"
        "    const auto lrz_dinfo = GRAS_LRZ_DEPTH_BUFFER_INFO(A7XX, .depth_format = dfmt);\n"
        "    const auto lrz_cb = GRAS_LRZ_CB_CNTL(\n"
        "        A7XX, .double_buffer_pitch = static_cast<uint32_t>(lrz_layer_size));\n"
        "\n"
        "    const std::pair<uint32_t, uint32_t> lrz_buf_crb[] = {\n"
        "        {lrz_base.reg, static_cast<uint32_t>(lrz_base.value & 0xFFFFFFFFu)},\n"
        "        {lrz_base.reg + 1u, static_cast<uint32_t>((lrz_base.value >> 32u) & 0xFFFFFFFFu)},\n"
        "        {lrz_pitch_reg.reg, static_cast<uint32_t>(lrz_pitch_reg.value)},\n"
        "        {lrz_fc_base.reg, static_cast<uint32_t>(lrz_fc_base.value & 0xFFFFFFFFu)},\n"
        "        {lrz_fc_base.reg + 1u, static_cast<uint32_t>((lrz_fc_base.value >> 32u) & 0xFFFFFFFFu)},\n"
        "        {lrz_dinfo.reg, static_cast<uint32_t>(lrz_dinfo.value)},\n"
        "        {lrz_cb.reg, static_cast<uint32_t>(lrz_cb.value)},\n"
        "    };\n",
        "    (void)dfmt;\n"
        "    const auto lrz_fc_base = pack_A6XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE({.qword = lrz_fc_va});\n"
        "\n"
        "    const std::pair<uint32_t, uint32_t> lrz_buf_crb[] = {\n"
        "        {lrz_base.reg, static_cast<uint32_t>(lrz_base.value & 0xFFFFFFFFu)},\n"
        "        {lrz_base.reg + 1u, static_cast<uint32_t>((lrz_base.value >> 32u) & 0xFFFFFFFFu)},\n"
        "        {lrz_pitch_reg.reg, static_cast<uint32_t>(lrz_pitch_reg.value)},\n"
        "        {lrz_fc_base.reg, static_cast<uint32_t>(lrz_fc_base.value & 0xFFFFFFFFu)},\n"
        "        {lrz_fc_base.reg + 1u, static_cast<uint32_t>((lrz_fc_base.value >> 32u) & 0xFFFFFFFFu)},\n"
        "    };\n",
        "sysmem_3d.cpp A690 LRZ buffer CRB (omit A7XX dinfo/cb_cntl)",
    )
    sys3d = must_replace(
        sys3d,
        "    if (!is_reuse) {\n"
        "        if (!defer_lrz_clear_event) {\n"
        "            st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = true));\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            st = writer.emit_reg32(GRAS_LRZ_CNTL2(A7XX, .disable_on_wrong_dir = true, .fc_enable = true));\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "        }\n"
        "        st = writer.emit_reg32(GRAS_LRZ_DEPTH_CLEAR(\n"
        "            A7XX, .gras_lrz_depth_clear = std::bit_cast<float>(ds.clear_value[0])));\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "\n"
        "        if (!defer_lrz_clear_event) {\n"
        "            const auto ev_clr = CP_EVENT_WRITE7_0(\n"
        "                .event = LRZ_CLEAR, .write_src = EV_WRITE_USER_32B, .write_dst = EV_DST_RAM);\n"
        "            const uint32_t w_clr = static_cast<uint32_t>(ev_clr.value);\n"
        "            st = writer.emit_pkt7(CP_EVENT_WRITE7, &w_clr, 1);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "        }\n"
        "    } else {\n"
        "        // Cross-pass reuse (Mesa tu_lrz_tiling_begin reuse + tu_lrz_before_sysmem_br errata fix):\n"
        "        // LRZ buffer + fast-clear metadata were flushed by the producer pass; re-program\n"
        "        // GRAS_LRZ_DEPTH_CLEAR for A6XX HW errata when lrz_write is disabled on LOAD draws.\n"
        "        st = writer.emit_reg32(GRAS_LRZ_DEPTH_CLEAR(\n"
        "            A7XX, .gras_lrz_depth_clear = std::bit_cast<float>(saved_clear_depth_bits)));\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "    }\n",
        "    const uint32_t eff_clear_bits = is_reuse ? saved_clear_depth_bits : ds.clear_value[0];\n"
        "    lrz_out.clear_depth_bits = eff_clear_bits;\n"
        "    lrz_out.clear_depth_valid = (eff_clear_bits == 0x00000000u || eff_clear_bits == 0x3F800000u);\n"
        "    if (!is_reuse) {\n"
        "        if (!defer_lrz_clear_event) {\n"
        "            st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = true, .fc_enable = true, .disable_on_wrong_dir = true));\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            const auto ev_clr = CP_EVENT_WRITE7_0(\n"
        "                .event = LRZ_CLEAR, .write_src = EV_WRITE_USER_32B, .write_dst = EV_DST_RAM);\n"
        "            const uint32_t w_clr = static_cast<uint32_t>(ev_clr.value);\n"
        "            st = writer.emit_pkt7(CP_EVENT_WRITE7, &w_clr, 1);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "        }\n"
        "    }\n",
        "sysmem_3d.cpp A690 LRZ begin clear (no CNTL2/DEPTH_CLEAR)",
    )
    sys3d = must_replace(
        sys3d,
        "            const auto g_cntl = GRAS_LRZ_CNTL(\n"
        "                A6XX,\n"
        "                .enable = true,\n"
        "                .lrz_write = lrz_write,\n"
        "                .greater = greater,\n"
        "                .z_write_enable = z_write,\n"
        "                .dir = hw_dir,\n"
        "                .dir_write = sDisableLrzV126 ? true : z_write,\n"
        "                .z_func = hw_zfunc,\n"
        "            );\n"
        "            const auto g_cntl2 = GRAS_LRZ_CNTL2(\n"
        "                A7XX,\n"
        "                .disable_on_wrong_dir = true,\n"
        "                .fc_enable = true,\n"
        "            );\n"
        "            const auto r_cntl = A6XX_RB_LRZ_CNTL(.enable = true);\n"
        "            cntl_val = static_cast<uint32_t>(g_cntl.value);\n"
        "            cntl2_val = static_cast<uint32_t>(g_cntl2.value);\n"
        "            rb_val = static_cast<uint32_t>(r_cntl.value);\n",
        "            // A6XX lacks GRAS_LRZ_DEPTH_CLEAR: HW interprets fast-clear 0x00 as\n"
        "            // (greater ? 0.0f : 1.0f). Guard fc_enable (and disable LRZ on non-reuse\n"
        "            // fast-cleared passes) when clear depth mismatches draw direction.\n"
        "            const bool fc_dir_match = lrz.clear_depth_valid &&\n"
        "                ((greater && lrz.clear_depth_bits == 0x00000000u) ||\n"
        "                 (!greater && lrz.clear_depth_bits == 0x3F800000u));\n"
        "            if (fc_dir_match || lrz.is_reuse) {\n"
        "                const auto g_cntl = GRAS_LRZ_CNTL(\n"
        "                    A6XX,\n"
        "                    .enable = true,\n"
        "                    .lrz_write = lrz_write,\n"
        "                    .greater = greater,\n"
        "                    .z_write_enable = z_write,\n"
        "                    .dir = hw_dir,\n"
        "                    .dir_write = sDisableLrzV126 ? true : z_write,\n"
        "                    .z_func = hw_zfunc,\n"
        "                    .fc_enable = fc_dir_match,\n"
        "                    .disable_on_wrong_dir = true,\n"
        "                );\n"
        "                const auto r_cntl = A6XX_RB_LRZ_CNTL(.enable = true);\n"
        "                cntl_val = static_cast<uint32_t>(g_cntl.value);\n"
        "                cntl2_val = 0u;\n"
        "                rb_val = static_cast<uint32_t>(r_cntl.value);\n"
        "            } else if (z_write) {\n"
        "                lrz.valid = false;\n"
        "            }\n",
        "sysmem_3d.cpp A690 per-draw GRAS_LRZ_CNTL fold fc_enable + disable_on_wrong_dir",
    )
    sys3d = must_replace(
        sys3d,
        "    NmEmitStatus st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .dword = cntl_val));\n"
        "    if (st != NM_EMIT_OK) return st;\n"
        "    st = writer.emit_reg32(GRAS_LRZ_CNTL2(A7XX, .dword = cntl2_val));\n"
        "    if (st != NM_EMIT_OK) return st;\n"
        "    return writer.emit_reg32(A6XX_RB_LRZ_CNTL(.dword = rb_val));\n",
        "    NmEmitStatus st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .dword = cntl_val));\n"
        "    if (st != NM_EMIT_OK) return st;\n"
        "    return writer.emit_reg32(A6XX_RB_LRZ_CNTL(.dword = rb_val));\n",
        "sysmem_3d.cpp A690 per-draw emit (no GRAS_LRZ_CNTL2)",
    )
    sys3d = must_replace(
        sys3d,
        "        st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = true));\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        st = writer.emit_reg32(GRAS_LRZ_CNTL2(A7XX, .disable_on_wrong_dir = true, .fc_enable = true));\n"
        "        if (st != NM_EMIT_OK) return st;\n",
        "        st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = true, .fc_enable = true, .disable_on_wrong_dir = true));\n"
        "        if (st != NM_EMIT_OK) return st;\n",
        "sysmem_3d.cpp A690 LRZ end flush_for_reuse",
    )
    sys3d = must_replace(
        sys3d,
        "    lrz.valid = false;\n"
        "    st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = false));\n"
        "    if (st != NM_EMIT_OK) return st;\n"
        "    st = writer.emit_reg32(GRAS_LRZ_CNTL2(A7XX, .dword = 0u));\n"
        "    if (st != NM_EMIT_OK) return st;\n",
        "    lrz.valid = false;\n"
        "    st = writer.emit_reg32(GRAS_LRZ_CNTL(A6XX, .enable = false));\n"
        "    if (st != NM_EMIT_OK) return st;\n",
        "sysmem_3d.cpp A690 LRZ end non-reuse disable (no GRAS_LRZ_CNTL2)",
    )

    sys3d = must_replace(
        sys3d,
        "NmEmitStatus emit_sysmem_render_pass_end(IbWriter &writer) {\n",
        "NmEmitStatus emit_sysmem_render_pass_end(IbWriter &writer) {\n"
        "    if (!writer.sysmem_fast_chain()) { writer.set_a690_rb_render_flag_mrts(0u); }\n",
        "sysmem_3d.cpp clear FLAG_MRTS on end",
    )
    start = sys3d.index("NmEmitStatus emit_oq_begin(")
    end = sys3d.index("NmEmitStatus emit_oq_epilogue(", start)
    if sys3d[start:end].count(".write_sample_count = true") != 2:
        raise ValueError("unexpected NativeMetal sample counter implementation")
    sys3d = sys3d[:start] + (COMPAT_DIR / "occlusion.inc").read_text(encoding="utf-8") + "\n" + sys3d[end:]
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
        "        if (rp.colors[i].pixel_format != NM_FMT_NONE && rp.colors[i].layout == NM_LAYOUT_UBWC_4 && rp.colors[i].va != 0ULL) {\n"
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
    # Mesa tu_device.h:45 VSC_PAD. Length registers and overflow references
    # must reserve the same tail in both stream types.
    gmem_header = stage_dir / "include/pm4_a740/gmem_a740.h"
    gmem_header.write_text(must_replace(
        gmem_header.read_text(encoding="utf-8"),
        "NM_A740_VSC_PAD_BYTES           UINT32_C(0x100)",
        "NM_A740_VSC_PAD_BYTES           UINT32_C(0x40)",
        "FD690 VSC stream padding"), encoding="utf-8")
    # tu_cmd_buffer.cc update_vsc_pipe only clears 0xd08 on A7xx+.
    start = gmem.index("    // REG_A7XX_VSC_UNKNOWN_0D08")
    end = gmem.index("    // Disable FS execution", start)
    gmem = gmem[:start] + "\n" + gmem[end:]
    gmem = must_replace(
        gmem,
        "NmEmitStatus emit_gmem_pass_epilogue(IbWriter &writer) {\n",
        "NmEmitStatus emit_gmem_pass_epilogue(IbWriter &writer) {\n"
        "    writer.set_a690_rb_render_flag_mrts(0u);\n",
        "gmem_a740.cpp clear FLAG_MRTS on epilogue",
    )
    gmem_path.write_text(gmem, encoding="utf-8")

    # 5. Patch `src/emitter.cpp`: SYSMEM-first for A690, retain cs_instrlen_wa, default chip_id A690.
    em_path = stage_dir / "src/emitter.cpp"
    em = em_path.read_text(encoding="utf-8")
    # A6XX end costs 5+1+7+7+10+1=31 dwords, begin fits the existing 8.
    # Reserve room for the late-Z update on a visibility mode change too.
    em = must_replace(em, "case NM_CMD_SET_VISIBILITY_RESULT: return 16u;",
                      "case NM_CMD_SET_VISIBILITY_RESULT: return 44u;", "estimate OQ switch")
    oq_start = em.index("case NM_CMD_SET_VISIBILITY_RESULT: {")
    oq_end = em.index("const bool was_active = (pstate.oq_slot_idx >= 0);", oq_start)
    em = em[:oq_start] + must_replace(em[oq_start:oq_end], "ensure_budget(12u,",
                                    "ensure_budget(40u,", "reserve OQ switch") + em[oq_end:]
    em = must_replace(em, "cur_pass_oq.extra_host_dwords() + 8u",
                      "cur_pass_oq.extra_host_dwords() + 32u", "reserve OQ close")

    # A barrier between draws cannot order overlapping primitives within
    # one draw. Use GRAS primitive ordering for linear attachments too.
    em = must_replace(
        em,
        """                    // SYSMEM passes emit explicit FB-fetch barriers before every FB-fetch draw.
                    // FLUSH_PER_OVERLAP_AND_OVERWRITE is only needed for explicit raster-order
                    // feedback or UBWC flag-cache coherence during FB-fetch draws (LINEAR targets
                    // have no UBWC flag buffer, and non-FB-fetch quads never self-read).
                    const bool want_flush =
                        pstate.pass_raster_order_feedback || (reads_fb && pstate.pass_has_ubwc_color);""",
        """                    // Gen6 also needs primitive ordering within a single linear FB-fetch draw.
                    const bool want_flush = pstate.pass_raster_order_feedback || reads_fb;""",
        "emitter.cpp order all Gen6 framebuffer fetches",
    )
    em = must_replace(
        em,
        "dst_writer.is_a750() ? FLUSH_PER_OVERLAP_AND_OVERWRITE : FLUSH_PER_OVERLAP;",
        "FLUSH_PER_OVERLAP_AND_OVERWRITE;",
        "emitter.cpp Gen6 sysmem feedback mode",
    )
    em = must_replace(
        em,
        "std::atomic<int> g_a740_3d_sysmem_1x_override{-1};\n"
        "std::atomic<int> g_a740_prefer_sysmem_1x_override{-1};\n",
        "std::atomic<int> g_a740_3d_sysmem_1x_override{1};\n"
        "std::atomic<int> g_a740_prefer_sysmem_1x_override{1};\n",
        "emitter.cpp SYSMEM-first overrides",
    )
    em = must_replace(
        em,
        "        uint32_t end, first_work, last_work, draws, fb_mask, fb_barriers;",
        "        uint32_t end, first_work, last_work, draws, fb_mask, fb_barriers;\n"
        "        uint32_t fb_draws, draws_before_fb, draws_at_fb_barrier;\n"
        "        bool broken_fb_chain;",
        "emitter.cpp count draws that actually read the framebuffer",
    )
    em = must_replace(
        em,
        "                    if (c.inline_args[0] == 1 && !c.inline_args[1]) ++f.fb_barriers;",
        """                    if (c.inline_args[0] == 1 && !c.inline_args[1]) {
                        ++f.fb_barriers;
                        f.draws_at_fb_barrier = f.draws;
                    }""",
        "emitter.cpp record where framebuffer feedback is synchronized",
    )
    em = must_replace(
        em,
        "                    if (pipe_fb && !f.fb_barriers) f.fb_before_barrier = true;",
        """                    // After the first draw, every draw in a fetch chain must read
                    // the result of its predecessor through a fresh fetch-only barrier.
                    if (f.draws && (!pipe_fb || f.draws_at_fb_barrier != f.draws))
                        f.broken_fb_chain = true;
                    if (pipe_fb) {
                        ++f.fb_draws;
                        f.draws_before_fb = f.draws;
                        if (!f.fb_barriers) f.fb_before_barrier = true;
                    }""",
        "emitter.cpp distinguish sparse feedback from a full feedback loop",
    )
    em = must_replace(
        em,
        "                case NM_CMD_WRITE_TIMESTAMP: break;",
        """                case NM_CMD_WRITE_TIMESTAMP:
                    // A timestamp must be emitted once, outside the per-tile body.
                    f.broken_fb_chain = true;
                    break;""",
        "emitter.cpp keep timestamp writes out of UBWC fetch replay",
    )
    # Keep SYSMEM-first by default on A690; when NM_PM4_EMIT_FLAG_PREFER_GMEM_1X or
    # NATIVE_METAL_PREFER_GMEM_1X=1 is explicitly enabled (M9 opt-in), keep A690-safe
    # high-value passes in 4 MiB on-chip GMEM (1x, no depth/stencil, no indirect, no cp_blit
    # store, <=16 tiles, and either multi-draw >=256K px or cleared >=1M px).
    em = must_replace(
        em,
        "                    const bool preferGmem1x = limits.prefer_gmem_1x || envPreferGmemTiled1x;\n"
        "                    const PassFacts facts = inspect_pass(ci, hdr.command_count, false);\n",
        "                    const bool preferGmem1x = limits.prefer_gmem_1x || envPreferGmemTiled1x;\n"
        "                    const PassFacts facts = inspect_pass(ci, hdr.command_count, false);\n"
        "                    const bool feedback = raster_order_feedback || facts.fb_mask || facts.fb_barriers;\n"
        """                    const uint64_t pixels = uint64_t(rp.render_width) * rp.render_height;
                    const bool a690_fb_target =
                        limits.chip_id == nm::pm4::a690::kChipIdA690 && preferGmem1x &&
                        facts.fb_mask == 1u && !facts.general_barrier && !facts.indirect &&
                        !raster_order_feedback && !pass_has_uav_writes && !resolve_mask &&
                        !oq_vis_va && !oq_vis_bytes && cur_pass_oq.slots.empty() &&
                        pixels <= 4194304u && rp.color_count == 1u && !rp.has_depth_stencil &&
                        rp.sample_count <= 1u && rp.reserved <= 1u && rp.colors[0].va &&
                        rp.colors[0].load_action == NM_LOAD_ACTION_LOAD &&
                        rp.colors[0].store_action == NM_STORE_ACTION_STORE;
                    // A single late color fetch on a large blended FP16 surface.
                    const bool a690_linear_fb = a690_fb_target && pixels >= 2000000u &&
                        facts.fb_draws == 1u && facts.fb_barriers == 1u && !facts.fb_before_barrier &&
                        facts.draws_at_fb_barrier == facts.draws_before_fb &&
                        facts.draws_before_fb >= 12u && facts.draws <= 32u &&
                        rp.colors[0].layout == NM_LAYOUT_LINEAR &&
                        rp.colors[0].pixel_format == NM_FMT_RGBA16_FLOAT;
                    // Load a full-size UBWC target once per tile for a chain of blends.
                    // Draw zero may either seed the tile or fetch its loaded contents.
                    const bool a690_ubwc_fb = a690_fb_target && pixels >= 262144u &&
                        facts.fb_draws >= 8u && facts.draws <= 96u && !facts.broken_fb_chain &&
                        facts.fb_barriers + 1u == facts.draws &&
                        rp.colors[0].layout == NM_LAYOUT_UBWC_4 &&
                        rp.colors[0].width == rp.render_width && rp.colors[0].height == rp.render_height &&
                        (rp.colors[0].pixel_format == NM_FMT_BGRA8_UNORM ||
                         rp.colors[0].pixel_format == NM_FMT_RGBA8_UNORM);
                    const bool a690_gmem_fb = a690_linear_fb || a690_ubwc_fb;
                    const bool a690_msaa_gmem =
                        limits.chip_id == nm::pm4::a690::kChipIdA690 &&
                        (rp.sample_count == 2u || rp.sample_count == 4u) &&
                        !feedback && !facts.general_barrier && !pass_has_uav_writes &&
                        rp.color_count <= 4u;
                    if (((!preferGmem1x && !a690_msaa_gmem) || (feedback && !a690_gmem_fb)) &&
                        rp.render_mode == NM_RENDER_MODE_GMEM &&
"""
        "                        can_fallback_to_sysmem(rp)) {\n"
        "                        rp.render_mode = NM_RENDER_MODE_SYSMEM;\n"
        "                    }\n",
        "emitter.cpp SYSMEM-first unless opt-in A690 GMEM",
    )
    em = must_replace(
        em,
        """                                        case NM_CMD_SET_GRAPHICS_BINDLESS:
                                        case NM_CMD_SET_SHADER_UBO:
                                        case NM_CMD_SET_FS_PREFETCH:
                                        case NM_CMD_WAIT_FENCE:
                                        case NM_CMD_SIGNAL_FENCE:
                                        case NM_CMD_BARRIER:
                                            break;""",
        """                                        case NM_CMD_SET_SHADER_UBO:
                                        case NM_CMD_SET_FS_PREFETCH:
                                        case NM_CMD_WAIT_FENCE:
                                        case NM_CMD_SIGNAL_FENCE:
                                        case NM_CMD_BARRIER:
                                            break;
                                        case NM_CMD_SET_GRAPHICS_BINDLESS:
                                            // An implicit scissor alone says little about coverage.
                                            // Check the first draw's fragment inputs for a large layer.
                                            if (a690_linear_fb && !sc_valid && !out.implicit_draws &&
                                                c.inline_args[0] == 1u) {
                                                out.large_input = false;
                                                for (const auto &rel : relocs_by_cmd[j]) {
                                                    if (rel.resource_index >= hdr.resource_count) return out;
                                                    const auto &src = resources[rel.resource_index];
                                                    if (src.token.kind == NM_RES_TEXTURE_2D &&
                                                        src.pixel_format == NM_FMT_RGBA16_FLOAT &&
                                                        uint64_t(src.width) * src.height >= pixels / 2u) {
                                                        out.large_input = true;
                                                        break;
                                                    }
                                                }
                                            }
                                            break;""",
        "emitter.cpp require a large initial source for the implicit feedback path",
    )
    em = must_replace(
        em,
        "                                            if (!sc_valid) return out;",
        """                                            if (!sc_valid) {
                                                if (!a690_linear_fb) return out;
                                                // Keep the full tile extent, but only count explicit
                                                // scissors when estimating useful drawing work.
                                                ++out.implicit_draws;
                                                ux0 = uy0 = 0u;
                                                ux1 = rp.render_width;
                                                uy1 = rp.render_height;
                                                break;
                                            }""",
        "emitter.cpp keep implicit draws outside the covered-area estimate",
    )
    em = must_replace(
        em,
        "                        bool fb_fetch_pre_vsc_demote = false;",
        """                        // Avoid a full tile load/store for a few small rectangles.
                        const bool large_prefix = scissor_clip.large_input && scissor_clip.implicit_draws >= 8u;
                        const uint64_t min_pixels = large_prefix
                            ? pixels / 4u : pixels + pixels / 2u;
                        const bool keep_linear_fb = a690_linear_fb && gmem_active_tiles >= 2u &&
                            scissor_clip.active && scissor_clip.draw_pixels >= min_pixels;
                        const bool keep_ubwc_fb = a690_ubwc_fb && gmem_active_tiles > 0u &&
                            (!facts.scissor || (scissor_clip.active && scissor_clip.draw_pixels >= pixels));
                        const bool keep_a690_fb = fused_spans.size() == 1u && plan.total_tiles <= 16u &&
                            (keep_linear_fb || keep_ubwc_fb);
                        bool fb_fetch_pre_vsc_demote = false;""",
        "emitter.cpp bound A690 full-surface feedback replay",
    )
    em = must_replace(
        em,
        "                            if (!pre_vsc_fb_guard_disabled() &&",
        """                            if (a690_gmem_fb) {
                                fb_fetch_pre_vsc_demote = !keep_a690_fb;
                            } else if (!pre_vsc_fb_guard_disabled() &&""",
        "emitter.cpp keep dense A690 feedback in GMEM",
    )
    # Each fetch rebind inserts LOAD_STATE6_FRAG (4 words), TEXMEMOBJ_BASE
    # (3), and TSIZE (2). Recompute after SDS can replace the recorded body.
    em = must_replace(
        em,
        "                        auto add_gmem_fb_fetch_budget = [&](GmemBudget &b, uint64_t fb_desc_dw) {",
        """                        constexpr uint32_t kInlineFbLoadWords = 9u;
                        auto inline_fb_body_words = [&](const GmemBudget &b) -> uint64_t {
                            if (sDisableInlineIb2FbLoad || !b.use_ib2 || body_fb_load_offsets.empty()) return 0;
                            const uint64_t words = uint64_t(body_batch.words.size()) +
                                uint64_t(body_fb_load_offsets.size()) * kInlineFbLoadWords;
                            return words <= 0xFFFFFu ? words : 0;
                        };
                        auto add_gmem_fb_fetch_budget = [&](GmemBudget &b, uint64_t fb_desc_dw) {""",
        "emitter.cpp size inline framebuffer loads with both descriptor addresses",
    )
    em = must_replace(
        em,
        """                            } else if (!sDisableInlineIb2FbLoad && b.use_ib2 &&
                                       static_cast<uint64_t>(body_batch.words.size()) +
                                           static_cast<uint64_t>(body_fb_load_offsets.size()) * 4ULL <= 0xFFFFFu) {
                                // Zero-split inline IB2 FB-load: splice 4-dw CP_LOAD_STATE6_FRAG(SB6_FS_TEX)
                                // directly into the single body IB2 block (1 IB2 call/tile instead of N+1).
                                const uint64_t merged_dw =
                                    static_cast<uint64_t>(body_batch.words.size()) +
                                    static_cast<uint64_t>(body_fb_load_offsets.size()) * 4ULL;""",
        "                            } else if (const uint64_t merged_dw = inline_fb_body_words(b)) {",
        "emitter.cpp budget the complete inline IB2 body",
    )
    em = must_replace(
        em,
        """                            const bool inline_ib2_fb_load =
                                !sDisableInlineIb2FbLoad &&
                                has_body_fb_loads &&
                                gmem_budget.use_ib2 &&
                                (static_cast<uint64_t>(body_batch.words.size()) +
                                     static_cast<uint64_t>(body_fb_load_offsets.size()) * 9ULL <= 0xFFFFFu);""",
        """                            const uint64_t inline_fb_dw = has_body_fb_loads ? inline_fb_body_words(gmem_budget) : 0;
                            const bool inline_ib2_fb_load = inline_fb_dw != 0;""",
        "emitter.cpp use the same IB2 size limit at emission",
    )
    em = must_replace(
        em,
        "merged_body.reserve(body_word_count + body_fb_load_offsets.size() * 9u);",
        "merged_body.reserve(inline_fb_dw);",
        "emitter.cpp reserve the budgeted IB2 body",
    )
    em = must_replace(
        em, "shift += 9u;", "shift += kInlineFbLoadWords;",
        "emitter.cpp shift patches by the inline load size",
    )
    em = must_replace(
        em,
        "                               uint32_t &out_num_tex) {",
        "                               uint32_t &out_num_tex, bool a690_gmem = false) {",
        "emitter.cpp identify A690 GMEM fetch descriptors",
    )
    em = must_replace(
        em,
        "gmem_fb_desc_words, gmem_fb_tex_count)) {",
        "gmem_fb_desc_words, gmem_fb_tex_count, a690_gmem_fb)) {",
        "emitter.cpp pass the A690 layout to both GMEM pack sites",
        count=2,
    )
    em = must_replace(
        em,
        "            dst[3] = 0u;\n        }\n    }\n    out_num_tex = num_tex;",
        """            dst[3] = 0u;
            if (a690_gmem) {
                // A690 GMEM starts at zero, an invalid VA for the linear texture
                // packer above. Replace just the address, preserving DW5 depth.
                const uint64_t address = nm::pm4::a690::kA690GmemBase + gmem_plan->color_gmem_offset[i];
                dst[4] = uint32_t(address);
                dst[5] = (dst[5] & ~A6XX_TEX_MEMOBJ_5_BASE_HI__MASK) |
                         A6XX_TEX_MEMOBJ_5_BASE_HI(uint32_t(address >> 32));
            }
        }
    }
    out_num_tex = num_tex;""",
        "emitter.cpp use the correct A690 tile address",
    )
    em = must_replace(
        em,
        "                            const bool gmem_fb_order = raster_order_feedback;",
        "                            const bool gmem_fb_order = raster_order_feedback || keep_a690_fb;",
        "emitter.cpp preserve primitive order within the fetch draw",
    )
    em = must_replace(
        em,
        "                                !sDisableDeferFbTileSync &&",
        "                                !keep_a690_fb && !sDisableDeferFbTileSync &&",
        "emitter.cpp complete tile loads before A690 feedback",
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
        "                                static const bool sA690StrictGmem = []() {\n"
        "                                    const char *e = std::getenv(\"NATIVE_METAL_A690_STRICT_GMEM\");\n"
        "                                    if (e && e[0] != '\\0') return e[0] != '0';\n"
        "#if defined(__APPLE__)\n"
        "                                    const char *p = ::getprogname();\n"
        "                                    return p && __builtin_strcmp(p, \"WindowServer\") == 0;\n"
        "#else\n"
        "                                    return false;\n"
        "#endif\n"
        "                                }();\n"
        "                                const bool a690_indirect_ok = !has_indirect_draw ||\n"
        "                                    (plan.total_tiles >= 1u && plan.total_tiles <= (sA690StrictGmem ? 1u : 16u));\n"
        "                                const bool a690_base_gmem = is_a690_chip && preferGmem1x &&\n"
        "                                    a690_indirect_ok && !any_color_uses_cp_blit_store &&\n"
        "                                    ((rp.sample_count ? rp.sample_count : 1u) == 1u) &&\n"
        "                                    (rp.color_count <= 4u);\n"
        "                                const uint32_t a690_min_draws = has_indirect_draw ? 1u : 2u;\n"
        "                                const bool a690_2d_gmem = a690_base_gmem && !rp.has_depth_stencil &&\n"
        "                                    (plan.total_tiles >= 1u && plan.total_tiles <= (sA690StrictGmem ? 16u : 24u)) &&\n"
        "                                    (((early_draw_count >= a690_min_draws && early_draw_count <= (sA690StrictGmem ? 48u : 128u) &&\n"
        "                                       early_rp_pixels >= 262144ULL)) ||\n"
        "                                     (early_rp_pixels >= 1000000ULL && any_clear && !any_load &&\n"
        "                                      early_draw_count >= 1u && early_draw_count <= (sA690StrictGmem ? 48u : 128u)));\n"
        "                                // 3D Color+Depth/MRT passes on A690 4 MiB GMEM (with PR #56 HW LRZ & Indirect Draw).\n"
        "                                const bool a690_3d_gmem = !sA690StrictGmem && a690_base_gmem && rp.has_depth_stencil &&\n"
        "                                    (plan.total_tiles >= 1u && plan.total_tiles <= 24u) &&\n"
        "                                    (early_draw_count >= a690_min_draws && early_draw_count <= 256u) &&\n"
        "                                    (early_rp_pixels >= 65536ULL) && (any_clear || !any_load);\n"
        "                                const bool a690_keep_gmem = a690_2d_gmem || a690_3d_gmem;\n"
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
    # Count actual scissor area per draw while the emitter builds the aligned
    # bounding box. Implicit draws do not contribute to the area estimate.
    em = must_replace(
        em,
        "                            NmA740GmemClipRect rect{};\n",
        "                            NmA740GmemClipRect rect{};\n"
        "                            uint64_t draw_pixels = 0;\n"
        "                            uint32_t implicit_draws = 0u;\n"
        "                            bool large_input = false;\n"
        "                            bool has_simple_draw = false;\n"
        "                            bool instanced = false;\n",
        "emitter.cpp track scissored draw area",
    )
    em = must_replace(
        em,
        "                                                ux0 = std::min(ux0, sx0);\n",
        """                                                out.draw_pixels += uint64_t(sx1 - sx0) * (sy1 - sy0);
                                                const bool indexed = c.opcode == NM_CMD_DRAW_INDEXED_PRIMITIVES;
                                                const uint32_t vertices = indexed ? uint32_t(c.inline_args[2])
                                                                                  : uint32_t(c.inline_args[1] >> 32);
                                                const uint32_t instances = indexed ? uint32_t(c.inline_args[2] >> 32)
                                                                                   : uint32_t(c.inline_args[2]);
                                                out.has_simple_draw |= vertices <= 6u;
                                                out.instanced |= instances != 1u;
                                                ux0 = std::min(ux0, sx0);
""",
        "emitter.cpp sum clamped nonempty scissors",
    )
    em = must_replace(
        em,
        "                        const bool high_tile_pre_vsc_demote =\n",
        """                        // A690 GMEM loads and stores the entire bounding box. Prefer
                        // direct rendering for sparse linear FP16 passes with little overdraw.
                        const auto &box = scissor_clip.rect;
                        const uint64_t box_pixels = uint64_t(box.x1 - box.x0) * (box.y1 - box.y0);
                        // Single triangles and quads can fill the entire scissor. Complex UI
                        // meshes often shade only a thin border within each rectangle.
                        const uint64_t sparse_limit = scissor_clip.has_simple_draw
                            ? box_pixels / 2u : box_pixels + box_pixels / 4u;
                        const bool a690_sparse_linear =
                            limits.chip_id == nm::pm4::a690::kChipIdA690 && preferGmem1x &&
                            scissor_clip.active && gmem_active_tiles >= 2u && plan.total_tiles <= 16u &&
                            !scissor_clip.instanced && scissor_clip.draw_pixels <= sparse_limit &&
                            fused_spans.size() == 1u && rp.color_count == 1u && !rp.has_depth_stencil &&
                            rp.sample_count <= 1u && !pass_has_indirect_draw && !pass_has_uav_writes &&
                            !feedback && !is_fb_fetch_pass && !has_general_midpass_barrier &&
                            !oq_vis_va && !oq_vis_bytes && cur_pass_oq.slots.empty() &&
                            rp.colors[0].layout == NM_LAYOUT_LINEAR &&
                            rp.colors[0].pixel_format == NM_FMT_RGBA16_FLOAT &&
                            rp.colors[0].load_action == NM_LOAD_ACTION_LOAD &&
                            rp.colors[0].store_action == NM_STORE_ACTION_STORE;
                        const bool high_tile_pre_vsc_demote =
                            a690_sparse_linear ||
""",
        "emitter.cpp A690 sparse linear load/store policy",
    )
    # Propagate A690 UBWC4 FLAG_MRTS into GMEM body_scratch so per-draw PSO binds preserve it.
    for anchor, dst, pre in (
        ("body_scratch.clear_dirty_domains();", "body_scratch", "preamble_scratch"),
        ("p2_pstate.color_count = cand_rp.color_count;", "cand_seam_p2_w", "cand_pre_w"),
    ):
        em = must_replace(
            em,
            anchor,
            anchor + "\n"
            f"                            {dst}.set_a690_rb_render_flag_mrts({pre}.a690_rb_render_flag_mrts());",
            f"emitter.cpp inherit validated GMEM FLAG_MRTS for {dst}",
        )
    # A690 (A6XX Gen4) has instr_cache_size=127 (Mesa freedreno_devices.py:210-223, 634-648;
    # tu_cmd_buffer.cc:8572-8599 applies to all generations). Keep upstream cs_instrlen_wa
    # (instrlen > 127u) enabled for large compute kernels (e.g. QuartzCore compute_simd_blur_27=264).
    # Propagate A6XX clear-depth metadata, reuse flag, and 512B FC cap into GMEM draw states
    # (gmem_pstate, bin_pstate, sds_pstate) so per-draw fc_dir_match works in GMEM.
    em = must_replace(
        em,
        "uint8_t gmem_lrz_init_prev_dir = 0u;\n",
        "uint8_t gmem_lrz_init_prev_dir = 0u;\n"
        "                        uint32_t gmem_lrz_init_clear_depth_bits = 0u;\n"
        "                        bool gmem_lrz_init_clear_depth_valid = false;\n"
        "                        const uint32_t gmem_lrz_blk_w = (rp.render_width + 7u) / 8u;\n"
        "                        const uint32_t gmem_lrz_blk_h = (rp.render_height + 7u) / 8u;\n"
        "                        const uint32_t gmem_lrz_fc_bytes = (((gmem_lrz_blk_w + 15u) / 16u) * ((gmem_lrz_blk_h + 3u) / 4u) + 7u) / 8u;\n",
        "emitter.cpp declare gmem_lrz clear-depth metadata + 512B FC cap",
    )
    em = must_replace(
        em,
        "                            if (ds.load_action == NM_LOAD_ACTION_CLEAR) {\n"
        "                                gmem_lrz_eligible = true;\n",
        "                            if (ds.load_action == NM_LOAD_ACTION_CLEAR && gmem_lrz_fc_bytes <= 512u) {\n"
        "                                gmem_lrz_eligible = true;\n"
        "                                gmem_lrz_init_clear_depth_bits = ds.clear_value[0];\n"
        "                                gmem_lrz_init_clear_depth_valid = (ds.clear_value[0] == 0x00000000u || ds.clear_value[0] == 0x3F800000u);\n",
        "emitter.cpp GMEM clear-pass LRZ metadata",
    )
    em = must_replace(
        em,
        "                                        gmem_lrz_init_prev_dir = s.prev_dir;\n"
        "                                        break;\n",
        "                                        if (gmem_lrz_fc_bytes <= 512u) {\n"
        "                                            gmem_lrz_init_prev_dir = s.prev_dir;\n"
        "                                            gmem_lrz_init_clear_depth_bits = s.clear_depth_bits;\n"
        "                                            gmem_lrz_init_clear_depth_valid = (s.clear_depth_bits == 0x00000000u || s.clear_depth_bits == 0x3F800000u);\n"
        "                                        } else {\n"
        "                                            gmem_lrz_eligible = false;\n"
        "                                            gmem_lrz_is_reuse = false;\n"
        "                                            gmem_lrz_reuse_slot = -1;\n"
        "                                        }\n"
        "                                        break;\n",
        "emitter.cpp GMEM reuse-pass LRZ metadata",
    )
    for st_name in ("gmem_pstate", "bin_pstate", "sds_pstate"):
        em = must_replace(
            em,
            f"{st_name}.lrz.prev_dir = gmem_lrz_init_prev_dir;",
            f"{st_name}.lrz.prev_dir = gmem_lrz_init_prev_dir;\n"
            f"                                    {st_name}.lrz.is_reuse = gmem_lrz_is_reuse;\n"
            f"                                    {st_name}.lrz.clear_depth_bits = gmem_lrz_init_clear_depth_bits;\n"
            f"                                    {st_name}.lrz.clear_depth_valid = gmem_lrz_init_clear_depth_valid;",
            f"emitter.cpp propagate LRZ metadata into {st_name}",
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
        "const auto upd = SP_UPDATE_CNTL(A6XX, .cs_bindless = 0xFFu);\n"
        "                    st = writer.emit_reg32(upd);",
        "st = writer.emit_a690_cs_bindless_update();",
        "emitter.cpp direct CS bindless update",
    )
    em = must_replace(
        em,
        "st = writer.emit_reg32(SP_UPDATE_CNTL(A6XX, .cs_bindless = 0xFFu));",
        "st = writer.emit_a690_cs_bindless_update();",
        "emitter.cpp indirect CS bindless update",
    )
    # Two mirrored 64-bit base writes (3 + 3), SP_UPDATE (2), invalidate (2).
    em = must_replace(
        em,
        "writer.ensure_budget(8, n_bos + 1, n_relocs, NM_IB_SEG_CONTAINS_COMPUTE);",
        "writer.ensure_budget(10, n_bos + 1, n_relocs, NM_IB_SEG_CONTAINS_COMPUTE);",
        "emitter.cpp NM_CMD_SET_COMPUTE_BINDLESS budget",
    )
    # A690 (A6XX) lacks A7XX_TPL1_A2D_BLT_CNTL (0xB2D2) TEX_IMG_BUFFER / start_offset_texels;
    # keep A7XX TEX_IMG_BUFFER disabled, and route unaligned 4B-aligned linear B2T/T2B copies
    # (> 512 B, non-overlapping) through pure A6XX_TEX_2D k-interleaved A2D blits instead of
    # slow CP_MEMCPY / 8B CP_MEM_TO_MEM loops (opt-out: NATIVE_METAL_DISABLE_A690_LINEAR_A2D=1).
    em = must_replace(
        em,
        "} // namespace\n"
        "\n"
        "static NmEmitStatus emit_command_batch_opts(const uint8_t *batch_bytes, size_t batch_len,\n",
        "} // namespace\n"
        "\n"
        "static inline bool a690_linear_rows_a2d_disabled() {\n"
        "    const char *v = getenv(\"NATIVE_METAL_DISABLE_A690_LINEAR_A2D\");\n"
        "    return v && v[0] && v[0] != '0';\n"
        "}\n"
        "\n"
        "// Copies `rows` rows of `row_bytes` bytes between two non-overlapping linear, 4B-aligned\n"
        "// layouts on A690 using pure A6XX_TEX_2D blits (32-bit raw texels, no A7XX TEX_IMG_BUFFER).\n"
        "// Adapted from sqlsec/Snapdragon-Hackintosh PR #136 (MIT): 64B-round each base with x offset,\n"
        "// and interleave k <= 16 row groups so k * pitch is 64B-aligned and >= (sx_max + width) * 4.\n"
        "template <typename AttachRefs>\n"
        "static NmEmitStatus emit_a690_linear_rows_a2d(IbWriter &writer, uint64_t src, uint32_t src_pitch,\n"
        "                                              uint64_t dst, uint32_t dst_pitch, uint64_t row_bytes,\n"
        "                                              uint32_t rows, uint32_t bo_refs, uint32_t relocs,\n"
        "                                              AttachRefs attach_refs) {\n"
        "    constexpr uint32_t kMaxPitch = 0x1FFFC0u; // TPL1_A2D_SRC_TEXTURE_PITCH: 21-bit 64B-aligned\n"
        "    constexpr uint64_t kStripBytes = 32768u;  // 8192 texels (multiple of 64; sx+width <= 8207)\n"
        "    enum a3xx_color_swap swap{};\n"
        "    enum a6xx_2d_ifmt ifmt{};\n"
        "    bool srgb = false;\n"
        "    const enum a6xx_format fmt = map_copy_pixel_format(NM_FMT_R32_UINT, swap, ifmt, srgb);\n"
        "    const auto phase = [](uint32_t pitch) -> uint32_t {\n"
        "        return (pitch & 63u) ? (64u / (pitch & (0u - pitch))) : 1u;\n"
        "    };\n"
        "    uint32_t groups = std::max(phase(src_pitch), phase(dst_pitch));\n"
        "    const uint64_t max_strip = std::min<uint64_t>(kStripBytes, row_bytes);\n"
        "    while (groups < rows &&\n"
        "           (static_cast<uint64_t>(groups) * src_pitch < max_strip + 60ULL ||\n"
        "            static_cast<uint64_t>(groups) * dst_pitch < max_strip + 60ULL)) {\n"
        "        if (static_cast<uint64_t>(groups) * 2ULL * std::max(src_pitch, dst_pitch) > kMaxPitch) {\n"
        "            groups = rows;\n"
        "            break;\n"
        "        }\n"
        "        groups *= 2u;\n"
        "    }\n"
        "    const bool single = static_cast<uint64_t>(groups) * std::max(src_pitch, dst_pitch) > kMaxPitch;\n"
        "    if (single || groups > rows) groups = rows;\n"
        "    const bool one_row = (groups == rows);\n"
        "    const uint32_t src_step = one_row ? static_cast<uint32_t>(kStripBytes + 64u) : (src_pitch * groups);\n"
        "    const uint32_t dst_step = one_row ? static_cast<uint32_t>(kStripBytes + 64u) : (dst_pitch * groups);\n"
        "\n"
        "    const auto state = [&]() -> NmEmitStatus {\n"
        "        NmEmitStatus st = attach_refs();\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        st = writer.emit_disable_all_draw_states();\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        const uint32_t marker = pack_set_marker(RM6_BLIT2DSCALE);\n"
        "        st = writer.emit_pkt7(CP_SET_MARKER, &marker, 1);\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        st = writer.emit_reg32(A6XX_RB_A2D_PIXEL_CNTL(.pixel_op = PIXEL_OP_DISABLED));\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        st = writer.emit_reg32(A6XX_RB_A2D_BLT_CNTL(\n"
        "            .rotate = ROTATE_0, .color_format = fmt, .scissor = true, .mask = 0xFu,\n"
        "            .ifmt = ifmt, .raster_mode = TYPE_TILED));\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        st = writer.emit_reg32(GRAS_A2D_BLT_CNTL(\n"
        "            A6XX, .rotate = ROTATE_0, .color_format = fmt, .scissor = true, .mask = 0xFu,\n"
        "            .ifmt = ifmt, .raster_mode = TYPE_TILED));\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        st = writer.emit_reg32(SP_A2D_OUTPUT_INFO(\n"
        "            A6XX, .half_precision = false, .ifmt_type = map_a2d_output_ifmt_type(NM_FMT_R32_UINT),\n"
        "            .color_format = fmt, .srgb = false, .mask = 0xFu));\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        const uint32_t no_flags[3] = {0u, 0u, 0u};\n"
        "        st = writer.emit_pkt4(__TPL1_A2D_SRC_TEXTURE_FLAG_BASE<A6XX>({}).reg, no_flags, 3);\n"
        "        if (st != NM_EMIT_OK) return st;\n"
        "        return writer.emit_pkt4(REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, no_flags, 3);\n"
        "    };\n"
        "\n"
        "    bool ready = false;\n"
        "    for (uint32_t g = 0; g < groups; ++g) {\n"
        "        const uint32_t height = (rows - g + groups - 1u) / groups;\n"
        "        for (uint64_t at = 0; at < row_bytes; at += kStripBytes) {\n"
        "            const uint32_t width = static_cast<uint32_t>(std::min(kStripBytes, row_bytes - at) / 4u);\n"
        "            const uint64_t from = src + static_cast<uint64_t>(g) * src_pitch + at;\n"
        "            const uint64_t to = dst + static_cast<uint64_t>(g) * dst_pitch + at;\n"
        "            const uint64_t from_base = from & ~63ULL, to_base = to & ~63ULL;\n"
        "            const uint32_t sx = static_cast<uint32_t>(from - from_base) / 4u;\n"
        "            const uint32_t dx = static_cast<uint32_t>(to - to_base) / 4u;\n"
        "            const uint32_t seg = writer.segment_count();\n"
        "            NmEmitStatus st = writer.ensure_budget(72, bo_refs, relocs, NM_IB_SEG_CONTAINS_BLIT);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            if (!ready || writer.segment_count() != seg) {\n"
        "                st = state();\n"
        "                if (st != NM_EMIT_OK) return st;\n"
        "                ready = true;\n"
        "            }\n"
        "            const auto src_info = TPL1_A2D_SRC_TEXTURE_INFO(\n"
        "                A6XX, .color_format = fmt, .tile_mode = TILE6_LINEAR, .color_swap = swap, .flags = false,\n"
        "                .srgb = false, .samples = MSAA_ONE, .unk20 = true, .unk22 = true);\n"
        "            const uint32_t src_regs[5] = {\n"
        "                static_cast<uint32_t>(src_info.value),\n"
        "                static_cast<uint32_t>(TPL1_A2D_SRC_TEXTURE_SIZE(A6XX, .width = sx + width, .height = height).value),\n"
        "                static_cast<uint32_t>(from_base & 0xFFFFFFFFu),\n"
        "                static_cast<uint32_t>((from_base >> 32u) & 0xFFFFFFFFu),\n"
        "                static_cast<uint32_t>(TPL1_A2D_SRC_TEXTURE_PITCH(A6XX, .pitch = src_step).value),\n"
        "            };\n"
        "            st = writer.emit_pkt4(src_info.reg, src_regs, 5);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            const auto dst_info = A6XX_RB_A2D_DEST_BUFFER_INFO(\n"
        "                .color_format = fmt, .tile_mode = TILE6_LINEAR, .color_swap = swap, .flags = false,\n"
        "                .srgb = false, .samples = MSAA_ONE);\n"
        "            const uint32_t dst_regs[4] = {\n"
        "                static_cast<uint32_t>(dst_info.value),\n"
        "                static_cast<uint32_t>(to_base & 0xFFFFFFFFu),\n"
        "                static_cast<uint32_t>((to_base >> 32u) & 0xFFFFFFFFu),\n"
        "                static_cast<uint32_t>(A6XX_RB_A2D_DEST_BUFFER_PITCH(.rb_a2d_dest_buffer_pitch = dst_step).value),\n"
        "            };\n"
        "            st = writer.emit_pkt4(dst_info.reg, dst_regs, 4);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            const auto tl = GRAS_A2D_DEST_TL(A6XX, .x = dx, .y = 0);\n"
        "            const auto br = GRAS_A2D_DEST_BR(A6XX, .x = dx + width - 1u, .y = height - 1u);\n"
        "            const uint32_t rect[2] = {static_cast<uint32_t>(tl.value), static_cast<uint32_t>(br.value)};\n"
        "            st = writer.emit_pkt4(tl.reg, rect, 2);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            const auto x0 = GRAS_A2D_SRC_XMIN(A6XX, .gras_a2d_src_xmin = static_cast<int32_t>(sx));\n"
        "            const auto x1 = GRAS_A2D_SRC_XMAX(A6XX, .gras_a2d_src_xmax = static_cast<int32_t>(sx + width - 1u));\n"
        "            const auto y0 = GRAS_A2D_SRC_YMIN(A6XX, .gras_a2d_src_ymin = 0);\n"
        "            const auto y1 = GRAS_A2D_SRC_YMAX(A6XX, .gras_a2d_src_ymax = static_cast<int32_t>(height - 1u));\n"
        "            const uint32_t window[4] = {static_cast<uint32_t>(x0.value), static_cast<uint32_t>(x1.value),\n"
        "                                        static_cast<uint32_t>(y0.value), static_cast<uint32_t>(y1.value)};\n"
        "            st = writer.emit_pkt4(x0.reg, window, 4);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            const auto sc_tl = GRAS_A2D_SCISSOR_TL(A6XX, .x = dx, .y = 0);\n"
        "            const auto sc_br = GRAS_A2D_SCISSOR_BR(A6XX, .x = dx + width - 1u, .y = height - 1u);\n"
        "            const uint32_t scissor[2] = {static_cast<uint32_t>(sc_tl.value), static_cast<uint32_t>(sc_br.value)};\n"
        "            st = writer.emit_pkt4(sc_tl.reg, scissor, 2);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "            const uint32_t blit = static_cast<uint32_t>(CP_BLIT_0(.op = BLIT_OP_SCALE).value);\n"
        "            st = writer.emit_pkt7(CP_BLIT, &blit, 1);\n"
        "            if (st != NM_EMIT_OK) return st;\n"
        "        }\n"
        "    }\n"
        "    return NM_EMIT_OK;\n"
        "}\n"
        "\n"
        "static NmEmitStatus emit_command_batch_opts(const uint8_t *batch_bytes, size_t batch_len,\n",
        "emitter.cpp inject emit_a690_linear_rows_a2d",
    )
    em = must_replace(
        em,
        "            if (!((tbase >= cp.buf_va + bspan) || (cp.buf_va >= tbase + tspan))) return false;\n"
        "            const bool contig = (eff_ch == 1u) || (cp.buf_bytes_per_row == rb && cp.tex_bytes_per_row == rb);\n",
        "            if (!((tbase >= cp.buf_va + bspan) || (cp.buf_va >= tbase + tspan))) return false;\n"
        "            if (!a690_linear_rows_a2d_disabled() && (rb * static_cast<uint64_t>(eff_ch) > 512ULL) && eff_ch <= 0x3FFFu) {\n"
        "                return false;\n"
        "            }\n"
        "            const bool contig = (eff_ch == 1u) || (cp.buf_bytes_per_row == rb && cp.tex_bytes_per_row == rb);\n",
        "emitter.cpp exclude A690 linear A2D rows from is_cp_memcpy_blit_rec",
    )
    em = must_replace(
        em,
        "                    const bool use_b2t_cp_memcpy =\n"
        "                        !disable_b2t_cp_memcpy && b2t_non_overlapping &&\n"
        "                        ((b2t_contiguous && contiguous_dwords >= 8ULL) ||\n"
        "                         (!b2t_contiguous && row_dwords >= 8ULL));\n"
        "\n"
        "                    if (use_b2t_cp_memcpy) {\n",
        "                    if (!a690_linear_rows_a2d_disabled() && b2t_non_overlapping &&\n"
        "                        (row_bytes * static_cast<uint64_t>(cp.copy_height) > 512ULL) &&\n"
        "                        cp.copy_height <= 0x3FFFu) {\n"
        "                        st = emit_a690_linear_rows_a2d(\n"
        "                            writer,\n"
        "                            b2t ? cp.buf_va : tex_base_va,\n"
        "                            b2t ? cp.buf_bytes_per_row : cp.tex_bytes_per_row,\n"
        "                            b2t ? tex_base_va : cp.buf_va,\n"
        "                            b2t ? cp.tex_bytes_per_row : cp.buf_bytes_per_row,\n"
        "                            row_bytes, cp.copy_height, n_bos + 2, n_relocs, attach_cmd_refs);\n"
        "                        if (st != NM_EMIT_OK) return st;\n"
        "                        break;\n"
        "                    }\n"
        "                    const bool use_b2t_cp_memcpy =\n"
        "                        !disable_b2t_cp_memcpy && b2t_non_overlapping &&\n"
        "                        ((b2t_contiguous && contiguous_dwords >= 8ULL) ||\n"
        "                         (!b2t_contiguous && row_dwords >= 8ULL));\n"
        "\n"
        "                    if (use_b2t_cp_memcpy) {\n",
        "emitter.cpp dispatch unaligned linear B2T/T2B through emit_a690_linear_rows_a2d",
    )
    em = must_replace(
        em,
        '    static const bool sDisableB2tUnalignedA2d = []() {\n'
        '        const char *v = getenv("NATIVE_METAL_DISABLE_B2T_UNALIGNED_A2D");\n'
        "        return v && v[0] && v[0] != '0';\n"
        '    }();\n',
        '    // No A7XX TEX_IMG_BUFFER / start_offset_texels on FD690, even with overrides.\n'
        '    constexpr bool sDisableB2tUnalignedA2d = true;\n',
        "emitter.cpp disable A7XX unaligned B2T A2D on A690",
    )
    em = stage_buffer_a2d(em)
    # One or more whole CCU lines need no partial-line head/tail handling.
    # Keep the existing conservative flush when the next fill is small.
    em = must_replace(em, "if (!enable_a2d_fill || size_bytes < 512u) {",
                      """const bool whole_lines = !((dst_va | size_bytes) & 255u);
                if (!enable_a2d_fill || (size_bytes < 512u && !whole_lines)) {""",
                      "A690 aligned 256-byte fill")
    # Order CP_ALWAYS_ON_COUNTER after preceding GPU work, even for an
    # unbarriered sample. The existing six-dword budget covers both waits.
    stamp = em.index("            case NM_CMD_WRITE_TIMESTAMP: {")
    packet = em.index("                const auto r2m0 = CP_REG_TO_MEM_0(", stamp)
    em = em[:packet] + """                st = writer.emit_pkt7(CP_WAIT_FOR_IDLE, nullptr, 0);
                if (st != NM_EMIT_OK) return st;
                st = writer.emit_pkt7(CP_WAIT_FOR_ME, nullptr, 0);
                if (st != NM_EMIT_OK) return st;
""" + em[packet:]
    em = stage_gmem_policy(em)
    em = stage_indirect_compute(em)
    em = stage_vsc(em)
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


def stage_buffer_a2d(em: str) -> str:
    # Both CP run classifiers use this predicate. Avoid partial RM6_BLIT2DSCALE
    # copies with a CP head/tail if the two addresses can never align together.
    em = must_replace(
        em,
        "        if ((s & 63u) != (d & 63u)) return false;\n"
        "        return (d >= s + sz) || (s >= d + sz);",
        """        if (s > UINT64_MAX - sz || d > UINT64_MAX - sz) return false;
        if (((s ^ d) & 63u) && a690_linear_rows_a2d_disabled()) return false;
        return (d >= s + sz) || (s >= d + sz);""", "CopyBuf A2D classifier")
    anchor = "                    const uint64_t head_misalign = (64u - (cur_dst & 63u)) & 63u;"
    em = must_replace(em, anchor, """                    if ((cur_src ^ cur_dst) & 63u) {
                        // Interleaved R32_UINT rows handle independent src/dst X.
                        // Bound each slice to the existing 14-bit height limit.
                        constexpr uint32_t pitch = 16384u;
                        while (rem) {
                            const uint32_t rows = static_cast<uint32_t>(
                                std::clamp<uint64_t>(rem / pitch, 1u, 0x3fffu));
                            const uint64_t width = std::min<uint64_t>(rem, pitch);
                            st = emit_a690_linear_rows_a2d(writer, cur_src, pitch, cur_dst, pitch,
                                width, rows, n_bos + 2, n_relocs, attach_cmd_refs);
                            if (st != NM_EMIT_OK) return st;
                            cur_src += width * rows;
                            cur_dst += width * rows;
                            rem -= width * rows;
                        }
                        st = writer.ensure_budget(80, 0, 0, NM_IB_SEG_CONTAINS_BLIT);
                        if (st != NM_EMIT_OK) return st;
                        st = writer.emit_a740_barrier(true, true, true);
                        if (st != NM_EMIT_OK) return st;
                        break;
                    }
""" + anchor, "CopyBuf mismatched offsets")
    # The interleaved B2T/T2B dispatch previously exited before the upstream
    # A2D completion barrier. A subsequent CP copy or shader can consume it.
    anchor = "                            row_bytes, cp.copy_height, n_bos + 2, n_relocs, attach_cmd_refs);"
    return must_replace(em, anchor, anchor + """
                        if (st != NM_EMIT_OK) return st;
                        st = writer.ensure_budget(80, 0, 0, NM_IB_SEG_CONTAINS_BLIT);
                        if (st != NM_EMIT_OK) return st;
                        st = writer.emit_a740_barrier(true, true, true);""", "close linear A2D writes")


def stage_gmem_policy(em: str) -> str:
    # Memoryless textures also have tokens and VAs. Use actions as the
    # observable transient hint, never drop a VA or rewrite a store/resolve.
    em = must_replace(
        em,
        "                    const bool preferGmem1x = limits.prefer_gmem_1x || envPreferGmemTiled1x;",
        "                    const bool prefer_requested = limits.prefer_gmem_1x || envPreferGmemTiled1x;",
        "preserve explicit preference")
    anchor = "                    const bool feedback = raster_order_feedback || facts.fb_mask || facts.fb_barriers;"
    em = must_replace(em, anchor, anchor + """
                    const bool a690_transient = [&] {
                        if (limits.chip_id != nm::pm4::a690::kChipIdA690 ||
                            rp.render_mode != NM_RENDER_MODE_GMEM || rp.sample_count > 1u ||
                            rp.reserved > 1u || feedback || facts.general_barrier ||
                            pass_has_uav_writes || resolve_mask || facts.indirect) return false;
                        auto transient = [](uint32_t load, uint32_t store) {
                            return load != NM_LOAD_ACTION_LOAD && store == NM_STORE_ACTION_DONT_CARE;
                        };
                        for (uint32_t i = 0; i < rp.color_count; ++i) {
                            const auto &a = rp.colors[i];
                            if (a.pixel_format != NM_FMT_NONE &&
                                transient(a.load_action, a.store_action)) return true;
                        }
                        if (!rp.has_depth_stencil) return false;
                        const auto &ds = rp.depth_stencil;
                        if (transient(ds.load_action, ds.store_action)) return true;
                        return (ds.flags & NM_ATT_FLAG_HAS_STENCIL_ACTIONS) &&
                            transient((ds.flags >> NM_ATT_FLAG_STENCIL_LOAD_SHIFT) & NM_ATT_FLAG_STENCIL_LOAD_MASK,
                                      (ds.flags >> NM_ATT_FLAG_STENCIL_STORE_SHIFT) & NM_ATT_FLAG_STENCIL_STORE_MASK);
                    }();
                    const bool preferGmem1x = prefer_requested || a690_transient;""", "transient 1x policy")
    # Let short adjacent passes reach the existing full seam checks. No
    # changes to alias, state reset, query, barrier or capacity validation.
    return must_replace(em,
        "                                const bool a690_keep_gmem = a690_2d_gmem || a690_3d_gmem;",
        """                                const bool a690_merge_candidate = [&] {
                                    if (!a690_base_gmem || sA690StrictGmem || pass_has_uav_writes ||
                                        facts.general_barrier || resolve_mask || oq_vis_va ||
                                        rp.has_depth_stencil || rp.color_count != 1u ||
                                        rp.colors[0].store_action != NM_STORE_ACTION_STORE ||
                                        plan.total_tiles != 1u || !early_draw_count ||
                                        facts.end + 1u >= hdr.command_count) return false;
                                    const auto &next = commands[facts.end + 1u];
                                    NmRenderPassBeginPayload rp2{};
                                    if (next.opcode != NM_CMD_BEGIN_PASS || next.inline_args[3] ||
                                        next.payload_bytes < sizeof(rp2)) return false;
                                    std::memcpy(&rp2, batch_bytes + hdr.payload_offset + next.payload_offset,
                                                sizeof(rp2));
                                    return rp2.render_mode == NM_RENDER_MODE_GMEM && !rp2.has_depth_stencil &&
                                        rp2.color_count == 1u && rp2.colors[0].va == rp.colors[0].va &&
                                        rp2.colors[0].load_action == NM_LOAD_ACTION_LOAD;
                                }();
                                const bool a690_keep_transient = a690_base_gmem && a690_transient &&
                                    plan.total_tiles <= 24u && !sA690StrictGmem;
                                const bool a690_keep_gmem = a690_keep_transient || a690_merge_candidate ||
                                    a690_2d_gmem || a690_3d_gmem;""", "keep GMEM through fusion checks")


def stage_indirect_compute(em: str) -> str:
    # The indirect packet always consumes three words, even when the shader
    # has no num_workgroups constant. Rust puts the argument BO in this span.
    start = em.index("                bool need_scratch_copy = false;", em.index("case NM_CMD_DISPATCH_COMPUTE_INDIRECT: {"))
    end = em.index("                    if ((indirect_va & 0xFULL)", start)
    if em[start:end].count("if (rem < 12ULL)") != 1:
        raise ValueError("unexpected indirect dispatch bounds check")
    return em[:start] + """                bool need_scratch_copy = false;
                uint64_t remaining = 0;
                for (uint32_t r = 0; r < cmd.resource_count; ++r) {
                    const auto &addr = resources[cmd.resource_start + r].gpu_addr;
                    if (!addr.va || indirect_va < addr.va) continue;
                    const uint64_t off = indirect_va - addr.va;
                    if (off < addr.size_bytes) {
                        remaining = addr.size_bytes - off;
                        break;
                    }
                }
                if (remaining < 12u || indirect_va > UINT64_MAX - 11u)
                    return NM_EMIT_ERR_BOUNDS_OVERFLOW;
                if (need_wg_load) {
                    const bool has_16b_room = remaining >= 16u;
""" + em[end:]


def stage_vsc(em: str) -> str:
    # Same exact opt-in as the Rust VSC allocator. No A750 simultaneous
    # binning, scratch visibility snapshots, ABS_MASK or empty-tile skip.
    anchor = "bool hw_vsc_disabled(uint32_t chip_id) {"
    em = must_replace(em, anchor, anchor + r'''
    if (chip_id == nm::pm4::a690::kChipIdA690) {
        static const bool disabled = [] {
            const char *v = std::getenv("NATIVE_METAL_DISABLE_HW_VSC");
            const char *skip = std::getenv("NATIVE_METAL_DISABLE_VSC_OVERFLOW_TEST");
            return !v || v[0] != '0' || v[1] != '\0' || (skip && *skip && *skip != '0');
        }();
        return disabled;
    }''', "FD690 explicit VSC opt-in")
    # LRZ eligibility is decided before the VS-only IB can be accepted.
    # A BO alone cannot guarantee that a multi-tile pass actually bins.
    em = must_replace(em, "                            (plan.total_tiles >= 2u &&\n"
                      "                             !hw_vsc_disabled(limits.chip_id) &&",
                      "                            (limits.chip_id != nm::pm4::a690::kChipIdA690 &&\n"
                      "                             plan.total_tiles >= 2u && !hw_vsc_disabled(limits.chip_id) &&",
                      "FD690 keep multi-tile LRZ independent of VSC allocation")
    anchor = "                        const bool vsc_pipes_ok = vsc_bo_ready && gmem_budget.use_ib2 &&"
    em = must_replace(em, anchor, """                        // First FD690 qualification envelope. The vertex cap is policy,
                        // not an estimate of the hardware stream encoding.
                        auto a690_vsc_safe = [&]() {
                            if (limits.chip_id != nm::pm4::a690::kChipIdA690) return false;
                            if ((limits.vsc_bo_va & 4095u) ||
                                limits.vsc_bo_va > UINT64_MAX - limits.vsc_bo_bytes ||
                                !rp.has_depth_stencil || rp.sample_count > 1u || rp.reserved > 1u ||
                                rp.color_count > 4u || plan.total_tiles > 24u || pass_draw_count > 256u ||
                                pass_has_indirect_draw || pass_has_uav_writes || feedback || is_fb_fetch_pass ||
                                resolve_mask || oq_vis_va || !cur_pass_oq.slots.empty() ||
                                fused_spans.size() != 1u || pass_body_has_sync_or_uav_write(ci, end_ci))
                                return false;
                            uint64_t vertices = 0;
                            for (uint32_t j = ci + 1u; j < end_ci; ++j) {
                                const auto &c = commands[j];
                                if (c.opcode == NM_CMD_DRAW_PRIMITIVES) {
                                    vertices += (c.inline_args[1] >> 32) * uint32_t(c.inline_args[2]);
                                } else if (c.opcode == NM_CMD_DRAW_INDEXED_PRIMITIVES) {
                                    vertices += (c.inline_args[2] >> 32) * uint32_t(c.inline_args[2]);
                                }
                                if (vertices > 65536u) return false;
                            }
                            return vertices > 0u;
                        };
""" + anchor + "\n                            a690_vsc_safe() &&", "FD690 direct 3D VSC policy")
    # Gen6 SET_BIN_DATA5_OFFSET reads real VSC registers. Reissue the
    # three address pairs per tile, as in tu_render_tile_select (1565-1575).
    anchor = "                                    st = emit_gmem_tile_begin(writer, rp, plan, tx, ty,"
    em = must_replace(em, anchor, """                                    if (run_hw_vsc) {
                                        st = emit_gmem_vsc_pseudo_regs(writer, limits.vsc_bo_va, &vsc_plan);
                                        if (st != NM_EMIT_OK) return st;
                                    }
""" + anchor, "restore Gen6 VSC bases per tile")
    return must_replace(em, "static_cast<uint64_t>(gmem_active_tiles) * 28ULL)",
                        "static_cast<uint64_t>(gmem_active_tiles) * (28ULL + 9ULL))",
                        "VSC per-tile address budget")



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
    pm4_test_src = ROOT / "tests/test_a690_pm4.cpp"
    if pm4_test_src.is_file():
        pm4_test_bin = out_dir / "test_a690_pm4"
        subprocess.run(
            [
                "clang++",
                "-std=c++20",
                "-O1",
                "-g",
                "-Wall",
                "-Wextra",
                f"-I{stage_dir / 'include'}",
                f"-I{COMPAT_DIR}",
                f"-I{UPSTREAM_SCHEMA}",
                f"-I{stage_dir / 'third_party/mesa-registers'}",
                f"-I{stage_dir / 'third_party/mesa-registers/generated'}",
                str(pm4_test_src),
                str(out_dir / "libpm4_a690.a"),
                "-o",
                str(pm4_test_bin),
            ],
            check=True,
        )
        subprocess.run([str(pm4_test_bin)], check=True)
        print("[pm4-test] tests/test_a690_pm4.cpp: PASS")
    if not TEST_SRC.is_file():
        print("[host-test] skipped (optional tests/pm4_a690_host.cpp not present)")
        return None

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
        0xB997: "SP_CS_CONST_CONFIG_0 (A690)",
        0xB998: "SP_CS_WGE_CNTL (A6XX offset)",
        0xB9D0: "HLSQ_CS_CTRL_REG1 (A690)",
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
        if ib_dir is not None:
            validate_ibs(ib_dir)


if __name__ == "__main__":
    main()
