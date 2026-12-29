# 从零复现指南（macOS 27.3 / 26C62）

本文面向首次接触本仓库的开发者，按顺序说明如何在华为 MateBook E Go（`gaokun3`，SC8280XP / Adreno 690 / WCN6855）上从公开源码与 Apple 官方 IPSW 完整构建并启动 macOS 27.3 正式版（`26C62`）。

> 建议保留平板上的 Windows 分区（`p1`–`p4`）以及一份可启动的 Ubuntu ARM64 救援系统（`p11` / `p12`），以便在启动失败时读取 `GK3LOG.BIN` 日志和回退。

如果已经能进桌面，更新驱动通常不需要重做 `Shared.raw`。保留原来的 `layout.json`、设备身份和独立恢复入口，从第 3 节重新生成有改动的组件。日用参数、M9 和带音视频的内置启动项有不同的构建要求，先按下表选一条路径。

| 目标 | 构建和安装 |
| --- | --- |
| 内置盘基础桌面 | 按第 1–4 节构建 M8b，按实际需要选登录键盘与桌面配置。 |
| M9、DPU 旋转、硬解 | 按第 3 节选择 M9，按[视频指南](board/gaokun3/VIDEO.md)安装固件并选择 VT 启动参数。 |
| 内置双扬声器与硬解共存 | 参考[完整外放步骤](board/gaokun3/AUDIO.md)。使用专用 EFI 应用、RW2、输出插件和 M9 视频配置。 |
| 外置盘试启动 | 使用[外置盘指南](docs/USB-TRIAL-BOOT.md)中的专用加载器及配置文件，保持内置菜单不变。 |

## 1. 宿主机环境与前置材料

### 宿主机依赖

- **macOS 宿主机**（推荐 Apple Silicon，安装**完整版 Xcode** 并确认 `xcode-select -p` 指向 `/Applications/Xcode.app/Contents/Developer`，仅装 Command Line Tools 时参照第 6 节补齐 XNU 编译所需的 `iig` 与 `migcom`）：用于构建 `arm64e` 内核、NativeMetal A690 GPU 插件及制作共享 APFS 容器。
  ```bash
  brew install llvm dtc meson ninja
  ```
- **Python ≥ 3.11**（使用标准库 `tomllib`）与 `git`；首次执行 `make fetch`、`make mesa`、Rust Cargo 构建和 `unixnu ipsw fetch` 需要访问 GitHub / crates.io / Apple CDN。
- **Rust 工具链（必须包含 `rust-src`）**：插件与内核构建脚本把 `RUSTUP_HOME` 固定为仓库内 `.build/rustup`，并指定 `1.98.0`。可用任意已安装的 rustup 把工具链装到该目录：
  ```bash
  export RUSTUP_HOME="$PWD/.build/rustup"
  rustup toolchain install 1.98.0 --component rust-src
  export CARGO_NET_OFFLINE=false   # 首次拉取 crates；也可提前准备离线 cargo 缓存
  ```
  脚本**不会**自动补装 `rust-src`；缺少它时上游 `build-native-metal-plugin.py` 的 host 检查会报 `Host environment check failed: rust_src`。若 `.build/rustup` 为空，请先按上面的命令装入 `1.98.0` 与 `rust-src`。
- **Linux / macOS 均可独立构建 `Gaokun3SlBounce.efi`**：仅需 `clang` 与 `lld-link`（无 EDK2 / `gnu-efi` 依赖）。

### 下载并校验 Apple 26C62 IPSW

所有 Apple 官方载荷均记录在 `pins/apple.lock.toml`，由用户直接从 Apple CDN 下载：

- 文件名：`UniversalMac_27.3_26C62_Restore.ipsw`
- 大小：`25,967,679,363` 字节
- SHA-256：`4a7db30fe135832b8955753c21722894324640f6cf772a5cb7522cda31d9cb87`
- 下载地址：`https://updates.cdn-apple.com/2026FallFCS/4686dae0-e307-41d0-91de-505318423d84/UniversalMac_27.3_26C62_Restore.ipsw`

建议放到 `.build/ipsw/UniversalMac_27.3_26C62_Restore.ipsw`（或在构建时通过 `UNIXNU_IPSW` 指定路径），并用 `shasum -a 256` 校验整包哈希。

### 获取 `tcblaunch.exe`（必须使用老旧版本）

