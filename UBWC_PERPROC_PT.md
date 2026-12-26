# Gaokun3 (SC8280XP / Adreno 690) macOS 27.3 — 120Hz UBWC 4.0 + Per-Process Pagetable + Low-Latency Touch + PM Shutdown Fix

Built on top of [`gaokun3/macos`](https://github.com/gaokun3/macos) (`rework` branch) and UniXNU. All changes below are hardware-verified on a Huawei MateBook E Go (`gaokun3`, SC8280XP, Adreno 690 `0x06090000`, 2560×1600 120Hz dual-DSI) running bare-metal macOS 27.3 (`26C62`, Darwin 25.5.0 arm64).

## Summary of Changes & Verified Benchmarks

| Area | Improvement | Verified Hardware Result |
|---|---|---|
| **Display (Phase 1 & 2)** | Dual 60/120Hz TimingElements + Full-screen `2560×1600` 32-bit XBGR8888 **UBWC 4.0** hardware scanout via Adreno 690 A2D 90° rotated blit + DPU 8.0 non-rotated 1:1 decompression (`MDSS_UBWC_STATIC=0x103e` HBB16, `CDP=0x0f`, SC8280XP macrotile QoS, `nativeView` zero-copyback) | `CADisplayLink = 120.5 Hz`, `99.2%` 1-VBlank locked (`262/264`), `ubwc=1`, `uerr=0`, `ue=0/0`, `gpuUs ≈ 2.26 ms`, `fast=96.6%`, zero stripes/tearing |
| **GPU Multi-Process (Phase 3)** | **Per-process SMMU pagetable (`gpu-ttbr=2/1`)**: independent `NativeAdrenoVm` + ASID pool (`16..65535`) + 3.5 GiB private GPU VA (`0x20000000..0x100000000`) + boot-time `checkCpSwitch()` (`CP_SMMU_TABLE_UPDATE` Gen6) + `keepStreamsOnFailure()` fault isolation + `jobs_[32]` ring queue | **31 concurrent per-process VMs** (`asid=16..48`), 4096-float Metal compute exact in `6.88 ms`, 3D render pipeline `5.27 ms`, full **Geekbench 6 Metal** benchmark completed cleanly with `WindowServer` staying on `singleClient()` fast path |
| **Mesa IR3 Compiler** | `patches/mesa-ir3-spill-oom.patch`: `O(defs)` local next-use fallback in `ir3_spill.c:compute_next_distance()` when `2 * blocks * defs > 16M` (64 MiB) | Fixes **11.8 GiB OOM `SIGSEGV`** in Safari QuartzCore uber-shader (`fixed_frag_lph_cpf`), memory reduced `~70,000x` (`~170 KiB`) |
| **Touch Latency** | Tuned Himax SPI active polling (`2 ms` active / `6 ms` warm / `12 ms` idle) & safe `5→10→20→40 ms` failure backoff | `GaokunTouchFilterHz: 39 → 120 Hz`, drag rate `24.8 → 35.6 Hz` (+43.5%), `avg_dt: 38.9 → 26.6 ms`, `first_move: 141.8 → 54.5 ms`, `Recoveries = 0` |
| **XNU Shutdown / Restart** | `board/gaokun3/patches/xnu/pm-active-event-sources.patch`: mark `IOPMRequestQueue`, `IOPMWorkQueue`, `IOPMCompletionQueue` active (`kActive`) in `IOServicePM.cpp` | Eliminates 30s `Restart timed out in phase 'Quiescing PM'` kernel panic |

## Build Instructions

### 1. (Required) Rebuild & Flash `NativeAdrenoMetal.bundle` (`gpuaddon` + `trustcache`)
> **Important:** Do **not** pair the new kernel (`gkh=8 gkl=1 gk-ubwc-scan=1 gpu-ttbr=2`) with an older (e.g. Dec 23) `NativeAdrenoMetal.bundle` / `kernel-*.macho.gpuaddon`.
> - Keeping an old bundle without `patches/mesa-ir3-spill-oom.patch` causes Safari to crash with a null-pointer OOM in `compile_air_entry_to_ir3`.
> - Keeping a pre-M9 bundle causes magenta/purple backdrop blur corruption, speckled window edges, and garbled/blank System Settings & Finder icons.

`tools/_lib/build_nm_a690_plugin.py` now automatically applies `patches/mesa-ir3-spill-oom.patch` and rebuilds `src/freedreno/ir3/libfreedreno_ir3.a` before linking `NativeAdrenoMetal.bundle`. Make sure to flash **all three** updated payloads to your ESP:
- `kernel-*.macho`
- `kernel-*.macho.gpuaddon`
- `kernel-*.macho.trustcache`

### 1b. Clear Stale Icon Caches After Updating `gpuaddon` (UniXNU #307)
If Finder folders or System Settings sidebar icons appear blank or garbled after switching GPU bundles, clear the stale `iconservices` stores and restart Finder/Dock:
```bash
sudo rm -rf /Library/Caches/com.apple.iconservices.store
sudo find /private/var/folders -maxdepth 4 \( -name "com.apple.iconservices" -o -name "com.apple.iconservices.store" -o -name "com.apple.dock.iconcache" \) -exec rm -rf {} +
sudo killall -9 iconservicesagent iconservicesd
killall Finder Dock
```

### 2. Build Kernel + Addons
```bash
export JOBS=3
export GK3_NM_BUNDLE_DIR=/Users/cool/gaokun3-macos/.build/m9/fb_fix
export RUSTUP_HOME=/Users/cool/gaokun3-macos/.build/rustup
export RUSTUP_TOOLCHAIN=1.98.0
/opt/homebrew/bin/python3 tools/build_kernel.py --skip-wifi
```

### 3. Recommended `unixnu.toml` Boot Arguments
Append to your D39 M9 boot entry:
```text
gk-ubwc-scan=1 gpu-ttbr=2
```
- `gk-ubwc-scan=1`: enables full-screen 32-bit UBWC 4.0 A2D rotated hardware scanout at 120Hz.
- `gpu-ttbr=2`: enables per-process pagetables with boot-time `checkCpSwitch()` verification (automatically falls back to `gpu-ttbr=1` CPU idle `TTBR0` switch if needed).

## Credits
Built on [`gaokun3/macos`](https://github.com/gaokun3/macos) and **UniXNU**. All original licenses preserved.
