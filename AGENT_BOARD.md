# AGENT_BOARD.md

Multi-agent shared status board for **Gaokun3 native macOS 27.3 (`26C5035r`)**.
Keep this file **short (<150 lines), factual, and current**. Never write passwords, secrets, or raw logs here.

## 1. Live Snapshot
- **Branch / code checkpoint** dev @ D39 `cf1fe684` readiness + 7-step hardware qualification (`#8091`–`#8941`), OSK `#7923`, 9/9 host sanitizer suites PASS.
- **Installed on p5** D39 `cf1fe684faea8ea4614ed99988f03a668dc0bd1a87e33395c0559e2a50969131` (`kernel-d31.macho`). All experimental options default off.
- **[日用路线图](ROADMAP.md)** / **[参考实现方案](board/gaokun3/REF_PLAN.md)** GPU A1–A2 first (≥30 active copies/s), Wi-Fi W1–W3, then SPI C (FIFO/PIO, no GPI DMA). 10 upstream refs shallow-cloned under ignored `.local/refs/` (incl. `gaokun3/linux` `dev@fc0dc32e1`). Keep 16 KiB CPU / 4 KiB GPU pages and Turnip/AdrenoMetal.
- **Rollback** D37 #5331 via `make restore-d37`. D36.3 via `make restore-d363`.
- **Latest recorded boots (D39 `cf1fe684`)** `#7923` (2292b887 OSK verified), `#8091` (stats), `#8228` (preflight PASS), `#8436` (cache=1 PASS, 58.02% potential), `#8522` (fence=1 PASS), `#8748` (W1 PASS, WCN6855 `0x110317CB`), `#8850` (SE6 RO `end=clocks halt=5`), `#8941` (SPI probed `83121a`, first frame `rc=-1`, I2C fallback `rc=-8`). Zero panics across all 7 runs.

## 2. Subsystem Status Matrix
| Subsystem | State | Evidence / Notes |
| --- | --- | --- |
| SMP (7 cores) + PSCI | ✅ HW-verified | Six APs and restart notification sequence at #4804–#8850. |
| NVMe + Verified Root + p9 Data | ✅ HW-verified | Stable since D31.1; W1 `#8748` confirmed `nvme_inventory.consistent=true`. |
| A690 Desktop | ✅ HW-verified | `#8091`–`#8941` 0 GPU errors, `fault_ms=[]`, clean desktop + restart. |
| A1 GPU telemetry | ⚠️ Partial HW (`#8091`) | 67/67 `rc=0`, `270 MHz`, `busy=16.02%` (touch); **blocked**: `A1.mask=240` (TSENS2 `gpuss-0..3` read 0; TSENS3 valid 25.5–32.9°C). |
| A1 GMU DCVS | Blocked on TSENS2 | `gaokun-gpu-dcvs=1` requires `mask=255`; do not enable until TSENS2 `mask=240` root cause is fixed. |
| Display / Scanout | Active ~6.5–8.1 cps | `#8522` (fence=1) 8.06 cps, fence 15.55 ms/copy, lock-busy 23.64/copy. |
| A2a fence | ✅ HW-verified (`#8522`) | `A2.hit=18/wait=633/reject=0/first=820/poll=7469`; lower lock-busy (23.64 vs 25.81/34.37) & fence wait (15.55 vs 18.45/19.36 ms). |
| A2b cache | ✅ Mode 1 HW (`#8436`) | `wire=530 ok=510 empty=20 bad=0`, `active_publish_potential_pct=58.02%`. Ready for `gaokun-gpu-cache=2` trial. |
| A1.1 preflight | ✅ HW-verified (`#8228`) | `complete=true`, `take=adopted=144`, `miss=0`, `balance=0`, 569 MiB cleared off-lock in 19.92 ms. |
| A1.2 pins / A1.3 ACD | Unlinked | Host ASan/UBSan PASS (64 slots, 8-OPP/ACD/BW). No live ACD or IOSurface change. |
| Touch (HX83121A) | I²C ✅, SPI partial (`#8941`) | `#8850` SE6 RO `end=clocks halt=5`; `#8941` GPIO SPI probed `chip=83121a` (`stage=init-ready`), rejected first frame `rc=-1`, I2C fallback `rc=-8`. |
| Login keyboard | ✅ HW-verified (`#7923`) | Confirmed working on lock screen + desktop (`1158/1158` GPU, `33/33` touch, 0 panic). |
| USB MP / magnetic keyboard and trackpad | **Parked / Deferred** | Shared CB6 / active CB126 stage 2. Preserve evidence only. No further MP probes, host or SMMU changes. |
| Backlight / EC Battery / Buttons | ✅ HW-verified | EC + buttons stable across `#8091`–`#8941`. BL not enabled. |
| Wi-Fi QCNFA765 | ✅ W1 HW (`#8748`) | WCN6855 `0x110317CB` Gen2 x1 (`link=0x3012`), BAR0 `0x31C00000`, `ep=0` (`end=decode`), NVMe `consistent=true`. W2/W3a/W3b host-only. |
| Audio / BT / USB-C / Iris | 📋 Planned (Stage 3–4) | `GaokunAdsp/Audio` + `NativeIOA2Audio`; `GaokunBluetooth` + `QcaBluetooth`; `QcomDwc3`; `QcomIris` |

