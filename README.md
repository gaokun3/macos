# macos-gaokun3

Clean, reproducible port of **macOS 27.3 (`26C62`)** to the **Huawei MateBook E Go (`gaokun3`, Qualcomm SC8280XP / Adreno 690 / WCN6855)** built on top of [UniXNU](https://github.com/UniXNU/UniXNU) and [NativeMetal](https://github.com/UniXNU/NativeMetal).

See [hardware status](STATUS.md) for measured results and remaining limits, and the [build guide](REPRODUCE.md) for installation and recovery.

The internal test system uses M9 on the A690, 120 Hz DPU rotation, per-process GPU address spaces, SPI touch, the keyboard cover and trackpad, and WCN6855 Wi-Fi. [Iris VideoToolbox decode](board/gaokun3/VIDEO.md) and [stereo speaker output](board/gaokun3/AUDIO.md) can start together at boot. A separate [built-in microphone](board/gaokun3/AUDIO.md#内置麦克风) device provides 48 kHz mono input. For [H.264 and HEVC Main hardware encoding](board/gaokun3/VIDEO.md#videotoolbox-编码实验), build with `--iris-vt --iris-encode`. See the [low-latency and Screen Sharing checks](board/gaokun3/VIDEO.md#低延迟编码与高性能屏幕共享) for the separate network permissions and limitations. Bluetooth remains unverified.

## Repository Layout

- `board/` — SC8280XP board profile, DTS/DTB, A690/MSM tables, kernel patches (`board/gaokun3/patches/`), and board extensions (`board/gaokun3/native/`, `display/`, `osk/`, `package/`, `storage/`)
- `efi/slbounce/` — Open-source `Gaokun3SlBounce.efi` (BSD-3-Clause) EL1-to-EL2 UEFI driver
- [Firmware](firmware/README.md) — GPU, Wi-Fi and video images. Supply the ADSP image and legacy `tcblaunch.exe` separately.
- `efi/adsp/` — Optional per-entry ADSP loader for the built-in speakers
- `gpu/` — NativeMetal A690 PM4/AIR compatibility layer, kernel GPU bring-up, and display rotation shaders
- `licenses/` — Third-party upstream license texts
- `pins/` — Pinned public upstream commits (`sources.lock.toml`) and Apple OS metadata (`apple.lock.toml`)
- `tools/` — [Build and deployment commands](tools/README.md), including the [Shared.raw image builder](tools/SHARED_APFS.md)

## Quick Start

### 1. Prerequisites

- **macOS host** (Apple Silicon recommended, **full Xcode** with `xcode-select -p` pointing to `/Applications/Xcode.app/Contents/Developer` so `iig` and `migcom` are available, plus Homebrew `brew install llvm dtc meson ninja` and Rust with `rust-src` for NativeMetal) for building the `arm64e` XNU kernel, GPU plugin, and shared APFS container.
- **Linux or macOS host** with `clang` + `lld-link` can build `Gaokun3SlBounce.efi` standalone.
- Download the official macOS 27.3 (`26C62`) IPSW (`pins/apple.lock.toml`) and set `UNIXNU_IPSW` (`26C62` and NativeMetal A690 are enabled by default).
- Download the **legacy** `tcblaunch.exe` from `https://github.com/gaokun3/packages/blob/main/platform/el2/tcblaunch.exe` (newer Windows 11 versions may not work) and place it on the tablet's EFI partition (see `firmware/README.md`).

### 2. Fetch Pinned Upstreams

```bash
make fetch
# or inspect pins without cloning:
python3 tools/fetch.py --dry-run
```

### 3. Build

Create the shared macOS image before the first kernel build. For a **64 GiB** image, use the command below. Change `64` to another whole number of GiB (minimum 22, default 36). For a raw internal partition, add `--store-guid "$STORE_GUID"` using the target macOS partition’s PARTUUID. See the [image guide](tools/SHARED_APFS.md).

```bash
python3 tools/make_shared_apfs.py --gib 64
```

```bash
make efi-pair   # optional matched Huawei loader set in .build/efi/pair
make mesa
make local-nm-rotate
make plugin     # default M8b plugin
make kernel     # -> ath11k Wi-Fi core + XNU 26C62 kernel + validated p5 package
```

For the **M9 + hardware decode + speakers** configuration, replace the last two commands with the [speaker build and export sequence](board/gaokun3/AUDIO.md#构建与安装). Include the [matching video firmware on Data](board/gaokun3/VIDEO.md#构建和启用). Rebuild the GPU bundle after PM4 emitter changes, then rebuild the kernel, GPU addon and trustcache as one set.

Existing working loaders can stay in place. For the optional BIOS 9.01 path, read the [pairing and recovery notes](efi/slbounce/README.md) first.

### 4. Deploy & Inspect Logs

For a [USB-C trial boot](docs/USB-TRIAL-BOOT.md), connect the drive directly to either port. The 64 GiB image booted on both ports under 26C62, and Wi-Fi connected in both tests. Use `python3 tools/build_efi.py --usb` and `gaokun-usb-store=2` on the external EFI only. Keep the internal boot menu unchanged.

For new layouts, use the [ESP export procedure](REPRODUCE.md#4-部署到平板启动参数与在线更新). The maintenance commands below depend on the historical GPT layout and known payload hashes. Set `UBUNTU_IP` to the tablet’s address in Ubuntu. Keep a separate recovery path and verify the selected slot before updating.

```bash
make deploy IP="$UBUNTU_IP"
make verify IP="$UBUNTU_IP"
make logs   IP="$UBUNTU_IP"
```

For advanced options (variants, `mac-update`, `--skip-wifi`, etc.), see `tools/README.md` or run `--help` on any script in `tools/`.

## License

See [LICENSE](LICENSE), [NOTICE](NOTICE) and file-level SPDX identifiers. The ADSP loader, SlBounce and imported drivers have their own license terms. See the [firmware notes](firmware/README.md) before redistributing a build.
