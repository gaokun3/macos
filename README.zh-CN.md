# macos-gaokun3 · macOS 27.3.1 / 26C91

[English](README.md) · **简体中文**

为 **华为 MateBook E Go（`gaokun3`，高通 SC8280XP / Adreno 690 / WCN6855）** 打造的简洁、开箱即用、可复现的 **macOS 27.3.1（`26C91`）** 移植仓库，基于 [UniXNU](https://github.com/UniXNU/UniXNU) 与 [NativeMetal](https://github.com/UniXNU/NativeMetal) 构建。

硬件实测状态与已知边界见 [STATUS.md](STATUS.md)，完整命令清单、分区细节与首启排查见 [REPRODUCE.md](REPRODUCE.md)。

日常开发基于 `dev`，实测稳定后合入 `main` 制作共享镜像。按 `BUILD-INFO.txt` 中的提交和运行编号核对版本，使用同一目录的完整文件。内屏在背光和触控驱动就绪后默认请求 120 Hz，保留手动选择的 60 Hz。可用 `sysctl -n hw.unixnu_panel_hz` 查看实际刷新率。夜览默认启用硬件调色。

**从旧四卷版升级**需要先备份个人文件并完整重装，不能只刷 EFI。默认管理员的短名和显示名均为 `gaokun`。

## 直接下载（开箱即用成品镜像）

- **完整开箱即用镜像包（OneDrive 网盘）**：**[gaokun3-macos](https://1drv.ms/f/c/ff4d884b3727a25f/IgAhRIXHimFdSImZo9s0NRxPAXo-RRgZsYwvMbfz1JMewUs?e=gWlAYa)** —— 包含 `MAC27EFI.img.zst`、2 GiB 分片 `Shared.raw.zst.part-*`、`flash-gaokun3.sh`、`identity.py`、`grow_apfs.py`、`SHA256SUMS` 与 `README-FLASH.txt`。无需 Fork、无需 Mac，进入最新 `gaokun3-26C91-*` 目录将全部文件下载到平板 Linux 同一文件夹后即可直接刷入。
- **纯 EFI + 驱动包（GitHub Actions）**：可在 [Actions](https://github.com/gaokun3/macos/actions/workflows/build-tablet-image.yml) 最新通过的构建底部直接下载 `gaokun3-26C91-esp-*`。

新版 OneDrive 整包上传完成后，目录里最后会出现 `READY`。请等它出现，把它和同一次构建的 `BUILD-INFO.txt`、两份校验清单、分片及其他文件一起下载。刷写脚本会核对两份清单是否配套，只更新 EFI 时不需要下载 `READY` 或 APFS 分片。旧版整包沿用原来的校验规则。

### AI 助手一键引导提示词（刷机 / 构建复现）

> 如果你在平板 Linux 或开发机上使用 AI 终端助手（Claude Code / Codex / Gemini / Antigravity），可直接复制下方提示词，让它严格按「先只读预检、确认后再写入」的安全流程带你完成分区刷机或自定义构建：

```text
请严格按照本仓库的 REPRODUCE.md 和 tools/flash-gaokun3.sh 帮我在华为 MateBook E Go（gaokun3）上安装或更新 macOS 27.3.1（26C91）：
1. 先只读检查当前 NVMe 分区布局（lsblk -o NAME,SIZE,FSTYPE,PARTLABEL,MOUNTPOINT 与 sudo sgdisk -p /dev/nvme0n1），确认磁盘任意位置（盘首/盘中/盘尾）是否存在 ≥ 65 GiB 未分配空间，或是否已有 MAC27EFI / macOS 分区；不要直接改动分区。
2. 核对下载目录中的全部镜像与校验文件齐全后，先运行默认【只读预检模式】：首次安装使用 `sudo ./flash-gaokun3.sh --auto-partition --disk /dev/nvme0n1 --dir <目录>`，已有系统仅升级内核使用 `sudo ./flash-gaokun3.sh --esp-dev <EFI分区> --esp-only --dir <目录>`。
3. 将完整的预检方案（保持不动的 Windows/Linux 分区、选中的空闲空间或目标分区、三码 IDENTITY.BIN 方案）展示给我，等待我明确确认后再加 `--yes` 执行实际分区与刷写。
（如果我需要修改 build.env 并通过 GitHub Actions 或本地 Mac 复现构建，请直接按 REPRODUCE.md 逐步引导我完成。）
```

## 默认开箱包含的功能

所有已经过真机验证的硬件驱动和体验优化在 `dev` 分支均默认编译并启用，不再需要挑选历史变体，也不再需要手抄平板的 GPT `PARTUUID`：

- **macOS 27.3.1（`26C91`）单容器五卷共享 APFS**（`System` / `Data` / `AppOS` / `SystemOS` / `Preboot`），默认启用 **Portable GPT** 便携匹配模式（开机按容器 UUID、分区大小与主备 GPT CRC 安全识别目标分区），完整保留 `Data` 卷服务目录元数据（`com.apple.rootless` / `SF_RESTRICTED`），预建可直接 `sudo` 的管理员账号（默认 `gaokun` / `0000`）
- **Adreno 690 M9 GPU**（GMEM 分块渲染 + 私有 UBWC4、512 MiB 缓冲上限、Mesa IR3 寄存器压力调度、小缓冲视图复用），默认包含进程独立 GPU 页表与别名隔离、分进程 CP 环背压、完整 DCVS 调频阶梯（含视频硬解防抖）、120 Hz DPU8 双 VIG 硬件旋转以及**原生无黑块扁平菜单栏**
- **Iris VPU2** 默认启用 H.264、HEVC Main/Main10、VP9 Profile 0/2 硬解，以及 H.264、HEVC Main 8 位硬编。
- **内置双扬声器与内置麦克风**（仓库已直接内置 `firmware/qcadsp8280.mbn` 供 `AdspTrial.efi` 打包，配套输出 `GaokunAudio.driver` 与 `GaokunMic.driver`）
- **8 核 Edge 调度**、EPSS 动态 CPU/L3 调频、RSC CPU 空闲与 GMU 四档带宽投票、CPU/MMU LLCC 缓存片、Inner Shareable 内存一致性、桌面级 XNU 资源配额、后台守护进程小核绑定、NVMe APST 节电以及合盖息屏待机
- **WCN6855 `ath11k` Wi-Fi**（自动重连、PHY 模式、BPF 抓包、已连网后台扫描抑制）、**HX83121A SPI6 触屏**（空闲降频与跳频）、**华为磁吸键盘盖与触控板**、**USB-C 左侧 C0 10 Gbps 高速模式**、EC 电池电量、双路背光与实体按键

**浏览器与账户**  五卷镜像支持在系统设置中创建本地用户并在重启后登录。使用[软件密钥服务](board/gaokun3/SYSTEM_KEYCHAIN.md)，没有硬件安全隔区，不支持 FileVault。预建账户和新用户默认跳过启动失败的通行密钥代理，便于 Chrome 和 Edge 启动。系统通行密钥弹窗不可用，可按[恢复步骤](REPRODUCE.md#浏览器兼容设置)重新启用。Apple 账户登录仍有问题。

## 从构建到刷机

1. 在 macOS 上执行 `make image-all && make flash-pack`。默认生成 64 GiB 系统镜像，刷机包在 `.build/local-flash-pack/`。已有同版本基础镜像时用 `make build`，只改内核用 `make kernel`。
2. 使用云端成品时，下载同一目录的所有文件。系统镜像按 2 GiB 分片，不用手动合并。保留原文件名。
3. 在平板 Linux 上进入刷机包目录，运行 `sudo bash ./flash-gaokun3.sh`。先查看只读预检，确认目标盘和最终容量后再输入 `yes`。首次自动分区使用所选的整段连续未分配空间。100 GiB 空间会分成约 1 GiB EFI 和 99 GiB macOS。已有系统仅换内核选“仅更新 MAC27EFI”，完整重刷会清空原 macOS 数据。

[构建、预检、安装与排错](REPRODUCE.md) · [硬件状态](STATUS.md)

## 镜像附加内容总览（EFI 与 APFS）

相对于原版 Apple macOS 27.3.1（`26C91`），本仓库附加的所有引导、内核、驱动与固件均清晰隔离在两处（完整文件树与权限清单见 **[REPRODUCE.md](REPRODUCE.md#镜像附加内容总清单efi-与-apfs-文件树)**）：

- **EFI 分区（`MAC27EFI`，1 GiB FAT32）**：UniXNU 引导链（`BOOTAA64.EFI`、`Gaokun3SlBounce.efi`、`DarwinBoot.efi`、`tcblaunch.exe`、`AdspTrial.efi`）、XNU 内核及配套 `.adt` / `.vroot` / `.trustcache` / `.gpuaddon`（含 M9 `NativeAdrenoMetal.bundle` 与 `apfs_boot_util`）、`WIFI_FW/`（WCN6855 固件）、Visor 菜单项、`GK3LOG.BIN` 持久日志，以及刷机时按机自动生成并持久继承的 `EFI/UniXNU/IDENTITY.BIN`（本机三码）。
- **APFS 容器（`Shared.raw`，五卷共享）**：`System` 作为只读根卷，与可写的 `Data` 配对。两个密封的系统组件卷挂载在 `Preboot` 下。`Data` 卷预装 `/Library/Audio/Plug-Ins/HAL/{GaokunAudio,GaokunMic}.driver` 与 `/private/var/db/gaokun-video/qcvss8280.mbn`；M9 显卡包、Wi-Fi 后台服务（`unixnu-wpa_supplicant` / `unixnu-absentd`）和可选屏幕键盘由内核在启动时自动校验并挂载到位。

每一步的完整命令、完整附加文件树、分区参数、外置 USB-C 试启动与排障方式，请直接查阅 **[REPRODUCE.md](REPRODUCE.md)**。

## 仓库目录结构

- `build.env` — 本地构建与 GitHub Actions 共用的声明式默认变量（优先级：`workflow_dispatch` / 命令行环境变量 > 本地 `build.local.env` > `build.env`）
- `board/` — SC8280XP 板级配置、设备树、A690/MSM 表、整合后的 `armcpu`/`display` 与 XNU 补丁、日用启动参数 `daily.flags` 及板级驱动源码
- `efi/slbounce/` 与 `efi/adsp/` — 开源 `Gaokun3SlBounce.efi`（EL1→EL2 跳板，含双系统回退）与 `AdspTrial.efi` 音频预加载器
- `firmware/` — 锁定的 GPU、Wi-Fi、Iris 视频与 ADSP（`qcadsp8280.mbn`）固件（见 [firmware/README.md](firmware/README.md)）
- `gpu/` — NativeMetal A690 M9 PM4/AIR 兼容层、内核 GPU 驱动与旋转/UBWC4 着色器
- `pins/` — 锁定的公开上游提交（`sources.lock.toml`）与 Apple `26C91` 元数据（`apple.lock.toml`）
- `tools/` — 本地与云端共用的构建脚本（[命令总览](tools/README.md)、[镜像制作说明](tools/SHARED_APFS.md)、[`flash-gaokun3.sh`](tools/flash-gaokun3.sh)）
- `.github/workflows/` — `host.yml`（ARM64 Linux 单测与 ASan/UBSan）与 `build-tablet-image.yml`（两阶段云端出图流水线）

## 许可说明

详见 [LICENSE](LICENSE)、[NOTICE](NOTICE) 及各源文件头部的 SPDX 标识。分发任何固件或系统镜像前请先阅读 [firmware/README.md](firmware/README.md)。
