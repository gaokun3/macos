# AGENTS.md

Constraints and working conventions for **Gaokun3 (Huawei MateBook E Go / SC8280XP / Adreno 690) native macOS 27.3 (`26C5035r`)**.

## 1. Platform Invariants
- Target: SC8280XP, 7 active cores (skip MPIDR `0x100`), 16 KiB CPU pages + 4 KiB GPU SMMU tables, Adreno 690 (`0x06090000`), panel `1600x2560` rotated to `2560x1600` (`scale=2`).
- Keep Turnip/`AdrenoMetal` for A690 in the short term (`UniXNU/NativeMetal` currently targets A740/A750 `pm4-a740`, not `a6xx`).
- Reuse verified SC8280XP hardware sequences from local `.build/src/Gaokun3-UniXNU/UniXNU-gaokun3/drivers/` and `gaokun3-dev/linux`; reuse macOS 27.3 KPI/IOKit patterns from `UniXNU/UniXNU-sheng`, `UniXNU/GopFramebuffer`, `UniXNU/Ath12kWifi`, `UniXNU/QcaBluetooth`, and `breezeczz/NativeIOA2Audio`. Do not reinvent already-verified register sequences.

## 2. Hard Safety Guardrails
- **Never** modify read-only OS partitions (`p6`–`p8`), destroy `p9` Data, or alter `p5` (`MAC27EFI`) `GK3LOG.BIN` preallocated cluster chain.
- **Never** set `BootNext` or automatically reboot the tablet. All `p5` updates must go through `tools/device_install.py` (preflight → verify → switch → readback) with a working rollback target preserved.
- **Never** blindly write to EL2/XPU-protected `apps_smmu` (`0x15000000`) slots (triggers instant EL2 reset on SC8280XP WoA); keep UEFI/EL2 passthrough unless explicitly audited.
- **Never** commit secrets, passwords, `.local/`, `.build/`, firmware binaries, IPSW/DMG images, device identities, or raw `GK3LOG.BIN` dumps.
- GPU power/BW votes remain high-draw until DCVS/thermal/retire is implemented: keep hardware tests short and never claim thermal/long-run safety without telemetry.

## 3. Architecture & Iteration Speed
- **No micro-variant sprawl**: integrate new subsystems into the unified mainline kernel behind independent `boot-args` flags (e.g., `gaokun-bl=1`, `gaokun-ec=1`, `gaokun-buttons=1`, `gaokun-cover=1`, `gaokun-digitizer=1`) rather than creating a new build profile for every minor change.
- Disabling a feature's `boot-arg` must preserve exact baseline behavior (ordered SMP, PSCI power transitions, A690 desktop, journal integrity).
- Do not guess MMIO offsets, clocks, or IOKit vtable slots—verify against source code, headers, or ABI tooling first.

## 4. Mandatory Local Verification Gates
Before claiming any code change is ready or deploying to `p5`:
- Kernel link/prelink check: `missing == 0` and `prelink_stubs == 0` in `.build/native/<sha256>/device.json`.
- Package and candidate verification: `make package` / `make check-candidates` passes cleanly.
- USB/cover ABI changes: `python3 -B tools/cover_abi.py` passes cleanly.
- Never silently overwrite verified prebuilt GPU bundles (`.build/build/adreno-metal-plugin-macos27/`) or existing `.local/backups/` manifests.

## 5. Evidence & Reporting Discipline
- **Never** fabricate or extrapolate physical boot results. Explicitly label every change as either **build/host-verified only** or **hardware-verified (with exact `boot` number & journal SHA-256)**.
- Distinguish `a690_verified` (offscreen PM4 self-test) from `desktop_gpu.verified` (WindowServer advancing submits + GOP copies). When `GK3LOG.BIN` has no new boot header, do not infer panic causes from an older boot.
- Keep status reports concise: list modified files, local verification results, exact `boot-args` to test, acceptance criteria, and rollback command.

## 6. Multi-Agent Shared Board (`AGENT_BOARD.md`)
All agents share `AGENT_BOARD.md` as the live whiteboard:
- **On start**: read `AGENT_BOARD.md` (live `p5` state, latest boot #, dead-ends, active locks) and claim your task + file scope in `Active Work & Locks` before editing code.
- **Before finishing**: update `Live Snapshot`, `Subsystem Status Matrix`, and any new `Verified Dead-Ends`, clear your lock, and append one concise line to `Recent Handoff Log` (keep last 8 entries).
- **Hygiene**: keep `AGENT_BOARD.md` factual and under 150 lines; **never** write passwords, secrets, private identities, or raw logs into it.
