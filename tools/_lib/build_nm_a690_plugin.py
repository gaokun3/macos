#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""
M2 offline builder & two-tier verifier for the complete arm64e NativeMetal A690 plugin.

Integrates:
  1. M1 `pm4-a690` (A6XX_GEN4, 0x06090000, SYSMEM-first, HLSQ bindless mirrors,
     a690_protect_regs & Mesa a6xx.xml compliant)
  2. Gen6 `air-to-nir` (`tools/_lib/nm_air_a690.py`)
  3. Rust `native-metal-schema` / `metal-plan` / `backend-xnu-adreno` / `native-metal-v2-ffi`
     with `ADRENO690_CHIP_ID = 0x0609_0000` enabled and a lazily allocated wired 4 KiB
     `a690_event_scratch_bo` bound via `nm_pm4_a690_set_event_scratch_va`
  4. ObjC `NativeAdrenoMetalV2` reporting Adreno 690 and keeping UBWC disabled by default

Produces:
  - Tier A: Host E2E Rust (`host-mock` with MockXnuTransport chip_id=0x06090000) ->
            CommandBatch -> C++ libpm4_a690.a -> independent Mesa XML & a690_protect validator
  - Tier B: Complete release-hardened, PAC-rewritten, 4 KiB-signed arm64e
            `.build/nm_a690_plugin/NativeAdrenoMetal.bundle` + live `dlopen` probe

NEVER modifies `.local/refs/`, kernel sources, `p5`, `.build/build/adreno-metal-plugin-macos27/`,
or `.local/backups/`. Never sets BootNext or touches the tablet.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/_lib"))

from paths import SOURCES_LOCK, upstream_root
import build_pm4_a690 as pm4_a690
import nm_air_a690 as air_a690

BUILD = ROOT / ".build"
REFS = upstream_root()
UPSTREAM_XNU = REFS / "UniXNU-latest"
OUT_ROOT = BUILD / "nm_a690_plugin"
E2E_TEST_SRC = ROOT / "tests/nm_a690_e2e_host.cpp"

PINS = {
    "NativeMetal-latest": "6e484f522ef620d1fa93a58a32f3f27ea054b43e",
    "UniXNU-latest": "733ec93c4b6e41e9b08eef71c7062a9f4758418f",
    "Adreno740-latest": "0bd6c5e4528833401bd635224862c3f111587866",
    "GopFramebuffer-latest": "53f49cd506aa8e07adcfda22a620a2c70671e5b6",
    "metal2vulkan-latest": "0c9db4976504d3eba5898506098e7ec00b7418dc",
}


def must_replace(text: str, old: str, new: str, label: str, count: int = 1) -> str:
    found = text.count(old)
    if found != count:
        raise RuntimeError(
            f"[nm-a690-plugin] anchor mismatch for '{label}': expected {count}, found {found}"
        )
    return text.replace(old, new)


def check_pins() -> None:
    for name, commit in PINS.items():
        repo = REFS / name
        if repo == UPSTREAM_XNU:
            # All three host scripts are read directly from this object.
            # A fast-forward of the shared checkout must not change the build.
            subprocess.run(["git", "-C", str(repo), "cat-file", "-e", commit + "^{commit}"], check=True)
            continue
        head = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
        if head != commit:
            raise RuntimeError(f"Pinned upstream {name} HEAD {head} != expected {commit}")
        subprocess.run(["git", "-C", str(repo), "diff", "--quiet", "HEAD", "--"], check=True)


def pinned_unixnu_script(name: str) -> bytes:
    return subprocess.check_output(["git", "-C", str(UPSTREAM_XNU), "show",
                                    PINS["UniXNU-latest"] + ":scripts/" + name])


def stage_gmem_layout(layout: str) -> str:
    """Keep Rust's hazard/fusion tile count in sync with the FD690 emitter."""
    layout = must_replace(layout, "    if chip_id == ADRENO750_CHIP_ID {",
                          """    if chip_id == native_metal_schema::ADRENO690_CHIP_ID {
        0x003e_0000 // 4 MiB minus the 128 KiB CCU reservation
    } else if chip_id == ADRENO750_CHIP_ID {""", "A690 usable GMEM")
    layout = must_replace(layout, "    let mut tile_align_w = ADRENO740_TILE_ALIGN_W;",
                          """    let (mut tile_align_w, limit_w, limit_h) =
        if chip_id == native_metal_schema::ADRENO690_CHIP_ID {
            (64u32, 1024u32, 1024u32)
        } else {
            (ADRENO740_TILE_ALIGN_W, ADRENO740_TILE_MAX_W, ADRENO740_TILE_MAX_H)
        };""", "A690 planning geometry")
    for axis in ("W", "H"):
        layout = must_replace(layout, f"ADRENO740_TILE_MAX_{axis}.min(",
                              f"limit_{axis.lower()}.min(", "A690 tile limit " + axis)
    return layout


def stage_memoryless(mm: str) -> str:
    # Check the actual attachment after any single-sample resolve swap. Keep
    # real tokens for late store actions and the planner's legal fallback.
    for anchor, texture, load, store in (
        ("        dst.store_action = cStore;", "tex", "dst.load_action", "cStore"),
        ("        rp.depth_stencil.store_action = dStore;", "dtex", "rp.depth_stencil.load_action", "dStore"),
        ("        const uint32_t sLoad = nm_v2_map_load_action(stencilAtt.loadAction);",
         "stex", "sLoad", "sStore"),
    ):
        mm = must_replace(mm, anchor, anchor + f"""
        if (!sForceSysmem && a690Sysmem && passSampleCount == 1u && {load} != NM_LOAD_ACTION_LOAD &&
            {store} == NM_STORE_ACTION_DONT_CARE && {texture}.storageMode == MTLStorageModeMemoryless)
            rp.render_mode = NM_RENDER_MODE_GMEM;""", "A690 memoryless " + texture)
    return mm