## 3. Verified Dead-Ends & Key Findings (Do Not Re-Test)
- **USB handoff**: #4679 had HCH=1, old rings, IMAN enabled and CCS=0. SIDDQ was reported by the same-board R35 reference, not sampled by #4679. D37 actively resets MP only on opt-in.
- **Do not rewrite `NativeMetal` for A690 right now**: upstream `UniXNU/NativeMetal` (Dec 2026) only implements `pm4-a740`; keep Turnip on A690 short-term.
- **Do not touch EL2/XPU-protected `apps_smmu (0x15000000)` slots blindly**: causes immediate EL2 reset on SC8280XP WoA; keep UEFI/EL2 passthrough unless audited.
- **`12d1:10b8` quirks**: must suppress EP0 `GET_REPORT` (`HID_QUIRK_NO_INIT_REPORTS`), clear `DEVICE_REMOTE_WAKEUP`, and keep Port 3 out of U3 suspend.
- **#6129**: Console ends at 30.373 s, HUD at 77.593 s. Global GPU opens/closes 2/1. Cannot infer wallpaper crashes. MEM.MiB counts repeated ranges. Overlapping ring submissions do not identify a surface writer.
- **#6313**: 550 µs >= 500 µs on INT_MASK_BASE path. LR-4 resolves to _kern_timeout_try_panic+0x294. Old caller alone cannot identify the masking thread. Keep timeout policy intact. Read GK3BT and GK3CoverIRQ on future panics.
- An unchanged journal confirms no persistent start record. It cannot localize a reset relative to startLog() or implicate the #6313 panic or the IRQ revision.
- **#6393**: 826 µs vs 500 µs in sched_clutch_thread_update_scan+0xfc. Lock wait versus scan cost unknown. D30 comparison deployed after this boot. All late IRQ masking is affected, shorter latency spikes may go unreported.
- **#6474**: Post-BSD masking option present. Different check fired on CPU4: 10.682 ms net versus 5 ms preemption limit on task exit in pmap_remove_options_internal. Lock acquisition vs page work unresolved. Earlier no-header reset remains unattributed.
- **#6646**: startPort=0x206e1 indicates connection only. DRV2 VRM commands have no direct BCM targets. XPU may reset even on APPS SMMU reads. No SMMU writes. Preserve default XNU policy.
- **#6738**: 527 µs vs 500 µs on timer IPC thread wakeup at waitq_resume_identified_thread+0x80. No snapshot for the 395 ms after start. Do not infer DMA success or failure, or change timeout policy.

