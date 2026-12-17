# Gaokun3 移植核对记录

本次以本机核验过的 D30 Screen、26C5035r 系统卷和七核 HVF 来宾为依据。测试内核留在本机，平板仍保留原启动环境。以下实验不修改 Mac 系统设置、平板 EFI 或 Data。

## 怎样读结果

[接口清单](../../evidence/d30-audit.json) 逐项复核了备份八个文件的 SHA-256，列出插件的 12 个文件、D30 与实验版的参数差异，以及内核中符合 `gaokun*` 的独立符号。数组中的名字是含有该符号的实验内核。空数组表示未找到同名符号。重命名、内联及改走上游通用路径的实现都可能没有同名符号。这个数量不能作为移植进度百分比。

| 领域 | 证据和现状 | 仍须完成 |
|---|---|---|
| CPU 与内存 | [二进制比对](../../evidence/user-va47.json) 已恢复 47 位用户地址、39 位内核地址和独立页表。D30 的 7 个 MPIDR 和 11.5 GiB 窗口仅做真机元数据比对。 | 真机 EL2 交接、ISA 兼容、频率和温控。未启用 0x100。 |
| 存储 | [VerifiedRoot](../../evidence/verified-root.json) 认证 System，同一机制认证 SystemOS。VM 数据盘按原版模板创建，重启时重置。 | 真机 PCIe2A、SMMU 所有权及可写 Data 的隔离。App 卷只测过单卷。 |
| 显示 | [Metal 对照](../../evidence/metal.json) 已验证注册、映射、JIT、交换及双线性缩小。D30 的 CPU 插件来自已核验备份。 | 面板方向、分辨率、背光和唤醒尚未验证。虚拟屏幕只验证 800×600。 |
| GPU 与视频 | [Linux 实测](../../evidence/p12.json) 有物理 A690 像素读回。[A690 独立内核](../../evidence/gpu-bringup.json) 已通过七核 HVF 早期启动检查，另有[虚拟 GIC 分发](../../evidence/p12-irq.json)和[内存同步范围](../../evidence/board-resources.json)验证。 | 真机 GMU 电源与时钟、ZAP、命令环中断、fence、IOSurface 与 Iris 编解码。 |
| 时间、网络、输入 | 时钟接口为没有上行链路的虚拟以太网，仅供 TimeSync 生成时钟标识。 | 无线网络、USB、磁吸键盘触摸板、SPI 触摸和 EC。此前真机已能使用 I²C 触摸。 |
| 日志 | QMP 分开保存早期、最终日志和崩溃缓冲区，能定位来宾 PID 1 和 WindowServer 的等待点。 | 仍需恢复物理 p5 日志，不能用 VM 记录代替。 |

## 对照依据

