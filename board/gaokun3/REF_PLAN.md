# Gaokun3 开源参考分析与分模块实现方案

日期：2026-12-19 · 适用目标：华为 MateBook E Go（SC8280XP / Adreno 690 / macOS 27.3 `26C5035r`）。
本文档面向协作 Agent，汇总已拉取到 `.local/refs/`（被 `.gitignore` 忽略，不影响 `.build/src/` 固定依赖）的参考仓库源码分析与可直接落地的实现蓝图。实施前请先阅读 `AGENTS.md` 与 `AGENT_BOARD.md`，认领任务与文件锁后再编辑代码。

---

## 0. 本地参考仓库索引（`.local/refs/`）

| 本地路径（`.local/refs/`） | HEAD / 日期 | 核心参考价值 |
| --- | --- | --- |
| `onepluspad-2pro-macos` | `43924be` (2026-12-19) | `v0.13.0`；同为 macOS 27.3，涵盖显示 fence 捕获、早回收闪屏修复、缓存维护裁剪、512 GiB GPU VA 分区、深度休眠/合盖与 Wi-Fi/音频 |
| `UniXNU-uke` | `84197ad` (2026-12-06) | `docs/GPU-IOS27.md`：IOKit 外层锁拆分（`map` 锁等待 P99 从 `17.2 ms` 降至 `1–2 µs`）、动态 OPP、fence IRQ 合并唤醒；另含 AudioReach 与 WCN6750 BT |
| `UniXNU-gts8wifi` | `61fc580` (2026-12-14) | **macOS 27.3 (`26C5035r`) 实机跑通 `ath11k` Wi-Fi**（`docs/macos-wifi.md`、`drivers/Ath11kWifi/`、`package/Gts8Wifi*.cpp`、`Gts8Ethernet.cpp`）及蓝牙/音频 |
| `WCN6855-macOS` | `3deef55` (2026-12-17) | 同款 **WCN6855 hw2.1（`17CB:1103`）** 硬件怪癖（单 MSI、`<4 GB` DP DMA 环持久化、1-credit WMI 共享、AID 掩码） |
| `QcomGeniSpi` | `d73c35b` (2026-12-19) | `GeniSpi.h` / `GeniSpi.c`：UniXNU 原生高通 GENI SPI **FIFO (PIO) 模式**主控驱动（支持 `allow_fifo_disabled=1`，无需 GPI DMA） |
| `EGoTouchRev-Linux` | `475a6db` (2026-04-08) | `touchscreen-hx83121a-dkms/`：本机 HX83121A SPI 原始帧协议与纯 C 无浮点无动态分配解算管线（`hx-algo.c`/`.h`） |
| `UniXNU-tb710fu` | `5a625d4` (2026-12-17) | `package/Tb710fuOtg/`：macOS 27 实机验证的 DWC3 + USB 3.0 + `AppleUSBXHCI` 虚表桥接 + UCSI 自动 Host/Device 切换 |
| `GopFramebuffer-latest` | `46de784` (2026-12-18) | 最新 `NativeScanReturn.h`、`NativeSnapshotPin.h`、`NativeLatchSchedule.h`、`NativeTimedPresent.h`、`NativeDpuBackend.h`、`NativeHalfCodes.h` |
| `UniXNU-sheng-latest` | `969ce47` (2026-12-19) | 最新 `16 KiB CPU / 4 KiB GPU` 默认配置、SM8550 DPU 9.0 后端、`WifiNet.cpp`、`WifiScanResult.h`（`26C5035r` 扫描布局）、`QcaBluetooth` |

---

## 1. 轨道 A：GPU 流畅度与显示优化（目标：全分辨率活跃拷屏 ≥30 次/秒）

> **协作进度**　A2b 已完成本地编译并释放锁。W1 只读探测已接入统一构建，W2 仅编译独立对象。实验默认关闭，实机状态与任务范围见[共享白板](../../AGENT_BOARD.md)。

