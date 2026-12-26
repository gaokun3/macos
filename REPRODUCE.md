# 从零复现指南（macOS 27.3 / 26C62）

本文面向首次接触本仓库的开发者，按顺序说明如何在华为 MateBook E Go（`gaokun3`，SC8280XP / Adreno 690 / WCN6855）上从公开源码与 Apple 官方 IPSW 完整构建并启动 macOS 27.3 正式版（`26C62`）。

> 建议保留平板上的 Windows 分区（`p1`–`p4`）以及一份可启动的 Ubuntu ARM64 救援系统（`p11` / `p12`），以便在启动失败时读取 `GK3LOG.BIN` 日志和回退。

## 1. 宿主机环境与前置材料

### 宿主机依赖

- **macOS 宿主机**（推荐 Apple Silicon，安装**完整版 Xcode** 并确认 `xcode-select -p` 指向 `/Applications/Xcode.app/Contents/Developer`，仅装 Command Line Tools 缺少 XNU 编译所需的 `iig` 与 `migcom`）：用于构建 `arm64e` 内核、NativeMetal A690 GPU 插件及制作共享 APFS 容器。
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

Adreno 690（`a660_gmu.bin`、`a660_sqe.fw`、`qcdxkmsuc8280.mbn`、`qcvss8280.mbn`）与 WCN6855 Wi-Fi（`wcn6855/{amss,board-2,m3,regdb}.bin`）固件已随仓库放在 `firmware/` 中，构建脚本会自动读取（可通过 `GK3_FIRMWARE_DIR` 覆盖）。详见 `firmware/README.md`。

## 2. 拉取上游源码并制作共享 APFS 容器

### 拉取锁定的公开上游仓库

```bash
make fetch
# 或先预览锁定列表：
python3 tools/fetch.py --dry-run
```

所有上游仓库会按 `pins/sources.lock.toml` 检出到 `.build/upstream/`（参考与 NativeMetal 上游，可通过 `GK3_UPSTREAM_DIR` 覆盖）和 `.build/src/`（内核与驱动补丁基线）。`UniXNU/NativeMetal` 需要读取历史提交（如 `f99ddcd` 的 M7 panel-pacing 源码），`tools/fetch.py` 会为它拉取完整历史；其余仓库为浅克隆。

> 本仓库的固件已放在 `firmware/`；不要修改或删除 `.build/` 之外的任何已检入文件。

### 规划平板分区布局

当前 `26C62` 采用**单容器共享 APFS** 布局（不再拆分为独立的 OS / SystemOS / AppOS / Data 分区）：

| 分区 | 建议大小 | 用途 |
| :--- | :--- | :--- |
| `p1`–`p4` | 原位不动 | Windows 11 ARM64 |
| `p11` / `p12` | 原位不动 | Ubuntu EFI 与救援系统 |
| `p5`（`MAC27EFI`） | `1 GiB`（FAT32） | 独立 macOS EFI 引导分区与 `GK3LOG.BIN` 持久日志 |
| `p6`（`macOS`） | 剩余空间（按 1 MiB 对齐，如 ~126 GiB） | 单 APFS 容器，共享 `System`、`Data`、`AppOS`、`SystemOS` 四个卷 |

### 在 Mac 本地生成 `Shared.raw` 与 `layout.json`

1. **解包 IPSW**：使用 `.build/upstream/UniXNU-latest` 的 `Ipsw` 工具按 `pins/apple.lock.toml` 提取 `kernelcache.release.mac17j`（解压后 SHA-256 应为 `7e467fe71f477b9ccdb9aa6381f0531cf604d407d7df9cbdf69d4e95937b109e`）、DeviceTree、三份 trustcache、root hash 及三个明文镜像：
   - OS：`141-78788-086.dmg.aea`（明文 `14,384,365,568` B / `3,511,808` 个 4 KiB 块）
   - SystemOS：`141-78703-088.dmg.aea`（明文 `2,929,721,344` B / `715,264` 个 4 KiB 块）
   - AppOS：`141-78526-089.dmg`（明文 `54,525,952` B / `13,312` 个 4 KiB 块）