`Gaokun3SlBounce.efi` 依赖 Qualcomm Secure Launch SMC 跳板从 EL1 切入 EL2，**必须使用老旧版本的 `tcblaunch.exe`**（新版 Windows 11 ARM64 自带的 `tcblaunch.exe` 可能已不再兼容 EL2 跳板）。

推荐直接下载社区验证过的旧版文件：

- `https://github.com/gaokun3/packages/blob/main/platform/el2/tcblaunch.exe`

下载后放到平板 macOS EFI 分区（`p5`）的根目录 `\tcblaunch.exe` 或 `\EFI\UniXNU\tcblaunch.exe`。

### 硬件固件

仓库 [firmware/](firmware/README.md) 包含 GPU、Wi-Fi 和 Iris 视频固件。自动硬解需要把 `qcvss8280.mbn` 放进目标系统的 Data 卷。内置外放另需自行提供 `qcadsp8280.mbn`，它由 `tools/build_adsp_efi.py` 打包进本地 EFI 应用。两个固件用途不同。

## 2. 拉取上游源码并制作共享 APFS 容器

### 拉取锁定的公开上游仓库

```bash
make fetch
# 或先预览锁定列表：
python3 tools/fetch.py --dry-run
```

所有上游仓库会按 `pins/sources.lock.toml` 检出到 `.build/upstream/`（参考与 NativeMetal 上游，可通过 `GK3_UPSTREAM_DIR` 覆盖）和 `.build/src/`（内核与驱动补丁基线）。`UniXNU/NativeMetal` 需要读取历史提交（如 `f99ddcd` 的 M7 panel-pacing 源码），`tools/fetch.py` 会为它拉取完整历史；其余仓库为浅克隆。

上游提交由锁文件决定。检查上游进展时可单独 fetch，修改构建版本前要验证所用补丁和接口。

### 规划平板分区布局

当前 `26C62` 采用**单容器共享 APFS** 布局（不再拆分为独立的 OS / SystemOS / AppOS / Data 分区）：

| 分区 | 建议大小 | 用途 |
| :--- | :--- | :--- |
| `p1`–`p4` | 原位不动 | Windows 11 ARM64 |
| `p11` / `p12` | 原位不动 | Ubuntu EFI 与救援系统 |
| `p5`（`MAC27EFI`） | `1 GiB`（FAT32） | 独立 macOS EFI 引导分区与 `GK3LOG.BIN` 持久日志 |
| `p6`（`macOS`） | 与镜像等大，例如 64 GiB | 单 APFS 容器，共享 `System`、`Data`、`AppOS`、`SystemOS` 四个卷 |

### 在 Mac 上按 GiB 生成镜像

准备好第 1 节的 IPSW 并完成 `make fetch` 后，在仓库根目录运行以下命令即可生成 **64 GiB** 的四卷共享镜像。只需把 `64` 换成所需的整数 GiB 数，最小 22，默认 36。

```bash
python3 tools/make_shared_apfs.py --gib 64
```

直接写入内置分区时，生成前把目标 `macOS` 分区的 PARTUUID 赋给 `STORE_GUID`，在命令末尾追加 `--store-guid "$STORE_GUID"`。分区应与镜像等大。输出在 `.build/26C62/` 下，包含 `Shared.raw` 和 `layout.json`。生成成功后直接进入第 3 节。参见[镜像生成速查](tools/SHARED_APFS.md)。

<details>
<summary>手工制作流程与布局字段（使用生成工具时可跳过）</summary>

1. **解包 IPSW**：使用 `.build/upstream/UniXNU-latest` 的 `Ipsw` 工具按 `pins/apple.lock.toml` 提取 `kernelcache.release.mac17j`（解压后 SHA-256 应为 `7e467fe71f477b9ccdb9aa6381f0531cf604d407d7df9cbdf69d4e95937b109e`）、DeviceTree、三份 trustcache、root hash 及三个明文镜像：
   - OS：`141-78788-086.dmg.aea`（明文 `14,384,365,568` B / `3,511,808` 个 4 KiB 块）
   - SystemOS：`141-78703-088.dmg.aea`（明文 `2,929,721,344` B / `715,264` 个 4 KiB 块）
   - AppOS：`141-78526-089.dmg`（明文 `54,525,952` B / `13,312` 个 4 KiB 块）
