# macos-gaokun3 · macOS 27.3.1 / 26C91

**English** · [简体中文](README.zh-CN.md)

Clean, batteries-included port of **macOS 27.3.1 (`26C91`)** for the **Huawei MateBook E Go (`gaokun3`, Qualcomm SC8280XP / Adreno 690 / WCN6855)**, built on top of [UniXNU](https://github.com/UniXNU/UniXNU) and [NativeMetal](https://github.com/UniXNU/NativeMetal).

See [STATUS.md](STATUS.md) for measured hardware status and remaining limits, and [REPRODUCE.md](REPRODUCE.md) for exact commands, recovery steps, and first-boot checks.

Develop against `dev`. Promote tested changes to `main` for shared images. Match the commit and run in `BUILD-INFO.txt` and use all files from that run together. The primary display requests 120 Hz once the backlight and touch drivers are ready and respects a saved 60 Hz selection. Check `sysctl -n hw.unixnu_panel_hz` for the applied rate. Night Shift uses the display hardware by default.

**Upgrading from a four-volume installation requires a backup and a full reinstall.** The default short name and display name are both `gaokun`.

## Direct Download (Ready-to-Flash Images)

- **Full Ready-to-Flash Image Pack (OneDrive)**: **[gaokun3-macos](https://1drv.ms/f/c/ff4d884b3727a25f/IgAhRIXHimFdSImZo9s0NRxPAXo-RRgZsYwvMbfz1JMewUs?e=gWlAYa)** — contains `MAC27EFI.img.zst`, 2 GiB split `Shared.raw.zst.part-*`, `flash-gaokun3.sh`, `identity.py`, `grow_apfs.py`, `SHA256SUMS`, and `README-FLASH.txt` (no fork or Mac required; download all files in the latest `gaokun3-26C91-*` folder into one directory on Linux and flash with `flash-gaokun3.sh`).
- **Open-Source EFI + Drivers Pack (GitHub Actions)**: Download `gaokun3-26C91-esp-*` directly from the latest green run of **Build ready-to-flash tablet image** under [Actions](https://github.com/gaokun3/macos/actions/workflows/build-tablet-image.yml).

For new OneDrive builds, wait for `READY` before downloading a full pack. Keep it with `BUILD-INFO.txt`, both checksum manifests and all parts from the same run. The flash helper checks the pair before writing. EFI-only updates do not need `READY` or APFS parts. Older packs use their original checks.

### Ready-to-Copy AI Assistant Prompt (Guided Flash or Build)

> If you use an AI CLI assistant (Claude Code / Codex / Gemini / Antigravity) on your Linux tablet or build machine, paste the prompt below—it enforces read-only preflight first and asks for explicit confirmation before touching GPT or disk blocks:

```text
Please follow REPRODUCE.md and tools/flash-gaokun3.sh in this repository to help me install or update macOS 27.3.1 (26C91) on my Huawei MateBook E Go (gaokun3):
1. First inspect my NVMe partition layout (lsblk -o NAME,SIZE,FSTYPE,PARTLABEL,MOUNTPOINT and sgdisk -p /dev/nvme0n1) without modifying anything, and confirm whether there is >= 65 GiB of unallocated free space anywhere on the disk (start, middle, or tail) or existing MAC27EFI/macOS partitions.
2. Verify all downloaded release files are in one folder and run flash-gaokun3.sh in default READ-ONLY PREFLIGHT mode (--auto-partition --disk /dev/nvme0n1 --dir <DIR> for first install, or --esp-dev <ESP> --esp-only --dir <DIR> for kernel update).
3. Show me the exact preflight plan (untouched Windows/Linux partitions, chosen free gap or target partitions, and identity plan) and WAIT for my explicit confirmation before re-running with --yes.
(If I instead want to customize build.env and reproduce a build via GitHub Actions or local macOS, guide me step-by-step through REPRODUCE.md.)
```

## What Works Out of the Box

Every verified hardware and user-experience improvement is built and enabled by default—no extra feature flags or manual GPT `PARTUUID` binding required:

- **macOS 27.3.1 (`26C91`)** in a single shared 5-volume APFS container (`System`, `Data`, `AppOS`, `SystemOS`, `Preboot`) using **Portable GPT** matching (locates your `MAC27EFI` and `macOS` partitions safely by container UUID, exact size, and GPT CRCs), with preserved SIP/service metadata on `Data` and a `sudo`-ready admin account (`gaokun` / `0000` by default)
- **Adreno 690 M9 GPU** (GMEM binning + private UBWC4, 512 MiB buffer limit, Mesa IR3 register-pressure scheduling, small-buffer view reuse), per-process GPU page tables with alias isolation, per-process CP ring backpressure, full DCVS frequency ladder with video-decode calm mode, 120 Hz DPU8 dual-VIG hardware rotation, and **native flat menu bar** (no notch/black block)
- **Iris VPU2** enables H.264, HEVC Main/Main10 and VP9 Profile 0/2 hardware decoding, plus H.264 and HEVC Main 8-bit hardware encoding via VideoToolbox.
- **Built-in stereo speakers and microphone** (`AdspTrial.efi` with bundled `firmware/qcadsp8280.mbn`, plus `GaokunAudio.driver` and `GaokunMic.driver`)
- **8-core Edge scheduler**, EPSS dynamic CPU/L3 DVFS governor, RSC CPU idle + GMU 4-tier bandwidth voting, CPU/MMU LLCC slices, Inner Shareable normal memory, desktop XNU resource sizing, daemon E-core pinning, NVMe APST, and lid/clamshell display standby
- **WCN6855 `ath11k` Wi-Fi** (auto-join, PHY mode, BPF tap, connected-scan suppression), **HX83121A SPI6 touch** (idle/freq-hop), **Huawei magnetic keyboard cover & trackpad**, **USB-C C0 10 Gbps SuperSpeed**, EC battery reporting, dual-DSI backlight, and hardware buttons

**Browsers and accounts** — The five-volume image supports creating local users and signing in after restart. The [software key store](board/gaokun3/SYSTEM_KEYCHAIN.md) has no hardware-backed protection. FileVault is unsupported. Local users skip a failing passkey service so Chrome and Edge can start. System passkey prompts are unavailable unless [re-enabled](REPRODUCE.md#浏览器兼容设置). Apple Account sign-in remains unresolved.

## Build and install

1. On macOS, run `make image-all && make flash-pack` for a 64 GiB base image. The pack is in `.build/local-flash-pack/`. Use `make build` with an existing layout or `make kernel` for a kernel change.
2. For a cloud build, download all files from one run. Keep the names of the 2 GiB parts. The installer reads them in sequence.
3. From the pack directory on Linux, run `sudo bash ./flash-gaokun3.sh`. Review the read-only plan before typing `yes`. Automatic partitioning fills one selected gap. A 100 GiB gap gives about 1 GiB to EFI and 99 GiB to macOS. Use the EFI-only option to keep an existing installation. A full reflash erases macOS data.

[Build, install and troubleshoot](REPRODUCE.md) · [Hardware status](STATUS.md)

## What Is Added to EFI & macOS APFS

Everything beyond stock Apple macOS 27.3.1 (`26C91`) lives in two clean layers (see the full file tree and permissions in **[REPRODUCE.md](REPRODUCE.md#镜像附加内容总清单efi-与-apfs-文件树)**):

- **EFI partition (`MAC27EFI`, 1 GiB FAT32)**: UniXNU boot chain (`BOOTAA64.EFI`, `Gaokun3SlBounce.efi`, `DarwinBoot.efi`, `tcblaunch.exe`, `AdspTrial.efi`), XNU kernel + ADT + verified root + trustcache + `gpuaddon` (M9 `NativeAdrenoMetal.bundle` + `apfs_boot_util`), `WIFI_FW/` (WCN6855 firmware), Visor entry, `GK3LOG.BIN`, and per-device `EFI/UniXNU/IDENTITY.BIN` (Serial/MLB/ROM/ECID, auto-generated on first flash and inherited across updates).
- **APFS container (`Shared.raw`, 5 shared volumes)**: The read-only `System` volume mounts at / and is paired with writable `Data`. Both sealed cryptexes mount below `Preboot`. `Data` contains `/Library/Audio/Plug-Ins/HAL/{GaokunAudio,GaokunMic}.driver` and `/private/var/db/gaokun-video/qcvss8280.mbn`, while the kernel mounts M9 GPU (`Desktop.gpuaddon`), Wi-Fi services (`unixnu-wpa_supplicant`, `unixnu-absentd`), and optional OSK automatically at boot.

For the exact commands, full file tree, partition setup, USB-C external trial boot, and troubleshooting, see **[REPRODUCE.md](REPRODUCE.md)**.

## Repository Layout

- `build.env` — Declarative build defaults shared by local builds and GitHub Actions (overridden by `build.local.env`, shell env, or `workflow_dispatch`)
- `board/` — SC8280XP board profile, DTS/DTB, A690/MSM tables, consolidated `armcpu`/`display` and XNU patches, `daily.flags`, and board drivers
- `efi/slbounce/` & `efi/adsp/` — Open-source `Gaokun3SlBounce.efi` (EL1→EL2 bounce with dual-boot bypass) and `AdspTrial.efi` audio loader
- `firmware/` — Pinned GPU, Wi-Fi, Iris video, and ADSP (`qcadsp8280.mbn`) firmware ([notes](firmware/README.md))
- `gpu/` — NativeMetal A690 M9 PM4/AIR compatibility layer, kernel GPU bring-up, and rotation/UBWC4 shaders
- `pins/` — Pinned public upstream commits (`sources.lock.toml`) and Apple `26C91` metadata (`apple.lock.toml`)
- `tools/` — Shared local + CI entrypoints ([overview](tools/README.md), [Shared.raw guide](tools/SHARED_APFS.md), [`flash-gaokun3.sh`](tools/flash-gaokun3.sh))
- `.github/workflows/` — `host.yml` (ARM64 Linux unit + ASan/UBSan checks) and `build-tablet-image.yml` (2-stage cloud image pipeline)

## License

See [LICENSE](LICENSE), [NOTICE](NOTICE), and file-level SPDX identifiers. Review [firmware/README.md](firmware/README.md) before redistributing any firmware or system image.
