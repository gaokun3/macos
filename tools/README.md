# Tools

The commands below are the user-facing entry points. Internal helpers live under `_lib/`.

| Command | `Makefile` shortcut | Purpose |
| :--- | :--- | :--- |
| `python3 tools/fetch.py` | `make fetch` | Clone/checkout all pinned public upstreams from `pins/sources.lock.toml` (including M9 video-planes and audio/mic HAL sources) into `.build/{upstream,src,refs}/`. Pass `--dry-run` to inspect pins. |
| `python3 tools/build_efi.py` | `make efi` | Build the matched AArch64 `UniXNU.efi`, `DarwinBoot.efi`, and `Gaokun3SlBounce.efi` set (works on ARM64 Linux or macOS). |
| `python3 tools/build_plugin.py` | `make plugin` | Build the signed `arm64e` NativeMetal A690 GPU plugin (defaults to the active M9 GMEM + video-planes configuration) and publish the latest bundle to `.build/nm_a690_plugin/`. |
| `python3 tools/build_kernel.py` | `make kernel` | Build the `ath11k` Wi-Fi core (auto-runs `make ath11k-fetch` if needed), XNU `26C91` kernel (NativeMetal A690 M9, Iris VideoToolbox decode and H.264/HEVC Main encode built in), ADT, trustcache, and validated boot package. Use `--skip-wifi` to reuse a matching Wi-Fi build; `--package-only` validates an existing candidate. |
| `python3 tools/esp_export.py` | — | Assemble a bootable ESP directory (`EFI/`, `unixnu.toml`, `AdspTrial.efi`, Visor loader entry, `tcblaunch.exe`, optional `GK3LOG.BIN`, `SHA256SUMS`); automatically uses `board/gaokun3/daily.flags`, `.build/efi/adsp/AdspTrial.efi`, and microphone for internal boot. |
| `python3 tools/make_shared_apfs.py --gib 64` | `make shared-apfs` | [Create a 64 GiB 26C91 Shared.raw image](SHARED_APFS.md) and matching `layout.json` on macOS. Use whole GiB (22..1354, default 36). Add `--manifest PATH` for the optional manifest. |
| `python3 tools/nvme_esp_tool.py` | — | Build or check a 1 GiB `MAC27EFI` FAT32 image with its 4 MiB log. Check file chains for each menu slot and its requested GPU and Wi-Fi files. `verify-nvme` also checks the GPT and APFS layout read-only. |
| `python3 tools/fetch.py --video-planes` | — | Fetch the pinned TB710FU two-plane patch (consumed by `make plugin`). |
| `python3 tools/fetch.py --audio-hal` | — | Fetch the pinned Pipa CoreAudio source without changing the normal kernel pins. |
| `python3 tools/fetch.py --audio-mic` | — | After `make fetch`, fetch the pinned sheng input helpers. Run [the offline capture checks](../board/gaokun3/AUDIO.md#内置麦克风) with `python3 -B tests/check_mic.py`. |
| `python3 tools/build_adsp_efi.py` | `make adsp-efi` | Build the per-entry `AdspTrial.efi` for internal speaker/microphone boot (reads `firmware/qcadsp8280.mbn` automatically). |
| `python3 tools/build_audio_hal.py` / `--microphone` | `make audio` | Build, sign and test both `GaokunAudio.driver` (speakers) and `GaokunMic.driver` (microphone); automatically pre-installed into `Data` by `make shared-apfs`. |
| `python3 tools/build_audio_hal.py --mic-check` | — | Build a two-second input meter that requests macOS microphone access and prints counts and levels. |
| `tools/flash-gaokun3.sh` | — | Safe Linux flashing & lossless APFS expansion helper (defaults to read-only preflight; `--auto-partition` fills one gap by default, `--grow-macos`, `--esp-only`; auto-generates/inherits per-device `IDENTITY.BIN`). |
| `python3 tools/identity.py` | — | Standalone pure-Python per-device identity tool (`IDENTITY.BIN` v2 `DRID` generate/inspect, pure-Python ADT + XNU V3 NVRAM patch/extract). |
| `python3 tools/grow_apfs.py` | — | Standalone pure-Python lossless in-place APFS container grower (up to 1354 GiB, Linux/macOS, verified against macOS 27 `fsck_apfs`). |
| `make check` | `make check` | Run all offline Python unit tests and ASan/UBSan C/C++ host suites. Use `make check-iris` and `make check-adsp` after fetching media dependencies. |

Run `make image-all && make flash-pack` to produce `.build/local-flash-pack/` for Linux. The shared EFI image checks run locally and on Actions.

## Linux flashing and OneDrive checks

For full installs, keep `Shared.raw.zst.sha256` and all 2 GiB parts together. The helper uses the part list from preflight. It accepts one compressed file as well. A 64 GiB source image expands inside the selected contiguous gap after writing. Check the proposed boundaries before confirming. The helper rejects mounted devices, active swap and device mappings on the target. Never change mounts or partition mappings while it runs.

Pipe reads use `dd bs=4M iflag=fullblock` to accumulate short reads, with `conv=fsync` at the end. The progress rate includes decompression and source reads. The final `[stream]` lines show elapsed, user CPU and kernel CPU seconds per stage. Stages overlap, so don't sum the elapsed times. If one process uses nearly one CPU second per elapsed second, record its name and `dd --version` when reporting a slow write.

OneDrive builds pass the APFS manifest digest and split file sizes from the APFS job to the EFI job. Re-running the full workflow creates a fresh folder for that attempt. A retry of just the EFI job uses the original APFS folder and stops if the set is missing or already marked complete. Run a fresh full build if the folder has been deleted. After both uploads pass their checks, `READY` binds the two manifests. Use `sha256sum -c READY` in that folder to check the pair. The flash helper also checks the actual part contents locally.

## Build notes

- [Base image](SHARED_APFS.md) and [build order](../REPRODUCE.md). Local and cross builds use the same M9 staging path, including capture synchronization and recycled NV12/P010 planes.
- [VideoToolbox](../board/gaokun3/VIDEO.md) is always built into `make kernel`, and `make shared-apfs` pre-installs `firmware/qcvss8280.mbn` onto `Data`.
- [Internal speakers & mic](../board/gaokun3/AUDIO.md) are enabled automatically by `tools/esp_export.py` when `.build/efi/adsp/AdspTrial.efi` is built, and `make shared-apfs` pre-installs both HAL bundles onto `Data`.
- [USB-C trial](../docs/USB-TRIAL-BOOT.md) uses its dedicated loader (`tools/build_efi.py --usb`) and menu. Keep the speaker EFI option off that path.
- `make mesa` builds the pinned Mesa compiler archives; `make rotate` regenerates the A690 rotation/UBWC4 shader artifacts consumed by `make kernel`.
- To build the open-source `Gaokun3SlBounce.efi` driver separately, run `make slbounce`.
