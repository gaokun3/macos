# Tools

The commands below are the user-facing entry points. Internal helpers live under `_lib/`.

| Command | `Makefile` shortcut | Purpose |
| :--- | :--- | :--- |
| `python3 tools/fetch.py` | `make fetch` | Clone/checkout pinned public upstream repositories from `pins/sources.lock.toml` into `.build/{upstream,src}/`. Pass `--dry-run` to inspect pins. |
| `python3 tools/build_plugin.py` | `make plugin` | Build the signed `arm64e` NativeMetal A690 GPU plugin (defaults to the active M8b WindowServer configuration) and publish the latest bundle to `.build/nm_a690_plugin/`. |
| `python3 tools/build_kernel.py` | `make kernel` | Build the `ath11k` Wi-Fi core (auto-runs `make ath11k-fetch` if needed), XNU kernel (`26C62`, NativeMetal A690 enabled by default), ADT, trustcache, and validated boot package. Use `--iris-vt` on a full build for the optional decoder. Use `--skip-wifi` to reuse a matching Wi-Fi build. `--package-only` validates an existing candidate. |
| `python3 tools/deploy.py` | `make deploy` / `make logs` | Run `preflight`, `update`, `verify`, `logs`, or `mac-update` against the tablet's `p5` ESP over SSH (author-specific partition/hash checks). |
| `python3 tools/esp_export.py` | — | Assemble a generic bootable ESP directory (`EFI/`, `unixnu.toml`, Visor loader entry, `tcblaunch.exe`, optional `GK3LOG.BIN`, `SHA256SUMS`) from built artifacts; never touches a device. Recommended for third-party tablets. |
| `python3 tools/make_shared_apfs.py --gib 64` | — | [Create a 64 GiB Shared.raw image](SHARED_APFS.md) and matching `layout.json` on macOS. Use whole GiB (minimum 22, default 36). Add `--manifest PATH` for the optional manifest. |
| `python3 tools/nvme_esp_tool.py` | — | Build or check a 1 GiB `MAC27EFI` FAT32 image with its 4 MiB log. Check file chains for each menu slot and its requested GPU and Wi-Fi files. `verify-nvme` also checks the GPT and APFS layout read-only. Check file contents separately with `SHA256SUMS`. |
| `python3 tools/fetch.py --video-planes` | — | Fetch the pinned TB710FU two-plane patch. Pass `--sync-video-planes` with the M9 plugin build. |
| `python3 tools/fetch.py --audio-hal` | — | Fetch the pinned Pipa CoreAudio source without changing the normal kernel pins. |
| `python3 tools/fetch.py --audio-mic` | — | After `make fetch`, fetch the pinned sheng input helpers. Run [the offline capture checks](../board/gaokun3/AUDIO.md#内置麦克风) with `python3 -B tests/check_mic.py`. |
| `python3 tools/build_adsp_efi.py --firmware /path/to/qcadsp8280.mbn` | — | Build the per-entry `AdspTrial.efi` for internal boot. |
| `python3 tools/build_audio_hal.py` | — | Build, sign and test the output-only `GaokunAudio.driver`. Installation is separate. |
| `python3 tools/build_audio_hal.py --microphone` | — | Build the input-only `GaokunMic.driver`. Use `--microphone` together with `--speaker-efi` at ESP export. |
| `python3 tools/build_audio_hal.py --mic-check` | — | Build a two-second input meter that requests macOS microphone access and prints counts and levels. |
| `make check-candidates` | — | Run offline packaging and native tests. Use `python3 -B tests/check_iris.py` and `python3 -B tests/check_adsp.py` after fetching the media dependencies. |

## Select the build

- [Base image](SHARED_APFS.md) and [build order](../REPRODUCE.md). The default plugin is M8b. A separate M9 build uses a fresh directory and `GK3_NM_BUNDLE_DIR`.
- [VideoToolbox](../board/gaokun3/VIDEO.md) requires `--iris-vt` and the decoder firmware on Data. Use `gk-vfw=1 gk-vt=1` for automatic registration. Add `gk-vp9=1` for VP9 Profile 0 and 2. `iris_vt_start.sh` is for manual regression boots only.
- [Internal speakers](../board/gaokun3/AUDIO.md) use `--speaker-efi .build/efi/adsp/AdspTrial.efi` with the full internal boot arguments. The export creates the RW2 payloads and adds `gk-spk=1`. Do not add the firmware handoff marker by hand.
- [USB-C trial](../docs/USB-TRIAL-BOOT.md) uses its dedicated loader and menu. Keep the speaker EFI option off that path.

## Local maintenance

For a known installation the IP is positional, for example `python3 tools/deploy.py "$HOST" preflight`. Check the installed layout before selecting an update command. For another layout, export an ESP directory instead.

`make mesa` builds the pinned Mesa compiler archives. `make local-nm-rotate` regenerates the A690 rotation/UBWC4 shader artifacts consumed by `make kernel`. See `REPRODUCE.md` for the full ordered build.

To build the open-source `Gaokun3SlBounce.efi` driver separately, run `make slbounce` (or `make -C efi/slbounce`).
