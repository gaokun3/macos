# AGENT_BOARD.md

Multi-agent shared status board for **Gaokun3 native macOS 27.3 (`26C5035r`)**.
Keep this file **short (<150 lines), factual, and current**. Never write passwords, secrets, or raw logs here.

## 1. Live Snapshot
- **Branch / code checkpoint** dev @ 496850c (opt-in LoginWindow/Aqua agent, xHCI pair ordering and cover packet handling).
- **Installed on p5** D39 6bf34178… sole kernel-d31.macho. gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-cover=2 gaokun-usb-gfsr=1 gaokun-usb-check=1 gaokun-usb-cb=1 gaokun-usb-s2=1 gaokun-usb-audit=1 gaokun-usb-pool=1. Read-only verification after #7607 passed 9/9. Both FAT chains and journal checked, p5 unmounted. No writes or reboot this turn.
- **Rollback** D37 #5331 via make restore-d37. D36.3 via make restore-d363.
- **Last recorded boot** D39 #7607 on 6bf34178, SHA-256 `b1a5f1bdc0b1c3ed9a4a61e0bb82af01ccd7d61cc46d9b8558e29a96b8288712`. 106 records to 64.925 s, no panic or losses. Seven cores. Finder and Dock at 42.404 s.
- **Pending** Local a7a3a1ac, four gates passed. Separate approval required for p5 and creation of the two OSK files on p9. No boot results for this candidate.

## 2. Subsystem Status Matrix
| Subsystem | State | Evidence / Notes |
| --- | --- | --- |
| SMP (7 cores) + PSCI | HW-verified | Six APs and restart notification sequence at #4804. |
| NVMe + Verified Root + p9 Data | ✅ HW-verified | Stable since D31.1 |
| A690 Desktop | #7607 verified | 513 user submits, 0 submit errors, 395 copies. Last hardware count 515 submitted / 513 completed, no sampled GPU faults. |
| Display / Scanout | #6822 background flashes black, foreground stays visible | blank=0, badFmt=0, rejected=0, wallpaper family denies=2. Causality unknown. Owner prioritizes cover. |
| Touch (HX83121A) | #5331 two contacts observed | 7523 HID reports, 107 multi-touch, 398/398 down/up. Gesture fluidity pending. GENI SPI/GPI later. |
| Login keyboard | Host verified only | gaokun-osk=1, native Accessibility Keyboard. OSK.rc, agent and assist are diagnostics, only a physical tap and backspace confirm input. |
| Keyboard Cover | #7607 isolated | Port 3 connected, no DMA or input. Local a7a3a1ac adds 29/58-byte packets and Linux xHCI register order. |
| Backlight / EC Battery / Buttons | EC + buttons hardware-verified #5331 | Lid detection only. BL off until cover passes, then test BL.stage=4, req/ok increasing, failed=0. |
| Wi-Fi (`QCNFA765` / `ath11k`) | 📋 Planned (Stage 2) | Combine `UniXNU/Ath12kWifi` + `GaokunAth11k.c` + `UniXNU-sheng/WifiNet.cpp` |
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

## 3b. External USB/xHCI References (online leads, not verified on this board)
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

## 5. Next Priority Queue
1. **Stage 1B**: First check the opt-in LoginWindow keyboard. Only install the two p9 files and update p5 when authorized. Rollback #5331 restores the boot payload only, not Data. Explicit gaokun-osk=2 removes exact matches.
2. **Stage 1B**: Separate single-page MP proof on request. No unapproved changes to SMMU, no other mappings or Apple host. After polling works, isolate IRQ delivery per PureDarwin and proceed to port 3. Backlight after input passes.
3. **Stage 2**: Port QCNFA765 Wi-Fi (`ath11k` + `UniXNU/Ath12kWifi` + `WifiNet`).
4. **Stage 3**: Measure GX, implement DCVS/thermal retire, address lock contention and imported BO maintenance with surface ownership and multi-client isolation. Then GaokunRotate / DPU 8.0 VBlank flips.
5. **Stage 4**: Audio (`NativeIOA2Audio`), Bluetooth (`QcaBluetooth`), USB-C (`c0`/`c1`), sleep/lid, `QcomIris`.

## 6. Recent Handoff Log (Keep Last 8 Entries)
- **2026-12-19 (Codex)**: 496850c local a7a3a1ac. Validated five menus, dedicated OSK trust, all gates, 15 boot replays and both #5331 slots. Pending deployment approval.
- **2026-12-19 (Codex)**: cad154d local 00cb3a4e. Four gates, 15 journal replays, 452 prefixes, old-image rejection and #5331 checks. No device action.
- **2026-12-19 (Codex)**: bb4de0f, local 2b329b43. Checked address separation, retirement, 15 real replays, 452 USB prefixes, four gates and both #5331 slots. No p5 action.
- **2026-12-19 (Codex)**: dc4c6f0 recorded #7607, p5 read-only 9/9. Local fe3821a1 slot 336 and host guards passed four gates, 15 journal replays and both #5331 slots. No reboot.
- **2026-12-19 (Codex)**: 3721e54 archived #7499. Deployed authorized 6bf34178 pool inspection after four gates, 10 replays and #5331 checks. Independent readback 9/9. No reboot.
- **2026-12-18 (Codex)**: Archived #7393 and deployed approved 119d0d2f isolation check. Four gates, 9 replays, p5 9/9 and #5331 recovery verified. Driver snapshot 39ecb5f on dev. No reboot.
- **2026-12-18 (Codex)**: fbf126b verified p12 MP DMA and deployed approved 21f69417 isolation audit. Four gates, 8 replays, #5331 rollback and 9/9 files verified. No reboot.
- **2026-12-18 (Codex)**: b27fe0e archived #7290, distinguished S2 enabled vs fault in journal.py, checked 8 boot replays and p5 9/9. No reflash or reboot.
