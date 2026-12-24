# Tools

Only four top-level commands are meant to be run directly. All internal build, ABI, packaging, and log-decoding modules live under `_lib/` and are invoked automatically by these entrypoints (or via the root `Makefile`).

| Command | `Makefile` shortcut | Purpose |
| :--- | :--- | :--- |
| `python3 tools/fetch.py` | `make fetch` | Clone/checkout pinned public upstream repositories from `pins/sources.lock.toml` into `.build/{upstream,src}/`. Pass `--dry-run` to inspect pins. |
| `python3 tools/build_plugin.py` | `make plugin` | Build the signed `arm64e` NativeMetal A690 GPU plugin (defaults to the active M8b WindowServer configuration) and publish the latest bundle to `.build/nm_a690_plugin/`. |
| `python3 tools/build_kernel.py` | `make kernel` | Build the `ath11k` Wi-Fi core (auto-runs `make ath11k-fetch` if needed), XNU kernel (`26C62`, NativeMetal A690 enabled by default), ADT, trustcache, and validated boot package. Supports `--skip-wifi` and `--package-only`. |
| `python3 tools/deploy.py` | `make deploy` / `make logs` | Run `preflight`, `update`, `verify`, `logs`, or `mac-update` against the tablet's `p5` ESP over SSH (author-specific partition/hash checks). |
| `python3 tools/esp_export.py` | — | Assemble a generic bootable ESP directory (`EFI/`, `unixnu.toml`, Visor loader entry, `tcblaunch.exe`, optional `GK3LOG.BIN`, `SHA256SUMS`) from built artifacts; never touches a device. Recommended for third-party tablets. |

Prerequisite helpers: `make mesa` builds the pinned Mesa compiler archives; `make local-nm-rotate` regenerates the A690 rotation/UBWC4 shader artifacts consumed by `make kernel`. See `REPRODUCE.md` for the full ordered build.

To build the open-source `Gaokun3SlBounce.efi` driver separately, run `make slbounce` (or `make -C efi/slbounce`).