- **#6822**: Firmware ConIn ends at ExitBootServices. MP mode 2 reached stage 4, host=0 with port3 CCS=1, GFSR=0, no DMA or IRQ expected. 625 additional copies after first periodic sample, no #6646 collapse. Does not identify culprit within full host startup.

- **#6929**: MPBOOT sampled 5 ms before panic, RUN=1 HCH=0 CRR=1 HSE=0 GFSR=0. Five ring register classes had high addresses. Internal buffers use AppleUSBHostDMABufferMemoryDescriptor directly, not slot 335. No post-start frame timing. Cannot infer high addresses caused the reset.

- **#7010**: First pages at all eight ring targets were WC above 4 GiB. MPBOOT age 1198 ms. low=0 implies vm_first_phys >= 0xff000000. No verified low page pool. Do not force 32-bit DMA, reuse firmware pages, or interpret GFSR=0 as proof of bypass.

- **#7094**: S2CR.TYPE=0 and SCTLR.M=0 alone do not establish bypass. CFCFG=1 is policy, not a stalled transaction. bf9b5055 only recognized TYPE=1 with stable and clean context and command/stop checks. No SMMU writes.

- **#7194**: CB6 TYPE=3 links another bank. -232 preceded DMA, not a failed command. See board/gaokun3/STAGE1.md. Both recent kernels match Pipa’s 11 IR sites. The active filter skips signalInterrupt outside IRQ. HIDRM_PolicyEnabled=No on #6646, #6738, #7094 and #7194. No evidence of HIDRM denial. No SMMU rebind.

- **#7290**: MPS2 valid=1 enabled=1 stalled=0 fsr=400 fault=0. -237 stopped the host before DMA. This does not prove earlier resets were S2 faults. IDR0.ATOSNS=1. The last bank is in use. Do not assume another is free based on S2CRs alone.

- **p12 after #7290**: Approved read-only check found EL2, strict translated DMA, SID 0x800, MP solo in group 9. Command and event ring IOVAs are 36-bit. Linux IORT RMR count 0 does not indicate a free CB. See evidence/d39.json mp_linux. No /dev/mem access.

- **#7393**: Exact match for SID 0x800. Three direct CB6 references and seven CB126 links. 98 unreferenced higher banks, highest index 123. Old -244 returned before reading MPBANK. Do not infer CB123 state or peer identities. 1536 inactive descriptor reads, four leaves, zero controller submissions.

- **#7499**: MPPEER c0=1 c1=1 other=0. All three inspected candidates (123, 122, 121) enabled, skip each. Do not assume all remaining candidates are enabled or free. No repeated three-at-a-time trials.

- **#7607**: MPREF unref=98 highest=123 covers 16..125. MPPOOL excludes all 105 in 16..120 by reference or CBAR policy. No MPBAND, no candidate SCTLR checked. CBAR cannot prove a free bank or ownership. -237 stopped before DMA. Do not repeat or widen the scan blindly.

- **After #7607**: Installed 19-node ADT has no iommu-parent, USB or SMMU node. Current IOService nub supplies no mapper. DarwinBoot has EL1 and EL2 entry paths. Neither establishes MP DMA rights. Private graph IOVA must never be issued to CB126.

- **Single-page limits**: XNU-managed normal RAM only. If the root or a descriptor is not safely readable, stop. Never map excluded RAM to get around a refusal. No reverse search. See board/gaokun3/STAGE1.md.

- **USB references checked**: PureDarwin X13s reports three USB streams on CB6 but S2 bypass, unlike #7607. Do not copy the physical-address assumption. Local Linux uses high-first only for ERSTBA initialization. See board/gaokun3/STAGE1.md.