2. **生成干净 Data 种子**：运行 `UniXNU` 的 `make-macos-data-seed.py`（加 `--skip-setup --interactive-user` 和板级 Data UUID）创建初始 `Data.raw`，确认 UID 501 属于 `admin`/`staff` 且 `/private/etc/sudoers` 权限为 `0440`。
3. **合并为单容器镜像 `Shared.raw`**：
   - 将 OS 明文 DMG 复制为 `.build/26C62/Shared.raw` 并稀疏扩展到平板 `p6` 的精确字节数。
   - 使用 `.build/upstream/onepluspad-2pro-macos/image/apfs-tools/scripts/apfs-add-volumes.py` 将 `Data.raw` 以 `D` 角色加入并与 `S` 卷成组。
   - 用 `hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount` 挂接 `Shared.raw`，先建好两个无配额暂存卷并分别放入 `AppOS`、`SystemOS` 镜像。两个暂存卷均卸载后，依次用 `apfs_invert` 转换。
   - 运行 `fsck_apfs -n` 确认容器与四卷健康、两倒置卷通过 `apfs_checkseal`，并将实际生成的 `os` / `data` / `app` / `systemos` / `container` UUID 与字节数写入 `.build/26C62/layout.json`。

> **`layout.json`（构建的单一布局来源）：** `tools/_lib/release_apfs.py` 现在从 `.build/26C62/layout.json` 读取（也可用环境变量 `GK3_APFS_LAYOUT` 指向另一份），不再把作者卷 UUID/容量写死。它据此生成 release profile 的 volume UUID、`XNU_OWNER_DATA_VOLUME_UUID`、`System.vroot` 卷 ID 与 `data_sectors`，并把 `store_guid` 编入 `GkImages::storeGuid` 供 `GaokunNvmeGpt.h` 匹配 GPT 的 p6 分区项。字段（必须与你的实际容器一致）：
>
> - `os`、`data`、`app`、`systemos`、`container`：实际生成后的 APFS 卷 UUID 与容器 UUID（UUID 字符串；读取时会规范为大写）。
> - `bytes`：实际 `Shared.raw` / p6 的字节数（正整数且为 4096 的倍数；p6 按 512 字节扇区对齐）。
> - `store_guid`：**第三方容器必须提供**，是你平板 `p6` 的 GPT 分区 PARTUUID（例：`lsblk -ndo PARTUUID /dev/nvme0n1p6` 或对应 GPT 导出）。作者原始布局没有该字段时保留历史值 `BC7F75C9-4409-4704-829E-A929708BF65C` 作为兼容；其他 UUID/容量布局缺少 `store_guid` 会在构建 `System.vroot` 时明确拒绝，避免生成启动后找不到自身 p6 的内核。
>
</details>

每次重新生成镜像，都要用配套的 `layout.json` 重新生成 `System.vroot`、内核和 ADT。生成命令只在 Mac 上创建文件。首次安装还需在救援环境中核对目标分区并写入 `Shared.raw`，另按第 4 节导出配套 ESP。

## 3. 构建 EFI、GPU 插件与内核启动包

在仓库根目录指定 IPSW 路径并按以下顺序构建（默认即目标 `26C62` 并启用 NativeMetal A690 插件）：

```bash
export UNIXNU_IPSW="$PWD/.build/ipsw/UniversalMac_27.3_26C62_Restore.ipsw"
# Rust 工具链与 rust-src 见第 1 节（RUSTUP_HOME 指向 $PWD/.build/rustup）

# 1. 仅当需要构建新的华为引导组合时执行。已有可用引导可跳过。
make efi-pair

# 2. 首次构建一次 Mesa 编译器归档（精确锁定提交 85fda3b3…，上游脚本自动拉取/打补丁/编译到 .build/upstream/UniXNU-latest/{build,.cache}，
#    并在 .build/build/mesa-tu、.build/build/mesa-tu-macos27、.build/.cache/mesa-work 建立软链；已存在时增量，几秒完成）
make mesa

# 3. 生成内核需要的 A690 旋转/UBWC4 shader 与 arm64e 编码器（输出在 .build/native/rotate*，由 nm_kernel.py 校验固定 SHA-256）
make local-nm-rotate

# 4. 构建 NativeMetal A690 GPU 插件（默认 M8b：--ws-tiles --ws-capture-fix，成功后发布到 .build/nm_a690_plugin/）
make plugin

# 5. 构建 ath11k Wi-Fi 核心（首次自动拉取依赖）、XNU 26C62 内核、ADT、trustcache 与启动包
make kernel
```