### 1.1 IOKit 外层锁拆分（优先攻克 `#7829` 140.4 次/拷屏锁忙）
- **现状痛点**：`#7829` 活跃期单次拷屏 `fence` 等待 `42.67 ms`、`PROBE.lockBusy` 达 `140.415 次/拷屏`。`UniXNU-uke` 实测证实在同 client 外部调用持锁期间执行大块非连续 `BoAlloc` 页准备（`prepareSystem`）与阻塞 `WaitFence`，会直接卡死编码线程的 `map` 与显示查询。
- **参考来源**：`.local/refs/UniXNU-uke/docs/GPU-IOS27.md`（2026-11-04 锁范围修复、ready 门控、WaitFence 第二阶段及 `IONew` 零初始化回归记录）。
- **实现要点**：
  1. **门控与防早启回归**：增加全局 `ready` 原子标志（初始 `0`），仅在 `gpu/native/GaokunDesktop.cpp` 中 `published` 就绪后以 `__ATOMIC_RELEASE` 置 `1`；XNU 包装器与驱动两侧双重检查，防止早期启动阶段（挂载 SystemOS 前）误入新 IPC 路径。
  2. **锁外 BO 预准备**：将非连续 `BoAlloc` 尚未发布的页面 `prepareSystem` 移至 IOKit 映射互斥锁之外；进锁后复核 client `live` 状态、内存配额与请求参数再采用，若 `close` 抢先完成则拒绝并回收。
  3. **锁外非零 `WaitFence`**：非零超时的 `WaitFence` 在锁外执行原有等待/退休检查，锁内仅复核存活并返回结果；零超时轮询保留原路径；`IONew` 分配的上下文结构必须显式零初始化（避免 `UniXNU-uke` 踩过的未初始化导致回退锁内重复 prepare 的坑）。
  4. **独立开关与观测**：新增 `gaokun-gpu-preflight=1`（默认 0），在 `GaokunDesktop.cpp` 的 `gaokun_gpu_cost_sample()` 输出锁外命中数与 `PROBE.lockBusy` 对比；主机单测覆盖 `map`/`close` 并发与提前关闭回收。

### 1.2 显示 Fence 捕获时机与防早回收闪屏
- **现状痛点**：单缓冲 GOP 与显示查询锁竞争叠加，易产生额外一帧等待或动态壁纸背景黑闪。
- **参考来源**：
  - `.local/refs/onepluspad-2pro-macos/CHANGELOG.md`（`v0.10.3` PR `#263`/`#269`、`v0.12.1` 提交时刻捕获 fence、`v0.12.3` PR `#356`）。
  - `.local/refs/GopFramebuffer-latest/`（`NativeScanReturn.h`、`NativeSnapshotPin.h`、`NativeLatchSchedule.h`）。
- **实现要点**：
  1. **提交时刻记录 fence**：在命令提交时（而非硬件编程/扫描准备时）锁定当前帧对应的 GPU 进度 fence，避免在流水线重叠时误采下一帧的 fence。
  2. **合帧与扫出后回收**：对单次刷新周期内到达的多次呈现请求做合并，并按 `NativeSnapshotPin.h` / `NativeScanReturn.h` 约束仅在当前帧完成拷屏/扫出后再释放对应 IOSurface 引用。
  3. **减少翻页逐页属性查询**：参照 `onepluspad-2pro-macos` PR `#356`，避免每次显示翻转都逐页查询内存缓存属性。

### 1.3 A2b 导入缓存维护裁剪（压降 `#7829` 1,067 MiB/拷屏冗余同步）
- **本地候选**　固定版 Adreno650 的 `publishMapped()` 在全局锁内遍历全部映射。已签名插件和 Turnip 含逐次提交清单的接口。内核已适配旧版方法 19，实际覆盖率仍未知。先用 `gaokun-gpu-cache=1` 观测清单并保留全量维护。仅当观测符合[验收标准](../../ROADMAP.md)时才考虑模式 2。
- **参考来源**：
  - `.build/src/Adreno740/`（`NativeAdrenoPublish.cpp`、`NativeAdrenoCpu.cpp`、`NativeAdrenoMemory.cpp`，含两阶段无锁 `dc civac` 回收、`NativeAdrenoMapFlagRequireUncached` WC 探测、`gpu-impw-seed-skip=2` 批量物理跨度维护）。
  - `.local/refs/onepluspad-2pro-macos/`（PR `#343` 去除每次提交/完成冗余 flush、跳过 `DontCare` 目标回写）。