- **#7713**: Codesign success did not catch a missing LC_UUID. dyld_info reproduced the failure. Do not reuse the old executable or rely on 2-second samples to exclude short-lived processes. The exact signed file hash and original plist must match before an upgrade.
- **#7829**: OSK preference, helper presence and panel visibility are distinct. Repeating SetEnabled with unchanged state skips the settings notification. A desktop helper PID change is not proof of lock-screen input. No lock timestamp in this sample.
- **GPU**: 270 MHz is the initial request. No measured GX clock in #7829. MEM.MiB=723186 counts repeated maintenance (~706.24 GiB). IB handles omit indirect surfaces. Keep their cache maintenance. Extended ABI needs a complete list and isolated mappings. No seed or coherent shortcut.
- **A1 validity**: CP cycles over the sampling period include idle and clock gating. Never infer the instantaneous OPP from this average, or use TSENS0 CPU temperatures as GPUSS. Omit invalid or absent samples.
- **DCVS**: Do not replay cold OOB or reinitialize HFI. HLOS MX/CX and MC0/SH0 are already high initial requests. A matched ACK indicates a vote only. Require retire=2 ack=1 err=0 for normal shutdown floor confirmation. Never retry a poisoned queue.
- **Wi-Fi**: dma-coherent does not establish bypass. R35 sets MEM + Bus Master on RC and endpoint during probe. W1 must keep BME off. Never restart the live NVMe SMMU for W2.
- **W1/W2** Mode 2 in the draft programmed a temporary iATU window. Production accepts only 0/1. NVMe start replaces r.dma with IOVAs. Check the original PA inventory against L3. Require an exclusive CMDQ, pinned memory and a stopped endpoint. Quarantine uncertain syncs, including detach.
- **W3a** ath11k board-2 TLVs start at byte offset 20. Chip-id 2 is diagnostic only. Reject images starting at or above the IOVA limit before subtraction.
- **A1.3** 0x03d99004 is outside recorded GPUCC [0x03d90000,0x03d99000). No ACD register read or HFI feature activation without independent mapping and AOSS review.
- **Waits and SPI** D39 already sleeps outside g.lock. A free-list access requires serialization. Linux force-gsi-mode cannot establish SE6 FIFO usability. Keep the SE6 survey separate from GPIO input.

