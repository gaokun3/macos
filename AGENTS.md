# AGENTS.md — `dev` Branch Engineering Contract (`macos-gaokun3`)

This file governs all AI agents (Gemini, Codex/GPT, Claude, etc.) and contributors working on the `dev` branch of `gaokun3/macos`.

## 1. Mission & Non-Negotiable Goals

`dev` is the **clean, simplified, single-target (`macOS 27.3.1 / 26C91`)** rewrite of `macos-gaokun3`, inspired by the clean layouts of `onepluspad-2pro-macos` and `UniXNU-sheng`:

1. **Aggressive Simplification & Batteries-Included Defaults**:
   - Single OS target (`26C91`), single GPU plugin default (**M9**: `--ws-gmem --ws-capture-fix --sync-video-planes`).
   - **Never add opt-in toggles for obvious, verified hardware/UX features**: dual speakers (`AdspTrial.efi` using bundled `firmware/qcadsp8280.mbn` + `GaokunAudio.driver`), built-in microphone (`GaokunMic.driver`), Iris VideoToolbox decode (always compiled into `build_kernel.py` + `qcvss8280.mbn` pre-installed into `Shared.raw`), M9 GPU, 120 Hz DPU, 8-core Edge scheduler, WCN6855 Wi-Fi, SPI touch, keyboard cover/trackpad, and Portable GPT matching MUST all be built, pre-installed, and enabled by default with zero opt-in switches.
   - Prune settled historical A/B switches, legacy `26C5035r` beta fallback paths, `D30`–`D38` historical variants, `M4`/`M8b`/Turnip legacy GPU paths, author-private SSH deploy & log-scraping monoliths, and merge fragmented patches cleanly by subsystem.
