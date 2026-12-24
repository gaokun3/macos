# Gaokun3SlBounce.efi

Open-source, standalone UEFI boot service driver (`BSD-3-Clause`) that transitions Qualcomm SC8280XP platforms (such as the Huawei MateBook E Go / `gaokun3`) from EL1 to EL2 via the Qualcomm Secure Launch SMC interface (`0xC3000001`) before `DarwinBoot.efi` launches XNU.

Based on the Secure Launch protocol documented and implemented in [TravMurav/slbounce](https://github.com/TravMurav/slbounce).

## Build

Requires LLVM (`clang` and `lld-link`, e.g. `brew install llvm` on macOS or `apt install clang lld` on Linux) — no EDK2 or `gnu-efi` tree needed:

```bash
make -C efi/slbounce
```

Output binary: `.build/efi/slbounce/Gaokun3SlBounce.efi` (AArch64 PE32+ EFI Boot Service Driver, 4 KiB-aligned `.text.Sl` bounce page).

## Runtime Requirement

Place a **legacy** `tcblaunch.exe` binary on the EFI System Partition (`\tcblaunch.exe` or `\EFI\UniXNU\tcblaunch.exe`) — newer Windows 11 ARM64 versions may not work with the EL2 bounce. You can download the verified legacy binary from `https://github.com/gaokun3/packages/blob/main/platform/el2/tcblaunch.exe` (see `firmware/README.md`). Load `Gaokun3SlBounce.efi` before `DarwinBoot.efi` in `EFI/UniXNU/unixnu.toml`.