- **后续衔接**　按实机清单覆盖率与等待耗时决定是否继续拆分 IOKit 外层锁，或评估 Adreno740 两阶段缓存回收，保留已签名插件。

### 1.4 A3 准入后工作（仅在 A1–A2 稳定 ≥30 次拷屏/秒后启动）
- **DPU 8.0 硬件翻页与 VBlank**：对照 `.local/refs/UniXNU-sheng-latest/` 的 SM8550 DPU 9.0 后端与 `.local/refs/GopFramebuffer-latest/NativeDpuBackend.h`、`NativeHalfCodes.h`，适配 SC8280XP DPU 8.0 寄存器目录；先验证 `RGBA16F` 转存或 GPU 旋转（`gpu/display/GaokunRotate.mm`），再切双缓冲 VBlank。
- **多客户端 GPU VA 扩展**：参照 `onepluspad-2pro-macos` PR `#310` 将单一小 VA 扩展为大地址空间分区（WindowServer 与普通客户端隔离），配合 `Adreno740` 的单进程故障隔离。

---

## 2. 轨道 B：Wi-Fi（QCNFA765 / WCN6855 hw2.1）分阶段实现（W1 → W2 → W3）

> **硬件边界**　同机 Linux EL2 设备树将 PCIe4 的 RID `0x0100` 路由到 PCIe SMMUv3（`0x14f80000`），预期 SID `0x60100`。本机 `GaokunNvmeSmmu.h` 的 `split=8`、19 位 SID 使 NVMe 与 Wi-Fi 使用不同的一级目录项 `0x201` 和 `0x601`，两者仍共享控制器、命令队列和故障处理。实机路由、队列所有权及并发安全尚待验证。

### 2.1 W1 固件链路与 BHI 只读探测（`gaokun-wifi=1`）
- **参考来源**：`.build/src/Gaokun3-UniXNU/UniXNU-gaokun3/drivers/`（仅参考电源/时钟/PHY 序列，**禁止照搬**其 `GaokunWifi.cpp` 打开 RC/端点 BME 或改写 BAR/ASPM 的做法）、`.local/refs/UniXNU-gts8wifi/package/Gts8WifiProbe.cpp`、`Gts8WifiPcie.h`。
- **实现要点**：
  1. 已接入主线，在 Finder、Dock 和首帧就绪后执行一次，只检查已有的电源、时钟、链路和 iATU 配置。固件没有保留可用窗口时直接停下。
  2. 只读核验端点 `17cb:1103`、BAR0 解码、BHI 偏移及版本。最多映射 128 KiB，W2 前另行核对 R35 所需的完整 BAR 空间。RC 和端点 BME 必须关闭，不发起任何 DMA、MSI、门铃或固件下载。
  3. 遇到活动设备或未知映射立即中止并记录到持久日志，同时核验 NVMe 读写零异常。

### 2.2 W2 PCIe SMMUv3 独立映射与 MHI/BHI 固件加载（规划，模式 2 禁用）

[GaokunWifiSmmu.h](native/GaokunWifiSmmu.h) 已接入目标编译和主机测试，未链接实机写路径。以下为后续接入条件。
- **参考来源**：
  - 本机 `board/gaokun3/native/GaokunNvmeSmmu.h`（活动 SMMUv3 控制器结构）。
  - `.local/refs/WCN6855-macOS/wifi/`（WCN6855 hw2.1 专有坑：单 MSI、`mon_status_ring`、`<4 GB` DP DMA 环持久化、1-credit WMI 共享）。
  - `.local/refs/UniXNU-gts8wifi/package/MhiBoot.c`、`MhiBoot.h`、`WifiFirmware.c`。