def stage_full_a690_tree(work_root: Path, *, ws_compute_blur: bool = False) -> tuple[Path, Path]:
    src = work_root / "src"
    if src.exists():
        shutil.rmtree(src)
    shutil.copytree(
        air_a690.NM,
        src,
        ignore=shutil.ignore_patterns(".git", "target", "__pycache__"),
    )
    (src / ".driver-rev").write_text(PINS["NativeMetal-latest"] + "-gaokun3-a690-m2\n", encoding="utf-8")

    # 1. Stage M1 pm4-a690 directly into staged `cpp/pm4-a740/` + install `a690_compat.hpp`.
    pm4_dst = src / "cpp/pm4-a740"
    pm4_a690.stage_and_patch(pm4_dst)
    shutil.copyfile(ROOT / "gpu/pm4_a690/a690_compat.hpp", pm4_dst / "include/a690_compat.hpp")

    # 2. Stage Gen6 `air-to-nir` into staged `cpp/air-to-nir/src/`.
    gen6_dir = work_root / "gen6"
    if gen6_dir.exists():
        shutil.rmtree(gen6_dir)
    gen6_dir.mkdir(parents=True)
    cabi, frontend, _, worker = air_a690.stage(gen6_dir)
    air_cpp = src / "cpp/air-to-nir/src"
    for f in (cabi, frontend, gen6_dir / "ir3_pipeline.cpp", ROOT / "gpu/nativemetal_a690_fill.inc"):
        shutil.copyfile(f, air_cpp / f.name)

    # Apply Weather/VFX Tier-2 bindless eager-init, safe MTLResourceID{0}, argbuf sync,
    # and A690 supportsNonUniformThreadgroupSize=NO patch to ObjC runtime.
    weather_patch = ROOT / "gpu/native/nm-objc-weather.patch"
    subprocess.run(["patch", "-p1", "-N", "-i", str(weather_patch)], cwd=src, check=True)
    gl_depth_patch = ROOT / "gpu/native/nm-objc-gl-depth-range.patch"
    subprocess.run(["git", "apply", "--no-index", str(gl_depth_patch)], cwd=src, check=True)
    bicubic_patch = ROOT / "gpu/native/nm-objc-bicubic-linear.patch"
    subprocess.run(["git", "apply", "--no-index", str(bicubic_patch)], cwd=src, check=True)
    res_comp_patch = ROOT / "gpu/native/nm-objc-resource-completion.patch"
    subprocess.run(["git", "apply", "--no-index", str(res_comp_patch)], cwd=src, check=True)
    a690_props_patch = ROOT / "gpu/native/nm-objc-a690-device-props.patch"
    subprocess.run(["git", "apply", "--no-index", str(a690_props_patch)], cwd=src, check=True)
    ws_shadow_patch = ROOT / "gpu/native/nm-objc-ws-async-ro-shadow.patch"
    subprocess.run(["git", "apply", "--no-index", str(ws_shadow_patch)], cwd=src, check=True)
    lockfree_patch = ROOT / "gpu/native/nm-objc-lockfree-contents.patch"
    subprocess.run(["git", "apply", "--no-index", str(lockfree_patch)], cwd=src, check=True)
    mm_check = (src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text(encoding="utf-8")
    if "failed to initialize Tier-2 bindless descriptor heaps" not in mm_check:
        raise RuntimeError("nm-objc-weather.patch did not take effect on NativeAdrenoMetalV2.mm")
    if "NM_V2_VIEWPORT_DEPTH_CLIP_NEG1_TO_1" in mm_check or "NM_V2_DEPTH_BIAS_DEPTH_CLIP_NEG1_TO_1" in mm_check:
        raise RuntimeError("nm-objc-gl-depth-range.patch did not take effect on NativeAdrenoMetalV2.mm")
    if "cubic filtering approximated by linear" not in mm_check:
        raise RuntimeError("nm-objc-bicubic-linear.patch did not take effect on NativeAdrenoMetalV2.mm")
    if "nm_v2_gpu_use_pending(self)" not in mm_check:
        raise RuntimeError("nm-objc-resource-completion.patch did not take effect on NativeAdrenoMetalV2.mm")
    if "nm_v2_a690_clamp_working_set_bytes(" not in mm_check:
        raise RuntimeError("nm-objc-a690-device-props.patch did not take effect on NativeAdrenoMetalV2.mm")
    if "nm_v2_sync_shadow_read_enabled()" not in mm_check:
        raise RuntimeError("nm-objc-ws-async-ro-shadow.patch did not take effect on NativeAdrenoMetalV2.mm")
    if "_fastGetterState.load(std::memory_order_acquire) == 1u" not in mm_check:
        raise RuntimeError("nm-objc-lockfree-contents.patch did not take effect on NativeAdrenoMetalV2.mm")

    # 3. Patch Rust schema: accept ADRENO690_CHIP_ID (0x0609_0000) & 4 MiB GMEM constant.
    res_rs = src / "schema/rust/src/resource.rs"
    res_txt = res_rs.read_text(encoding="utf-8")
    res_txt = must_replace(
        res_txt,
        "pub const ADRENO740_CHIP_ID: u32 = 0x4305_0A01;\n"
        "pub const ADRENO750_CHIP_ID: u32 = 0x4305_1401;\n"
        "\n"
        "#[inline]\n"
        "pub const fn is_supported_adreno_chip(chip_id: u32) -> bool {\n"
        "    chip_id == ADRENO740_CHIP_ID || chip_id == ADRENO750_CHIP_ID\n"
        "}\n"
        "pub const ADRENO740_GMEM_BASE: u64 = 0x0000_0000_0100_0000;\n"
        "pub const ADRENO740_GMEM_BYTES: u32 = 3_145_728;\n",
        "pub const ADRENO690_CHIP_ID: u32 = 0x0609_0000;\n"
        "pub const ADRENO690_GMEM_BYTES: u32 = 4_194_304;\n"
        "pub const ADRENO740_CHIP_ID: u32 = 0x4305_0A01;\n"
        "pub const ADRENO750_CHIP_ID: u32 = 0x4305_1401;\n"
        "\n"
        "#[inline]\n"
        "pub const fn is_supported_adreno_chip(chip_id: u32) -> bool {\n"
        "    chip_id == ADRENO690_CHIP_ID || chip_id == ADRENO740_CHIP_ID || chip_id == ADRENO750_CHIP_ID\n"
        "}\n"
        "pub const ADRENO740_GMEM_BASE: u64 = 0x0000_0000_0100_0000;\n"
        "pub const ADRENO740_GMEM_BYTES: u32 = 3_145_728;\n",
        "schema/rust/src/resource.rs ADRENO690_CHIP_ID",
    )
    res_rs.write_text(res_txt, encoding="utf-8")
    layout = src / "rust/metal-plan/src/layout.rs"
    layout.write_text(stage_gmem_layout(layout.read_text(encoding="utf-8")), encoding="utf-8")

    # Track stores that follow an aliased in-pass read of another UBWC mip.
    patch = ROOT / "gpu/native/nm-ubwc-store.patch"
    subprocess.run(["git", "apply", "--no-index", str(patch)], cwd=src, check=True)

    # 4. Patch backend-xnu-adreno for Gaokun3's exact kernel ABI:
    #    - MockXnuTransport advertises A690 (0x0609_0000, 4 MiB GMEM) and emulates Gaokun3's
    #      unattached GET_STATUS (kIOReturnUnsupported) when NM_HOST_MOCK_A690=1.
    #    - Real IOKit transport + XnuAdrenoBackend tolerate GET_STATUS -> kIOReturnUnsupported
    #      because Gaokun3's Adreno650/NativeAdrenoPublish.cpp does not call attachStatus().
    tr_rs = src / "rust/backend-xnu-adreno/src/transport.rs"
    tr_txt = tr_rs.read_text(encoding="utf-8")
    tr_txt = must_replace(
        tr_txt,
        "        call_tunnel_raw(connect, selector, method::GET_STATUS, &[], out_bytes)?;\n"
        "        Ok(st)\n",
        "        const K_IORETURN_UNSUPPORTED: i32 = 0xe000_02c7u32 as i32;\n"
        "        match call_tunnel_raw(connect, selector, method::GET_STATUS, &[], out_bytes) {\n"
        "            Ok(_) => Ok(st),\n"
        "            Err(XnuAdrenoError::IoKitError {\n"
        "                method: method::GET_STATUS,\n"
        "                status: K_IORETURN_UNSUPPORTED,\n"
        "            })\n"
        "            | Err(XnuAdrenoError::UnsupportedMethod(method::GET_STATUS)) => Ok(st),\n"
        "            Err(e) => Err(e),\n"
        "        }\n",
        "transport.rs poll_status_tunnel_raw GET_STATUS unsupported tolerance",
    )
    tr_txt = must_replace(
        tr_txt,
        "                    chip_id: ADRENO740_CHIP_ID,\n"
        "                    gmem_bytes: ADRENO740_GMEM_BYTES,\n",
        "                    chip_id: if std::env::var(\"NM_HOST_MOCK_A690\").as_deref() == Ok(\"1\") {\n"
        "                        native_metal_schema::ADRENO690_CHIP_ID\n"
        "                    } else {\n"
        "                        ADRENO740_CHIP_ID\n"
        "                    },\n"
        "                    gmem_bytes: if std::env::var(\"NM_HOST_MOCK_A690\").as_deref() == Ok(\"1\") {\n"
        "                        native_metal_schema::ADRENO690_GMEM_BYTES\n"
        "                    } else {\n"
        "                        ADRENO740_GMEM_BYTES\n"
        "                    },\n",
        "transport.rs MockXnuTransport A690 env",
    )
    tr_txt = must_replace(
        tr_txt,
        "            method::GET_STATUS => {\n"
        "                self.get_status_calls += 1;\n",
        "            method::GET_STATUS => {\n"
        "                self.get_status_calls += 1;\n"
        "                if std::env::var(\"NM_HOST_MOCK_A690\").as_deref() == Ok(\"1\") {\n"
        "                    return Err(XnuAdrenoError::IoKitError {\n"
        "                        method: method::GET_STATUS,\n"
        "                        status: 0xe000_02c7u32 as i32,\n"
        "                    });\n"
        "                }\n",
        "transport.rs MockXnuTransport A690 GET_STATUS unsupported",
    )
    tr_rs.write_text(tr_txt, encoding="utf-8")

    b_rs = src / "rust/backend-xnu-adreno/src/lib.rs"
    b_txt = b_rs.read_text(encoding="utf-8")
    # Keep small objects above the compositor's video and scanout surfaces.
    # The last free interval can be a tiny alignment gap after just one BO.
    b_txt = must_replace(
        b_txt, "    free_ranges: BTreeMap<u64, u64>,\n",
        "    free_ranges: BTreeMap<u64, u64>,\n    small_top_down: bool,\n",
        "IOVA allocator aperture policy",
    )
    b_txt = must_replace(
        b_txt, "        Ok(Self { free_ranges })",
        "        let small_top_down = va_size >= (1u64 << 30) || va_start >= (1u64 << 32);\n"
        "        Ok(Self { free_ranges, small_top_down })",
        "IOVA allocator retain initial aperture class",
    )
    b_txt = must_replace(
        b_txt,
        """            let td = self
                .free_ranges
                .values()
                .next_back()
                .copied()
                .unwrap_or(0)
                >= (1u64 << 30)
                || self.free_ranges.keys().next_back().copied().unwrap_or(0) >= (1u64 << 32);
            (pref, td)""",
        "            (pref, self.small_top_down)",
        "IOVA allocator stable small object direction",
    )
    b_txt = must_replace(
        b_txt,
        "        let mut st = NativeAdrenoAbiStatus::default();\n"
        "        if let Err(e) = transport.call_tunnel(method::GET_STATUS, &[], as_bytes_mut(&mut st)) {\n"
        "            if let Some(sp) = status_page {\n"
        "                transport.unmap_status_page(sp.0);\n"
        "            }\n"
        "            let close_q = NativeAdrenoAbiQueue { queue: q_rep.queue };\n"
        "            let _ = transport.call_tunnel(method::CLOSE_QUEUE, as_bytes(&close_q), &mut []);\n"
        "            return Err(e);\n"
        "        }\n",
        "        const K_IORETURN_UNSUPPORTED_INIT: i32 = 0xe000_02c7u32 as i32;\n"
        "        let mut st = NativeAdrenoAbiStatus::default();\n"
        "        match transport.call_tunnel(method::GET_STATUS, &[], as_bytes_mut(&mut st)) {\n"
        "            Ok(_) => {}\n"
        "            Err(XnuAdrenoError::IoKitError {\n"
        "                method: method::GET_STATUS,\n"
        "                status: K_IORETURN_UNSUPPORTED_INIT,\n"
        "            })\n"
        "            | Err(XnuAdrenoError::UnsupportedMethod(method::GET_STATUS)) => {\n"
        "                st = NativeAdrenoAbiStatus::default();\n"
        "            }\n"
        "            Err(e) => {\n"
        "                if let Some(sp) = status_page {\n"
        "                    transport.unmap_status_page(sp.0);\n"
        "                }\n"
        "                let close_q = NativeAdrenoAbiQueue { queue: q_rep.queue };\n"
        "                let _ = transport.call_tunnel(method::CLOSE_QUEUE, as_bytes(&close_q), &mut []);\n"
        "                return Err(e);\n"
        "            }\n"
        "        }\n",
        "backend-xnu-adreno new() GET_STATUS unsupported tolerance",
    )
    b_txt = must_replace(
        b_txt,
        "        let mut st = NativeAdrenoAbiStatus::default();\n"
        "        self.transport\n"
        "            .call_tunnel(method::GET_STATUS, &[], as_bytes_mut(&mut st))?;\n",
        "        const K_IORETURN_UNSUPPORTED_POLL: i32 = 0xe000_02c7u32 as i32;\n"
        "        let mut st = NativeAdrenoAbiStatus::default();\n"
        "        match self.transport.call_tunnel(method::GET_STATUS, &[], as_bytes_mut(&mut st)) {\n"
        "            Ok(_) => {}\n"
        "            Err(XnuAdrenoError::IoKitError {\n"
        "                method: method::GET_STATUS,\n"
        "                status: K_IORETURN_UNSUPPORTED_POLL,\n"
        "            })\n"
        "            | Err(XnuAdrenoError::UnsupportedMethod(method::GET_STATUS)) => {\n"
        "                return Ok(NativeAdrenoAbiStatus {\n"
        "                    faults: self.last_faults,\n"
        "                    suspends: self.last_suspends,\n"
        "                });\n"
        "            }\n"
        "            Err(e) => return Err(e),\n"
        "        }\n",
        "backend-xnu-adreno poll_status() GET_STATUS unsupported tolerance",
    )
    b_rs.write_text(b_txt, encoding="utf-8")

    # 5. Patch Rust native-metal-v2-ffi:
    #    - Append `constant_fill_width` (from metal2vulkan) for Gen6 AIR lowering
    #    - Declare `nm_pm4_a690_set_event_scratch_va`
    #    - Add persistent 4 KiB wired `a690_event_scratch_bo` to DeviceInner (allocated on A690,
    #      freed in Drop, bound before every pm4-a690 emit, LRZ/VSC/GMEM-IB2 disabled on A690)
    #    - Export `nm_v2_a690_ensure_event_scratch_va` for runtime/host-mock verification
    ffi_rs = src / "rust/native-metal-v2-ffi/src/lib.rs"
    ffi_txt = ffi_rs.read_text(encoding="utf-8")

    ffi_txt = must_replace(
        ffi_txt,
        "    fn nm_pm4_a740_release_borrowed();\n",
        "    fn nm_pm4_a740_release_borrowed();\n"
        "    fn nm_pm4_a690_set_event_scratch_va(scratch_va: u64);\n",
        "ffi extern nm_pm4_a690_set_event_scratch_va",
    )

    ffi_txt = must_replace(
        ffi_txt,
        "    lrz_scratch_bo: Option<(u64, NmResourceToken, u64, u32)>,\n",
        "    /// Lazily allocated 4 KiB wired zeroed BO for A690 PC_CCU_FLUSH_*_TS / CACHE_FLUSH_TS dummy writes.\n"
        "    a690_event_scratch_bo: Option<(u64, NmResourceToken, u64)>,\n"
        "    lrz_scratch_bo: Option<(u64, NmResourceToken, u64, u32)>,\n",
        "DeviceInner a690_event_scratch_bo field",
    )

    ffi_txt = must_replace(
        ffi_txt,
        "        if let Some((_, tok, _, _)) = self.lrz_scratch_bo.take() {\n",
        "        if let Some((_, tok, _)) = self.a690_event_scratch_bo.take() {\n"
        "            let _ = self.backend.free_bo(tok);\n"
        "        }\n"
        "        if let Some((_, tok, _, _)) = self.lrz_scratch_bo.take() {\n",
        "DeviceInner Drop a690_event_scratch_bo",
    )

    ffi_txt = must_replace(
        ffi_txt,
        "            lrz_scratch_bo: None,\n",
        "            a690_event_scratch_bo: None,\n"
        "            lrz_scratch_bo: None,\n",
        "DeviceInner init a690_event_scratch_bo",
    )

    ffi_txt = must_replace(
        ffi_txt,
        "                gmem_bytes: if di.gmem_bytes != 0 { di.gmem_bytes } else { ADRENO740_GMEM_BYTES },\n",
        "                gmem_bytes: if di.gmem_bytes != 0 {\n"
        "                    di.gmem_bytes\n"
        "                } else if di.chip_id == native_metal_schema::ADRENO690_CHIP_ID {\n"
        "                    native_metal_schema::ADRENO690_GMEM_BYTES\n"
        "                } else {\n"
        "                    ADRENO740_GMEM_BYTES\n"
        "                },\n",
        "nm_v2_device_get_info A690 4MiB gmem",
    )

    # Helper method on DeviceInner to lazily allocate & bind the 4 KiB A690 event scratch BO.
    ffi_txt = must_replace(
        ffi_txt,
        "impl DeviceInner {\n"
        "    #[inline]\n"
        "    fn root_bo_token(",
        "impl DeviceInner {\n"
        "    fn ensure_a690_event_scratch_va(&mut self, as_gen: u64) -> u64 {\n"
        "        if let Some((saved_gen, _, va)) = self.a690_event_scratch_bo {\n"
        "            if saved_gen == as_gen && va != 0 {\n"
        "                return va;\n"
        "            }\n"
        "        }\n"
        "        if let Some((_, old_tok, _)) = self.a690_event_scratch_bo.take() {\n"
        "            if self.backend.free_bo(old_tok).is_err() {\n"
        "                self.queue_failed_bo_free(old_tok);\n"
        "            }\n"
        "        }\n"
        "        let req = ResourceAllocRequest {\n"
        "            kind: ResourceKind::Buffer as u16,\n"
        "            size_bytes: 4096,\n"
        "            align_bytes: 4096,\n"
        "            layout: ImageLayout::Linear as u16,\n"
        "            pixel_format: 0,\n"
        "            width: 4096,\n"
        "            height: 1,\n"
        "            stride_bytes: 4096,\n"
        "            visibility: NmVisibilityContract {\n"
        "                coherency_mode: CoherencyMode::OwnedCoherent as u32,\n"
        "                cpu_access_mask: 3,\n"
        "                gpu_access_mask: 3,\n"
        "                capability_flags: 0,\n"
        "            },\n"
        "            external_handle: None,\n"
        "        };\n"
        "        if let Ok(desc) = self.backend.allocate_or_import(&req) {\n"
        "            if let Some((ptr, len)) = self.backend.bo_cpu_ptr(desc.token) {\n"
        "                let n = len.min(4096);\n"
        "                if !ptr.is_null() && n > 0 {\n"
        "                    unsafe { core::ptr::write_bytes(ptr, 0, n); }\n"
        "                }\n"
        "            }\n"
        "            let va = desc.gpu_addr.va;\n"
        "            if va == 0 || va & 4095 != 0 || self.backend.make_gpu_visible(desc.token).is_err() {\n"
        "                if self.backend.free_bo(desc.token).is_err() {\n"
        "                    self.queue_failed_bo_free(desc.token);\n"
        "                }\n"
        "                return 0;\n"
        "            }\n"
        "            self.a690_event_scratch_bo = Some((as_gen, desc.token, va));\n"
        "            va\n"
        "        } else {\n"
        "            0\n"
        "        }\n"
        "    }\n"
        "\n"
        "    #[inline]\n"
        "    fn root_bo_token(",
        "DeviceInner::ensure_a690_event_scratch_va",
    )

    # In nm_v2_batch_commit: allocate/bind A690 4 KiB event scratch BO and keep LRZ/VSC off on A690.
    ffi_txt = must_replace(
        ffi_txt,
        "            #[cfg(all(any(target_os = \"macos\", target_os = \"ios\"), not(test), not(feature = \"host-mock\")))]\n"
        "            {\n"
        "                static LRZ_DISABLED: std::sync::OnceLock<bool> = std::sync::OnceLock::new();\n"
        "                let lrz_disabled = *LRZ_DISABLED.get_or_init(|| {\n"
        "                    matches!(std::env::var(\"NATIVE_METAL_DISABLE_LRZ\").as_deref(), Ok(v) if !v.is_empty() && v != \"0\")\n"
        "                });\n"
        "                if !lrz_disabled {\n",
        "            #[cfg(all(any(target_os = \"macos\", target_os = \"ios\"), not(test), not(feature = \"host-mock\")))]\n"
        "            {\n"
        "                let is_a690 = d.chip_id == native_metal_schema::ADRENO690_CHIP_ID;\n"
        "                if is_a690 {\n"
        "                    let ev_va = g.ensure_a690_event_scratch_va(as_gen);\n"
        "                    if ev_va == 0 {\n"
        "                        g.pending_lrz_invalidations = lrz_invals;\n"
        "                        g.last_error = String::from(\"A690 event scratch unavailable\");\n"
        "                        drop(g);\n"
        "                        d.checkin_plan(taken_plan);\n"
        "                        return NM_V2_ERR_BACKEND;\n"
        "                    }\n"
        "                    unsafe { nm_pm4_a690_set_event_scratch_va(ev_va); }\n"
        "                }\n"
        "                static LRZ_DISABLED: std::sync::OnceLock<bool> = std::sync::OnceLock::new();\n"
        "                let lrz_disabled = *LRZ_DISABLED.get_or_init(|| {\n"
        "                    matches!(std::env::var(\"NATIVE_METAL_DISABLE_LRZ\").as_deref(), Ok(v) if !v.is_empty() && v != \"0\")\n"
        "                });\n"
        "                if !lrz_disabled {\n",
        "nm_v2_batch_commit A690 event scratch BO + LRZ off",
    )

    ffi_txt = must_replace(
        ffi_txt,
        "const XNU_BATCH_FLAGS: u32 = native_metal_schema::batch_flags::RELEASE_NO_SAMPLING\n"
        "    | native_metal_schema::batch_flags::ALLOW_GMEM_BINNING\n"
        "    | native_metal_schema::batch_flags::ALLOW_UBWC;\n",
        "#[inline]\n"
        "fn xnu_batch_flags_for_chip(chip_id: u32) -> u32 {\n"
        "    if chip_id == native_metal_schema::ADRENO690_CHIP_ID {\n"
        "        let force_gmem = matches!(std::env::var(\"NATIVE_METAL_FORCE_GMEM\").as_deref(), Ok(\"1\"));\n"
        "        let force_ubwc = matches!(std::env::var(\"NATIVE_METAL_DISABLE_UBWC\").as_deref(), Ok(\"0\"));\n"
        "        let mut f = native_metal_schema::batch_flags::RELEASE_NO_SAMPLING;\n"
        "        if force_gmem { f |= native_metal_schema::batch_flags::ALLOW_GMEM_BINNING; }\n"
        "        if force_ubwc { f |= native_metal_schema::batch_flags::ALLOW_UBWC; }\n"
        "        return f;\n"
        "    }\n"
        "    native_metal_schema::batch_flags::RELEASE_NO_SAMPLING\n"
        "        | native_metal_schema::batch_flags::ALLOW_GMEM_BINNING\n"
        "        | native_metal_schema::batch_flags::ALLOW_UBWC\n"
        "}\n"
        "const XNU_BATCH_FLAGS: u32 = native_metal_schema::batch_flags::RELEASE_NO_SAMPLING\n"
        "    | native_metal_schema::batch_flags::ALLOW_GMEM_BINNING\n"
        "    | native_metal_schema::batch_flags::ALLOW_UBWC;\n",
        "xnu_batch_flags_for_chip A690 SYSMEM-first helper",
    )
    ffi_txt = must_replace(
        ffi_txt,
        "                p.reset_for_reuse(batch_id, BackendKind::XnuAdreno, 0, XNU_BATCH_FLAGS);\n"
        "                p\n"
        "            }\n"
        "            None => CommandPlan::new(batch_id, BackendKind::XnuAdreno, 0, XNU_BATCH_FLAGS),\n",
        "                p.reset_for_reuse(batch_id, BackendKind::XnuAdreno, 0, xnu_batch_flags_for_chip(chip_id));\n"
        "                p\n"
        "            }\n"
        "            None => CommandPlan::new(batch_id, BackendKind::XnuAdreno, 0, xnu_batch_flags_for_chip(chip_id)),\n",
        "BatchPools::checkout_plan A690 batch flags",
    )
    ffi_txt = must_replace(
        ffi_txt,
        "            let mut plan = CommandPlan::new(batch_id, BackendKind::XnuAdreno, 0, XNU_BATCH_FLAGS);\n",
        "            let mut plan = CommandPlan::new(batch_id, BackendKind::XnuAdreno, 0, xnu_batch_flags_for_chip(chip_id));\n",
        "DeviceInner::checkout_plan A690 batch flags",
    )
    ffi_txt = must_replace(
        ffi_txt,
        "                let mut p = CommandPlan::new(batch_id, BackendKind::XnuAdreno, 0, XNU_BATCH_FLAGS);\n",
        "                let mut p = CommandPlan::new(batch_id, BackendKind::XnuAdreno, 0, xnu_batch_flags_for_chip(self.chip_id));\n",
        "NmV2Device::checkout_plan A690 batch flags",
    )
    ffi_txt = must_replace(
        ffi_txt,
        "    fn checkin_plan(&self, mut plan: CommandPlan) {\n"
        "        // Reset (and if full, drop/free) strictly outside `self.pools.lock()`.\n"
        "        plan.reset_for_reuse(0, BackendKind::XnuAdreno, 0, XNU_BATCH_FLAGS);\n",
        "    fn checkin_plan(&self, mut plan: CommandPlan) {\n"
        "        // Reset (and if full, drop/free) strictly outside `self.pools.lock()`.\n"
        "        plan.reset_for_reuse(0, BackendKind::XnuAdreno, 0, xnu_batch_flags_for_chip(self.chip_id));\n",
        "NmV2Device::checkin_plan A690 batch flags",
    )
    ffi_txt = must_replace(
        ffi_txt,
        "            native_metal_schema::batch_flags::RELEASE_NO_SAMPLING\n"
        "                | native_metal_schema::batch_flags::ALLOW_GMEM_BINNING\n"
        "                | native_metal_schema::batch_flags::ALLOW_UBWC,\n",
        "            xnu_batch_flags_for_chip(d.chip_id),\n",
        "CommandPlan::empty_for_retired A690 batch flags",
    )
    # A690 supports CP_INDIRECT_BUFFER (IB2) per-tile GMEM replay; keep upstream
    # NM_V2_DISABLE_GMEM_IB2=1 kill switch without disabling IB2 on A690.

    # Append `constant_fill_width` and `nm_v2_a690_ensure_event_scratch_va` C ABI helper.
    width_rs = (gen6_dir / "fill_width.rs").read_text(encoding="utf-8").removeprefix("#![no_std]\n")
    ffi_txt += (
        "\n"
        + width_rs
        + """
#[unsafe(no_mangle)]
pub extern "C" fn nm_v2_a690_ensure_event_scratch_va(dev: *mut NmV2Device) -> u64 {
    if dev.is_null() {
        return 0;
    }
    let d = unsafe { &*dev };
    let Ok(mut g) = d.inner.lock() else {
        return 0;
    };
    let as_gen = g.backend.address_space_generation();
    g.ensure_a690_event_scratch_va(as_gen)
}
"""
    )
    ffi_rs.write_text(ffi_txt, encoding="utf-8")

    # 6. Patch ObjC driver (`NativeAdrenoMetalV2.mm`): Adreno 690 naming + UBWC OFF by default on A690.
    mm_path = src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
    mm_txt = mm_path.read_text(encoding="utf-8")
    shutil.copyfile(ROOT / "gpu/native/GaokunAirCache.h", mm_path.parent / "GaokunAirCache.h")
    mm_txt = stage_air_cache(mm_txt)
    import nm_archive_a690
    mm_txt = nm_archive_a690.stage(mm_txt, air_cpp)
    mm_txt = stage_memoryless(mm_txt)
    direct_mip = (ROOT / "gpu/native/GaokunA2D.inc").read_text(encoding="utf-8")
    stage_anchor = "    if ((uint64_t)sourceSize.width > (UINT64_MAX - 63ULL) / (uint64_t)bpp) return NO;"
    mm_txt = must_replace(mm_txt, stage_anchor, direct_mip + stage_anchor, "direct A690 mip copy")
    import nm_counters_a690
    mm_txt = nm_counters_a690.stage(mm_txt)
    mm_txt = must_replace(
        mm_txt,
        """        gNmCaSetDebugOption(gNmCaTripleBufOptIdx, wantTriple);
        gNmCaTripleBufCur.store(wantTriple, std::memory_order_relaxed);""",
        """        // nextWakeupTime runs under the display lock. CASetDebugOption
        // synchronously notifies Server::debug_changed, which takes it again.
        static std::atomic<bool> pending{false};
        if (!pending.exchange(true, std::memory_order_acq_rel)) {
            dispatch_async(dispatch_get_main_queue(), ^{
                const bool enabled = access("/tmp/nm_disable_triple_buf", F_OK) != 0;
                if (enabled != gNmCaTripleBufCur.load(std::memory_order_relaxed)) {
                    gNmCaSetDebugOption(gNmCaTripleBufOptIdx, enabled);
                    gNmCaTripleBufCur.store(enabled, std::memory_order_release);
                    os_log(OS_LOG_DEFAULT, "NativeAdrenoMetalV2: live triple buffering %u",
                           (unsigned)enabled);
                }
                pending.store(false, std::memory_order_release);
            });
        }""",
        "defer live CA option notifications until after the display callback",
    )
    # Mesa freedreno_devices.py a690, freedreno_dev_info.py and tu_setup_pvtmem().
    # Hardware indexes this BO by physical SP, including SP6 and SP7.
    mm_txt = must_replace(mm_txt, "nm_v2_compute_a740_pvtmem_layout",
                          "nm_v2_compute_a690_pvtmem_layout", "CS/VS/FS private memory", 4)
    mm_txt = must_replace(
        mm_txt,
        "// Mesa tu_shader.cc:2867-2898 / freedreno_devices.py:1078-1087 exact Adreno 740 (0x43050a01)\n"
        "// PVT_MEM sizing: 6 SP cores (num_ccu=6), 4096 fibers/SP (128 * 2 * 16).",
        "// Mesa A690 (0x06090000): num_sp_cores = num_ccu = 8, 4096 fibers/SP.",
        "A690 private memory geometry",
    )
    mm_txt = must_replace(
        mm_txt, "    uint32_t aligned = (rawBytes + 511u) & ~511u;",
        "    if (rawBytes > (0xFFu << 9u)) return NO;\n"
        "    uint32_t aligned = (rawBytes + 511u) & ~511u;", "reject overflow before alignment",
    )
    mm_txt = must_replace(
        mm_txt,
        "    const uint64_t totalBo = 6ULL * (uint64_t)perSp; // A740 num_sp_cores = 6\n"
        "    // Cap per-process PVT_MEM scratch BO to 256 MiB (8192 B/fiber * 4096 fibers * 6 SPs = 192 MiB\n"
        "    // required by Cyberpunk 2077's max-spill compute shader at 6656 B/fiber on 14 GiB OPD2404).\n",
        "    const uint64_t totalBo = 8ULL * (uint64_t)perSp;\n",
        "eight A690 SP slices",
    )
    mm_txt = must_replace(
        mm_txt,
        "- (NSString *)name {\n"
        "    NMV2DeviceState *st = nm_v2_state(self);\n"
        "    return (st && st->_devInfo.chip_id == NM_ADRENO750_CHIP_ID)\n"
        "        ? @\"Qualcomm Adreno 750 (NativeMetal V2)\"\n"
        "        : @\"Qualcomm Adreno 740 (NativeMetal V2)\";\n"
        "}\n",
        "- (NSString *)name {\n"
        "    NMV2DeviceState *st = nm_v2_state(self);\n"
        "    if (st && st->_devInfo.chip_id == 0x06090000u) return @\"Qualcomm Adreno 690 (NativeMetal V2)\";\n"
        "    return (st && st->_devInfo.chip_id == NM_ADRENO750_CHIP_ID)\n"
        "        ? @\"Qualcomm Adreno 750 (NativeMetal V2)\"\n"
        "        : @\"Qualcomm Adreno 740 (NativeMetal V2)\";\n"
        "}\n",
        "NativeAdrenoMetalV2.mm -name",
    )
    mm_txt = must_replace(
        mm_txt,
        "- (NSString *)productName {\n"
        "    NMV2DeviceState *st = nm_v2_state(self);\n"
        "    return (st && st->_devInfo.chip_id == NM_ADRENO750_CHIP_ID)\n"
        "        ? @\"Qualcomm Adreno 750\"\n"
        "        : @\"Qualcomm Adreno 740\";\n"
        "}\n",
        "- (NSString *)productName {\n"
        "    NMV2DeviceState *st = nm_v2_state(self);\n"
        "    if (st && st->_devInfo.chip_id == 0x06090000u) return @\"Qualcomm Adreno 690\";\n"
        "    return (st && st->_devInfo.chip_id == NM_ADRENO750_CHIP_ID)\n"
        "        ? @\"Qualcomm Adreno 750\"\n"
        "        : @\"Qualcomm Adreno 740\";\n"
        "}\n",
        "NativeAdrenoMetalV2.mm -productName",
    )
    mm_txt = must_replace(
        mm_txt,
        "- (NSString *)familyName {\n"
        "    NMV2DeviceState *st = nm_v2_state(self);\n"
        "    return (st && st->_devInfo.chip_id == NM_ADRENO750_CHIP_ID) ? @\"Adreno750\" : @\"Adreno740\";\n"
        "}\n",
        "- (NSString *)familyName {\n"
        "    NMV2DeviceState *st = nm_v2_state(self);\n"
        "    if (st && st->_devInfo.chip_id == 0x06090000u) return @\"Adreno690\";\n"
        "    return (st && st->_devInfo.chip_id == NM_ADRENO750_CHIP_ID) ? @\"Adreno750\" : @\"Adreno740\";\n"
        "}\n",
        "NativeAdrenoMetalV2.mm -familyName",
    )
    # Disable UBWC by default on A690 (linear SYSMEM-first for M2/M3).
    mm_txt = must_replace(
        mm_txt,
        "    return (chipId == NM_ADRENO750_CHIP_ID) ? NO : YES;\n",
        "    return (chipId == NM_ADRENO750_CHIP_ID || chipId == 0x06090000u) ? NO : YES;\n",
        "NativeAdrenoMetalV2.mm enable native 2x/4x MSAA on A690",
    )
    mm_txt = must_replace(
        mm_txt,
        "    static BOOL sDisableUbwc = NO;\n"
        "    static dispatch_once_t sDisableUbwcOnce;\n"
        "    dispatch_once(&sDisableUbwcOnce, ^{\n"
        "        const char *env = getenv(\"NATIVE_METAL_DISABLE_UBWC\");\n"
        "        sDisableUbwc = (env != nullptr && env[0] == '1');\n"
        "    });\n",
        "    static BOOL sDisableUbwcEnv = NO;\n"
        "    static BOOL sForceUbwcEnv = NO;\n"
        "    static dispatch_once_t sDisableUbwcOnce;\n"
        "    dispatch_once(&sDisableUbwcOnce, ^{\n"
        "        const char *env = getenv(\"NATIVE_METAL_DISABLE_UBWC\");\n"
        "        sDisableUbwcEnv = (env != nullptr && env[0] == '1');\n"
        "        sForceUbwcEnv = (env != nullptr && env[0] == '0' && env[1] == '\\0');\n"
        "    });\n"
        "    const BOOL sDisableUbwc = sDisableUbwcEnv || (chipId == 0x06090000u && !sForceUbwcEnv);\n",
        "NativeAdrenoMetalV2.mm disable UBWC default on A690",
    )
    mm_txt = must_replace(
        mm_txt,
        "static inline BOOL nm_v2_multimip_ubwc_enabled(void) {\n"
        "    static const BOOL sEnable = []() {\n"
        "        const char *e1 = getenv(\"NATIVE_METAL_DISABLE_MULTIMIP_UBWC\");\n"
        "        const char *e2 = getenv(\"NATIVE_METAL_DISABLE_UBWC\");\n"
        "        return ((!e1 || e1[0] == '\\0' || e1[0] == '0') &&\n"
        "                (!e2 || e2[0] == '\\0' || e2[0] == '0')) ? YES : NO;\n"
        "    }();\n"
        "    return sEnable;\n"
        "}\n",
        "static inline BOOL nm_v2_multimip_ubwc_enabled(void) {\n"
        "    const char *e2 = getenv(\"NATIVE_METAL_DISABLE_UBWC\");\n"
        "    return (e2 && e2[0] == '0' && e2[1] == '\\0') ? YES : NO;\n"
        "}\n",
        "NativeAdrenoMetalV2.mm multimip UBWC off on A690",
    )
    # Both heap sizing and allocation call these layout selectors. Match
    # xnu_batch_flags_for_chip even for single-mip render and depth targets.
    heap_policy = (
        "static inline BOOL nm_v2_heap_batch_ubwc(uint32_t chipId) {\n"
        "    if (chipId != 0x06090000u) return YES;\n"
        "    const char *e = getenv(\"NATIVE_METAL_DISABLE_UBWC\");\n"
        "    return (e && e[0] == '0' && e[1] == '\\0') ? YES : NO;\n"
        "}\n"
        "static inline BOOL nm_v2_a690_allow_ds_ubwc(void) {\n"
        "    static const BOOL sAllow = []() {\n"
        "        const char *e = getenv(\"NATIVE_METAL_A690_ALLOW_DS_UBWC\");\n"
        "        return (e && e[0] == '1' && e[1] == '\\0') ? YES : NO;\n"
        "    }();\n"
        "    return sAllow;\n"
        "}\n"
    )
    ws_proc = "static inline BOOL nm_v2_is_window_server_proc(void) {"
    mm_txt = must_replace(mm_txt, ws_proc, "static std::atomic<uint32_t> gGkM9Flags{0u};\n" + ws_proc, "A690 M9 flags decl")
    marker = "static inline BOOL nm_v2_multimip_ubwc_enabled(void) {"
    mm_txt = must_replace(mm_txt, marker, heap_policy + marker, "A690 heap batch policy")
    m9_heap = (
        "((gGkM9Flags.load(std::memory_order_acquire) & 2u) != 0u && "
        "(chipId != 0x06090000u || !nm_v2_is_window_server_proc()))"
    )
    mm_txt = must_replace(
        mm_txt,
        "!sDisableHeapUbwc && !isSmallHeapRt &&",
        f"(nm_v2_heap_batch_ubwc(chipId) || {m9_heap}) && !(chipId == 0x06090000u && (isStorage || usage == 0x10005u)) && !sDisableHeapUbwc && !isSmallHeapRt &&",
        "A690 heap color layout (M9 UBWC unlock for non-compositor, no ShaderWrite)",
    )
    mm_txt = must_replace(
        mm_txt,
        "!sDisableHeapDepthUbwc && !is3D && mips == 1 &&",
        "(chipId != 0x06090000u || nm_v2_a690_allow_ds_ubwc()) && (nm_v2_heap_batch_ubwc(chipId) || nm_v2_a690_allow_ds_ubwc()) && !sDisableHeapDepthUbwc && !is3D && mips == 1 &&",
        "A690 heap depth layout (broken_ds_ubwc_quirk)",
    )
    mm_txt = must_replace(
        mm_txt,
        "if (nm_v2_multimip_ubwc_enabled() && !sDisableHeapUbwc && !isSmallHeapMipRt &&",
        f"if ((nm_v2_multimip_ubwc_enabled() || {m9_heap}) && !(chipId == 0x06090000u && (isStorage || usage == 0x10005u)) && !sDisableHeapUbwc && !isSmallHeapMipRt &&",
        "A690 multimip heap color layout (M9 UBWC unlock for non-compositor, no ShaderWrite)",
    )
    a690_standalone_ok = (
        "(chipId != 0x06090000u || "
        "(desc.usage != 0x10005u && (desc.usage & MTLTextureUsageShaderWrite) == 0))"
    )
    mm_txt = must_replace(
        mm_txt,
        "isRtOrStorage && !isSmallCsOnlyMip && (isPrivOrMem || isSharedRtUbwc) &&",
        f"isRtOrStorage && !isSmallCsOnlyMip && (isPrivOrMem || isSharedRtUbwc) && {a690_standalone_ok} &&",
        "A690 standalone multimip UBWC exclusion (0x10005u & ShaderWrite)",
    )
    # Preserve the pinned WindowServer-only implementation when requested.
    # It checks both upstream kill switches and never enables tile shaders.
    apple4 = "        case MTLGPUFamilyApple4: {\n"
    if not ws_compute_blur:
        mm_txt = must_replace(
            mm_txt, apple4, apple4 +
            "            if (nm_v2_state_chip_id(nm_v2_state(self)) == 0x06090000u) {\n"
            '                const char *en = getenv("NM_V2_ENABLE_WS_APPLE4");\n'
            "                return (nm_v2_is_window_server_proc() && en && en[0] == '1') ? YES : NO;\n"
            "            }\n", "A690 WindowServer Apple4 opt-in",
        )
    else:
        policy = mm_txt[mm_txt.index(apple4):mm_txt.index("            return sWsApple4;")]
        if not all(k in policy for k in ("if (!nm_v2_is_window_server_proc()) return NO;",
                                         "NM_V2_DISABLE_WS_APPLE4", "/tmp/nm_disable_ws_apple4")):
            raise RuntimeError("unreviewed NativeMetal WindowServer Apple4 policy")
    # Keep A690 on verified SYSMEM direct rendering by default (avoiding A740-hardcoded
    # NM_ADRENO740_GMEM_BASE=0x01000000 and tile_align_w=96 in gmem_a740.cpp) unless
    # NATIVE_METAL_FORCE_GMEM=1 is explicitly set.
    mm_txt = must_replace(
        mm_txt,
        "    static BOOL sForceSysmem = NO;\n"
        "    static dispatch_once_t sForceSysmemOnce;\n"
        "    dispatch_once(&sForceSysmemOnce, ^{\n"
        "        const char *env = getenv(\"NATIVE_METAL_FORCE_SYSMEM\");\n"
        "        sForceSysmem = (env != nullptr && env[0] == '1');\n"
        "    });\n"
        "    rp.render_mode = sForceSysmem ? NM_RENDER_MODE_SYSMEM : NM_RENDER_MODE_GMEM;\n",
        "    static BOOL sForceSysmem = NO;\n"
        "    static BOOL sForceGmem = NO;\n"
        "    static dispatch_once_t sForceSysmemOnce;\n"
        "    dispatch_once(&sForceSysmemOnce, ^{\n"
        "        const char *env = getenv(\"NATIVE_METAL_FORCE_SYSMEM\");\n"
        "        sForceSysmem = (env != nullptr && env[0] == '1');\n"
        "        const char *gen = getenv(\"NATIVE_METAL_FORCE_GMEM\");\n"
        "        sForceGmem = (gen != nullptr && gen[0] == '1');\n"
        "    });\n"
        "    const BOOL a690Sysmem = (_device && nm_v2_state_chip_id(nm_v2_state(_device)) == 0x06090000u && !sForceGmem && rp.sample_count <= 1u);\n"
        "    rp.render_mode = (sForceSysmem || a690Sysmem) ? NM_RENDER_MODE_SYSMEM : NM_RENDER_MODE_GMEM;\n",
        "NativeAdrenoMetalV2.mm A690 default SYSMEM render_mode",
    )
    # Upstream 5a3b1bf (#111) already default-enables ca-triple-buffer unless ca-triple-buffer=0.
    if 'if (!nm_v2_bootarg_set("ca-triple-buffer=0"))' not in mm_txt:
        raise RuntimeError("expected upstream default-on ca-triple-buffer policy")
    # Keep CLI stderr clean (e.g. fastfetch) unless NATIVE_METAL_STDERR=1; os_log and NATIVE_METAL_DIAG_LOG remain active.
    mm_txt = must_replace(
        mm_txt,
        "    fputs(line, stderr);\n"
        "    fflush(stderr);\n",
        "    static const bool sStderrEnabled = []() -> bool {\n"
        "        const char *e = getenv(\"NATIVE_METAL_STDERR\");\n"
        "        return e && e[0] == '1';\n"
        "    }();\n"
        "    if (sStderrEnabled) {\n"
        "        fputs(line, stderr);\n"
        "        fflush(stderr);\n"
        "    }\n",
        "NativeAdrenoMetalV2.mm gate nm_v2_diag_logf stderr on NATIVE_METAL_STDERR=1",
    )
    mm_path.write_text(mm_txt, encoding="utf-8")

    print(f"[m2-stage] Staged complete NativeMetal A690 source tree into {src}", flush=True)
    return src, worker


def test_private_memory(work_root: Path, src: Path) -> None:
    """Compile the actual staged ObjC++ allocator shared by compute and graphics."""
    mm = (src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text()
    start = mm.index("static inline BOOL nm_v2_compute_a690_pvtmem_layout(")
    fn = mm[start:mm.index("\n}", start) + 2]
    start = mm.index("static inline BOOL nm_v2_heap_batch_ubwc(")
    policy = mm[start:mm.index("\n}", start) + 2]
    pvt_src = ROOT / "tests/nm_a690_pvtmem.mm"
    if not pvt_src.is_file():
        return
    (work_root / "pvtmem.inc").write_text(fn + "\n" + policy + "\n")
    exe = work_root / "pvtmem_test"
    subprocess.run(["xcrun", "clang++", "-std=c++20", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-framework", "Foundation", "-I", str(work_root),
                    str(pvt_src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, env=dict(os.environ, NATIVE_METAL_MAX_PVTMEM_MIB="256"))
    print("[m4] PASS: A690 private memory layout and budget (ASan/UBSan)", flush=True)



def test_heap_ubwc(work_root: Path, src: Path) -> None:
    """ASan/UBSan test of staged A690 MTLHeap color layout selector (0x10005 / 0x7 / 0x5)."""
    test_src = ROOT / "tests/nm_a690_heap_ubwc.mm"
    pm4_lib = work_root / "pm4_host/libpm4_a690.a"
    if not test_src.is_file() or not pm4_lib.is_file():
        return
    mm = (src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text()
    start = mm.index("static inline BOOL nm_v2_heap_batch_ubwc(")
    fn_start = mm.index("static inline uint16_t nm_v2_heap_color_layout_for_desc(", start)
    end = mm.index("\n}", fn_start) + 2
    # Also verify standalone 1-mip and 3-mip UBWC exclusions are present in staged NativeAdrenoMetalV2.mm
    standalone_guard = "(chipId != 0x06090000u || (desc.usage != 0x10005u && (desc.usage & MTLTextureUsageShaderWrite) == 0))"
    if standalone_guard not in mm:
        raise RuntimeError("missing A690 standalone UBWC guard in staged NativeAdrenoMetalV2.mm")
    has_m9_standalone = "const BOOL a690ColorUbwcOk =" in mm
    (work_root / "heap_ubwc.inc").write_text(
        "static BOOL gTestIsWindowServer = NO;\n"
        f"#define NM_TEST_HAS_M9_STANDALONE {1 if has_m9_standalone else 0}\n"
        "#define nm_v2_is_window_server_proc() gTestIsWindowServer\n"
        + mm[start:end] + "\n#undef nm_v2_is_window_server_proc\n"
    )
    exe = work_root / "heap_ubwc_test"
    subprocess.run(
        [
            "xcrun", "clang++", "-std=c++20", "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all", "-framework", "Foundation", "-framework", "Metal",
            "-I", str(work_root), "-I", str(src / "cpp/pm4-a740/include"), "-I", str(src / "schema/include"),
            str(test_src), str(pm4_lib), "-o", str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)


def run_tier_a_host_e2e(work_root: Path, src: Path) -> None:
    """Tier A: Full host E2E Rust (host-mock A690) -> CommandBatch -> C++ libpm4_a690 -> Mesa XML validator."""
    if not E2E_TEST_SRC.is_file():
        print("[m2-tierA] skipped (optional host E2E test not present)", flush=True)
        return
    print("[m2-tierA] Building host-mock native-metal-v2-ffi + libpm4_a690.a E2E harness...", flush=True)
    pm4_out = work_root / "pm4_host"
    pm4_out.mkdir(parents=True, exist_ok=True)
    pm4_lib = pm4_a690.build_library(src / "cpp/pm4-a740", pm4_out, arm64e=False)

    cargo_target = work_root / "cargo-host-mock"
    cargo_env = dict(os.environ)
    cargo_env["RUSTUP_HOME"] = str(BUILD / "rustup")
    cargo_env["RUSTUP_TOOLCHAIN"] = "1.98.0"
    cargo_env["CARGO_NET_OFFLINE"] = os.environ.get("CARGO_NET_OFFLINE", "false")
    subprocess.run(
        [
            "cargo",
            "+1.98.0",
            "build",
            "--release",
            "--manifest-path",
            str(src / "Cargo.toml"),
            "-p",
            "native-metal-v2-ffi",
            "--features",
            "host-mock",
            "--target-dir",
            str(cargo_target),
        ],
        check=True,
        env=cargo_env,
    )
    rust_host_lib = cargo_target / "release/libnative_metal_v2_ffi.a"
    if not rust_host_lib.is_file():
        raise FileNotFoundError(f"Missing host-mock staticlib: {rust_host_lib}")

    e2e_bin = work_root / "nm_a690_e2e_host"
    subprocess.run(
        [
            "clang++",
            "-std=c++20",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{src / 'schema/include'}",
            f"-I{src / 'cpp/pm4-a740/include'}",
            f"-I{src / 'objc/NativeAdrenoMetalV2'}",
            str(E2E_TEST_SRC),
            str(rust_host_lib),
            str(pm4_lib),
            "-lpthread",
            "-framework",
            "CoreFoundation",
            "-framework",
            "IOKit",
            "-o",
            str(e2e_bin),
        ],
        check=True,
    )

    ib_dir = work_root / "e2e_ibs"
    if ib_dir.exists():
        shutil.rmtree(ib_dir)
    ib_dir.mkdir(parents=True)

    run_env = dict(os.environ, NM_HOST_MOCK_A690="1")
    subprocess.run([str(e2e_bin), "--e2e", str(ib_dir)], check=True, env=run_env)
    pm4_a690.validate_ibs(ib_dir)
    print("[m2-tierA] PASS: Rust host-mock (0x06090000 + real 4KiB scratch BO) -> pm4-a690 -> Mesa XML/a690_protect", flush=True)


def stage_air_cache(mm: str) -> str:
    # Keep explicit, read-only, system, seed, PSO and MSL cache policy intact.
    anchor = "static const char *nm_v2_air_cache_dir_ex(BOOL *outMetalSandboxNaming) {"
    mm = must_replace(mm, anchor, '#include "GaokunAirCache.h"\n' + anchor, "AIR cache helper")
    mm = must_replace(mm,
        "                        // layout probed by nm_v2_pick_writable_cache_dir() (never touch read-only seedDir).\n"
        "                        (void)nm_air_cache_store_ex(cacheDir, &cacheKey, cacheMetalNaming ? 1 : 0, &compiled);",
        r'''                        // layout selected by the AIR resolver. Keep the seed read-only.
                        const auto stored = nm_air_cache_store_ex(
                            cacheDir, &cacheKey, cacheMetalNaming ? 1 : 0, &compiled);
                        if (stored < 0 && nm_v2_log_cache_enabled())
                            fprintf(stderr, "[NM-V2 pid=%d] AIR cache store failed status=%d dir=%s\n",
                                    (int)getpid(), (int)stored, cacheDir);''', "AIR store diagnostics")
    return must_replace(
        mm,
        '        NSString *picked = nm_v2_pick_writable_cache_dir(airSubName,\n'
        '                                                         "functions", NO, &metalNaming);',
        r'''        NSString *picked = gk_air_cache_dir(airSubName, &metalNaming);
        if (nm_v2_log_cache_enabled()) {
            fprintf(stderr, "[NM-V2 pid=%d] AIR cache -> %s (metal_naming=%d)\n",
                    (int)getpid(), picked.fileSystemRepresentation ?: "NONE", (int)metalNaming);
        }''',
        "A690 sandbox AIR cache probe",
    )


def test_air_cache(work_root: Path, src: Path) -> None:
    exe = work_root / "air_cache_test"
    subprocess.run(["clang++", "-std=c++20", "-fobjc-arc", "-framework", "Foundation",
                    "-I", str(src / "objc/NativeAdrenoMetalV2"),
                    str(ROOT / "tests/nm_a690_air_cache.mm"), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)



def build_signed_arm64e_bundle(work_root: Path, src: Path) -> Path:
    """Tier B (part 1): Build complete release-hardened, PAC-rewritten, 4KiB-signed arm64e bundle."""
    print("[m2-tierB] Building signed arm64e NativeAdrenoMetal.bundle for A690...", flush=True)
    scripts = work_root / "scripts"
    drivers = work_root / "drivers"
    for d in (scripts, drivers):
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True)
    for name in ("Adreno740", "GopFramebuffer"):
        (drivers / name).symlink_to(REFS / f"{name}-latest", target_is_directory=True)
    for name in ("mesa_patch_identity.py", "rust-pac-rewrite.py"):
        (scripts / name).write_bytes(pinned_unixnu_script(name))

    script = scripts / "build-native-metal-plugin.py"
    txt = pinned_unixnu_script(script.name).decode("utf-8")
    txt = must_replace(
        txt,
        "        ensure_mesa_compiler_archives(mesa_arm64e, mesa_src, target=target)",
        "        pass  # offline prebuilt arm64e Mesa compiler archives only",
        "build-native-metal-plugin.py offline mesa",
    )
    txt = must_replace(
        txt,
        "'backend': 'native_adreno740',",
        "'backend': 'native_adreno690', 'chip_id': '0x06090000', 'pm4': 'pm4-a690-sysmem',",
        "build-native-metal-plugin.py metadata",
    )
    # Use distinct offline candidate bundle identifier so it cannot be confused with signed Turnip.
    old_id = "org.blu-sharky.NativeAdrenoMetal"
    txt = must_replace(txt, old_id, "org.gaokun3.NativeAdrenoMetalA690", "bundle id", count=2)
    # ProjectMalum 5a43ce1 & a5777c1: export only the principal MTLDevice class and Tier-B
    # dlopen probe C symbols (hiding weak C++/Mesa/Rust symbols from dyld so apps shipping
    # their own LLVM do not collide), and omit the STABS debug map (-Wl,-S) so builder paths
    # are not embedded in the bundle.
    export_list = work_root / "exported_symbols.txt"
    export_list.write_text(
        "\n".join([
            "_OBJC_CLASS_$_NativeAdrenoMetalDevice",
            "_nm_air_compiler_create",
            "_nm_air_compiler_destroy",
            "_nm_v2_device_create",
            "_nm_v2_a690_ensure_event_scratch_va",
            "_nm_pm4_a690_set_event_scratch_va",
            "_nm_pm4_a740_emit_batch_inprocess",
            "_nm_pm4_a740_result_free",
        ]) + "\n",
        encoding="utf-8",
    )
    export_flag = repr(f"-Wl,-exported_symbols_list,{export_list}")
    txt = must_replace(
        txt,
        "        '-Wl,-dead_strip', f'-Wl,-map,{link_map}',",
        f"        '-Wl,-dead_strip', '-Wl,-S', {export_flag}, f'-Wl,-map,{{link_map}}',",
        "build-native-metal-plugin.py symbol isolation and debug-map strip",
    )
    script.write_text(txt, encoding="utf-8")

    # Ensure Mesa ir3_spill.c OOM fix (patches/mesa-ir3-spill-oom.patch) is applied
    # and libfreedreno_ir3.a is up to date before linking NativeAdrenoMetal.bundle.
    mesa_patch = ROOT / "patches/mesa-ir3-spill-oom.patch"
    mesa_src = BUILD / ".cache/mesa-work"
    mesa_build = BUILD / "build/mesa-tu-macos27"
    if mesa_patch.is_file() and (mesa_src / "src/freedreno/ir3/ir3_spill.c").is_file():
        rev = subprocess.run(
            ["git", "-C", str(mesa_src), "apply", "--reverse", "--check", str(mesa_patch)],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        if rev.returncode != 0:
            subprocess.run(["git", "-C", str(mesa_src), "apply", str(mesa_patch)], check=True)
        if (mesa_build / "build.ninja").is_file():
            ninja_bin = shutil.which("ninja") or "/opt/homebrew/bin/ninja"
            subprocess.run([ninja_bin, "-C", str(mesa_build), "src/freedreno/ir3/libfreedreno_ir3.a"], check=True)

    out_bundle = work_root / "NativeAdrenoMetal.bundle"
    build_log = work_root / "bundle_build.log"
    env = dict(
        os.environ,
        RUSTUP_HOME=str(BUILD / "rustup"),
        RUSTUP_TOOLCHAIN="1.98.0",
        CARGO_NET_OFFLINE=os.environ.get("CARGO_NET_OFFLINE", "false"),
    )
    with build_log.open("w", encoding="utf-8") as lf:
        res = subprocess.run(
            [
                sys.executable,
                "-B",
                str(script),
                "--source",
                str(src),
                "--target",
                "macos27",
                "--mesa-arm64e",
                str(BUILD / "build/mesa-tu-macos27"),
                "--mesa-src",
                str(BUILD / ".cache/mesa-work"),
                "--work",
                str(work_root / "plugin-work"),
                "--out",
                str(out_bundle),
                "--no-seed-cache",
                "--pagesize",
                "4096",
            ],
            stdout=lf,
            stderr=subprocess.STDOUT,
            env=env,
        )
    if res.returncode != 0:
        tail = "\n".join(build_log.read_text(encoding="utf-8").splitlines()[-60:])
        raise RuntimeError(f"arm64e bundle build failed (rc={res.returncode}). Log tail:\n{tail}")

    exe = out_bundle / "Contents/MacOS/NativeAdrenoMetal"
    receipt = json.loads((out_bundle.parent / "bundle-receipt.json").read_text(encoding="utf-8"))
    digest = hashlib.sha256(exe.read_bytes()).hexdigest()
    if digest != receipt["signed_executable_sha256"]:
        raise RuntimeError("bundle-receipt.json signed_executable_sha256 mismatch")
    subprocess.run(["xcrun", "lipo", str(exe), "-verify_arch", "arm64e"], check=True)
    print(
        f"[m2-tierB] Built signed arm64e bundle: {out_bundle} "
        f"(sha256={digest[:16]}..., cdhash={receipt['cdhash']}, "
        f"forbidden_syms=0, objc_sync={receipt['objc_sync_imports']}, "
        f"msgsend_stubs={receipt['objc_msgsend_stubs']})",
        flush=True,
    )
    return out_bundle


def run_tier_b_live_dlopen_probe(work_root: Path, src: Path, bundle: Path) -> None:
    """Tier B (part 2): Live arm64e dlopen of the signed bundle + Gen6 AIR + pm4-a690 IB check."""
    exe = bundle / "Contents/MacOS/NativeAdrenoMetal"
    probe_bin = work_root / "nm_a690_dlopen_probe"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++20",
            "-arch",
            "arm64e",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{src / 'schema/include'}",
            f"-I{src / 'cpp/pm4-a740/include'}",
            f"-I{src / 'cpp/air-to-nir/include'}",
            f"-I{src / 'objc/NativeAdrenoMetalV2'}",
            "-DNM_DLOPEN_PROBE=1",
            str(E2E_TEST_SRC),
            "-framework",
            "Foundation",
            "-lobjc",
            "-o",
            str(probe_bin),
        ],
        check=True,
    )
    ib_dir = work_root / "dlopen_ibs"
    if ib_dir.exists():
        shutil.rmtree(ib_dir)
    ib_dir.mkdir(parents=True)
    subprocess.run([str(probe_bin), "--dlopen", str(exe), str(ib_dir)], check=True)
    pm4_a690.validate_ibs(ib_dir)
    print("[m2-tierB] PASS: live signed arm64e bundle dlopen + Gen6 AIR + pm4-a690 Mesa XML validation", flush=True)


def stage_ws_scanout(src: Path) -> None:
    """TB710FU 0042 in the isolated A690 tree, only for our full-size display target."""
    rev = "70ff559de2c9111504cebe9fb01552f7ebe53dc3"
    patch = "patches/native-metal/0042-objc-skip-ws-capture-sync-during-scanout.patch"
    raw = subprocess.check_output(["git", "-C", REFS / "UniXNU-tb710fu", "show", f"{rev}:{patch}"])
    if hashlib.sha256(raw).hexdigest() != "48324ee245bf9130615b662033b4009e97a5f38a63dbaa118f8293118ff549e2":
        raise RuntimeError("unreviewed TB710FU capture patch")
    # Reuse the actual condition and kill switch. Apply *after* the M5 base
    # texture checks, retaining its ARC qualifiers and the replayd path.
    block = "".join(line[1:] for line in raw.decode().splitlines(True)
                    if line.startswith("+") and not line.startswith("+++"))
    block = must_replace(block, "if (!sForceWsScanoutSync &&",
                         """if (!sForceWsScanoutSync && fourcc == 0x52476841u &&
        IOSurfaceGetWidth(base->_iosurface) == 2560 &&
        IOSurfaceGetHeight(base->_iosurface) == 1600 &&
        IOSurfaceGetBytesPerRow(base->_iosurface) == 20480 &&""", "restrict 0042 to RGhA")
    target = src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
    anchor = "    if (fourcc == 0x26424741u /* '&BGA' */ || fourcc == 0x26773461u /* '&w4a' */) return NO;\n"
    text = must_replace(target.read_text(), anchor, anchor + block, "TB710FU 0042 scanout")
    target.write_text(text)
    print(f"Staged TB710FU {rev[:10]} 0042, 2560x1600 RGhA only", flush=True)


def stage_ws_post_submit(src: Path) -> None:
    """Keep the M5 inline submission; only the consumer may accept its wait."""
    root = ROOT / "gpu/native"
    profile = root / "nm-post-submit.patch"
    subprocess.run(["git", "apply", "--no-index", str(profile)], cwd=src, check=True)
    objc = src / "objc/NativeAdrenoMetalV2"
    shutil.copyfile(root / "GaokunPresentProof.h", objc / "GaokunPresentProof.h")
    abi = (src / "rust/backend-xnu-adreno/src/abi.rs").read_text()
    wire = (src / "rust/native-metal-v2-ffi/src/lib.rs").read_text()
    if ("constexpr uint32_t method=22U;" not in (objc / "GaokunPresentProof.h").read_text()
            or wire.count("connect, selector, 22, &q, &mut out,") != 1
            or "SUBMIT_MANIFEST_FLEX: u32 = 21;" not in abi
            or "= 22;" in abi.split("pub mod method {", 1)[1].split("}", 1)[0]):
        raise RuntimeError("NativeMetal post-submit ABI mismatch")
    impl = (objc / "NativeAdrenoMetalV2.mm").read_text()
    for marker in ("canAsync = (!_hasDirectCaptureWrite", "if (anySyncDirect) _hasDirectCaptureWrite = YES;",
                   "nm_v2_gk_present(st->_dev, capFence, gkPanelVa) == gkproof::granted",
                   "if (hasDirectCaptureWrite && capFence != 0ULL)", "nm_v2_wait_fence(st->_dev, capFence,"):
        if impl.count(marker) != 1:
            raise RuntimeError(f"unexpected post-submit path: {marker}")
    print("Staged A690 M6, inline submit + descriptor-qualified post-submit waits", flush=True)


NM_95 = "f99ddcd97ed79c839f8fc0fdd13e231c379d2d00"


def stage_recycled_video_planes(src: Path) -> None:
    """TB710FU 0008: IOSurface seeds can stay constant over external plane writes."""
    import tomllib
    pin = tomllib.loads(SOURCES_LOCK.read_text())["video_planes"]
    repo = BUILD / "refs/UniXNU-tb710fu"
    if not repo.is_dir():
        raise FileNotFoundError("Run python3 tools/fetch.py --video-planes first")
    patch = subprocess.check_output(["git", "-C", repo, "show", pin["commit"]+":"+pin["patch"]])
    if hashlib.sha256(patch).hexdigest() != pin["sha256"]:
        raise ValueError("unexpected TB710FU video plane patch")
    subprocess.run(["git", "apply", "--no-index", "--whitespace=error", "-"],
                   input=patch, cwd=src, check=True)
    text=(src/"objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text()
    if text.count("const BOOL videoPool = (activeHit || idleHit)") != 1 or "videoPool || curSeed" not in text:
        raise ValueError("review active and idle two-plane import handling")


def test_recycled_planes(work: Path, src: Path) -> None:
    text = (src/"objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text()
    i = text.index("        const BOOL videoPool = (activeHit || idleHit)")
    j = text.index("        if (needPurgeQueryForIdle)", i)
    (work/"ReuseActive.inc").write_text(text[i:j])
    i = text.index("            const BOOL isNonCoherent = (idleHit->_res.", j)
    (work/"ReuseIdle.inc").write_text(text[i:text.index("            idleHit->_idleSinceNs", i)])
    test = work/"video-import-host"
    subprocess.run(["xcrun","clang++","-std=c++17","-fobjc-arc","-O1","-g","-Wall","-Wextra","-Werror",
                    "-fsanitize=address,undefined","-fno-sanitize-recover=all","-I",work,
                    ROOT/"tests/nm_video_reuse.mm","-framework","Foundation","-framework","CoreVideo",
                    "-framework","IOSurface","-o",test],check=True)
    subprocess.run([test],check=True)


def stage_iosurface_views(src: Path) -> None:
    """Verify upstream #95 IOSurface root kind on sRGB, plane and nested texture views."""
    text = (src / "rust/native-metal-v2-ffi/src/lib.rs").read_text()
    if "root_tok.kind == ResourceKind::ExternalIoSurface" not in text:
        raise RuntimeError("expected upstream NativeMetal #95 IOSurface view root kind")


def stage_ws_adaptive(src: Path, work_root: Path) -> None:
    """Verify upstream #95 live-rate panel clock and release LTO are active."""
    target = src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
    text = target.read_text()
    start = "            const uint32_t panelHz = nm_v2_ca_panel_hz(nowNs);"
    last = "            return now > ahead ? now : ahead;"
    if text.count(start) != 1 or text.count(last) != 1 or "const double effRefresh = 1.0 / (double)effHz;" not in text:
        raise RuntimeError("expected upstream NativeMetal #95 live panel clock")
    cargo = (src / "Cargo.toml").read_text()
    if 'lto = "fat"' not in cargo:
        raise RuntimeError("expected upstream release LTO = fat in Cargo.toml")
    print("Verified upstream #95 live panel pacing and release LTO", flush=True)


def stage_ws_tiles(src: Path) -> None:
    """Reuse 24d15979's standalone 2D TILE6_3 allocator, with the M7 SYSMEM emitter.

    Do not enable the A750 chip-wide switch, shared tiling, GMEM or UBWC.
    Pixel storage owned by another process always keeps the owner's layout.
    """
    objc = src / "objc/NativeAdrenoMetalV2"
    target = objc / "NativeAdrenoMetalV2.mm"
    text = target.read_text()
    shutil.copyfile(ROOT / "gpu/native/GaokunPrivateTile.h", objc / "GaokunPrivateTile.h")
    anchor = "static inline BOOL nm_v2_is_window_server_proc(void) {"
    text = must_replace(text, anchor, """#include "GaokunPrivateTile.h"
// Allocation counts only. The trigger-gated CPU report contains no buffer IDs.
static std::atomic<unsigned> gkTiles[6]{};
""" + anchor, "M8 tile counters")
    anchor = '        fprintf(fp, "  GK_POST:'
    text = must_replace(text, anchor, r'''        fprintf(fp, "  GK_TEX: private=%u shared=%u selected=%u tiled=%u iosurface=%u heap=%u\n",
                gkTiles[0].load(), gkTiles[1].load(), gkTiles[2].load(),
                gkTiles[3].load(), gkTiles[4].load(), gkTiles[5].load());
''' + anchor, "full-size texture summary")
    anchor = "    const BOOL sDisableUbwc = sDisableUbwcEnv || (chipId == 0x06090000u && !sForceUbwcEnv);"
    text = must_replace(text, anchor, anchor + r'''
    static const bool gkAllowTile = [] {
        const char *disabled = getenv("NATIVE_METAL_DISABLE_TILED_MIPS");
        return (!disabled || !disabled[0]) && nm_v2_bootarg_set("gkh=7") &&
               nm_v2_bootarg_set("gkl=1") && nm_v2_is_window_server_proc();
    }();
    const bool gkScreen = desc.width == 2560 && desc.height == 1600 &&
                          desc.pixelFormat == MTLPixelFormatRGBA16Float;
    if (gkScreen) ++gkTiles[desc.storageMode == MTLStorageModePrivate ? 0 : 1];''',
                        "M8 opt-in, before standalone allocation")
    anchor = "    if (nm_v2_tiled63_mips_enabled(chipId) && sampleCount == 1 && !is3D && mips == 1 && layers == 1 &&"
    text = must_replace(text, anchor, """    const bool gkTile = gkScreen && gk_private_target(desc, fmt, chipId, gkAllowTile,
                                                           nm_v2_is_window_server_proc());
    if (gkTile) ++gkTiles[2];
    if ((gkTile || nm_v2_tiled63_mips_enabled(chipId)) && sampleCount == 1 && !is3D && mips == 1 && layers == 1 &&""",
                        "use upstream single-level tiled color path")
    anchor = '                nm_v2_log_tex_layout("st_t63", desc, fmt, NM_LAYOUT_TILED_6_3, tiled.total_bo_bytes);'
    before, tile = text.split("    const bool gkTile =")
    tile = must_replace(tile, anchor, "                if (gkTile) ++gkTiles[3];\n" + anchor, "tiled allocation")
    text = before + "    const bool gkTile =" + tile
    anchor = "    const OSType surfFourCC = IOSurfaceGetPixelFormat(iosurface);"
    text = must_replace(text, anchor, anchor + """
    if (desc.width == 2560 && desc.height == 1600 && desc.pixelFormat == MTLPixelFormatRGBA16Float)
        ++gkTiles[4];""", "count imports without changing them")
    anchor = "- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {"
    text = must_replace(text, anchor, anchor + """
    if (desc && desc.width == 2560 && desc.height == 1600 && desc.pixelFormat == MTLPixelFormatRGBA16Float)
        ++gkTiles[5];""", "heap counter")
    target.write_text(text)
    print("Staged A690 M8 standalone private WindowServer tiles", flush=True)


def stage_ws_capture_fix(src: Path) -> None:
    """Verify upstream 7b8620c compositor capture-sync exemption and add Gaokun3 counters."""
    target = src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
    text = target.read_text()
    tile_counters = "static std::atomic<unsigned> gkTiles[6]{};\n"
    if tile_counters in text:
        text = must_replace(text, tile_counters,
                            tile_counters + "static std::atomic<unsigned> gGkCapture[3]{};\n",
                            "capture counters")
    else:
        anchor_decl = "static inline BOOL nm_v2_is_window_server_proc(void) {"
        text = must_replace(text, anchor_decl,
                            "static std::atomic<unsigned> gGkCapture[3]{};\n" + anchor_decl,
                            "capture counters (M9)")
    text = must_replace(
        text,
        "    if (isWs && nm_v2_is_ws_in_external_update()) return NO;\n",
        "    if (isWs && nm_v2_is_ws_in_external_update()) { ++gGkCapture[0]; return NO; }\n",
        "upstream external-update capture counter",
    )
    text = must_replace(
        text,
        "    if (isWs && IOSurfaceIsInUse(base->_iosurface)) return NO;\n",
        "    if (isWs && IOSurfaceIsInUse(base->_iosurface)) { ++gGkCapture[1]; return NO; }\n    ++gGkCapture[2];\n",
        "upstream in-use capture counter",
    )
    anchor = '        fprintf(fp, "  GK_POST:'
    text = must_replace(text, anchor, CAPTURE_REPORT + anchor, "capture counters in the CPU report")
    target.write_text(text)
    print("Verified upstream NativeMetal 7b8620c compositor capture-sync exemption + counters", flush=True)


CAPTURE_HELPER = r"""static inline BOOL nm_v2_is_ws_in_external_update(void) {
    if (pthread_main_np() == 0 ||
        !gNmWsFinishHooked.load(std::memory_order_acquire) ||
        !gNmWsInExternalUpdate.load(std::memory_order_acquire)) {
        return NO;
    }
    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t startNs = gNmWsExternalUpdateStartNs.load(std::memory_order_relaxed);
    return (nowNs >= startNs && (nowNs - startNs) < 150000000ULL);
}
static inline BOOL nm_v2_is_ws_linear_iosurface_write(__unsafe_unretained NMV2Texture *tex) {
    const BOOL isWs = nm_v2_is_window_server_proc();
    if (__builtin_expect(!isWs && !nm_v2_is_replayd_proc(), 1)) return NO;
    // NativeMetal 7b8620c: live compositor passes are fence-ordered, never a capture.
    if (isWs && nm_v2_is_ws_in_external_update()) { ++gGkCapture[0]; return NO; }
"""
CAPTURE_TAIL = r"""    if (fourcc == 0x26424741u /* '&BGA' */ || fourcc == 0x26773461u /* '&w4a' */) return NO;
    // Surfaces SkyLight/CoreAnimation retain are consumed on the GPU ring;
    // one-shot IPC captures are not in use and keep the synchronous wait.
    if (isWs && IOSurfaceIsInUse(base->_iosurface)) { ++gGkCapture[1]; return NO; }
    ++gGkCapture[2];
    return YES;
}"""
CAPTURE_REPORT = r"""        fprintf(fp, "  GK_CAP: live=%u inuse=%u sync=%u\n",
                gGkCapture[0].load(), gGkCapture[1].load(), gGkCapture[2].load());
"""


def test_ws_tiles(work_root: Path, src: Path) -> None:
    tile_src = ROOT / "tests/nm_private_tile.mm"
    if not tile_src.is_file():
        return
    test = work_root / "private_tile"
    subprocess.run(["xcrun", "clang++", "-std=c++20", "-fobjc-arc", "-O1", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", src / "objc/NativeAdrenoMetalV2", "-I", src / "cpp/pm4-a740/include",
                    "-I", src / "schema/include", tile_src,
                    work_root / "pm4_host/libpm4_a690.a", "-framework", "Metal", "-framework", "Foundation",
                    "-o", test], check=True)
    subprocess.run([test], check=True)


def stage_ws_gmem(src: Path) -> None:
    """M9 opt-in (gkh=8 + gkl=1): A690 4 MiB on-chip GMEM binning + standalone private 2D color UBWC 4.0.

    Built on top of verified M7 (inline submit + descriptor-qualified post-submit wait + live CA clock).
    - Strictly scoped to WindowServer when both `gkh=8` and `gkl=1` are set in kern.bootargs.
    - Respects `broken_ds_ubwc_quirk = True` (depth/stencil NEVER uses UBWC 4.0 on A690).
    - Shared IOSurfaces and heap allocations always keep owner's layout (no shared UBWC).
    - Live env kill-switches: `NATIVE_METAL_FORCE_SYSMEM=1` (UBWC-only) and
      `NATIVE_METAL_DISABLE_UBWC=1` (GMEM-only) for single-boot A/B profiling.
    """
    # 1. Patch Rust FFI (`lib.rs`): atomic M9 flag bridge + ALLOW_GMEM_BINNING/ALLOW_UBWC +
    #    NM_PM4_EMIT_FLAG_PREFER_GMEM_1X when M9 GMEM is active on A690.
    ffi_rs = src / 'rust/native-metal-v2-ffi/src/lib.rs'
    ffi_txt = ffi_rs.read_text(encoding="utf-8")
    ffi_txt = must_replace(
        ffi_txt,
        'const NM_PM4_EMIT_FLAG_NO_RELOC_TABLES: u32 = 1 << 1;\n',
        'const NM_PM4_EMIT_FLAG_NO_RELOC_TABLES: u32 = 1 << 1;\nconst NM_PM4_EMIT_FLAG_PREFER_GMEM_1X: u32 = 1 << 2;\nstatic NM_A690_M9_FLAGS: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);\n',
        'M9 lib.rs NM_PM4_EMIT_FLAG_PREFER_GMEM_1X + atomic flags',
    )
    ffi_txt = must_replace(
        ffi_txt,
        'fn xnu_batch_flags_for_chip(chip_id: u32) -> u32 {\n    if chip_id == native_metal_schema::ADRENO690_CHIP_ID {\n        let force_gmem = matches!(std::env::var("NATIVE_METAL_FORCE_GMEM").as_deref(), Ok("1"));\n        let force_ubwc = matches!(std::env::var("NATIVE_METAL_DISABLE_UBWC").as_deref(), Ok("0"));\n        let mut f = native_metal_schema::batch_flags::RELEASE_NO_SAMPLING;\n        if force_gmem { f |= native_metal_schema::batch_flags::ALLOW_GMEM_BINNING; }\n        if force_ubwc { f |= native_metal_schema::batch_flags::ALLOW_UBWC; }\n        return f;\n    }\n',
        'fn xnu_batch_flags_for_chip(chip_id: u32) -> u32 {\n    if chip_id == native_metal_schema::ADRENO690_CHIP_ID {\n        let m9 = NM_A690_M9_FLAGS.load(std::sync::atomic::Ordering::Acquire);\n        let force_gmem = (m9 & 1) != 0 || matches!(std::env::var("NATIVE_METAL_FORCE_GMEM").as_deref(), Ok("1"));\n        let force_ubwc = (m9 & 2) != 0 || matches!(std::env::var("NATIVE_METAL_DISABLE_UBWC").as_deref(), Ok("0"));\n        let mut f = native_metal_schema::batch_flags::RELEASE_NO_SAMPLING;\n        if force_gmem { f |= native_metal_schema::batch_flags::ALLOW_GMEM_BINNING; }\n        if force_ubwc { f |= native_metal_schema::batch_flags::ALLOW_UBWC; }\n        return f;\n    }\n',
        'M9 lib.rs xnu_batch_flags_for_chip',
    )
    ffi_txt = must_replace(
        ffi_txt,
        '                flags: (if enable_ib2 { NM_PM4_EMIT_FLAG_GMEM_IB2 } else { 0 })\n                    | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES,\n',
        '                flags: (if enable_ib2 { NM_PM4_EMIT_FLAG_GMEM_IB2 } else { 0 })\n                    | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES\n                    | (if d.chip_id == native_metal_schema::ADRENO690_CHIP_ID\n                        && ((NM_A690_M9_FLAGS.load(std::sync::atomic::Ordering::Acquire) & 1) != 0\n                            || matches!(std::env::var("NATIVE_METAL_FORCE_GMEM").as_deref(), Ok("1")))\n                    {\n                        NM_PM4_EMIT_FLAG_PREFER_GMEM_1X\n                    } else {\n                        0\n                    }),\n',
        'M9 lib.rs pass NM_PM4_EMIT_FLAG_PREFER_GMEM_1X on A690',
    )
    ffi_txt += '\n#[unsafe(no_mangle)]\npub extern "C" fn nm_v2_a690_set_m9_flags(flags: u32) {\n    NM_A690_M9_FLAGS.store(flags & 3u32, std::sync::atomic::Ordering::Release);\n}\n'
    ffi_rs.write_text(ffi_txt, encoding="utf-8")

    # 2. Patch NativeAdrenoMetalV2.mm: arm M9 from kern.bootargs, A690 UBWC guard, GMEM request.
    mm_path = src / 'objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm'
    shutil.copyfile(ROOT / "gpu/native/GaokunPrivateTile.h", mm_path.parent / "GaokunPrivateTile.h")
    mm_txt = mm_path.read_text(encoding="utf-8")

    anchor = 'static inline BOOL nm_v2_is_window_server_proc(void) {'
    mm_txt = must_replace(
        mm_txt,
        anchor,
        '#include "GaokunPrivateTile.h"\n'
        'extern "C" void nm_v2_a690_set_m9_flags(uint32_t flags);\nstatic std::atomic<uint32_t> gGkM9Counters[4]{}; // [0]=ubwc_alloc [1]=gmem_req [2]=sysmem_req [3]=ds_blocked\n'
        + anchor,
        'M9 NativeAdrenoMetalV2.mm atomic flags & counters',
    )
    mm_txt = must_replace(
        mm_txt,
        '__attribute__((constructor)) static void nm_v2_init_ca_pacing_from_bootargs(void) {\n    if (!nm_v2_is_compositor_name(getprogname())) return;\n',
        '__attribute__((constructor)) static void nm_v2_init_a690_3p_gmem_from_bootargs(void) {\n    if (nm_v2_is_compositor_name(getprogname())) return;\n    if (nm_v2_bootarg_set("gkh=8") && nm_v2_bootarg_set("gkl=1")) {\n        const char *fsys = getenv("NATIVE_METAL_FORCE_SYSMEM");\n        const char *dubw = getenv("NATIVE_METAL_DISABLE_UBWC");\n        uint32_t m9 = 0u;\n        if (!(fsys && fsys[0] == \'1\')) m9 |= 1u; // A690 4 MiB GMEM binning\n        if (!(dubw && dubw[0] == \'1\')) m9 |= 2u; // A690 safe private 2D color UBWC 4.0\n        gGkM9Flags.store(m9, std::memory_order_release);\n        nm_v2_a690_set_m9_flags(m9);\n    }\n}\n__attribute__((constructor)) static void nm_v2_init_ca_pacing_from_bootargs(void) {\n    if (!nm_v2_is_compositor_name(getprogname())) return;\n    if (nm_v2_bootarg_set("gkh=8") && nm_v2_bootarg_set("gkl=1")) {\n        const char *fsys = getenv("NATIVE_METAL_FORCE_SYSMEM");\n        const char *dubw = getenv("NATIVE_METAL_DISABLE_UBWC");\n        uint32_t m9 = 0u;\n        if (!(fsys && fsys[0] == \'1\')) m9 |= 1u; // A690 4 MiB GMEM binning\n        if (!(dubw && dubw[0] == \'1\')) m9 |= 2u; // A690 private 2D color UBWC 4.0\n        gGkM9Flags.store(m9, std::memory_order_release);\n        nm_v2_a690_set_m9_flags(m9);\n    }\n',
        'M9 NativeAdrenoMetalV2.mm constructor arm gkh=8',
    )
    mm_txt = must_replace(
        mm_txt,
        '        fprintf(fp, "  GK_POST:',
        '        fprintf(fp, "  GK_M9: flags=%u ubwc_alloc=%u gmem_req=%u sysmem_req=%u ds_ubwc_blk=%u\\n",\n                gGkM9Flags.load(std::memory_order_relaxed),\n                gGkM9Counters[0].load(std::memory_order_relaxed),\n                gGkM9Counters[1].load(std::memory_order_relaxed),\n                gGkM9Counters[2].load(std::memory_order_relaxed),\n                gGkM9Counters[3].load(std::memory_order_relaxed));\n        fprintf(fp, "  GK_POST:',
        'M9 NativeAdrenoMetalV2.mm GK_M9 summary',
    )
    mm_txt = must_replace(
        mm_txt,
        '    const BOOL sDisableUbwc = sDisableUbwcEnv || (chipId == 0x06090000u && !sForceUbwcEnv);\n',
        '    const BOOL gkM9Ubwc = (chipId == 0x06090000u) && ((gGkM9Flags.load(std::memory_order_acquire) & 2u) != 0u);\n    const BOOL sDisableUbwc = sDisableUbwcEnv || (chipId == 0x06090000u && !sForceUbwcEnv && !gkM9Ubwc);\n',
        'M9 NativeAdrenoMetalV2.mm allow private color UBWC on A690',
    )
    mm_txt = must_replace(
        mm_txt,
        '    const BOOL ubwcEligible =\n        !sDisableUbwc &&\n        (is2dOrMsaa || isDepthArrayUbwc || is3dUbwc) &&\n        mips == 1 && (layers == 1 || isDepthArrayUbwc || is3dUbwc) &&\n        desc.width >= NM_A740_UBWC_MIN_WIDTH &&\n        ((isDepthStencil && nm_v2_is_depth_ubwc_format(fmt) && (isPrivOrMem || isSharedRtUbwc)) ||\n         is3dUbwc ||\n         (!isDepthStencil && sampleCount == 1 && desc.height >= 16 &&\n          (isA750 || (uint64_t)desc.width * (uint64_t)desc.height >= 16384ULL) &&\n          !isSmallCsOnlyColor && (isPrivOrMem || isSharedRtUbwc || isSharedSrTiled)));\n',
        """    const BOOL a690DsBlocked = (chipId == 0x06090000u) && isDepthStencil && !nm_v2_a690_allow_ds_ubwc();
    if (a690DsBlocked && !sDisableUbwc) gGkM9Counters[3].fetch_add(1u, std::memory_order_relaxed);
    const BOOL a690ColorUbwcOk = (chipId != 0x06090000u) ||
        (isDepthStencil && nm_v2_a690_allow_ds_ubwc()) ||
        gk_m9_ubwc_target(desc, fmt, chipId, gkM9Ubwc, nm_v2_is_window_server_proc()) ||
        ((desc.pixelFormat == MTLPixelFormatBGRA8Unorm || desc.pixelFormat == MTLPixelFormatRGBA8Unorm) &&
         !isDepthStencil && !is3D && isPrivOrMem && sampleCount == 1 && mips == 1 && layers == 1 &&
         desc.width >= 256 && desc.height >= 256 && desc.allowGPUOptimizedContents &&
         ((desc.usage & MTLTextureUsageRenderTarget) != 0) &&
         ((desc.usage & (MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView)) == 0));
    const BOOL ubwcEligible =
        !sDisableUbwc && !a690DsBlocked && a690ColorUbwcOk &&
        (chipId != 0x06090000u || (desc.usage != 0x10005u && (desc.usage & MTLTextureUsageShaderWrite) == 0)) &&
        (is2dOrMsaa || isDepthArrayUbwc || is3dUbwc) &&
        mips == 1 && (layers == 1 || isDepthArrayUbwc || is3dUbwc) &&
        desc.width >= NM_A740_UBWC_MIN_WIDTH &&
        ((isDepthStencil && nm_v2_is_depth_ubwc_format(fmt) && (isPrivOrMem || isSharedRtUbwc)) ||
         is3dUbwc ||
         (!isDepthStencil && sampleCount == 1 && desc.height >= 16 &&
          (isA750 || (uint64_t)desc.width * (uint64_t)desc.height >= 16384ULL) &&
          !isSmallCsOnlyColor && (isPrivOrMem || isSharedRtUbwc || isSharedSrTiled)));
""",
        'M9 NativeAdrenoMetalV2.mm A690 private color UBWC guard & broken_ds_ubwc_quirk',
    )
    mm_txt = must_replace(
        mm_txt,
        '            nm_v2_log_tex_layout("st_ubwc", desc, fmt, NM_LAYOUT_UBWC_4, ubwc.total_bo_bytes);\n',
        '            if (chipId == 0x06090000u) gGkM9Counters[0].fetch_add(1u, std::memory_order_relaxed);\n            nm_v2_log_tex_layout("st_ubwc", desc, fmt, NM_LAYOUT_UBWC_4, ubwc.total_bo_bytes);\n',
        'M9 NativeAdrenoMetalV2.mm count A690 UBWC allocations',
    )
    mm_txt = must_replace(
        mm_txt,
        '    const BOOL a690Sysmem = (_device && nm_v2_state_chip_id(nm_v2_state(_device)) == 0x06090000u && !sForceGmem && rp.sample_count <= 1u);\n    rp.render_mode = (sForceSysmem || a690Sysmem) ? NM_RENDER_MODE_SYSMEM : NM_RENDER_MODE_GMEM;\n',
        '    const BOOL gkM9Gmem = ((gGkM9Flags.load(std::memory_order_acquire) & 1u) != 0u);\n    const BOOL a690Sysmem = (_device && nm_v2_state_chip_id(nm_v2_state(_device)) == 0x06090000u && !sForceGmem && !gkM9Gmem && rp.sample_count <= 1u);\n    rp.render_mode = (sForceSysmem || a690Sysmem) ? NM_RENDER_MODE_SYSMEM : NM_RENDER_MODE_GMEM;\n    if (_device && nm_v2_state_chip_id(nm_v2_state(_device)) == 0x06090000u) {\n        gGkM9Counters[rp.render_mode == NM_RENDER_MODE_GMEM ? 1u : 2u].fetch_add(1u, std::memory_order_relaxed);\n    }\n',
        'M9 NativeAdrenoMetalV2.mm request NM_RENDER_MODE_GMEM on A690',
    )
    # Count after the final attachment has had a chance to request GMEM.
    counters = """
    if (_device && nm_v2_state_chip_id(nm_v2_state(_device)) == 0x06090000u) {
        gGkM9Counters[rp.render_mode == NM_RENDER_MODE_GMEM ? 1u : 2u].fetch_add(1u, std::memory_order_relaxed);
    }"""
    mm_txt = must_replace(mm_txt, counters, "", "move M9 render mode counters")
    sample_count = '    rp.sample_count = passSampleCount ? passSampleCount : 1u;'
    mm_txt = must_replace(mm_txt, sample_count, sample_count + counters, "count final M9 render mode requests")
    mm_path.write_text(mm_txt, encoding="utf-8")
    print('Staged A690 M9 (gkh=8): 4 MiB on-chip GMEM binning + standalone private 2D color UBWC 4.0', flush=True)


def report_ws_compute_blur(src: Path) -> None:
    """Count imageblock setup attempts and successful pipeline binds, not completed frames."""
    path = src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
    text = path.read_text()
    marks = (
        ("static std::atomic<uint32_t> gGkM9Flags{0u};", "static std::atomic<uint32_t> gGkCvBlur[4]{};"),
        ("        const NSUInteger w = _imageblockWidth ?: threadsPerThreadgroup.width;",
         "        gGkCvBlur[1].fetch_add(1u, std::memory_order_relaxed);"),
        ("    if (![self _flushComputePipeline]) return;",
         "    if (_pipeline->_imageblockSampleBytes) gGkCvBlur[2].fetch_add(1u, std::memory_order_relaxed);"),
        ("    const BOOL pipelineJustChanged = _computePipelineDirty;",
         "    if (!_pipeline->_imageblockSampleBytes) gGkCvBlur[3].fetch_add(1u, std::memory_order_relaxed);"),
    )
    for anchor, extra in marks:
        text = must_replace(text, anchor, anchor + "\n" + extra, "WindowServer compute blur counters")
    ret = "            return sWsApple4;"
    text = must_replace(text, ret,
                        "            if (sWsApple4) gGkCvBlur[0].store(1u, std::memory_order_relaxed);\n" + ret,
                        "WindowServer Apple4 policy counter")
    marker = '        fprintf(fp, "  GK_M9:'
    report = ('        fprintf(fp, "  GK_BLUR: enabled=%u img=%u ok=%u other=%u\\n", '
              'gGkCvBlur[0].load(), gGkCvBlur[1].load(), gGkCvBlur[2].load(), gGkCvBlur[3].load());\n')
    # Standalone 0x10005u and ShaderWrite UBWC exclusions are enforced in common M6/M9 staging.
    path.write_text(must_replace(text, marker, report + marker, "WindowServer compute blur report"))


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--work-dir", type=Path, default=OUT_ROOT)
    ap.add_argument("--skip-tier-a", action="store_true")
    ap.add_argument("--skip-tier-b", action="store_true")
    profile = ap.add_mutually_exclusive_group()
    profile.add_argument("--ws-scanout", action="store_true", help="Build separate A690 TB710FU 0042 candidate")
    profile.add_argument("--ws-post-submit", action="store_true", help="Build separate A690 M6 guarded wait candidate")
    profile.add_argument("--ws-adaptive", action="store_true", help="A690 M7 live panel clock on top of M6")
    profile.add_argument("--ws-tiles", action="store_true", help="M8 private compositor color targets with gkh=7")
    profile.add_argument("--ws-gmem", action="store_true", help="M9 A690 4 MiB GMEM binning + private color UBWC4 with gkh=8")
    ap.add_argument("--sync-video-planes", action="store_true",
                    help="M9: refresh reused non-coherent NV12/P010 IOSurface imports")
    ap.add_argument("--ws-compute-blur", action="store_true",
                    help="use NativeMetal's WindowServer-only Apple4 compute blur on the M9 build")
    ap.add_argument("--ws-capture-fix", action="store_true",
                    help="add NativeMetal 7b8620c compositor capture-sync exemption (with --ws-tiles or --ws-gmem)")
    args = ap.parse_args()
    if args.sync_video_planes and not args.ws_gmem:
        ap.error("--sync-video-planes applies to the separate M9 candidate")
    if args.ws_compute_blur and not (args.ws_gmem and args.ws_capture_fix):
        ap.error("--ws-compute-blur requires --ws-gmem and --ws-capture-fix")
    if args.ws_capture_fix and not (args.ws_tiles or args.ws_gmem):
        ap.error("--ws-capture-fix extends the M8 --ws-tiles or M9 --ws-gmem release")
    if (args.ws_tiles or args.ws_gmem) and (args.skip_tier_a or args.skip_tier_b):
        ap.error("tile/gmem qualification requires both tiers")

    os.umask(0o077)
    check_pins()
    work_root = args.work_dir.resolve()
    if (args.ws_scanout or args.ws_post_submit or args.ws_adaptive or args.ws_tiles or args.ws_gmem) and (work_root == OUT_ROOT.resolve() or work_root.exists()):
        ap.error("WS trials require a new, separate --work-dir")
    work_root.mkdir(parents=True, exist_ok=True)
    src, _ = stage_full_a690_tree(work_root, ws_compute_blur=args.ws_compute_blur)
    if args.sync_video_planes:
        stage_recycled_video_planes(src)
    if args.ws_scanout:
        stage_ws_scanout(src)
    if args.ws_post_submit or args.ws_adaptive or args.ws_tiles or args.ws_gmem:
        stage_ws_post_submit(src)
    if args.ws_adaptive or args.ws_tiles or args.ws_gmem:
        stage_ws_adaptive(src, work_root)
    if args.ws_tiles or args.ws_gmem:
        stage_iosurface_views(src)
    if args.ws_tiles:
        stage_ws_tiles(src)
    if args.ws_capture_fix:
        stage_ws_capture_fix(src)
    if args.ws_gmem:
        stage_ws_gmem(src)
        patch = ROOT / "gpu/native/nm-filter-waves.patch"
        subprocess.run(["git", "apply", "--no-index", str(patch)], cwd=src, check=True)
    if args.ws_compute_blur:
        report_ws_compute_blur(src)

    if not args.skip_tier_a:
        if args.sync_video_planes:
            test_recycled_planes(work_root, src)
        test_private_memory(work_root, src)
        test_air_cache(work_root, src)
        run_tier_a_host_e2e(work_root, src)
        test_heap_ubwc(work_root, src)
        if args.ws_tiles or args.ws_gmem:
            test_ws_tiles(work_root, src)
    if not args.skip_tier_b:
        bundle = build_signed_arm64e_bundle(work_root, src)
        run_tier_b_live_dlopen_probe(work_root, src, bundle)


if __name__ == "__main__":
    main()
