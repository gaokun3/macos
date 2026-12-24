# Hardware & Subsystem Status (macOS 27.3 / 26C62)

Target device: **Huawei MateBook E Go (Qualcomm Snapdragon 8cx Gen 3 / SC8280XP, Adreno 690, 2560×1600 120 Hz dual-DSI panel)**.

| Subsystem | Status | Notes |
| --- | --- | --- |
| Boot & EL2 | Working | Visor -> `BOOTAA64.EFI` -> `Gaokun3SlBounce.efi` -> `DarwinBoot.efi` -> XNU (16 KiB host pages, 4 KiB GPU pages) |
| CPU | Working | All 8 cores enabled by default (`gk8=2 cpus=8`, MPIDR `0x100` via holding pen); pass `gk8=0 cpus=7` for 7-core fallback |
| NVMe & Shared APFS | Working | Single shared APFS container (`System`, `Data`, `AppOS`, `SystemOS`), PCIe SMMUv3 SID `0x20100`, FSKit EFI RW |
| GPU (Adreno 690) | Working (60 Hz) | NativeMetal M8 + `--ws-capture-fix` + `gkp=1`: 53–59 flips/s at 60 Hz, 48.5 flips/s at 120 Hz; M9 `--ws-gmem` (4 MiB GMEM) passed initial device health check (`boot #128221`, `gkh=8 gkl=1`, `fault_ms=[]`), 60/120 Hz motion benchmark pending |
| 3rd-party Metal | Not yet | Only WindowServer currently admitted; per-client GPU page tables are deferred until 120 Hz reaches target |
| Wi-Fi (WCN6855) | Working | `ath11k` via PCIe SMMUv3 SID `0x60100`, system Wi-Fi menu + `wpa_supplicant` + SSH/Safari/Homebrew |
| Display & Backlight | Working | Dual-DSI RGB565 hardware flip, 60/120 Hz runtime switch (`kern.gaokun_hz`), backlight floor 82–4095 |
| Touch & Login OSK | Working | I2C digitizer & GENI SPI6 (`HX83121A`), login screen accessibility OSK (`apfs_boot_util`) |
| EC & Battery | Working | Battery percentage, charge/discharge time estimates, buttons |
| USB-C / Bluetooth / Audio | In progress | External USB-C host/HID, QCA Bluetooth, AudioReach pass host tests; device bring-up pending |
| Built-in USB MP (Keyboard Cover) | Paused | Shares CB6 / CB126 stage-2 SMMU; do not probe or write protected APPS SMMU |
