# Gaokun3 原生 macOS · 重建工作区

华为 MateBook E Go 2023，SC8280XP，Adreno 690，macOS 27.3 26C5035r。重建于 2026-12-17。

**真实 A690 已在 Ubuntu p12 上通过 Metal AIR 计算和绘图测试。** [实测输出](evidence/p12.json) 来自平板的 Linux MSM 和 Mesa Turnip。现有 macOS 桌面仍使用 CPU 合成。D30 Screen 的启动载荷和日志已取回，原 Git 历史、完整板级源码与旧回退包尚未恢复。请勿单独替换 p9 的图形插件。

**两轮联测均由七核 XNU 来宾生成 PM4，平板 Linux MSM 在实际 A690 上执行，XNU 收到结果并通过校验。** [两轮证据](evidence/pm4-relay.json) 只覆盖 8×8 写入和旋转拷贝，不代表 WindowServer 已经使用硬件合成。 [实测记录](evidence/p12-cp.json) 同时保存了 Turnip 复测和直接向 MSM 提交 PM4 的输出。Linux 负责启动设备、地址映射和 fence。[XNU 硬件启动路径](gpu/native/GaokunLaunch.cpp) 已独立预链接。[七核 HVF 测试](evidence/gpu-bringup.json) 进入根盘等待，未激活物理 GPU。

**本地 HVF 已显示软件合成画面。** 七核来宾的 800×600 屏幕出现了彩色背景和鼠标指针，仍未看到登录控件或 Finder 桌面。[D30 差异审计和复测说明](board/gaokun3/PORTING.md) 与 [实测记录](evidence/metal.json) 分开列出了内核服务、TimeSync、插件映射、JIT 和显示拷贝。这些步骤未在平板上复测。

同一 6 GiB 内核窗口的 100 秒无逐条 DMA 跟踪样本完成 2,141 次交换，拒绝 0 次，没有 panic。另一次 120 秒观察在第 81 秒因抢占超时重启，开启逐条跟踪的样本也有超时。尚未证明稳定性。实验内核只在指定条件下为 26C5035r 的 WindowServer 开启软件 Metal JIT 权限，具体限制见移植说明。原 D30 保留为真机基线。

## 本地开发内核