- **SMMUv3 安全共存设计（关键）**：
  1. 在 `GaokunNvmeSmmu.h` 中为命令环访问（`kCmdProd`/`kCmdCons`）增加轻量互斥锁，**严禁**再次写 `CR0`、重置 `GBPA` 或修改 `t.directory[0x201]`。
  2. 为 Wi-Fi 分配独立的 16 KiB 二级流表页 `wifiStreams[256][8]`、独立 CD（**`ASID = 2`**，与 NVMe `ASID = 1` 隔离）和独立有界 L1/L2/L3 IOVA 页表（4 KiB 粒度，覆盖所需 32/36-bit DMA 缓冲）。
  3. 填充 `wifiStreams[0x00]`（对应 `SID 0x60100`）并 clean 缓存后，写入 `t.directory[0x601] = wifiStreamsPa | 9` 并 clean 该目录项。
  4. 先持锁确认队列空闲，核对控制器、队列、NVMe 物理页与 L3 表。仅发 `CMD_CFGI_STE(0x60100)`、`CMD_TLBI_NH_ASID(2)` 和 `CMD_SYNC`，确认消费进度和 `GERROR ^ GERRORN`。
  5. 仅在 SMMUv3 映射确认无误后开启 BME 并进行 MHI/BHI 固件下载；固件优先从校验过的本地载荷提供（清单：`amss.bin`、`m3.bin`、`board-2.bin` 核对 `HW_GK3` + `qmi-chip-id=18`、`regdb.bin`，来源 p12 `/lib/firmware/ath11k/WCN6855/hw2.1/`，需获授权采集到 `.local/firmware/ath11k/WCN6855/hw2.1/`）。
  6. **失败处理**　先停设备并关闭 BME。已确认挂载时由原所有者执行定向卸载。若发布或卸载后同步超时、结果不确定，标记 `uncertain`，保留表和缓冲区，禁止重试或回收。

### 2.3 W3 `ath11k`、macOS 27.3 系统网络接口与 `en0` 共存（规划，模式 3 禁用）
- **参考来源**：
  - `.local/refs/UniXNU-gts8wifi/docs/macos-wifi.md`、`drivers/Ath11kWifi/`（`fetch.py`/`prepare-ath11k.sh`/`lx_ath11k.h`）、`package/Gts8WifiStack.cpp`、`Gts8WifiNet.cpp`、`Gts8Ethernet.cpp`。
  - `.local/refs/UniXNU-sheng-latest/package/WifiNet.cpp`、`WifiScanResult.h`（`26C5035r` 扫描记录 `0x8e8` B、IE 偏移 `0x8c`、关联事件 `548` B）。
- **实现要点**：
  1. 复用 `UniXNU/Ath12kWifi` 公共 shim 挂载 Linux `ath11k` + `mac80211` + `cfg80211`（避免误走 `ath12k` PCI 入口），DMA 回调全部接入 W2 的有界 SMMUv3 映射。
  2. **用户态必备守护进程**（`UniXNU-gts8wifi` 实测关键坑）：打包 `unixnu-wpa_supplicant`（`-Dsheng -ien0`）以及 **`unixnu-absentd`**（缺少 `unixnu-absentd` 会导致 macOS Wi-Fi 服务永久等待 `wifip2pd`，系统设置里完全不显示网络列表），并将两者 CDHash 加入 trust bundle。
  3. **`en0` 共存处理**：与现有占位网卡 `board/gaokun3/package/GaokunClockEthernet.cpp` 共用同一 `en0` 挂载点——`gaokun-wifi=0` 时保持原占位丢包行为，开启 Wi-Fi 后接管输出/请求/链路回调，避免注册双 `en0` 或重复类冲突。
  4. 验证顺序：扫描（不记 SSID/密码到日志）→ WPA2/WPA3 关联 → DHCP/DNS → 双向流量与重连 → 经授权后启用 macOS 原生密钥 SSH。

---

## 3. 轨道 C：SPI 触摸（HX83121A，纯 FIFO/PIO，禁止 GPI DMA）

- **约束红线**：QUP0 SE6 的 GPI DMA（`SID 0x576`）挂在受 EL2/XPU 保护的 `apps_smmu`（`0x15000000`），**严禁启用 GPI DMA 或 `use_dma=1` 写 SMMU**。
- **参考来源**：
  - `.local/refs/QcomGeniSpi/GeniSpi.h` / `GeniSpi.c`（**已核实原生实现高通 GENI SPI FIFO/PIO 主控模式**，含 `allow_fifo_disabled=1` 选项可在 `GENI_IF_DISABLE_RO` 置位时回退尝试 FIFO 模式，完全不依赖 GPI DMA）。
  - `.local/refs/EGoTouchRev-Linux/touchscreen-hx83121a-dkms/`（`himax-spi-core.c` 帧格式与纯 C `hx-algo.c`/`.h` 解算）。
  - 本机已有基础：`board/gaokun3/native/Himax/`、`GaokunTouch.cpp`。