**首次构建必需的网络资源**：`make mesa` 会由上游 UniXNU 脚本下载 Mesa 源与 Python 构建依赖（meson/mako 等进入 `.build/upstream/UniXNU-latest/.cache/mesa-venv`）；`make plugin` 会由 Cargo 拉取 NativeMetal 依赖的 crates（首次需要 crates.io 访问，设 `CARGO_NET_OFFLINE=false`；仓库不再强制离线，联网后可保留本地 cargo 缓存供后续离线构建）。`make kernel` 首次会通过 `unixnu ipsw fetch` 从 Apple CDN 解包 IPSW（需磁盘约 60 GiB+）。请先构建选定版本的插件，再打包匹配的内核。

### 构建 M9 `gkh=8`（GMEM binning + 私有 UBWC4）插件

第 3 节前面的 `make plugin` 和 `make kernel` 构建基础版。选择 M9 时，完成 Mesa 和旋转着色器构建后，改用下面的命令。每次使用新的工作目录，后续打包保持同一个 `GK3_NM_BUNDLE_DIR`。

```bash
python3 tools/fetch.py --video-planes
export GK3_NM_BUNDLE_DIR="$PWD/.build/nm_a690_plugin/m9-$(date +%Y%m%d-%H%M%S)"
python3 tools/build_plugin.py --ws-gmem --ws-capture-fix --sync-video-planes \
    --work-dir "$GK3_NM_BUNDLE_DIR"
python3 tools/build_kernel.py --iris-vt
```

这套配置启用 M9 和视频表面复用修复。只做 M9 图形时可省略 `--iris-vt`。修改 `build_pm4_a690.py` 后必须重编插件，例如 #27 的稀疏绘制和 #30 的密集绘制策略。请将插件、内核、GPU addon 和 trustcache 当作一套，导出时明确选择第 4 节对应的启动参数。

如果只需要重编内核（跳过 `ath11k`）或只重新校验打包当前候选：

```bash
python3 tools/build_kernel.py --skip-wifi --iris-vt  # 复用 Wi-Fi，保留硬解
python3 tools/build_kernel.py --package-only         # 只校验并打包已有候选
```

**已知前置（从干净 clone 必读）**：`make kernel` 的 `rebuild.configure()` 还会读取 `.build/26C62/layout.json`（共享 APFS 卷 UUID 与容量，见第 2 节）并校验三个 trustcache/解压内核缓存；只提供 IPSW 文件路径并不会自动生成 `layout.json` 与 `Shared.raw`。首次构建请先按第 2 节运行 [`tools/make_shared_apfs.py`](tools/SHARED_APFS.md)。

### 组装 `p5`（`MAC27EFI`）目录

引导组合和内核包分开构建。下图是普通内置盘导出结构。使用扬声器选项时，内核包改名为 `kernel-rw2.macho*`，同目录会多出 `AdspTrial.efi`。

```text
MAC27EFI (p5)
├── tcblaunch.exe                          # 旧版 tcblaunch.exe（见第 1 节下载链接）
├── GK3LOG.BIN                             # 预分配持久内核日志（4 MiB）
├── loader/entries/gaokun3-unixnu.conf     # Visor 菜单项，指向 /EFI/BOOT/BOOTAA64.EFI
└── EFI/
    ├── BOOT/BOOTAA64.EFI                  # UniXNU AArch64 启动入口
    └── UniXNU/
        ├── unixnu.toml                    # 驱动加载顺序：Gaokun3SlBounce.efi -> DarwinBoot.efi
        ├── Drivers/
        │   ├── Gaokun3SlBounce.efi        # 与 DarwinBoot 配套
        │   └── DarwinBoot.efi             # UniXNU 产出
        └── Payloads/
            ├── kernel-d31.macho           # make kernel 产出（支持 d31 / d32 双槽切换）
            ├── kernel-d31.macho.adt
            ├── kernel-d31.macho.vroot
            ├── kernel-d31.macho.trustcache
            └── kernel-d31.macho.gpuaddon
```

### 按 BIOS 批次保留可回退的引导组合

已经能启动的设备可以保留原有引导。PR #14 作者报告华为 GK-W7X BIOS 9.01 可启动，其他批次仍需验证。只更新内核时无需更换这三个 EFI 文件，也不会更新主板 BIOS。

