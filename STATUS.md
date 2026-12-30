# Gaokun3 hardware status · macOS 27.3 (26C62)

Huawei MateBook E Go · SC8280XP · Adreno 690 · WCN6855 · 2560×1600 dual DSI.

The internal test system uses the [daily flags](board/gaokun3/configs/rework-daily.args) with `gkh=8`, DPU rotation, VideoToolbox and the speaker EFI entry. A default build does not enable every feature in this table. See the [build guide](REPRODUCE.md) for the options and recovery procedure.

| Subsystem | Verified on the tablet | Scope and limits |
| --- | --- | --- |
| Boot and CPU | Eight cores, 16 KiB CPU and 4 KiB GPU pages. The [paired loader](efi/slbounce/README.md) has a contributor report for BIOS 9.01. | Keep an independent recovery path. Two kernel entries can share the same failing EFI drivers. |
| NVMe and APFS | System, Data, AppOS and SystemOS share one container. [The builder](tools/SHARED_APFS.md) accepts an integer size in GiB. | Match the target partition size, GUID, layout and kernel. The SSH installer assumes a specific disk history. |
| A690 graphics | NativeMetal M9, private UBWC4 targets and per-process GPU tables. Applications and WindowServer use hardware acceleration. | Some workloads still use SYSMEM. The [contributor benchmarks](UBWC_PERPROC_PT.md) cover specific applications and workloads. |
| Panel and rotation | 60/120 Hz switching. At 120 Hz, 32-bit UBWC scanout with dual VIG rotation passed orientation, text and center-seam checks. | A690 still converts the composited frame. Panel frequency does not establish 120 distinct frames/s or end-to-end zero-copy. |
| Touch and controls | HX83121A over GENI SPI6, power buttons, backlight and EC battery reporting. | SPI is selected by the board profile. Check the live bus and scan counter after changing kernels. |
| Keyboard cover | Keyboard and trackpad work with the internal MP controller and live GPU clocks. | Use the complete cover profile. The login accessibility keyboard is a separate option. |
| Wi-Fi | WCN6855, system Wi-Fi menu, DHCP and SSH on internal NVMe. Wi-Fi also connected after USB boot on each side. | Export the firmware and matching service trustcache with the selected menu. |
| [USB-C data](docs/USB-TRIAL-BOOT.md#内置启动时的高速模式) | [#38](https://github.com/gaokun3/macos/pull/38#issuecomment-8144957249) reports 10 Gbps and up to 496 MB/s sequential reads on C0 with a direct RTL9210B-CG enclosure. | The internal `gk3=1` profile tries SuperSpeed on C0 by default. C1 stays on the firmware path. Use `gk-ssmask=0` to revert. USB boot retains the firmware path on both ports. |
| [External boot](docs/USB-TRIAL-BOOT.md) | A 64 GiB image booted over either USB-C port with `gaokun-usb-store=2`. Internal boot still works. | Verified with a directly attached BOT bridge. Automatic fallback, UAS and arbitrary enclosures are unverified. |
| [Video decode](board/gaokun3/VIDEO.md) | Iris VPU2 and VideoToolbox. H.264, HEVC Main and Main10 passed 2,164 isolated frame checks and 894 AVPlayer/Metal readbacks. Automatic registration worked across two boots. VP9 Profile 0 and 2 passed 600 isolated 4K frame checks. | Add `gk-vp9=1` for VP9. Requires `--iris-vt`, `gk-vfw=1 gk-vt=1` and the pinned VPU image on Data. Safari and sustained 4K playback need separate verification. |
| [Video encode](board/gaokun3/VIDEO.md#videotoolbox-编码实验) | VideoToolbox H.264 and HEVC Main on 26C62. Concurrent 720p AVC and 1080p HEVC passed 900 frames each. ScreenCaptureKit recordings and AVAssetWriter files passed hardware playback checks. | Opt in with `--iris-vt --iris-encode`. NV12 input, 8-bit, no B frames. Short 4K tests do not establish sustained throughput. Standard Screen Sharing used a separate path in testing. [High Performance](board/gaokun3/VIDEO.md#低延迟编码与高性能屏幕共享) delivered HEVC over UDP with local network permission. Image quality and sustained performance remain experimental. |
| [Built-in speakers](board/gaokun3/AUDIO.md) | Stereo CoreAudio output at 48 kHz. Both channels were heard. Audio and HEVC Main10 passed playback in both start orders. | Internal speaker EFI entry and HAL required. The speaker driver remains output only. |
| [Built-in microphone](board/gaokun3/AUDIO.md#内置麦克风) | WCD9380 MICB1 and VA DMIC1. 48 kHz mono input, live macOS input meter and concurrent playback and capture in both start orders. | Optional internal boot with `--speaker-efi`, `--microphone` and the separate GaokunMic HAL. Array processing and headset capture remain untested. |
| Bluetooth | [Experimental WCN6855 UART and H4 driver](board/gaokun3/BLUETOOTH.md), disabled by default. | System integration, pairing persistence and audio need testing. |

## Internal verification

The [microphone tests](board/gaokun3/AUDIO.md#内置麦克风) cover 29,181 completed reads in a single input session. Both microphone and speakers work on kernel `e2f48e23` with the [#33](https://github.com/gaokun3/macos/pull/33) and [#34](https://github.com/gaokun3/macos/pull/34) GPU changes. Changing stream direction rebuilds the graphs and can briefly interrupt audio.

With both audio streams active, AVPlayer returned 142/144 Main10 frames on the first run after reboot. Repeat playback and isolated VideoToolbox decode both matched all 144 timestamps and frame hashes. The first-run gap remains open.

After rebuilding the M9 plugin with [#30](https://github.com/gaokun3/macos/pull/30), kernel `994a637a` loaded the new signed executable (`6baccf64`). The desktop reported 120 Hz, `ubwc=1 drot=1 uerr=0`. Both media services registered and the speaker HAL remained the default 48 kHz output. An HEVC Main10 AVPlayer test reused 19 surfaces across 90 frames. All 90 Metal readbacks and presentation timestamps matched the software reference. This check measures output correctness. Frame-rate comparisons require a separate workload.

## What changed

- [#17](https://github.com/gaokun3/macos/pull/17) and [#19](https://github.com/gaokun3/macos/pull/19) addressed glass rendering, filtering and frame handoff. [#20](https://github.com/gaokun3/macos/pull/20) added DPU rotation and [#21](https://github.com/gaokun3/macos/pull/21) corrected GPU counter resets. Apps scrolling improved on the test device. Its icons can still populate late after login.
- [#25](https://github.com/gaokun3/macos/pull/25) and [#26](https://github.com/gaokun3/macos/pull/26) corrected stale GPU mappings and slow-fence handling. [#27](https://github.com/gaokun3/macos/pull/27) favors SYSMEM for sparse passes. [#30](https://github.com/gaokun3/macos/pull/30) keeps eligible dense single-fetch passes in GMEM. These emitter changes require a plugin rebuild.
- The [video startup change](https://github.com/gaokun3/macos/commit/872d746ef1ca1b5fc300c7895d965fe66bce0f5d) runs one handshake without decoding fixtures. The [speaker integration](https://github.com/gaokun3/macos/commit/31b429c89b0a92f3a07547f4403b190d523f03da) registers the output at boot and opens the PCM path only for audio data.