- [UniXNU 的 macOS 移植说明](https://github.com/UniXNU/UniXNU/blob/46e733132a52b16fb92f12802cfbe244814e6f2b/docs/porting/macos.md) 与 [sheng 的原版类绑定检查](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/scripts/build-gop-legacy-display-27.py) 说明了时钟标识与以太网接口的关系。D30 的 GaokunClockEthernet 同样走 IONetworkingFamily。实验版核对 400 个槽位和 134 个导入，虚拟机使用固定的本地管理地址并丢弃外发数据包。
- [xnulinux 的 XnuCpuMetal](https://github.com/AFK-surf/xnulinux/blob/1a2a246e2b3532a83367b806c4cf48b8d95aa765/kexts/XnuCpuMetal/XnuCpuMetal.cpp) 和 [Pipa 的注册过程](https://github.com/DevEslam1/UniXNU-pipa-macos27/blob/13ed0feb5ba402dc44a7750718da509a72aecbbe/package/GpuProbe.cpp) 用于确认服务基类、属性和注册时机。这里的插件名是 GaokunCpuMetal26，设备类是 XnuCpuMetalDevice。
- [小米的软合成方案](https://github.com/lenzhang/UniXNU-xiaomipad8pro/blob/db63836ae7da5cd70731462f93905010d8fcd364/docs/drivers/soft-metal.md) 把服务发现、首次提交和实际显示分开验收。此处使用有实际光栅化能力的 D30 lavapipe 插件。
- [一加的 GopScale](https://github.com/yzddmr6/onepluspad-2pro-macos/blob/a7d97d915a5b6a8b1b5a2fd35abec824da023beb/drivers/soc/display/NativeGopDisplay/GopScale.h) 提供整数插值依据。这个移植只接受等尺寸和精确 2:1 全屏。其余比例、裁剪、多层或越界请求继续拒绝。保留 [来源许可](LICENSE-oneplus)。
- [DroidVM 的复制路径](https://github.com/Droid-VM/macOS-DroidVM/blob/610ec4aeea0f2ffc0ef1becf9ada6935cae2a07f/docs/k27-gpu-cpu-copy-audit.md) 与 [reims-vgpu 视频协议](https://github.com/Droid-VM/macOS-DroidVM/blob/610ec4aeea0f2ffc0ef1becf9ada6935cae2a07f/docs/reims-vgpu-vtpv-contract.md) 涉及宿主支持。这里只借鉴验证方法。[caihong 的 GPU 验收标准](https://github.com/breezeczz/UniXNU-caihong/blob/d6e55af82d1837190fa1b8ce22e22ba328f6c66d/docs/gpu-acceptance-criteria.md) 对应 Adreno 750，不能据此推断 A690 性能。

## 软件呈现实验

按根目录说明准备基础、双卷、可写 Data 和公开状态查询版本后，在工作区根目录逐项运行。实验均使用本地 QEMU 的 HVF，七个虚拟核心，网络关闭。每个目标都保留单一启动项。修改前请保留旧记录，同一配置重跑会更新对应目录。

| 命令 | 单项变化与验收 |
|---|---|
| `make metal-service` | 使用备份里的插件与配套信任缓存，注册 GaokunCpuMetal，核对正确的 Info.plist。此时 WindowServer 等在 TimeSync。 |
| `make metal-clock` | 启动本地时钟接口，WindowServer 成功映射插件、转译库、Vulkan 加载器与 lavapipe。保留 JIT 被拒的对照。 |
| `make metal-render` | 仅在独立开发内核测试软件渲染 JIT。标准的代码签名监视器检查保留。 |
| `make metal-sizing` | 将虚拟显示用的显示比例降至 1×，验证 1600×1200 到 800×600 的矩形差异是否消失。运行记录显示仍需缩放。 |
| `make metal-scale` | 先用 ASan 和 UBSan 验证缩小，再编译临时 GOP 副本并打开完整 DMA 跟踪。该测试有抢占超时失败记录。 |
| `make metal-observe`、`make metal-login` | 相同内核、相同 6 GiB 窗口，分别观察 100 和 120 秒。关闭 QEMU 的逐条 DMA 跟踪，保留签名块检查、内核超时和崩溃采集。 |
| `make metal-audit` | 复核原始输入和各次捕获。即使已显示画面，只要完整跟踪组发生 panic，仍会在写出报告后返回失败。 |

JIT 实验增加了一个明确的权限例外。仅在含 `renderer-vm.patch` 的实验内核且设置 `cpu-metal-jit=1` 时，满足代码签名、平台二进制、特定版本 WindowServer 的 CDHash、该进程已映射 lavapipe、虚拟存储及渲染服务就绪条件的私有匿名 JIT 请求，才适用实验权限。此例外降低了来宾对该进程的动态代码限制。没有改宿主或其他进程的 JIT 策略，未写入平板，禁止将该实验内核当成日常启动内核。

`legacy_swap_accepted_count` 是显示家族接受的交换数，`legacy_retired_frames` 是完成的交换数。`scaled_frames` 只数成功的 2:1 缩小。`gop_transfers` 属于独立的 presenter，会在当前直接向启动帧缓冲区拷贝的路径上保持 0。是否真的显示需结合虚拟机屏幕截图确认。提交相同画面也会增加这些计数，不能折算为应用帧率。