需要测试该组合时，在 macOS 构建机上安装 LLVM、LLD、NASM 和构建依赖，运行 `make efi-pair`。它复用 UniXNU 的构建脚本和 [LordCasser/DarwinBoot 的交接实现](https://github.com/LordCasser/DarwinBoot/commit/ff0b3391002824eb2b334d9f3613ee1bd848ab25)。源码版本锁在 `pins/sources.lock.toml`，产物和校验清单位于 `.build/efi/pair/`。只运行 `make slbounce` 不会生成配套加载器。

先在独立可恢复的启动介质上验证冷启动、重启和回退。内核菜单里的另一个启动项共用同一套 EFI，无法恢复发生在加载内核之前的故障。详见[引导组合说明](efi/slbounce/README.md)。

## 4. 部署到平板、启动参数与在线更新

### 通用 FAT32 ESP 导出（首次部署 / 任意分区布局，推荐）

`tools/deploy.py` 与 `device_install.py` 的在线控制保留了作者本机的 GPT 几何、分区 PARTUUID 与历史内核哈希表，**不能直接用于第三方的平板**。首次部署或任意 FAT32 ESP（`p5 / MAC27EFI`）请使用只生成目录树、不访问任何设备的 `tools/esp_export.py`：

```bash
python3 tools/esp_export.py \
  --output .build/esp-export \
  --efi-dir .build/efi/pair \
  --tcblaunch /path/to/legacy/tcblaunch.exe \
  --esp-partuuid "$ESP_PARTUUID"
# 可选：--boot-args "gk3=1 ..." 用 device_package.menu() 重新生成 unixnu.toml
```

上例的 `ESP_PARTUUID` 是目标 EFI 分区的 GPT 标识。若不生成持久日志，可省去该参数。专用 MAC27EFI 镜像工具与内核日志写入器仍要求项目指定的分区标识和几何。使用原有启动服务驱动时，可用 `--loader`、`--darwinboot`、`--slbounce` 显式指定同一套已验证文件，不能与 `--efi-dir` 混用。

导出工具按最终菜单选择 `WIFI_FW/` 中的固件。`gaokun-wifi=5` 或 `6` 使用四个 WCN6855 文件，`4` 只使用 `amss.bin`，关闭 Wi-Fi 时无需固件。默认读取仓库 `firmware/wcn6855/`，可用 `--wifi-fw <目录>` 指定相同版本的文件。写出前检查 SHA-256，排除个人联网配置 `GK3JOIN.BIN`。

普通内置导出目录包含 `EFI/BOOT/BOOTAA64.EFI`、`EFI/UniXNU/Drivers/{Gaokun3SlBounce,DarwinBoot}.efi`、`EFI/UniXNU/Payloads/kernel-d31.macho*`（由 `tools/build_kernel.py` 的候选打包产出复制）、单条目 `unixnu.toml`、Visor 菜单项 `loader/entries/gaokun3-unixnu.conf`、`tcblaunch.exe`、可选的 4 MiB `GK3LOG.BIN`（`--esp-partuuid` 写入你的分区 UUID）与 `SHA256SUMS`。导出器只生成本地文件。平板还需要第 2 节的系统卷。

首次部署到空白专用 ESP 时，核对挂载点后复制导出目录的内容，在目标卷根目录执行 `sha256sum -c SHA256SUMS`（macOS 用 `shasum -a 256 -c SHA256SUMS`）。更新已有 ESP 时先备份，逐项核对同名文件，特别是默认加载器、菜单和日志。仅替换本次更新所需文件并回读校验，保留其他系统的引导文件和独立恢复槽。

导出时传入完整的板级参数。已有可用输入设备的内置桌面可直接读取[仓库日用参数](board/gaokun3/configs/rework-daily.args)。下面示范带视频和双扬声器的版本，需提前按板级指南构建 ADSP 应用、HAL 和带 `--iris-vt` 的内核。普通 M9 配置可以去掉音视频选项。

```bash
flags="$(sed 's/gkh=7/gkh=8/g' board/gaokun3/configs/rework-daily.args) gk-dpu-rot=1 gk-vfw=1 gk-vt=1"
python3 tools/esp_export.py --efi-dir .build/efi/pair --tcblaunch /path/to/legacy/tcblaunch.exe \
    --speaker-efi .build/efi/adsp/AdspTrial.efi \
    --boot-args "$flags" --output .build/esp-media
```

如需[板载麦克风](board/gaokun3/AUDIO.md#内置麦克风)，在上面的导出命令中增加 `--microphone`，单独构建并安装 `GaokunMic.driver`。

导出器会给扬声器入口加入 `gk-spk=1`。固件交接标志 `gk-adsp-pre` 由 EFI 应用生成。普通入口和 USB 专用入口均不手填该标志。

日用参数不包含登录屏幕键盘。如果首装依赖屏幕键盘，请按下面的完整示例生成登录配置，检查匹配的 OSK、Wi-Fi 和信任缓存。不要把两个配置的同名参数拼接在一起。

```text
gk3=1 gaokun-bl=1 gaokun-ec=1 gaokun-buttons=1 ca-triple-buffer=1 ca-free-wakeup=1 gaokun-pmap-slice=1 gaokun-osk=1 gaokun-osk-lock=1 gaokun-osk-login=1 gaokun-wifi=5 gkp=1 gk8=2 gw=1 gaokun-ec-info=1 gk-pair=9 gkh=7 gkl=1
```

- **M9（`gkh=8`）**：使用同一行但把 `gkh=7` 替换为 `gkh=8`（`gkl=1` 必须保留）；且打包内核时必须通过 `GK3_NM_BUNDLE_DIR` 指向按上节构建的 M9 插件。
- **M9 全分辨率 UBWC 扫描输出**：在上面的 M9 参数末尾追加 `gk-ubwc-scan=1 gpu-ttbr=2`。前者让 A690 将 2560×1600 的半浮点合成结果旋转到 1600×2560 的 UBWC4 双缓冲，后者启用进程独立页表和硬件页表切换。启动后用 `sysctl kern.gaokun_pace kern.gaokun_cadence kern.gaokun_hz hw.unixnu_panel_hz` 检查。动画期间 `ubwc=1`、`uflips` 持续增加、`uerr=0` 表示双路显示控制器正在确认翻页。两次 `uflips` 之差除以采样秒数得到全屏翻页率，单个应用的帧率还需单独测量。
- **可选的 DPU 旋转**。在上述 `gkh=8 gkl=1 gk-ubwc-scan=1 gpu-ttbr=2` 配置末尾追加 `gk-dpu-rot=1`，重新打包并启动。A690 将半浮点画面直接转换为横向 2560×1600 的 XBGR8888 UBWC4，两路 VIG 各读取 2560×800 并顺时针旋转。检查 `kern.gaokun_pace` 中的 `ubwc=1 drot=1`、`uerr=0` 和持续增加的 `uflips`。在 60 Hz 和 120 Hz 下分别查看实屏，确认字形方向正确、画面中线两侧连续。去掉 `gk-dpu-rot=1` 并重启即可使用原来的 A690 旋转路径（`drot=0`）。
- M9 插件也支持保留 `gkh=7` 的 SYSMEM 渲染和全分辨率 UBWC 双缓冲。120 Hz 下，后续提交最多为同步旋转等 6 ms。显式选择 `gkh=8` 后，兼容的任务可使用 GMEM，捕获的 UBWC 帧可在同一条 CP 队列预留一次旋转，等待上限为 32 ms。超时不会被当成 GPU 完成。
- 若需要键盘盖与实时调频共用，在上述 8 核配置上使用 `gk-ubwc-scan=1 gpu-ttbr=2 gaokun-cover=1 gk-live-cover=1`。保留 `gaokun-wifi=5 gkp=1 gk-pair=9 gkl=1`，不要叠加 USB 或蓝牙探测。切换配置时只替换当前启动项。
- **7 核回退**：`--boot-args gk8=0`（`menu()` 保留模板的 `cpus=7` 并生成不含 `gk8`/`gkfq` 的参数；手工编辑 `unixnu.toml` 时等价的设备端写法是 `gk8=0 cpus=7`）。
- **外置 USB-C 试启动**已用同一份 64 GiB 镜像从左右两个接口分别启动，两次都成功连接 Wi-Fi。用 `python3 tools/build_efi.py --usb` 构建外置引导器，把 `Shared.raw` 放在外置 exFAT 根目录。内外盘共存时仅在外置 EFI 使用 `gaokun-usb-store=2`，内置菜单保持原样。详见[制作及验证步骤](docs/USB-TRIAL-BOOT.md)。

### 作者环境专用的在线更新命令（仅历史发行版 / 维护者）

以下命令仅适用于与历史安装包完全匹配的设备。`device_install.py` 会检查 GPT 分区号、标识、大小、APFS 卷和候选摘要。其他布局请用上一节的 `esp_export.py`。这里的 `UBUNTU_IP` 和 `MACOS_IP` 分别填写平板在两个系统下的地址。

平板进入 Ubuntu 并联网后先预检。未设置 `GK3_UBUNTU_PASS` 时，按提示输入 sudo 密码。

```bash
# 先只读检查 p5 状态
python3 tools/deploy.py "$UBUNTU_IP" preflight

# 部署当前候选内核与启动包（首次加 --visor 生成 Visor 菜单项）
make deploy IP="$UBUNTU_IP"

# 只读回查启动清单中各文件的 SHA-256
make verify IP="$UBUNTU_IP"
```

### 常用 `boot-args` 开关速查

完整菜单由打包脚本自动生成，日常 `26C62` 桌面常用的板级开关如下（不要用单行覆盖整条 `unixnu.toml` 参数）：

| 开关 | 作用 |
| :--- | :--- |
| `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1` | 启用触摸屏、EC 电量与物理按键 |
| `gaokun-wifi=5` | 启用 WCN6855 `ath11k` Wi-Fi 与系统 Wi-Fi 菜单 |
| `gaokun-osk=1 gaokun-osk-lock=1 gaokun-osk-login=1` | 需要时在登录和锁屏窗口启用系统辅助屏幕键盘 |
| `gaokun-touch-spi=1 gaokun-touch-geni=1` | 启用 HX83121A 硬件 SPI6，`gk3=1` 已在[板级配置](board/gaokun3/native/GaokunProfile.def)提供默认值 |
| `gaokun-esp-rw=1` | 允许在 macOS 内通过 FSKit 挂载读写 `p5`（用于在线更新） |
| `gaokun-bl=1 gaokun-ec-info=1` | 启用双路 DSI 背光调节（下限 82）与电池充放电时间估算 |
| `gkh=8 gkl=1 gk-ubwc-scan=1 gpu-ttbr=2 gk-dpu-rot=1` | M9 桌面启用双 VIG 硬件旋转和独立 GPU 页表，须配套插件。 |
| `gk-vfw=1 gk-vt=1` | 独立固件域与硬件视频解码自动注册。 |
| `gk-spk=1` | 由 `--speaker-efi` 生成，只在完成 ADSP 预加载的入口启用扬声器。 |
| `gk-mic=1` | 由 `--microphone` 在内置扬声器入口生成。开机只注册输入设备，按 CoreAudio 请求采集。 |
| `gk-ssmask=0` | 关闭 USB-C 高速模式。内置盘日用配置 `gk3=1` 默认尝试左侧 C0 SuperSpeed，右侧 C1 仍走固件 USB 2.0 路径。详见[接口与回退](docs/USB-TRIAL-BOOT.md#内置启动时的高速模式)。 |
| `gk8=0 cpus=7` | 回退到 7 核兼容模式（默认已启用全部 8 核 `gk8=2 cpus=8`） |

### 在 macOS 内直接在线更新（FSKit，仅作者布局）

当系统已带 `gaokun-esp-rw=1` 启动并开启 SSH，且你已在 `.build/ssh/gaokun-macos-known_hosts` 固定了平板 macOS 的 SSH 主机公钥后，可以在 macOS 运行期间完成 `p5` 测试与双槽热更新（不会自动重启）；同样只适用于上述固定 GPT/PARTUUID 布局：

```bash
python3 tools/deploy.py "$MACOS_IP" mac-esp-test
python3 tools/deploy.py "$MACOS_IP" mac-update
```

## 5. 首启验收、运行时调节与救援

### 首启进桌面后验收

通过平板终端或 SSH 逐项核对：

```bash
# CPU 型号与核心数（默认 8 核）
sysctl machdep.cpu.brand_string hw.physicalcpu hw.logicalcpu

# Wi-Fi 与 Darwin 26 pipe2 / TLS 联网
/usr/bin/curl -q -fsS --max-time 10 -o /dev/null -w "%{http_code}\n" https://www.apple.com/library/test/success.html

# 硬件 SPI6 触摸计数（确认 GENI-SPI 且 Scans 随触摸增长）
ioreg -r -c GaokunTouch -l -w0 | grep '"GaokunTouch'

# EC 电池状态与剩余时间估算
pmset -g batt
ioreg -rc GaokunBattery -l | grep -E 'TimeRemaining|TimeToEmpty|TimeToFull|GaokunBattery'

# 背光调节（范围 0–100，硬件控制值 82–4095）
sudo sysctl -w kern.gaokun_bright=30

# 在系统设置的显示器页面切换刷新率，进入桌面后检查面板和扫出数据
sysctl kern.gaokun_hz kern.gaokun_pace

# 启用相应媒体功能时再执行
sysctl kern.gaokun_vt_boot kern.gaokun_vt_info
sysctl kern.gaokun_adsp_info
ioreg -r -c GaokunAudio -w0
```

完整桌面检查 `ubwc=1 drot=1 uerr=0`。刷新率、成功翻页和应用产生的不同画面分别统计。自动硬解应有 `kern.gaokun_vt_boot=2` 和 `up=1 mask=7`。外放应列出 Gaokun3 Speakers。按[视频](board/gaokun3/VIDEO.md)和[音频](board/gaokun3/AUDIO.md)的步骤独立验证。

### 启动失败时的救援与日志解码

1. 进入独立恢复系统，按分区标识、大小与卷标识别实际 ESP。保留原系统和当前日志。
2. 从 Mac 拉取并自动解码 `p5` 上的 `GK3LOG.BIN`（输出到 `.build/journal/`，含 panic 调用栈符号化与 GPU/Wi-Fi/触摸状态汇总）：
   ```bash
   make logs IP="$UBUNTU_IP"
   ```
3. 首先恢复上一次已验证的菜单和匹配的完整启动包，再回读核对摘要。旧版双槽安装器的 `update` 只适用于对应的历史布局。若故障发生在加载内核之前，使用独立的恢复介质还原匹配的 EFI 组合。日常只展示一个已验证启动项，临时对照测试结束后收回多余入口，保留恢复文件。

## 6. 免完整 Xcode 的纯 Command Line Tools / 平板本机自举构建

如果没有 Apple Silicon Mac 或完整版 Xcode，也可以直接在一台已启动 macOS 27.3（`26C62`）的 MateBook E Go（或仅安装 Apple Command Line Tools 27.3 的 ARM64 macOS 宿主机）上完成内核与 `NativeMetal` 插件的原生构建（实测在 E Go 本机 8 核下完整 XNU 编译约 4 分钟、增量重编约 2 分钟）：

1. **安装 Command Line Tools 27.3 与 Homebrew 依赖**：
   ```bash
   brew install llvm lld dtc meson ninja bison glslang cmake rustup mtools
   ```
2. **补齐 CLT 缺失的两个内核工具（`migcom` 与 `iig`）**：
   - CLT 27.3 已自带 `migcom` 位于 `/Library/Developer/CommandLineTools/usr/libexec/migcom`，软链到 `/Library/Developer/CommandLineTools/usr/bin/migcom` 即可被 `xcrun -find migcom` 发现。
   - 按 `.build/src/UniXNU/scripts/linux/setup-toolchain.py` 中的 `iig()` 步骤，从 `Nyktis/iig-port` 配合 Homebrew `llvm` 的 `libclang.dylib` 编译单文件 `iig` 并放入 `/Library/Developer/CommandLineTools/usr/bin/iig`。
3. **通过 `UniXNU` 内置工具链环境变量免 Xcode 构建**：
   - 建立独立工具目录（如 `.build/clt-tools/{bin,lib}`）：`bin/` 软链 CLT `usr/bin/*` 与 `ld-classic -> ld`（**不要**软链 CLT 自带的旧版 `python3`，确保优先使用 Homebrew Python ≥ 3.11），`lib/libclang.dylib` 指向 Homebrew `llvm/lib/libclang.dylib`。
   - 为单文件 `libfirehose_kernel` 放置轻量 `xcodebuild` 垫片，复用 `.build/src/UniXNU/scripts/build-firehose.sh` 中已有的免 Xcode `clang + libtool + unifdef` 分支（编译时补 `-I"$UNIXNU_LOCAL_SDK/usr/include"`），无需改动被 pin 的 `UniXNU` 源码树。
   - 导出后即可直接构建：
     ```bash
     export UNIXNU_KERNEL_SDK="/Library/Developer/CommandLineTools/SDKs/MacOSX27.3.sdk"
     export UNIXNU_KERNEL_TOOLS="$PWD/.build/clt-tools/bin"
     ```

### 多系统 `systemd-boot` 引导提示（规避 `EFI_OUT_OF_RESOURCES`）

若未采用 Visor 而使用 `systemd-boot` 并列引导 Windows / Android / macOS，直接由 `systemd-boot` chainload `EFI/BOOT/BOOTAA64.EFI`（UniXNU）可能因 `systemd-boot` 驻留高地址常规内存导致 `DarwinBoot.efi` 的 `AllocateSpan` 返回 `EFI_OUT_OF_RESOURCES`。建议在 `systemd-boot` 菜单项中改用一次性 UEFI `BootNext`（指向固件中 `MAC27EFI` 对应的 `BootXXXX` 启动项）加 `ResetSystem(EfiResetWarm)`，让固件以干净内存图直接进入 `UniXNU`，并在下次重启自动回到 `systemd-boot`。