2. **生成干净 Data 种子**：运行 `UniXNU` 的 `make-macos-data-seed.py`（加 `--skip-setup --interactive-user` 和板级 Data UUID）创建初始 `Data.raw`，确认 UID 501 属于 `admin`/`staff` 且 `/private/etc/sudoers` 权限为 `0440`。
3. **合并为单容器镜像 `Shared.raw`**：
   - 将 OS 明文 DMG 复制为 `.build/26C62/Shared.raw` 并稀疏扩展到平板 `p6` 的精确字节数。
   - 使用 `.build/upstream/onepluspad-2pro-macos/image/apfs-tools/apfs-add-volumes.py` 将 `Data.raw` 以 `D` 角色加入并与 `S` 卷成组。
   - 用 `hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount` 挂接 `Shared.raw`，通过 `diskutil apfs addVolume` 建两个无配额暂存卷，分别拷入 `AppOS` 和 `SystemOS` 明文 DMG 后卸载并用 `apfs_invert` 转换为倒置卷。
   - 运行 `fsck_apfs -n` 确认容器与四卷健康、两倒置卷通过 `apfs_checkseal`，并将实际生成的 `os` / `data` / `app` / `systemos` / `container` UUID 与字节数写入 `.build/26C62/layout.json`。
4. **写入平板 `p6`**：在 Ubuntu 救援环境下确认目标设备为 `p6`（切勿覆盖正在运行的 `p12`），将 `Shared.raw` 稀疏写入 `p6` 并回读验证 APFS 容器头。

> 每次重做 `Shared.raw` 或调整 `p6` 大小后，都必须重新生成 `System.vroot`、内核与 ADT，不可混用不同容器的写保护表。
>
> **`layout.json`（构建的单一布局来源）：** `tools/_lib/release_apfs.py` 现在从 `.build/26C62/layout.json` 读取（也可用环境变量 `GK3_APFS_LAYOUT` 指向另一份），不再把作者卷 UUID/容量写死。它据此生成 release profile 的 volume UUID、`XNU_OWNER_DATA_VOLUME_UUID`、`System.vroot` 卷 ID 与 `data_sectors`，并把 `store_guid` 编入 `GkImages::storeGuid` 供 `GaokunNvmeGpt.h` 匹配 GPT 的 p6 分区项。字段（必须与你的实际容器一致）：
>
> - `os`、`data`、`app`、`systemos`、`container`：实际生成后的 APFS 卷 UUID 与容器 UUID（UUID 字符串；读取时会规范为大写）。
> - `bytes`：实际 `Shared.raw` / p6 的字节数（正整数且为 4096 的倍数；p6 按 512 字节扇区对齐）。
> - `store_guid`：**第三方容器必须提供**，是你平板 `p6` 的 GPT 分区 PARTUUID（例：`lsblk -ndo PARTUUID /dev/nvme0n1p6` 或对应 GPT 导出）。作者原始布局没有该字段时保留历史值 `BC7F75C9-4409-4704-829E-A929708BF65C` 作为兼容；其他 UUID/容量布局缺少 `store_guid` 会在构建 `System.vroot` 时明确拒绝，避免生成启动后找不到自身 p6 的内核。
>
> 每次重做 `Shared.raw` 或调整 `p6` 大小/UUID 后，都要同步更新 `layout.json` 并重新生成 `System.vroot`、内核与 ADT。线上安装器 `tools/deploy.py` / `device_install.py` 仍保留作者历史 GPT/PARTUUID/扇区检查，**不是**通用第三方安装器；第三方请用第 4 节的 `tools/esp_export.py`。另外，仓库提供的是手工容器制作步骤（下方 1–4），仍未附带“Apple IPSW → Shared.raw/layout.json”的一键自动生成脚本；首次制作需要按步骤自己执行并验证。

## 3. 构建 EFI、GPU 插件与内核启动包

在仓库根目录指定 IPSW 路径并按以下顺序构建（默认即目标 `26C62` 并启用 NativeMetal A690 插件）：

