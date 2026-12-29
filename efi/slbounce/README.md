# Gaokun3SlBounce.efi

Open-source, standalone UEFI runtime driver (`BSD-3-Clause`) that transitions Qualcomm SC8280XP platforms (such as the Huawei MateBook E Go / `gaokun3`, including OEM BIOS 9.01) from EL1 to EL2 at `ExitBootServices()` via the Qualcomm Secure Launch SMC interface (`0xC3000001`) before `DarwinBoot.efi` launches XNU.

Based on the Secure Launch protocol documented and implemented in [TravMurav/slbounce](https://github.com/TravMurav/slbounce).

## Choose the loader set

The [original report](https://github.com/gaokun3/macos/pull/14) covers the Huawei GK-W7X on BIOS 9.01. Treat other firmware batches as untested. A kernel update can leave all existing EFI files alone. This driver does not flash or update the BIOS.

For the optional runtime driver, run `make efi-pair` at the repository root on macOS with the project build prerequisites, Homebrew LLVM, LLD and NASM. This runs the pinned UniXNU scripts in an isolated directory. It pairs this driver with [DarwinBoot ff0b339](https://github.com/LordCasser/DarwinBoot/blob/ff0b3391002824eb2b334d9f3613ee1bd848ab25/DarwinBootPkg/Driver/Entry.S#L86-L169), which checks the exception level **after** ExitBootServices and supports the EL1h handoff. The stock EL1-only entry point is incompatible with this path.

Use `tools/esp_export.py --efi-dir .build/efi/pair` with the normal export arguments and a compatible, signed `tcblaunch.exe`. Keep the three binaries and `efi-pair.json` together on the build host. The export check matches revisions and hashes to catch mixed files. Firmware still authenticates the launch image. Existing boot-service driver sets can use explicit `--loader`, `--darwinboot` and `--slbounce` paths.

For standalone compile checks only, `make slbounce` builds the driver with clang and lld-link on macOS or Linux. Use `python3 -B tests/test_efi_pair.py` and compile `tests/slbounce_host.c` on the host to check the pairing and bounds logic.

## Recovery and verification

Keep a separate, known-working EFI boot path. All kernel entries in a menu share the same EFI chain. An exception after boot services exit can park the CPU before XNU runs. Record the BIOS version and the three hashes before testing a new batch. Confirm both cold and warm boots and recovery before replacing a working set.

The driver looks for the launch file in `\EFI\UniXNU\Drivers`, then `\EFI\UniXNU`, then the ESP root. Keep one copy. It bounds PE32+ headers, mapped sections and certificate records before allocation. It snapshots the original firmware memory descriptors for each map key. Only the live hook frame needs a second stack clean, bounded by the containing region and including the saved FP/LR.

## Qualcomm QHEE / OEM BIOS Invariants

- Do not filter on `SystemTable->FirmwareVendor`: OEM BIOSes (such as Huawei BIOS 9.01) report OEM vendor strings instead of `"Qualcomm"`; `SL_CMD_IS_AVAILABLE` authoritatively probes QHEE.
- Unpack `tcblaunch.exe` PE headers and sections by `VirtualAddress` into a 2 MiB `EfiLoaderData` buffer; QHEE verifies the unpacked image, not raw file offsets.
- Embed `sl_el2_ctx_t` inline at `sl_tz_data_t + 0x68` (`tcblaunch.exe` passes `x0 = tz_data + 0x68` directly to `sl_el2_entry`).
- Never read or flush `tz_data` or `tcb_buf` after `SL_CMD_PREPARE`: QHEE removes both from HLOS Stage-2 page tables during `SL_CMD_PREPARE`, so any subsequent EL1 access or `dc civac` causes an immediate Stage-2 Data Abort.

## Dual-boot bypass (Windows 11 / EL1 OS chainload)

When `Gaokun3SlBounce.efi` is loaded globally by `UniXNU`, a non-macOS `type = "efi"` entry (such as Windows 11 `bootmgfw.efi`) can opt out of the EL1→EL2 bounce for that single boot attempt by setting the **volatile** UEFI variable `GaokunSlDisable` (`6a0c8280-2730-4c62-9a69-474b33534c01`) to the intended absolute EFI image path (`type = "ascii"` or `"ucs2"`):

```toml
[[entry]]
id = "windows-11"
title = "Windows 11"
type = "efi"
path = "/EFI/Microsoft/Boot/bootmgfw.efi"

[[entry.variable]]
name = "GaokunSlDisable"
guid = "6a0c8280-2730-4c62-9a69-474b33534c01"
type = "ascii"
value = "/EFI/Microsoft/Boot/bootmgfw.efi"
volatile = true
```

Bypass scoping and safety invariants:

- **Volatile only**: `GaokunSlDisable` is validated via `GetVariable()` attributes; persistent variables (`EFI_VARIABLE_NON_VOLATILE`) are rejected and never deleted, so stale NVRAM state cannot disable SlBounce on later cold boots.
- **Image-path-bound & scoped to one `StartImage()` attempt**: At `StartImage()` entry, `Gaokun3SlBounce.efi` extracts the target image's `MEDIA_FILEPATH_DP` from `EFI_LOADED_IMAGE_PROTOCOL.FilePath` and requires a normalized case-insensitive match with `GaokunSlDisable` (bare integer/boolean values are rejected). Any mismatch—such as an earlier EFI entry failing before `LoadImage()` (e.g. missing initrd) and the user selecting a different EL2 EFI entry—clears the stale volatile variable and runs the normal EL2 launch path. If deleting the volatile variable fails, bypass is refused and `clear_failed` is latched so the next boot attempt clears the leftover variable and runs EL2. Within a matched `StartImage()` call, `bypass_depth` stays active across nested `StartImage()` calls and `ExitBootServices()` retries, and resets to `0` on menu return while leaving hooks and Secure Launch allocations intact.
- **Tested loader revision**: The path-bound bypass works on unmodified `UniXNU/UniXNU` `733ec93` (and is complemented by loader-side entry-variable scoping and cleanup in [UniXNU/UniXNU#454](https://github.com/UniXNU/UniXNU/pull/454), commit `d260e4e`). Real-hardware dual-ESP Windows 11 + macOS 27.3 chainloading on Huawei MateBook E Go (`gaokun3`, BIOS 2.15) was verified with `UniXNU/UniXNU` `733ec93` plus [UniXNU/UniXNU#454](https://github.com/UniXNU/UniXNU/pull/454) (deferring `UniXNUConnectAll()` on BDS application boots and cross-volume EFI path resolution). Note that the current `make efi-pair` pin (`733ec93` in `pins/sources.lock.toml`) still calls `UniXNUConnectAll()` before loading the menu and resolves `type = "efi"` paths only on the entry volume, so reproducing dual-ESP Windows 11 chainloading requires a loader build including UniXNU/UniXNU#454.