- **实现要点**：
  1. 新增独立开关 `gaokun-touch-spi=1`（默认 0，关闭时完全保留已验证的 I²C 触控回退）。
  2. **第一步（只读硬件勘测）**：先调用 `geni_spi_read_info()` 打印 QUP0 SE6 的 `fw_revision`、`protocol`、`if_disable`（确认 `GENI_FIFO_IF_DISABLE` 状态）、`tx_fifo_depth` 与 `fifo_width_bits`，确认 SE 时钟状态。
  3. **第二步（纯 FIFO 帧采集）**：固定 `use_dma = 0`，视勘测结果启用 `allow_fifo_disabled = 1`，验证 12 MHz 时钟分频、持续片选（`keep_cs`）读取 5,132 字节原始帧（理论线速约 `3.42 ms`），统计 FIFO 溢出、CPU 占用与帧延迟分位数；硬件 strap 需注意 `gpio174` 拉低切 SPI（拉高切 `i2c4` HID）、TLMM 99 复位、TLMM 175 中断。
  4. **第三步（接 `hx-algo` 与 HID）**：校验通过后接入纯 C `hx-algo` 多点解算并沿用 `GaokunBoardHid` / `displayUUID` 上报。若实机证明 QUP0 SE6 硬件锁死 FIFO 不可用，保留 I²C 方案并记录为 Verified Dead-End。

---

## 4. 后续阶段预研入口（Stage 3–4）

- **USB-C（DWC3）**：参考 `.local/refs/UniXNU-tb710fu/package/Tb710fuOtg/` 的 `AppleUSBXHCI` 虚表桥接与 UCSI 状态机，将角色检测改接本机 `gaokun_ec`；注意 `.build/src/ewokos.hardwares` 对 SC8280XP 的提示——核验 `HCCPARAMS1.AC64`，未置位时 xHCI DMA 环须在 4 GB 以下。磁吸键盘/USB MP 仍维持 Parked，不做新试验。
- **蓝牙（WCN6855 UART）**：参考 `.local/refs/UniXNU-sheng-latest/`（`QcaBluetooth`）与 `.local/refs/UniXNU-gts8wifi/package/Gts8BluetoothProbe.cpp`、`Gts8QbtBoot.c`，替换 WCN6855 hw2.1 固件/NVM 与 SC8280XP UART/GPIO。
- **音频（ADSP / AudioReach）**：参考 `.local/refs/UniXNU-gts8wifi/package/Gts8Adsp.cpp`、`Gts8AudioReach.c`、`Gts8Audio.cpp` 及 `.local/refs/UniXNU-uke/` 的 `ShengAudioPlugIn`。
- **深度休眠 / 合盖 / 背光**：参考 `.local/refs/onepluspad-2pro-macos/`（macOS 27.3 深度休眠、合盖熄屏、唤醒重连 Wi-Fi 及背光专用线程防阻塞 PR `#337`）。
- **视频硬解（VPU2 HFI Gen1）**：`UniXNU/QcomIris` 仅支持 SM8550 VPU30（HFI v6），公开仓库暂无 HFI Gen1 实现，排期靠后。

---

## 5. 协作与验收纪律（所有 Agent 必守）

1. **领任务先加锁**：在 `AGENT_BOARD.md` 的 `Active Work & Locks` 注明任务与文件范围，避免与 Codex 的 A1 DCVS 改动冲突。
2. **本地门禁**：每次提交前必须通过 `make native`（`missing == 0`、`prelink_stubs == 0`）、`make package`、`make check-candidates`；涉及 USB ABI 时另跑 `python3 -B tools/cover_abi.py`。
3. **部署安全**：不修改 `p6`–`p8`，不破坏 `p5` 日志簇链，不设 `BootNext`，不自动重启；写 `p5` 前必须获机主明确授权，保留 D37 `#5331` 回退项，新功能默认以独立 `boot-arg` 关闭。