## 3b. Archived USB/xHCI references (Parked, no active tests)
- **Same OS (`26C5035r`) non-coherent DWC3 + `AppleUSBXHCI` + HID**: [DevEslam1/UniXNU-pipa-macos27](https://github.com/DevEslam1/UniXNU-pipa-macos27) (`package/PipaUsbHost.cpp`, `scripts/patch-xhci-single-ir.py`, 2026-12-16; host/build-verified only, not HW-proven on macOS 27). macOS 27.3 comparison against our `GaokunCover`:
  1. fe3821a1 checks slot 336 and configures kNonCoherent for fresh unbound DMA commands only. Caller-buffer policy is independent of ring allocation and address ownership. Host-verified only.
  2. fe3821a1 sets both USB LPM policy properties to false on the MP host. Effect untested.
  3. **Possible later lock-screen USB HID issue (`HIDRM`)**: without SEP, our `#6646`/`#6738` logs show `ACMTRM: HIDRM state changed (1) while LOCKED(1)`; `PipaUsbHost.cpp:1120-1148` watches `IOHIDEventService` and sets `HIDRMDeviceState="Allowed"`.
  4. **11-site `IR[1]/IR[2] -> IR[0]` patch** (`scripts/patch-xhci-single-ir.py`): rewrites hardcoded Transfer TRB target `0x400000`/`0x800000` in `26C5035r AppleUSBXHCI` to `IR[0]`, routing completions directly to wired SPI 165 (addresses OnePlus `#378` `filterOccurred()` context issue).
  5. **SMMU CB check & high-CB Normal-NC fallback** (`PipaUsbHost.cpp:300-410`): checks `s2crType==0 && SCTLR.M==0 && CBA2R.VA64==1 && CBAR.TYPE==1`; fallback binds SID to a free high CB with 4 KiB L1 identity map (2..64 GiB) + `MAIR0=0x44`.
- **SC8280XP `apps_smmu` live reference**: [gaokun3-dev/linux](https://github.com/gaokun3-dev/linux) (`arm-smmu-qcom.c`, running live on p12 `7.4.0-rc7-gaokun3-1`) writes `apps_smmu (0x15000000)` at EL1 for `a400000.usb (SID 0x800)` without EL2 reset by avoiding `GR0.CR0`, `S2CR=FAULT`, and reserved low banks (e.g. `CB15` CP_NON_PIXEL). Only consider an audited opt-in high-CB `S2CR[8]` rebind (per `QcomDwc3.cpp:353-410` / `PipaUsbHost.cpp:300-342` / R35 `GaokunUsbXhci.cpp:542-690`) **if** `bf9b5055` (`boot > 7094`) proves `CB6` fails `MPTEST` or faults `MPCBPOST`; if `CB6` passes `MPTEST` (`match=1`, clean `MPCBPOST`), focus purely on the `AppleUSBXHCI` macOS 27.3 gaps above.
- **Coherence/SMMU**: [UniXNU/QcomDwc3](https://github.com/UniXNU/QcomDwc3) (`QcomDwc3Xhci : AppleUSBXHCI`, iPadOS 27 24A446, SM8550). README and UniXNU sheng record state Apple's controller driver does no cache maintenance: own Stage-1 WB-ISH identity map on SID 0x40 is used; through the shared bypass bank the CPU reads stale event words. Host mode only reaches "Apple xHCI stack runs and completes commands"; peripheral enumeration unverified. Its `registerInterrupt` accepts source 0 only (not a template for our `reg=7 en=7` 26C5035r ABI). Does not authorize SMMU writes on SC8280XP.
- **Same OS version (26C5035r), AppleUSBXHCI + DWC3**: [limingerf/UniXNU-tb710fu PR #3](https://github.com/limingerf/UniXNU-tb710fu/pull/3) (SM8650). PR self-reports mouse/storage enumeration using 3 logical interrupters behind one GIC SPI via `GICD_ISPENDR`/`ICPENDR`, IMAN0 mask guard and 1 ms worker, plus SID 0x40 Stage-1 WB-ISH and `GSBUSCFG0`. Design reference only: PR not independently verified; SM8650 GIC/ABI/SMMU writes not audited for SC8280XP EL2/XPU safety.
- **Secondary interrupters / polling**: [yzddmr6/onepluspad-2pro-macos issue #378](https://github.com/yzddmr6/onepluspad-2pro-macos/issues/378) (SM8750). Issue analysis: `AppleUSBXHCI::start()` requires MaxIntrs>=3; `AppleUSBXHCIRequest::prepare()` hardcodes Interrupter Target 1 (iso 2); `filterOccurred()` requires `ml_at_interrupt_context()==1`, so thread-only polling cannot substitute (56 s enum/BulkTimeout). Must be re-verified against our 26C5035r image before acting; risk for our IM1/2 2 ms polling once enumeration starts. Includes cached No-Op coherence test method.
- **TRB target 1→0 (later enumeration/transfer phase, not current startup panic)**: [hbyonly1/XHCILagFix](https://github.com/hbyonly1/XHCILagFix) (Lilu hooks on x86 macOS 15/26; iso must stay IR2 per issue #3), [BC-250 PR #3](https://github.com/amethyst8118/BC-250-Hackintosh-OpenCore/pull/3), [anathema PR #274](https://github.com/summythq/anathema/pull/274) and PR #33 (title only).
- **Other ports (leads, not audited)**: [Snapintosh PR #17](https://github.com/Snapintosh/Snapintosh/pull/17) (X1E80100, 26C5035r, `SP11UsbXhci : AppleUSBXHCI` on two DWC3); [PureDarwin PR #187](https://github.com/PureDarwin/PureDarwin/pull/187) (SC8280XP X13s DWC3, source checked at ceb7038); gaokun3-dev/linux-patches PR #12/#25 and gaokun3/kernel PR #3 (Type-C/EC/deep-sleep titles only).
- **Timeout diagnostics**: `UniXNU-sheng/package/BootWatchdogPolicy.c` comment: preemption-debug mode 1 takes backtraces to kdebug/DTrace; interrupt timeout check takes timestamps at every mask/unmask while its static key is on. `interrupt-masked-debug-mode` is currently rejected by `tools/check_candidates.py`; persisting bounded records to the journal would be a code change, not an existing switch.

## 4. Active Work & Locks
*(Claim a task + file scope before editing; clear it when done.)*
- Gemini (sole owner): Committing D39 `cf1fe684` + 7-step HW qualification (`#8091`–`#8941`), then fixing TSENS2 `mask=240` (unblock DCVS), SPI touch first-frame/I2C fallback, and Wi-Fi W2 EP decode.

## 5. Next Priority Queue
1. **GPU A1–A2 (≥30 cps)**: Trial `gaokun-gpu-cache=2` (qualified by `#8436`), root-cause TSENS2 `mask=240` (`#8091`) to unlock `gaokun-gpu-dcvs=1` (270→690 MHz), then test combined `cache=2 + preflight=1 + fence=1 + dcvs=1`.
2. **Wi-Fi W2**: Enable WCN6855 EP MSE (`ep=0 -> MSE`) + BAR0 MHI/BHI read probe (building on `#8748` W1 `0x110317CB` / `consistent=true`).
3. **SPI Touch C1**: Fix `rejected SPI first frame rc=-1` and restore I²C mode on fallback (`#8941`); later ungate SE6 GCC clocks (`halt=5` at `#8850`) for hardware FIFO.
4. **A3 gate**: Only after stable 30+ full-resolution active copies/s.
5. **Deferred**: USB MP, cover and trackpad frozen. `#5331` remains the rollback.

## 6. Recent Handoff Log (Keep Last 8 Entries)
- **2026-12-19 (Gemini)**: Completed 7-step D39 `cf1fe684` HW qualification (`#8091` stats/TSENS2 `mask=240`, `#8228` preflight PASS, `#8436` cache=1 PASS 58.02%, `#8522` fence PASS, `#8748` W1 PASS `0x110317CB`, `#8850` SE6 `halt=5`, `#8941` SPI `83121a` first-frame `rc=-1`). Synced `AGENT_BOARD.md` and pushed `dev`.
- **2026-12-19 (Gemini)**: Took over from Codex; shallow-cloned `gaokun3/linux` (`dev@fc0dc32e1`) to `.local/refs/gaokun3-linux`, added Wi-Fi W3b (`GaokunWifiMhiRings.h` + `tests/wifi_w3_rings_host.cpp`) to `check_candidates.py` (9/9 sanitizer suites + D39 `cf1fe684` gates PASS).
- **2026-12-19 (Codex)** D39 cf1fe684 GPU preflight, W1 RAM checks, GPIO SPI and SE6 survey passed local gates. A1.2/A1.3/C2/W3a contracted only. Locks cleared for Gemini.
- **2026-12-19 (Codex)** D39 1b13bf2f integrated W1 and the unlinked W2 kernel contract. All local gates, sanitizer tests and #5331 passed.
- **2026-12-19 (Gemini)**: Implemented standalone Track A1.1 GPU off-lock preflight (`gpu/native/GaokunPreflight.h` + `tests/gpu_preflight.cpp`, ASan/UBSan PASS).
- **2026-12-19 (Gemini)**: Implemented standalone Track C QUP0 SE6 GENI SPI FIFO/PIO (`GaokunGeniSpi.h` + `tests/geni_spi_host.cpp`, ASan/UBSan PASS).
- **2026-12-19 (Codex)**: A2b f40d93ab passed all gates and 17 archived replays.
- **2026-12-19 (Gemini)**: Implemented standalone Wi-Fi W2 SMMUv3 (`GaokunWifiSmmu.h`) and W1 probe (`GaokunWifiProbe.{h,cpp}`) with host ASan/UBSan PASS.