2. **Dual Local + Cloud Linux ARM64 Actions Workflow**:
   - Local macOS (`make check`, `make build`, `make kernel`, `make plugin`, `make efi`) and GitHub Actions MUST share the same build entrypoints and scripts under `tools/`.
   - **Maximize ARM64 Linux (`ubuntu-24.04-arm`) usage** and eliminate reliance on slow-queued `macos-15` runners (which also lack Xcode 27.3 SDK).
   - Use [`owngoal-dev/xcodebuild-linux-action-arm64@v1`](https://github.com/owngoal-dev/xcodebuild-linux-action-arm64) (iDroid headless macOS 27.2 + full Xcode 27.3 on `ubuntu-24.04-arm`) for Darwin/Xcode 27.3 targets.
3. **Zero-Friction Ready-to-Flash Output (No Manual GUIDs)**:
   - Users must NEVER have to copy/type `PARTUUID`s (`store_guid`, `esp_guid`, `esp_serial`, `esp_first_lba`) into `workflow_dispatch`.
   - Portable GPT matching is always built into `GaokunNvmeGpt.h` and `GaokunBootLog.h` (no `--portable` / `GK3_PORTABLE_GPT` toggle): matches `MAC27EFI` (1 GiB FAT32 ESP) and `macOS` (`Apple_APFS` + exact `NXSB` container UUID `storeId` + exact size + non-overlapping + valid primary & backup GPT CRCs) on any tablet without external `PARTUUID` hard-binding.
   - `make_shared_apfs.py` pre-installs `qcvss8280.mbn`, `GaokunAudio.driver`, and `GaokunMic.driver` directly onto `Data` (rootless `root:wheel` APFS B-tree metadata) so first boot needs zero manual driver copying.
   - Ship a ready-to-use Linux flashing helper (`flash-gaokun3.sh`) alongside `MAC27EFI.img.zst` and optional `Shared.raw.zst`.

## 2. Hard Rules & Security Boundaries

- Use the contributor's configured Git identity for new commits. Preserve the original authorship of commits from pull requests.
- **Copyright / CI safety**:
  - NEVER upload `Shared.raw` (which contains Apple macOS system volumes) as a public artifact or public GitHub Release. Only allow `private-artifact` on private repos or `rclone-remote` to the user's own storage; `efi-only` (open-source boot pack + drivers) is safe for public repos.
  - NEVER accept passwords as `workflow_dispatch` inputs (plaintext in logs). Default admin password falls back to `IMAGE_DEFAULT_PASSWORD` (`0000` in `build.env`), overridden by repository secret `MACOS_ADMIN_PASSWORD` when set (always masked with `::add-mask::`), or skipped with `IMAGE_NO_USER=true`.
  - Configuration precedence (shared by local `make` and `build-tablet-image.yml` via `tools/_lib/build_config.py`): `workflow_dispatch` non-empty inputs / shell env > gitignored `build.local.env` > tracked `build.env`. `main` is the default branch (the former `rework` is archived as `archive/rework`); `build-tablet-image.yml` is strictly manual (`workflow_dispatch` only, never auto-triggered on `push`).
- **Workspace boundaries**:
  - Do NOT touch `../rework/` (the `archive/rework` worktree), `backup/*` branches, or flash a live tablet unless explicitly requested by the user.
  - Never hardcode `/opt/homebrew/...` paths in `tools/`; always resolve tools via `tools/_lib/toolchain.py` (`llvm_tool`, `bison_tool`, `zstd_libdir`, or `xcrun -f ...`).
  - Note: Inside iDroid, `/Applications/Xcode.app/Contents/Developer/usr/bin/python3` is **Python 3.9** (no `tomllib`, requires `from __future__ import annotations` for `X | Y` type hints). Keep scripts invoked inside iDroid Python 3.9 compatible (or lazy-import `tomllib`).
  - Avoid running `git apply --no-index` inside subdirectories of an existing Git checkout (stage in `tempfile.TemporaryDirectory()` first, then copy into `.build/idroid-stage/`).
  - Always use **relative symlinks** (or copies) when staging files on Linux host for iDroid (`/work/workspace`), because host and guest mount paths differ.

## 3. Verified iDroid (`ubuntu-24.04-arm`) Capabilities & Migration Checklist

Verified in iDroid guest (`Darwin 27.2.0 / Xcode 27.3 / MacOSX27.3.sdk + iPhoneOS27.3.sdk`):
- All 21 tools confirmed present: `clang`, `clang++`, `ld`, `codesign`, `dyld_info`, `iig`, `migcom`, `metal`, `metallib`, `lipo`, `ar`, `nm`, `objdump`, `strip`, `python3`, `git`, `make`, `hdiutil`, `diskutil`, `fsck_apfs`, `aea`.

| Stage | Target | iDroid Status | Notes |
| :--- | :--- | :--- | :--- |
| EFI + ADSP | `UniXNU.efi`, `DarwinBoot.efi`, `Gaokun3SlBounce.efi`, `AdspTrial.efi` | **GREEN (native Linux)** | Runs directly on `ubuntu-24.04-arm` |
| OSK + BootShim | `gaokun-osk`, `apfs_boot_util` (`arm64e-apple-macos27.0`) | **GREEN (iDroid)** | Verified in `idroid-poc.yml` |
| Audio + Mic HAL | `GaokunAudio.driver`, `GaokunMic.driver` | **GREEN (iDroid)** | Wired into `build-tablet-image.yml` (`audio-hal-idroid`) |
| Wi-Fi Core + Services | `libAth11kCore.a` (110 `ios27.0` objs), `unixnu-wpa_supplicant`, `unixnu-absentd` | **GREEN (iDroid + Linux)** | Verified (`52269586345`): 1.7M `libAth11kCore.a` (110 objs, 0 unresolved/collisions) + 729K `unixnu-wpa_supplicant` + 35K `unixnu-absentd` |
| APFS Smoke | `hdiutil` + `diskutil` + `fsck_apfs` inside iDroid | **BLOCKED (VM limit)** | Verified (`52263383786`): `hdiutil create` returns `Device not configured` (no `diskimages2` kext in iDroid). Keep lightweight APFS assembly (`make images REMOTE=1` + `make_shared_apfs.py`) on `macos-15-intel` (avoids Apple Silicon runner queue congestion), and run ALL Xcode 27.3 compilation on `ubuntu-24.04-arm` + iDroid! |
| Mesa + GPU Plugin (M9) | 14 `arm64e` Mesa archives + M9 `NativeAdrenoMetal.bundle` + `bundle-receipt.json` | **GREEN (Linux + iDroid)** | Verified (`52284291395`): LLVM 20 cross-compile on `ubuntu-24.04-arm` (3m22s) + reused iDroid link/PAC/codesign (38s, 15 MiB, `613 blr / 55 br / 51 jt`, `cdhash=6627c3f7...`) |
| Kernel Rotation Shaders | All 5 IR3 rotation/UBWC4 headers (`GaokunRotate*`, `GaokunUbwc4*`) | **GREEN (native Linux)** | Verified (`52291560393`, 5m17s): compiled + 4,096,000-px ASan/UBSan differential tests + bit-exact SHA-256 match on `ubuntu-24.04-arm` |
| Kernel Aux Toolchain | Python 3.12 + `tomllib`, CMake 4.5.2, Ninja, DTC 1.7.2, `unifdef`, LLVM binutils + `brew --prefix llvm` shim | **GREEN (iDroid)** | Verified (`52274948860`): staged in 22s via `tools/_lib/idroid_darwin_tools.py` (~136 MiB, zero Homebrew) |
| XNU Kernel + Boot Package | Full `26C91` XNU kernel (Iris VT built-in), prelink, ADT, trustcaches, ABI/PAC checks, ESP packaging | **GREEN (iDroid)** | Verified (`52312576816`, 28m12s): full `26C91` XNU kernel + validated boot package on `ubuntu-24.04-arm` |

### Target Cloud Image Pipeline (Zero Xcode 27.3 Needed on `macos-15-intel`)
1. **Stage A (ARM64 Linux + iDroid)**:
   - `efi-linux` (`ubuntu-24.04-arm`): `UniXNU.efi`, `DarwinBoot.efi`, `Gaokun3SlBounce.efi`, `AdspTrial.efi`
   - `darwin-userspace-idroid` (`ubuntu-24.04-arm` + iDroid Xcode 27.3): `GaokunAudio.driver`, `GaokunMic.driver`, `gaokun-osk`, `apfs_boot_util`, `libAth11kCore.a`, `unixnu-wpa_supplicant`, `unixnu-absentd`, M9 `NativeAdrenoMetal.bundle`, and all 5 IR3 shaders
2. **Stage B (`apfs-macos` on `macos-15-intel`, no compilation)**:
   - Consumes `GaokunAudio.driver` + `GaokunMic.driver` from Stage A, runs `make images REMOTE=1` + `make_shared_apfs.py` (pre-installing `qcvss8280.mbn` and both audio HAL bundles into `Data` rootlessly) -> `Shared.raw` + `layout.json` + `System.vroot` + `Release.trustcache`
3. **Stage C (`kernel-idroid` on `ubuntu-24.04-arm` + iDroid Xcode 27.3)**:
   - Consumes Stage A + B artifacts, builds `26C91` XNU kernel (Iris VT always built-in), runs `esp_export.py` (defaulting to `daily.flags` + `AdspTrial.efi` with `gk-spk=1 gk-mic=1`) + `esp_fat.build_image()` (`mtools` on Linux), bundles `MAC27EFI.img.zst` + `gaokun3-esp.tar.zst` + `GaokunAudio/Mic.driver.tar.zst` + `flash-gaokun3.sh` + `SHA256SUMS`.

## 4. Codebase Simplification Checklist

### Already Completed
- Deleted dead SSH deploy & identity modules (`tools/_lib/device_install.py`, `tools/_lib/device_identity.py`).
- Slimmed `tools/_lib/journal.py` from 3,395 lines (144 KiB) to 56 lines (`GK3LOG01` marker + CRC reader).
- Moved `expand_cpu8_adt` into `tools/_lib/device_package.py`.
- Defaulted `tools/build_plugin.py` to M9 + auto-publish to `.build/nm_a690_plugin/`.
- Made Portable GPT always-on in `GaokunNvmeGpt.h` & `GaokunBootLog.h`, removed opt-in switches (`--portable`, `GK3_PORTABLE_GPT`, `IMAGE_PORTABLE_GPT`, `--iris-vt`, `--microphone` in `esp_export`), pre-installed `qcvss8280.mbn` + `GaokunAudio.driver` + `GaokunMic.driver` into `Shared.raw`, and added `tools/flash-gaokun3.sh`.
- Eliminated all hardcoded `/opt/homebrew/opt/llvm/bin` & `/opt/homebrew/lib` paths across 12 `tools/_lib/` modules via `tools/_lib/toolchain.py`.
- Dropped legacy Turnip/D30 addon paths (`desktop_addon.py`), historical `GK3_BUILD_KIND` variants (`device.py`, `rebuild.py`, `kernel_board.py`, `desktop_gpu.py`, `build_kernel.py`), and unused `board/gaokun3/patches/xnu/renderer-vm.patch`.
- Consolidated 6 `armcpu` patches into `board/gaokun3/patches/armcpu/gaokun3-armcpu.patch` and 10 `display` patches into `board/gaokun3/display/gaokun3-display.patch` (verified byte-identical against pinned upstreams).
- Replaced historical `tools/_lib/d30.py` + `board/D30-Screen.{toml,sha256}` with clean `tools/_lib/board.py` and direct `device_package.menu()` template generation (verified byte-identical `unixnu.toml`).
- Consolidated disjoint settled XNU patches (`gaokun3-arm64-base.patch`, `gaokun3-iokit-pm.patch`, folded `shared-apfs-bootshim.patch` into `desktop-metal.patch`; kept upstream/tested patches `edge-scheduler.patch`, `daemon-ecore-pinning.patch`, `wifi-service.patch`, `upstream-darwin26-pipe2-retval.patch` distinct).
- Added standalone per-device `IDENTITY.BIN` (`DRID` v2) generator/extractor/patcher (`tools/identity.py`) integrated with `tools/flash-gaokun3.sh` and `tools/esp_export.py`.

### Remaining Cleanup (Execute Incrementally, Keep `make check` Green at Every Commit)
1. **Docs & CI**: Keep `.github/workflows/idroid-poc.yml` until `dev` becomes the default branch (so `build-tablet-image.yml` can be manually dispatched via `workflow_dispatch`), then remove `idroid-poc.yml`.

## 5. Required Verification Before Every Push

```bash
make check          # Offline Python unit tests + all ASan/UBSan C/C++ host suites
make check-apple    # On macOS/iDroid: arm64e OSK build, codesign & dyld_info
```
Never push broken tests or dirty trees. Verify GitHub Actions (`Host checks` + `idroid-poc.yml`) after pushing.