```bash
export UNIXNU_IPSW="$PWD/.build/ipsw/UniversalMac_27.3_26C62_Restore.ipsw"
# Rust 工具链与 rust-src 见第 1 节（RUSTUP_HOME 指向 $PWD/.build/rustup）

# 1. 构建开源 EL1->EL2 跳板驱动（产出 .build/efi/slbounce/Gaokun3SlBounce.efi）
make slbounce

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

**首次构建必需的网络资源**：`make mesa` 会由上游 UniXNU 脚本下载 Mesa 源与 Python 构建依赖（meson/mako 等进入 `.build/upstream/UniXNU-latest/.cache/mesa-venv`）；`make plugin` 会由 Cargo 拉取 NativeMetal 依赖的 crates（首次需要 crates.io 访问，设 `CARGO_NET_OFFLINE=false`；仓库不再强制离线，联网后可保留本地 cargo 缓存供后续离线构建）。`make kernel` 首次会通过 `unixnu ipsw fetch` 从 Apple CDN 解包 IPSW（需磁盘约 60 GiB+）。**注意**：以上 `make plugin` 产出的 M8b 插件才可被后续 `make kernel` 打包；请先成功完成 `make plugin`。

### 构建 M9 `gkh=8`（GMEM binning + 私有 UBWC4）插件

M8b（默认，`gkh=7`）是已验证可回退的默认桌面；M9 是 opt-in 的新路径。M9 要求显式传入新的私有工作目录（脚本拒绝复用已存在的目录），并同时组合 capture-sync 豁免：

```bash
mkdir -p .build/m9
python3 tools/build_plugin.py --ws-gmem --ws-capture-fix --work-dir "$PWD/.build/m9/<任意新目录名>"
# 产物：<work-dir>/NativeAdrenoMetal.bundle 与 <work-dir>/bundle-receipt.json
# 带参数调用不会自动替换 .build/nm_a690_plugin；用环境变量让内核打包直接使用 M9 插件：
export GK3_NM_BUNDLE_DIR="$PWD/.build/<work-dir>"
python3 -B tools/build_kernel.py --skip-wifi
```

注意：`make kernel` 生成的默认 `unixnu.toml` 只有基线选项，并不包含 `gkh=7`/`gkh=8`/`gkl=1` 这组 A690 flow 开关（这些由在线安装器切换时追加）。所以使用 M9 插件打包后，还必须在导出/安装菜单时显式加入 M9 的完整 `--boot-args`（见第 4 节，其中 `gkh=8 gkl=1`），否则新插件不会按 M9 flow 激活。

M9 运行需要启动参数 `gkh=8 gkl=1`（`gkl=1` 为 WindowServer M7 live panel 策略；脚本在 M9`+`capture-fix 组合下会自动处理 capture 计数器声明）。若用仓库内的在线更新控制，`nm-gmem`/`nm-gmem-off` 从已验证的 `gkh=7` `#112061 / be303429` + capfix 插件基线切换；这些精确哈希锁只适用于本仓库历史发行版，**不是通用平板的部署路径**（见第 4 节）。

如果只需要重编内核（跳过 `ath11k`）或只重新校验打包当前候选：

```bash
python3 tools/build_kernel.py --skip-wifi
python3 tools/build_kernel.py --package-only
```

**已知前置（从干净 clone 必读）**：`make kernel` 的 `rebuild.configure()` 还会读取 `.build/26C62/layout.json`（共享 APFS 卷 UUID 与容量，见第 2 节）并校验三个 trustcache/解压内核缓存；只提供 IPSW 文件路径并不会自动生成 `layout.json` 与 `Shared.raw`。首次从零构建必须先按第 2 节手工生成这两个文件（目前仓库未附带自动生成脚本）。

### 组装 `p5`（`MAC27EFI`）目录

除本仓库产出的 `Gaokun3SlBounce.efi` 和内核启动包外，`EFI/BOOT/BOOTAA64.EFI` 与 `EFI/UniXNU/Drivers/DarwinBoot.efi` 由上游 `UniXNU`（`.build/upstream/UniXNU-latest`）构建。完整的 `p5` 引导目录结构如下：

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
        │   ├── Gaokun3SlBounce.efi        # make slbounce 产出
        │   └── DarwinBoot.efi             # UniXNU 产出
        └── Payloads/
            ├── kernel-d31.macho           # make kernel 产出（支持 d31 / d32 双槽切换）
            ├── kernel-d31.macho.adt
            ├── kernel-d31.macho.vroot
            ├── kernel-d31.macho.trustcache
            └── kernel-d31.macho.gpuaddon
```

### 从上游 UniXNU 构建 `BOOTAA64.EFI` 与 `DarwinBoot.efi`

`make fetch` 只取上游 `UniXNU` 的**浅克隆**（不含子模块）。下面两个 EFI 需在同一份已固定的上游源码 `.build/upstream/UniXNU-latest` 中构建：

```bash
brew install llvm lld dtc meson ninja
cd .build/upstream/UniXNU-latest

# 1. 取回加载器/DarwinBoot 所需子模块（GitHub 可访问）
git submodule update --init --recursive drivers/DarwinBoot drivers/GopFramebuffer