已重建 [Gaokun3 板级工程](board/gaokun3/board.toml)。使用 [UniXNU 的 macOS 配置](https://github.com/UniXNU/UniXNU/blob/46e733132a52b16fb92f12802cfbe244814e6f2b/docs/porting/macos.md)、[SC8280XP 的硬件描述](https://github.com/grayawa/Gaokun3-UniXNU/tree/691328224104a897131ad26764e4edf09c563a2d) 和 [sheng 的图形与 AES 接口](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/scripts/build-gop-legacy-display-27.py)。版本锁定在 [sources.json](sources.json) 和 [unixnu.lock](board/gaokun3/unixnu.lock)。按该配置，XNU 12377.121.6 为 macOS 26C5035r 用户态提供内核环境。它与备份的 D30 Screen 不能互换。

除了下文的工具链，需安装 dtc、lld、QEMU 和 UniXNU 的构建依赖。本机还要有 `.local/backups/D30-Screen-*/EFI/UniXNU/` 中已核验的 D30 文件，以及 `.local/firmware/` 中的 a660_gmu.bin、a660_sqe.fw、qcdxkmsuc8280.mbn。首次运行要下载依赖和 Apple 构建输入。

```sh
make kernel
make board-adt
make kernel-check
```

- `make kernel` 编译 16 KiB 页的 arm64e 开发内核，校验预链接结果及 A690 入口。生成物在 `.build/gaokun3/gaokun3/macos-27.3-26C5035r/gaokun3_macos/kernel/kernel.macho`。其中含系统组件及本机固件，源码包不包含这些文件。
- `make board-adt` 对照备份逐节点核对真机配置。19 个节点中仅忽略每次生成的随机种子和设备标识的值，仍检查字段宽度。保留 D30 的七核拓扑和 11.5 GiB 窗口。这一步不测试硬件。
- `make kernel-check` 在 Apple Silicon 上用 QEMU HVF 启动双核和七核虚拟机。EL1 使用上游 DarwinBoot 的独立副本，[对齐修正](board/gaokun3/patches/darwinboot/virtual-16k.patch) 保证虚拟与物理基址在 32 MiB 二级映射块内偏移相同。验证工具同时核对引导日志里的实际地址。虚拟机使用连续的 CPU 编号、2 GiB RAM 和 1 GiB 内核窗口，没有平板的 NVMe 和 APFS 根卷。成功边界为等待指定 IOMedia，未执行 launchd、WindowServer 或实际送帧。
- [虚拟机测试](tools/bootcheck.py) 关闭屏幕文字镜像，保留内核日志。QMP 从内存读出 CPU 上线状态、定时器、核间中断和启动检查输出。仅在虚拟机里加上 `gaokun-timer-check=1`，给每个核心安排一次本地回调，要求全部在原核触发。独立的 512 KiB 虚拟崩溃区保存在 `.build/gaokun3/qemu/` 对应单次测试目录的 `panic.log` 中，`result.json` 含按当前内核符号表解析的调用栈。一次采样不能证明长时间稳定。
- `make kernel-check-tcg` 单独在指令模拟环境使用备份的 D30 EL2 加载器。[失败对照](evidence/kernel-controls.json) 记录七核在服务注册期间发生互斥锁竞争，CPU 1 关中断 616 微秒超过 500 微秒阈值。也有双核到达根盘等待后重启的记录。保留超时检查。两组的虚拟 CPU 与加载器均有区别，无法据此断言真机有同一问题。

[本次内核验证记录](evidence/kernel.json) 包含内核哈希、关键符号、日志片段和 D30 功能差异。HVF 在启动后 42 秒和 50 秒采样，调度器分别报告 2 和 7 个可用核心，逐核回调掩码为 `0x03`、`0x7f`，错核回调和崩溃日志字节数都为 0。七核日志在 5.607807 秒记录 A690 准备成功及 `submitted=0`，在 5.609231 秒等待根盘。这些时间仅描述虚拟机启动。

**不要写入 p5。** 基础内核仍缺少 D30 的真机 PCIe 和 DMA 交接、完整 APFS 根卷启动、指令兼容、时钟服务、触摸、旋转与持久日志。预链接工具没有给出运行资格。虚拟机的专用日志区只能用于本地调试。

## 只读存储实验

在以上基础内核和 HVF 加载器构建完成后执行。保留原内核，实验镜像单独生成在 `.build/gaokun3/storage/kernel.macho`。以下命令不登录平板，也不挂载主机的物理磁盘。

```sh
make storage-kernel
make storage-check
```

[实验驱动](board/gaokun3/storage/GaokunNvme.cpp) 复用 [Gaokun3 的 NVMe 命令队列和 IOKit 块设备](https://github.com/grayawa/Gaokun3-UniXNU/tree/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support)。[构建脚本](tools/storage.py) 从固定版本移除 iPadOS 分区选择、私有 Data 写入和刷新入口，核对 D30 的存储接口并使用 macOS 类布局。只有实验内核、专用虚拟设备树标记和 `gaokun-test-nvme=1` 同时存在，才会检查指定的 QEMU PCI 设备。一次只接入一块临时只读 NVMe 盘。

- [SMMUv3 页表](board/gaokun3/storage/PcieSmmu.h) 只映射 13 个 4 KiB 页，两个提交队列页对设备只读。参考 [Linux SMMUv3 定义](https://github.com/torvalds/linux/blob/master/drivers/iommu/arm/arm-smmu-v3/arm-smmu-v3.h) 和 [QEMU 的 SMMUv3 实现](https://github.com/qemu/qemu/blob/master/hw/arm/smmuv3.c)。虚拟机使用 SID `0x20`。D30 备份的 `prepareSmmu` 在偏移 4104 字节写入一级表项，二级表取第 0 项，按 8 位拆分得到真机 SID `0x20100`。真机表仅做离线校验。PCIe SMMUv3 和 A690 的 MMU-500 分开管理。
- [验证记录](evidence/storage.json) 同时检查 QEMU 的每条转换、NVMe 操作码、磁盘哈希、XNU 读请求、APFS 检查点、卷 UUID 和只读属性。两核和七核的成功标准为读取 26C5035r 的原版 AppCryptex。它是应用卷，系统应继续等待根盘。GPT 数组损坏、分区类型尾部不符、APFS 容器头损坏时，要求设备没有发布，IOKit 读请求为零。
- `make storage-system` 单独验证原版系统卷。首次需要 `ipsw` 命令、本机 `aea` 和约 10.6 GiB 的 Apple 系统组件下载空间，另需解包和临时测试盘空间。工具在编译目录里处理官方镜像，按 26C5035r 配置校验原始卷 SHA-256，再封装为测试盘。该命令要求已有五组存储测试记录。它保留 XNU 的根认证判断，不为实验盘强行设置认证成功。应用卷测试和根启动结果分别记录。

### 独立的根卷认证实验

[同盘对照记录](evidence/verified-root.json) 保留了两个不同内核的结果。`make storage-system` 使用未接入所有者认证的对照内核，APFS 挂载 Macintosh HD 后在 `bsd_init.c:1105` 触发 `rootvp not authenticated after mounting`。它返回非零状态。保留这条失败记录，再运行以下命令。

```sh
make verified-kernel
make verified-check
```

实验内核在 `.build/gaokun3/storage/verified/`。它复用 [UniXNU VerifiedRoot](https://unixnu.com/drivers/verified-root) 和 [sheng 的设备绑定](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/package/SourceRootBinding.cpp)。[清单生成器](tools/volume_policy.py) 仅重建 3,538,432 个 4 KiB 块的哈希，要求系统卷和整张表的摘要匹配上游签名头。使用上游固定公钥，不生成新密钥。内核校验签名和哈希表，[读取模块](board/gaokun3/storage/VerifiedRead.h) 再逐块检查独立副本，另行校验本地 GPT 和对齐空间。只有匹配卷 UUID、BSD 设备和只读提供者时才接受该根卷。

七核虚拟机的 90 秒采样中，Apple 认证返回 80，UniXNU 所有者认证通过。内核实际校验 404 个读取块，拒绝 0 个。另两次隔离测试分别修改了清单签名和第 256 块，均未被接受为根卷。第二个样本重新计算了 APFS 校验和，仍被签名哈希表拦下。镜像和清单只用于虚拟机。这些结论不覆盖平板 PCIe、Data 卷、SystemOS 共享缓存、WindowServer 或硬件加速。

### SystemOS 与地址空间

1. `make cache-kernel` 使用 26C5035r 的 SystemOS 组件。原始 SHA-256 与上游清单一致，额外验证 712,192 个块。两份完整清单需要 136,021,120 字节，双卷版加载器和对应的内核读取器把上限一起调到 130 MiB。单卷版保持原值。
2. `make cache-control` 先读取单卷版的 PID 1 线程状态，再测试双卷。此对照在 PID 1 发生异常时返回非零。[单卷与双卷记录](evidence/systemos.json) 显示单卷版在 Ignition 等待。双卷通过 SystemOS 认证和只读联合挂载后，PID 1 进入 Objective-C 类初始化，随后收到信号 11。
3. `make va47-kernel` 在独立目录应用 [47 位用户页表补丁](board/gaokun3/patches/xnu/user-va47.patch)，随后运行 [Mach-O 检查](tools/va_check.py)。对照内核的用户和内核地址都是 39 位。D30 与修正内核的用户地址为 47 位，内核地址为 39 位。内核映射需要独立的 39 位掩码。第一次只改宽度和页表大小时，内核在启动早期映射失败，未进入存储测试。
4. `make va47-check` 比较同一份双卷盘的哈希，用七核 HVF 虚拟机采样 PID 1。[对照证据](evidence/user-va47.json) 的旧异常来自原版 SystemOS 中的 libobjc。扣除共享缓存偏移，故障指令在 `realizeClassWithoutSwift + 56`。调用者按 `0x7ffffffffff8` 提取类地址，而发生异常时的访问地址超过了旧版的 39 位上限。此修正只进入独立实验内核，尚未合入基础内核或写到平板。

虚拟机各轮保留 `result.json`、`xnu.log`、`panic.log`、`dma.log`。用于对照的虚拟磁盘由已验证的原始卷生成，可删除重建。源码包不包含 Apple 镜像、签名清单、启动载荷或固件。

### 可写 Data 与启动服务

使用 `make data-seed` 在本机创建 3 GiB 逻辑容量的初始 Data 卷。上游脚本以管理员权限保留文件属主，只读挂载系统模板，把新卷打包到 `.build/gaokun3/storage/data/Data.dbr`，拒绝覆盖已有镜像。本次已创建，后续复测直接使用。没有创建账户或配置自动登录。内核只写内存中的稀疏副本，虚拟机退出后丢弃更改。

1. `make data-kernel` 和 `make data-control` 使用 [RamBlock 适配](tools/vm_data.py)。来宾在挂载 Data 以后使用上游 APFS 挂载辅助程序。受信任的辅助包仅有一个文件。早期启动完成后，旧内核缺少 26C5035r 需要的公开只读接口，触发 PID 1 中止。这是保留的失败对照。
2. `make public-kernel` 和 `make public-check` 单独应用 [Pipa 的 lockdown_mode_state_public 补丁](https://github.com/DevEslam1/UniXNU-pipa-macos27/blob/13ed0feb5ba402dc44a7750718da509a72aecbbe/patches/xnu-12377/05-macos-lockdown-mode-state-public.patch)，查询返回内核已有的锁定模式状态。该测试仍用相同的磁盘和 Data 种子。虚拟机配置为 2 GiB 内存、1 GiB XNU 窗口，日志记录到内存压力和空闲服务回收。
3. `make display-check` 用 3 GiB 内存、2 GiB XNU 窗口对照原版挂载辅助包与 D30 的软件图形包。在同一内核独立测试，保留失败状态。该测试不包含原 D30 的全部内核改动。AppCryptex 在更早的单卷测试中验证，本轮同盘只接入 System 和 SystemOS。

## 平板实测

- 计算结果 1,000 项、64×64 RGBA 画面 4,096 像素全部匹配。驱动没有提供校准时间戳，程序使用主机单调时钟。
- 2560×1600 BGRA 离屏绘制预热 2 帧后测 32 帧，逐帧改变颜色和位置，131,072,000 像素全部匹配。命令编码、绘制、拷贝至读回缓冲区和等待完成的中位耗时 3.265 ms，P95 为 4.042 ms。计时不含 CPU 准备顶点数据和逐像素比较。没有合成真实桌面或向物理屏幕送帧。

## 基线

- [D30 Screen 单项菜单](board/D30-Screen.toml) 与此前 p5 回读的 SHA-256 一致。移除标题后缀也能得到上一版菜单的哈希。[启动文件清单](board/D30-Screen.sha256) 的 8 个文件均已通过 SHA-256 复核，含 p5 上的 BOOTAA64.EFI、两个菜单驱动、菜单和四个载荷。这份副本不含 p9，未做恢复启动测试。私有副本保存在本机 `.local/backups/`，另含与 #2280 一致的 `GK3LOG.BIN`。4 份本机固件在 `.local/firmware/`。两者均不进入源码包。
- [板级信息](board/gaokun3.json) 保存七核 MPIDR、16 KiB 页、11.5 GiB 内存、2× 横屏、I²C 输入、GPU、Iris 和已知固件指纹。未确认归属的 0x100 核仍跳过。
- [上轮真机记录](evidence/previous.json) 来自会话。#2280 采样在 93.343 至 123.467 秒间新增 16 次完整点击，GOP 完成数始终为 30。最后一次采样为 266 帧、90 次按下与抬起、A690 提交 0。CPU 写屏平均耗时 10.132 ms。记录无法单独定位这 30 秒中是谁阻塞了新帧。
- [本次本地结果](evidence/local.json) 只记录重新运行的检查。Mac 上的 IOKit 和 GPU 完成信号由测试程序模拟，不能据此推算帧率或认定平板已经启用硬件加速。

## A690 原生启动模块

[板级构建](tools/kernel_board.py) 用 XNU 自身的编译参数重编平台库和命令环。[内核启动入口](board/gaokun3/package/GaokunEntry.cpp) 在图形服务的后期初始化阶段启动独立线程。`gaokun-a690=1` 仅在私有内存中准备页表、解析固件和生成电源请求表，结束后释放内存。没有对 GPU 寄存器写入、提交命令或启用硬件合成。独立的 [平台库](.build/build/arm64e/libGaokunA690Platform.a) 仍可单独构建和测试。

- [板上实读](board/a690-live.json) 来自 Ubuntu p12 的设备树与 cmd-db。更新时可在已授权连接下运行 `python3 tools/gpu_profile.py <平板IP>`。该命令只读，核对机型和分区，配置不同会停止，不覆盖已记录的数据。
- [准备阶段](gpu/native/GaokunPlan.cpp) 校验本机 GMU、SQE、ZAP 的 SHA-256，解析签名固件布局，检查 8 KiB ZAP 保留区。哈希与布局验证不能替代安全固件认证。按照 [高昆 Linux 的 GMU 分配](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/adreno/a6xx_gmu.c#L2381-L2448)，0x60000000 的占位区长 16 KiB。日志和 HFI 队列分别从 0x60004000 和 0x60008000 开始。CB1 共 4,111 个 4 KiB 映射，CB0 的启动区有 21 个，仅供指令环、读指针、暂存与 SQE，不含用户态图形缓冲。三个 SID 各按掩码 0xc00 展开成四条精确匹配。
- [时钟与启动](gpu/native/GaokunStart.cpp) 复用 [EwokOS 的 SC8280XP 时钟代码](https://github.com/MisaZhu/ewokos.hardwares/blob/865484bf31789dd1777f31230aaf3727c95d2038/qcom/8gen3/system/libs/adreno/src/adreno_gpucc.c) 和 [Pipa 的 GMU 流程](https://github.com/xVanTuring/UniXNU-pipa/blob/cdb3d62771e31d48d832853ee0c90964346d78da/package/A650Gmu.c)。A690 使用 8 档 GPU 和 2 档 GMU，另各有一个关闭档。启动请求采用最低活动档 270/200 MHz，峰值带宽 1,804,000 kB/s。[GMU 带宽消息](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/adreno/a6xx_hfi.c#L556-L585) 与 [系统互连请求](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/interconnect/qcom/bcm-voter.c#L80-L113) 分开。平台需合并其他客户端的请求并提供确认值。
- [IOKit 适配](gpu/native/GaokunKit.cpp) 只接受由板级服务持有、地址和长度匹配的映射。板级服务还需提供持有独占资源的 IOKit 客户端、共享电源请求的基线和可用的 PAS 服务。之后才能验收真机 GMU 应答、签名 ZAP 认证、CP 初始化、独立提交和 IOSurface 送帧。当前不开放写入入口，不通过启动参数强行通电。
- [主机验证](tests/platform.cpp) 用真实固件字节和模拟寄存器测试，覆盖 23 个拒绝或中断分支和 3 种模拟成功路径。测试应答仅存在于主机测试文件。对 D30 的离线符号比较仅说明同名符号存在，未验证链接、ABI 或硬件运行。

`make platform` 使用本地私有固件重建并执行平台测试。只有源码时先执行 `python3 tools/stack.py prepare`，再运行 `python3 tools/platform_a690.py --compile-only`。仅编译不会验证固件或执行测试。上述命令都不会访问平板。

### A690 独立启动实验

[高昆 Linux 的 GMU 恢复顺序](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/adreno/a6xx_gmu.c#L1331-L1365) 要求时钟先于初始带宽请求。[原生入口](gpu/native/GaokunLaunch.cpp) 使用已持有的板级资源，先由 [DRV2](gpu/native/GaokunRsc.cpp) 合并既有电源请求，开启时钟后再合并互连带宽。任一请求未收到全部应答则停止。写页表前先检查两个 SMMU 上下文，避免在第二个上下文被占用时先改动第一个。

[GX 初始化](gpu/native/GaokunGx.cpp) 复用 [EwokOS 的 A690 数据表](https://github.com/MisaZhu/ewokos.hardwares/blob/865484bf31789dd1777f31230aaf3727c95d2038/qcom/8gen3/system/libs/adreno/src/adreno_a6xx.c)。50 项时钟和 35 项保护范围已与 [Linux 对应型号](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/adreno/a6xx_catalog.c#L1218-L1239) 逐项比对。压缩布局按[本机 MSM 读数](board/a690-msm.json) 使用 HBB 16、swizzle 6、8 通道。[ZAP 路径](gpu/native/GaokunZap.cpp) 只处理固定签名固件，保留独立的 16 KiB 元数据页，要求受信任的加载服务在 8 KiB 保留区内暂存 4 KiB 镜像并解除 CPU 映射。认证未成功时不会继续提交。

[硬件与内核证据](evidence/gpu-bringup.json) 区分了三种验证。Ubuntu 负载下 GMU 和 Hub 时钟源均为 200 MHz，互连请求为 6,220,000 kB/s。该采样不代表实际吞吐量。主机测试验证寄存器顺序、超时、拒绝和回读。七核 HVF 中的 50 秒测试仅验证新内核早期启动到根盘等待。当前入口仍未获得板级服务提供的独占租约，不能上机刷写。

- `python3 tools/gpu_profile.py --layout <平板IP>` 以普通用户读取 Linux MSM 布局。加 `--load` 代替 `--layout` 时以普通用户跑离屏程序，另一个只读进程以 sudo 读取 debugfs 时钟及带宽。
- `python3 tools/scratch.py kernel` 独立构建，保存到 `.build/gaokun3/gpu-cp/<SHA256>/`，还原本地基础内核并核对哈希。
- `python3 tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 50 --gpu-build <SHA256>` 使用该目录的内核和独立的虚拟启动盘。此命令需要已有 HVF 加载器。

### 16 KiB 页验证

第二个独立内核仅在 HVF 加 `--gpu-dma` 时检查 IOKit 的映射。它在建立 SMMU 页表前后两次读取每个 16 KiB 页的物理地址和缓存属性。实测 GMU 1,028 页与命令区 8 页均为写合并，两个页表池各 4 页均为回写缓存。逐页检查的原始日志见[独立内存记录](evidence/gpu-bringup.json)。检查结束后释放私有缓冲区，没有 DMA 传输。平板设备树的 `gpu-mem@8bf00000` 标有 `no-map`，只覆盖该 16 KiB 页的前 8 KiB。不能把后半页算入显存或做整页写入。

### 常驻内存与资源所有权

[板级入口](board/gaokun3/package/GaokunEntry.cpp) 的 `attachResident` 把命令环、固件视图、页表及四个 IOKit 缓冲区保存在同一对象内。开始接管后，无论成功还是中途失败，都保留对象直到硬件确认停机。目前没有在线复位和回收路径。没有所有者时在接管前拒绝并释放私有对象。这个入口不接受用户态提交，也没有用于启用硬件的开机参数。

[常驻版记录](evidence/gpu-bringup.json) 的 `resident_check` 使用同一内核对照。无参数组仅做离线准备，`--gpu-dma` 组以空资源调用常驻入口。两组均为七核 HVF。后者检查 `refused=1 retained=0` 和 `submitted=0 completed=0 pinned=0`。此负向测试不能验证实际交接成功后的生命周期。

[资源适配层](board/gaokun3/package/GaokunResources.cpp) 接收设备服务授予的 [BoardGrant](gpu/native/GaokunResources.h)。它检查内存描述符、限定八个 MMIO 窗口、核实电源表原始数据，并为 ZAP 创建限时的 4 KiB 映射。GMU 窗口按实际使用的前 0x26000 字节映射，避免覆盖 GPUCC。DMA 同步只允许已验证的非缓存数据和一致性页表，拒绝错误方向、地址及范围。[资源实验](evidence/board-resources.json) 在真实 XNU 分配的虚拟机内存上检查了 11 个允许和 9 个拒绝条件，未操作物理寄存器。

Linux 的资源授予状态不能跨重启复用。D30 单项启动菜单不变。

### IOKit 独占打开

[GaokunProvider](board/gaokun3/package/GaokunProvider.cpp) 由内核的 `startProvider` 调用。它附加专用客户端，以普通方式独占打开提供方，根据物理起点和完整长度识别八个设备窗口、cmd-db 和 ZAP。无授权时在映射前释放所有引用。[独立 HVF 实验](evidence/provider.json) 通过真实 IOService 检查了逆序资源、第二个客户端打开失败、三个错误描述符和缺失授权的退出路径。该实验没有访问物理寄存器。可用 `python3 tools/scratch.py provider-kernel` 构建，随后运行 `python3 tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 25 --gpu-build <SHA256>`。

授权和描述符分别核验。板级代码仍须在本次冷启动中提供真实的 `BoardAuthority`，包括独占 SMMU 槽位与 ASID、共享电源请求快照、设备静止检查和签名固件认证服务。仅成功打开 IOService 不能代替这些条件。常规内核没有在启动时主动接管平板 GPU。

[槽位解析](gpu/native/GaokunStart.cpp) 在时钟就绪后读取本次授予的 12 个槽位。已有的精确 FAULT 项按实际 SID 配对，其余路由使用授权范围内的空闲 FAULT 项。掩码、重复匹配、翻译已开启或容量不足均停止。两种有效位格式和异常输入通过主机测试，未在裸机切换真实 SMMU。

### GPU 中断与页表验证

[中断模块](gpu/native/GaokunIrq.cpp) 复用 ArmCpu 的 GICv3 接口。先注册 SMMU，再接入 GMU/HFI，最后接入 GPU。处理 GPU 时按 [Linux a6xx_irq](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/adreno/a6xx_gpu.c#L1972-L2054) 的顺序保持供电、检查总线、读取并清除中断。出现异常时只屏蔽已接管的线路，不代替命令环判定 fence 完成。HFI 采用轮询应答，故障处理不清除轮询需要的位。

- `python3 tools/gpu_irq.py <平板IP>` 以普通用户在离屏程序前后读取 Linux 计数器。采样涵盖整机的渲染客户端。实测 GPU INTID 332 增加 174 次，336、337、704、705、712、713 均无增加。不能由此推算桌面帧率。
- `python3 tools/scratch.py irq-kernel` 构建专用测试内核。以 `python3 tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 30 --gpu-build <SHA256> --gpu-irq` 在 QEMU 里驱动 7 个外部输入。虚拟 INTID 为 192 至 198，XNU 实际处理分发，设备状态由测试提供。[中断记录](evidence/p12-irq.json) 分开保存两组结果。常规内核不编入该测试入口。
- 普通 `kernel` 变体使用 UniXNU 的 ArmSmmu4KAudit 和 ArmSmmu4KTableMemory 读取实际描述符，检查叶子、空槽、权限和目标地址。硬件路径在写入上下文前复核，写完两个上下文后会按观察到的 TTBR 再核对一次，完成后才连接流。HVF 验证只覆盖私有内存中的页表，真实 SMMU 回读仍待上机。

### XNU 与平板 A690 的单次联测

[联测内核](tests/relay_vm.cpp) 每次启动选一个 24 位颜色标记，并生成 453 个命令字。[主机](tools/gpu_relay.py) 从私有虚拟内存读取 1,812 字节。平板端用普通用户运行 [MSM 工具](gpu/msm_scratch.c)，在打开设备前逐字比较完整程序，只允许指定图案、地址和操作。MSM 负责真实设备和 fence。主机独立检查返回的 4 KiB 页，写回原始数据，通过虚拟 GIC 唤醒 XNU，再由来宾校验。普通内核和通用离屏工具不包含联测入口。

- `python3 tools/scratch.py relay-kernel` 在本机构建隔离版本，保留输出目录名中的完整散列。
- `python3 tools/bootcheck.py --hvf --no-text --cpus 7 --seconds 40 --gpu-build <SHA256> --gpu-relay <平板IP>` 会连接已登录 p12 桌面的平板，执行一次离屏任务。临时执行文件仅在 tmpfs 中。无需 sudo，不写 EFI。
- [两轮原始结果](evidence/pm4-relay.json) 分别使用 `332571` 和 `680421`，程序和回读页的哈希均不同。两次保护区、源像素和旋转像素错误数均为 0。来宾日志的 `offline ... submitted=0` 属于原生冷启动检查。另行记录的 `relay` 数据经过 Linux MSM，包含主机拷贝和网络传输，不可作为原生显示性能指标。

### 只验证命令处理器

[共享 PM4 命令](gpu/native/GaokunScratch.h) 在 GPU 虚拟地址 `0x10400c000` 的单个私有页写入 8×8 图案，再逐字旋转复制。两端用同一编码器。主机检查 67 个包的操作码、地址和数量。Linux 以普通用户从 [MSM render 节点](gpu/msm_scratch.c) 提交，等待 fence，比较 64 个源字、64 个结果字和 896 个保护字，并比对前后的 MSM 故障计数。该测试只验证命令处理器的数据搬运，不衡量渲染或帧率。

[原生调用](gpu/native/GaokunCp.cpp) 采用 [Pipa 的启动顺序](https://github.com/xVanTuring/UniXNU-pipa/blob/cdb3d62771e31d48d832853ee0c90964346d78da/package/GpuProbe.cpp#L762-L839) 和 [Adreno650 的单环 CP_ME_INIT](https://github.com/xVanTuring/Adreno650/blob/01db67e0620fe0e70ab8cbce533cbdb1369f5922/NativeAdrenoCpInit.cpp#L50-L59)。A690 的 APRIV 配置参照 [Gaokun3 Linux 设备表](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/adreno/a6xx_catalog.c#L1218-L1237)。必须先在相同租约下完成 GX 配置和 SQE 内容校验，随后初始化单个命令环，确认初始化 fence 和签名 ZAP 认证后，才允许提交回读。失败保留缓冲区并停止。启动参数仅调用离线检查，实际硬件测试需要板级服务交接。

- `python3 tools/scratch.py build` 需要已准备的 Mesa 源码及 Zig，检查地址范围，交叉编译 Linux 程序。
- `python3 tools/scratch.py run <平板IP>` 会重新编译并只在 p12 的 tmpfs 运行一次，不需要 sudo。测试需要已登录桌面和 GPU 渲染权限。直接提交命令有触发 GPU 恢复的风险。
- `python3 tools/scratch.py xnu` 复用现有 XNU 编译记录，在临时目录编译板级对象并检查原生命令环库的定义，不改之前测试过的内核。
- `make check` 包含 [主机上的 CP 测试](tests/cp.cpp)。寄存器、认证和 GPU 回应由测试代码模拟，覆盖停机和拒绝重复提交。真实硬件结果单列在 [p12 记录](evidence/p12-cp.json)。

## 从这里继续

硬件目标是让 WindowServer 通过 [AdrenoMetal](https://github.com/UniXNU/AdrenoMetal/tree/bfb49d4e7230e03898a51dea0d51c2ba79e69645)、[metal2vulkan](https://github.com/UniXNU/metal2vulkan/tree/87a869f7fc4b73265d4812c40d8cccb6a83c7b17)、[Mesa Turnip](https://docs.mesa3d.org/drivers/freedreno.html) 使用 A690。当前板级代码不注册 GPU 设备。测试程序读入 Metal AIR，生成计算和绘图管线，经 Turnip Darwin 接口提交到单队列。硬件启动接口尚待板级资源管理与实机验收。

| 路径 | 内容和边界 |
|---|---|
| [sources.json](sources.json) | 固定参考仓库版本。Mesa 源码树和补丁由锁定的 UniXNU 编译输入文件校验。Gaokun3 R35 用于查硬件，它的 iPadOS 配置不能直接用来启动 26C5035r。 |
| [gpu/patches](gpu/patches/) | 采用 [Pipa 的 A6xx 补丁](https://github.com/DevEslam1/UniXNU-pipa-macos27/blob/13ed0feb5ba402dc44a7750718da509a72aecbbe/patches/metal/0015-runtime-a650-floor-compat.patch)。设备缺少 8 位存储访问时使用转译器的替代路径。独立的 0016 补丁只在无交换链模式下允许缺少校准时钟，保留原始提交完成判断。 |
| [gpu/native](gpu/native/) | 参考 [Adreno650](https://github.com/xVanTuring/Adreno650/tree/01db67e0620fe0e70ab8cbce533cbdb1369f5922) 的 A6xx 缓存失效和时间戳包，适配锁定版本的 UniXNU 内核命令环。单队列、单地址空间，明确拒绝未移植的多环切换、抢占与时间线模式。仅用于专用构建。 |
| [tests](tests/) | 覆盖 Vulkan 设备能力、64 位地址、环形队列绕回、错误门铃、完成通知，以及 Mac 上的计算和绘图提交。 |
| [tools](tools/) | 构建、校验、只读副本导入与独立离屏验证工具。默认不访问平板。 |

在工作区根目录运行。需要 Apple Silicon、Xcode 和 macOS SDK、Python 3.11 以上、Rustup、Homebrew LLVM、Bison、Ninja、glslang 和 SPIR-V Tools。初次构建需要网络。

```sh
make metadata
make build
make check
```

`make metadata` 仅校验本地菜单、配置及历史清单。`make build` 构建 arm64e 用户态插件。`make check` 验证组件签名、运行能力与主机测试、构建内核命令环库与启动模块，在已有 p12 链接库时同时构建 Linux 离屏程序。依赖、临时源码和二进制在被 Git 忽略的 `.build/`。

- [arm64e 插件和 Turnip](.build/build/adreno-metal-plugin-macos27/NativeAdrenoMetal.bundle/) 已做本地签名校验，尚未进入系统信任或加载流程。
- [单队列 arm64e 静态库](.build/build/arm64e/libGaokunA690Ring.a) 包含命令环、A6xx 初始化和私有页回读代码，仍依赖板级硬件管理。
- [Linux ARM64 离屏程序](.build/target/aarch64-unknown-linux-gnu/release/gk-turnip) 严格指定 Turnip 和设备标识。此前 Linux 上跑通的原生命令旋转与本程序是不同测试。

## 复测与后续移植

1. 在 p12 确认机型和地址后，可运行 `python3 tools/collect.py <平板IP>`，按提示在终端输入 sudo 密码。工具私有只读挂载 p5，只取清单对应的文件和日志，出错即停止。已有导出副本时可运行 `python3 tools/d30.py --import-copy <导出副本目录>`，校验 8 个文件和日志头。副本保存到 `.local/backups/`。导入本地目录不会挂载分区。导出的二进制无法还原全部源码。
2. 保持 Ubuntu 图形桌面登录。运行 `python3 tools/probe.py run <平板IP>` 进行小图测试，或运行 `python3 tools/probe.py panel <平板IP>` 同时验证全尺寸连续画面。程序在临时内存中运行，不写 EFI。要求计算输出 1,000 项、绘图 4,096 像素均无差错。重新准备 Linux 链接输入时先执行 `python3 tools/probe.py syslib <平板IP>`，再执行 `python3 tools/probe.py build`。
3. 保留已验证的 D30 Screen 载荷。存储路径还要核实 PCIe2A 的控制器所有权、固件队列停机、地址窗口、各卷归属与根认证。GPU 路径分开验证电源与时钟、页表、固件认证、真实 fence 和像素，再考虑 WindowServer。每次只换一个测试项，未经单独安排不刷机或重启。