# 2. EDK2 基础树：package/build.sh 默认找 <UniXNU>/Mu_Basecore，build-darwinboot.sh 默认找 <UniXNU>/package/Mu_Basecore。
#    放在 package/Mu_Basecore 并显式 export，两个脚本都会使用它（要求 microsoft/mu_basecore release/202608）。
git clone --depth=1 --branch release/202608 https://github.com/microsoft/mu_basecore package/Mu_Basecore
export UNIXNU_EDK2="$PWD/package/Mu_Basecore"

# 3. 构建 UniXNU UEFI 加载器（脚本自动创建 .cache/toolchain 并使用 brew llvm/lld）
./scripts/build-unixnu.sh -b RELEASE
# 输出：Build/Out/AARCH64-RELEASE/UniXNU.efi（以及 UniXNUDxe.efi 等）-> 部署为 EFI/BOOT/BOOTAA64.EFI

# 4. 构建 DarwinBoot.efi（TARGET=DEBUG/CLANGPDB，OUTPUT_DIRECTORY=build/DarwinBoot）
./scripts/build-darwinboot.sh
# 输出：build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi -> 部署为 EFI/UniXNU/Drivers/DarwinBoot.efi
```

> 上述是上游脚本自带的构建入口；本仓库的 `tools/esp_export.py` 只是把这些预先构建好的 EFI 与内核包组装成一个目录。上游 EDK2 版本的固定/差异请以 `UniXNU-latest/package/build.sh` 与 `scripts/build-darwinboot.sh` 的错误提示为准。

## 4. 部署到平板、启动参数与在线更新

### 通用 FAT32 ESP 导出（首次部署 / 任意分区布局，推荐）

`tools/deploy.py` 与 `device_install.py` 的在线控制保留了作者本机的 GPT 几何、分区 PARTUUID 与历史内核哈希表，**不能直接用于第三方的平板**。首次部署或任意 FAT32 ESP（`p5 / MAC27EFI`）请使用只生成目录树、不访问任何设备的 `tools/esp_export.py`：

```bash
python3 tools/esp_export.py \
  --output .build/esp-export \
  --loader .build/upstream/UniXNU-latest/Build/Out/AARCH64-RELEASE/UniXNU.efi \
  --darwinboot .build/upstream/UniXNU-latest/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi \
  --slbounce .build/efi/slbounce/Gaokun3SlBounce.efi \
  --tcblaunch /path/to/legacy/tcblaunch.exe \
  --esp-partuuid <你的 p5 的 PARTUUID>
# 可选：--boot-args "gk3=1 ..." 用 device_package.menu() 重新生成 unixnu.toml
```

导出目录包含 `EFI/BOOT/BOOTAA64.EFI`、`EFI/UniXNU/Drivers/{Gaokun3SlBounce,DarwinBoot}.efi`、`EFI/UniXNU/Payloads/kernel-d31.macho*`（由 `tools/build_kernel.py` 的候选打包产出复制）、单条目 `unixnu.toml`、Visor 菜单项 `loader/entries/gaokun3-unixnu.conf`、`tcblaunch.exe`、可选的 4 MiB `GK3LOG.BIN`（`--esp-partuuid` 写入你的分区 UUID）与 `SHA256SUMS`。它**不**写入设备、不识别分区号、不修改 EFI 变量。之后用你自己的工具把目录内容复制到目标 ESP 根目录（例如在 Ubuntu 中挂载自己的 p5 后 `rsync -a --delete .build/esp-export/ /mnt/esptarget/`），并在 Visor 菜单中选择 `macOS 27.3 - UniXNU`。若目标机器尚未有共享 APFS 容器/系统卷，仅部署 EFI 还不能启动（见第 2 节）。

生成/重新生成 `unixnu.toml` 时可用 `--boot-args` 传入板级选项；必须像下面这样给出**完整展开**的板级集合（设备端习惯的简写 `gk3=1 gkp=1 gkh=8 gkl=1` 会被 `device_package.menu()` 拒绝为不完整，不能直接传给 `--boot-args`）。干净首装 8 核 M8 桌面（`gkh=7`）示例：

```text
gk3=1 gaokun-bl=1 gaokun-ec=1 gaokun-buttons=1 ca-triple-buffer=1 ca-free-wakeup=1 gaokun-pmap-slice=1 gaokun-osk=1 gaokun-osk-lock=1 gaokun-osk-login=1 gaokun-wifi=5 gkp=1 gk8=2 gw=1 gaokun-ec-info=1 gk-pair=9 gkh=7 gkl=1
```

- **M9（`gkh=8`）**：使用同一行但把 `gkh=7` 替换为 `gkh=8`（`gkl=1` 必须保留）；且打包内核时必须通过 `GK3_NM_BUNDLE_DIR` 指向按上节构建的 M9 插件。
- **7 核回退**：`--boot-args gk8=0`（`menu()` 保留模板的 `cpus=7` 并生成不含 `gk8`/`gkfq` 的参数；手工编辑 `unixnu.toml` 时等价的设备端写法是 `gk8=0 cpus=7`）。

### 作者环境专用的在线更新命令（仅历史发行版 / 维护者）

> **警告：** 以下命令只适用于已有与本仓库历史包完全匹配的平板（`device_install.py` 远程脚本固定检查 `/dev/nvme0n1p5`、PARTUUID `2064b796-031c-422d-bafc-a331e5832d5c`、卷标 `MAC27EFI`、起始扇区 `732555264`、大小 `2097152` 扇区，以及 `p6` 几何/APFS UUID）。第三方平板不要使用这些命令，改用上一节 `esp_export.py` 导出后自行复制。`mac-update` 还要求 `.build/ssh/gaokun-macos-known_hosts` 中已固定平板 macOS 的 SSH 主机公钥（通过 `ssh-keyscan` 生成并人工核对指纹）。

在作者布局的平板进入 Ubuntu（`p12`）并联网后，通过 `deploy.py` 或 `Makefile` 预检、写入并回读校验 `p5`（`GK3_UBUNTU_PASS` 可选，未设时会交互提示输入 sudo 密码）：

```bash
# 先只读检查 p5 状态
python3 tools/deploy.py --ip <UBUNTU_IP> preflight

# 部署当前候选内核与启动包（首次加 --visor 生成 Visor 菜单项）
make deploy IP=<UBUNTU_IP>

# 独立只读回读校验 9/9 SHA-256
make verify IP=<UBUNTU_IP>
```

### 常用 `boot-args` 开关速查

完整菜单由打包脚本自动生成，日常 `26C62` 桌面常用的板级开关如下（不要用单行覆盖整条 `unixnu.toml` 参数）：

| 开关 | 作用 |
| :--- | :--- |
| `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1` | 启用触摸屏、EC 电量与物理按键 |
| `gaokun-wifi=5` | 启用 WCN6855 `ath11k` Wi-Fi 与系统 Wi-Fi 菜单 |
| `gaokun-osk=1 gaokun-osk-lock=1 gaokun-osk-login=1` | 登录窗口与锁屏自动启用系统辅助屏幕键盘（干净首装必选） |
| `gaokun-touch-spi=1 gaokun-touch-geni=1` | 启用 `HX83121A` 硬件 GENI SPI6 触摸（不加则退回 I²C） |
| `gaokun-esp-rw=1` | 允许在 macOS 内通过 FSKit 挂载读写 `p5`（用于在线更新） |
| `gaokun-bl=1 gaokun-ec-info=1` | 启用双路 DSI 背光调节（下限 82）与电池充放电时间估算 |
| `gk8=0 cpus=7` | 回退到 7 核兼容模式（默认已启用全部 8 核 `gk8=2 cpus=8`） |

### 在 macOS 内直接在线更新（FSKit，仅作者布局）

当系统已带 `gaokun-esp-rw=1` 启动并开启 SSH，且你已在 `.build/ssh/gaokun-macos-known_hosts` 固定了平板 macOS 的 SSH 主机公钥后，可以在 macOS 运行期间完成 `p5` 测试与双槽热更新（不会自动重启）；同样只适用于上述固定 GPT/PARTUUID 布局：

```bash
python3 tools/deploy.py --ip <MACOS_IP> mac-esp-test
python3 tools/deploy.py --ip <MACOS_IP> mac-update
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

# 60 / 120 Hz 运行时刷新率切换（手指离开屏幕时执行，若异常切回 60）
sysctl kern.gaokun_hz
sudo sysctl -w kern.gaokun_hz=120
```

### 启动失败时的救援与日志解码

1. 重启后在 Visor 菜单手选 Ubuntu（`p12`）。
2. 从 Mac 拉取并自动解码 `p5` 上的 `GK3LOG.BIN`（输出到 `.build/journal/`，含 panic 调用栈符号化与 GPU/Wi-Fi/触摸状态汇总）：
   ```bash
   make logs IP=<UBUNTU_IP>
   ```
3. 如需回退，直接用 `python3 tools/deploy.py --ip <UBUNTU_IP> update` 切换回另一已验证的内核槽位（`d31` / `d32`），不要覆盖 `p12` Ubuntu 分区。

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
