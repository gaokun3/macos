# Gaokun3 · TurnipMetal A690

本分支在 26C91 平板上通过了独立 Metal 应用的计算、顶点与片元着色、缓冲复制、IOSurface 双向传输、共享事件和全尺寸离屏绘制测试。桌面使用独立的试验启动项，正式版 M9 和镜像构建路径保持原样。

## 本地构建

用 Apple Silicon Mac 和 Xcode 27.3 运行。需要 Python 3.11 以上、Meson、Ninja、CMake、Mako、PyYAML、LLVM 工具、较新版 Bison 及已安装的 Metal 工具链。将项目的 Mesa 虚拟环境放在 PATH 最前面，从仓库根目录执行。

```sh
python3 -B tools/build_turnipmetal.py
```

脚本在 `.build/turnipmetal` 构建，首次运行获取 [TurnipMetal 1.3.0](https://github.com/yzddmr6/TurnipMetal/tree/0ed185c6b13607e8f5697b3bb485465b33c7b031)、Mesa 41040220 和 LLVM 21.1.8。驱动接口版本取自 [pins/sources.lock.toml](../../pins/sources.lock.toml) 锁定的 Adreno740。上游用到的 Mesa 和 LLVM 版本必须配对，构建目录随补丁、编译器和 SDK 变化重建。应用、编译插件以及驱动均在本机签名。

- 第一阶段的 `query`、`offline`、`transfer`、`image` 针对底层 Darwin 后端。`bounds` 和 `timeline` 用 ASan/UBSan 检查分配、地址边界、包长度、完成通知和事件句柄复用。
- `phase2/test` 使用内存模型。测试只录制并检查命令，不伪造 GPU 围栏。它编译真实 Metal 源码但不向主机 GPU 提交 Adreno 命令。
- `phase2/run` 是普通账户使用的独立应用实验目录。仅在已验证的 Gaokun3 目标机运行。整个目录一并复制，工作目录内须有同次生成的 `metal-app` 和 `TurnipMetal.bundle`。测试程序显式核验设备所属的 bundle，不接受系统默认设备代替。
- `phase2/desktop` 用于桌面实验。保留现有签名和完整性检查，不要把测试文件直接覆盖到日用 EFI 或系统扩展目录。

## 应用实测

在目标机的独立测试目录中顺序执行。每个命令均应退出 0。有图形错误或无响应时停止，保留原版入口。

```sh
set -e
codesign --verify --strict --deep TurnipMetal.bundle
codesign --verify --strict metal-app
for test in compile graphics blit compute triangle surface events desktop pages pipeline ipc
do
    ./metal-app "$test"
done
```

| 验收 | 结果 |
|---|---|
| `compile`、`graphics` | AIR 经本地 TurnipMetal 编译器生成 A690 管线 |
| `blit` | 16 KiB 受保护区填充验证通过 |
| `compute` | GPU 对 4096 个输入执行整数变换，逐项匹配 |
| `triangle` | 自定义顶点和片元着色器绘制全屏三角形，4096 个像素逐项匹配 |
| `surface` | CPU 与 GPU 双向读写同一张 BGRA 共享表面通过 |
| `events` | 通过第二个共享事件句柄等待 CPU 信号，并在 GPU 写入后通知原事件 |
| `desktop` | 连续六次创建 2560×1600 RGhA 共享表面并绘制，每张 4096000 像素均通过 |
| `route` | 仅在同级另放原版 M9 bundle 和发布标记时使用。普通测试进程取得 NMV2MetalDevice，并通过缓冲复制 |

第一次运行完整 Metal API 时，原时间戳路径生成了 A8XX 专有的 CP_BARRIER，平板 GPU 等待失败并卡屏。A6XX 路径按 Mesa 的 tu_query_pool.cc 改为等待空闲，增加顶层命令包检查后通过上述测试。该检查只检测已知不兼容操作和顶层边界，不替代完整的命令校验。

## 桌面试验

在提交后的干净源码树运行 `python3 -B tools/prepare_turnipmetal_desktop.py /path/to/new-tree`，目标必须是新的目录。它仅准备另一份源代码及经过签名验证的测试驱动。按常规 26C91 构建准备该目录的 M9、内核和 APFS 输入，运行构建和 ESP 导出。保持原卷组、设备身份及 M9 回退路径。测试内核要求完全匹配的 GPU addon、信任清单和原版系统卷输入，不能混搭其他内核的文件。

实验内核声明 TurnipMetalDevice。试验插件只对 WindowServer 创建 AdrenoDevice，其他应用通过同目录的原版 NativeAdrenoMetal.bundle 初始化。内核按既有流程在 Data 的 /Library/GPUBundles 安装驱动。回退时原内核继续选择 M9，测试目录可能保留。验证时需同时确认所选内核、WindowServer 实际加载的映像、登录后持续送帧和硬件旋转。注册项或离屏用例通过本身不能证明桌面接管成功。

## 限制与来源

- 应用使用本进程的 TurnipMetal 编译器编译简单的同步管线。系统 MTLCompilerService 不识别临时路径里的插件。尚未覆盖所有异步管线、动态库、反射与编译缓存场景。
- 每个进程的多条逻辑队列共用本连接的原生提交环。队列可以等待尚未提交的事件。原生四环、跨客户端公平计时和稀疏资源绑定还未实现。已通过下述短时桌面对照，尚未做长时间稳定性验证。
- 地址空间按客户端实际窗口限制，最多 3 GiB，64 KiB 对齐，不跨 4 GiB 边界，内核确认释放后复用。只处理调用方可访问的表面。现有 ABI 的共享内存和上屏路径与原生 TurnipMetal 内核有差异。
- A6XX 命令布局适配参考 [UniXNU-dagu-macos27 的 A650 适配脚本](https://github.com/huakai2253/UniXNU-dagu-macos27/blob/efd0b614c4cd56bb7bf6f47a36aa1de5672f9ab4/scripts/build-dagu-turnip-metal.py)，遵循 BSD-2-Clause-Patent。保留本机的 A690 芯片号和 UCHE 配置。上游的硬件、编译器和驱动许可证见各自源码。

## 桌面接管记录

- 第一轮系统安装了 11 个已校验文件，旧启动条件只识别 6 或 7 个。改为从本轮实际校验的清单生成文件数，同时保留安装状态、写入数、保护状态和摘要检查。对应测试在 `tests/test_turnipmetal.py`。
- 第二轮已核对 WindowServer 实际加载的两份映像。系统编译服务无法从 /Library/GPUBundles 访问编译插件。在实验项中使用 UniXNU 的 `gpu-bundle-system=1`，将相同文件只读提供在 /System/Library/Extensions，保留原来的目录权限和系统签名检查。此项仅适用于独立试验入口。
- 启用系统扩展视图后，WindowServer 可创建设备并初步上屏，登录时发生 GPU 等待失败。该版不适合作为默认入口。后续版本补齐 A690 的 8 个着色器核心数，发生异常时记录实际返回码和内核锁存的中断信息。应用离屏结果不能替代完整登录验证。
- 在 8 核心配置下，保留 SYSMEM、NOLRZ、FLUSHALL 和 SYNCDRAW 后，已在 26C91 登录并确认 WindowServer 加载 TurnipMetal。桌面使用 120 Hz 面板和 UBWC4 硬件旋转。普通应用仍通过 M9 创建设备。

## A690 桌面对照

同机电池供电，2560 × 1600，2 倍缩放。每轮用两组滚动网格正序、反序各测五个场景，每段预热 0.55 秒后采样 5 秒。以 `kern.gaokun_cadence` 的 `seen` 增量除以经过时间，单位为驱动确认上屏次数每秒。迟到的轮询可能影响间隔分布。此指标不能当成面板实际扫描帧数或应用渲染速度。D39 测两轮，其他配置各一轮。拖动、缩放仅纳入完成 50 次调整的段。

| 实机配置 | 单窗口 | 双窗口 | 叠加毛玻璃 | 拖动 | 缩放 |
|---|---:|---:|---:|---:|---:|
| D39 · M9 | 111.0 | 85.9 | 74.2 | 70.2 | 70.1 |
| 9c28a8dc · 禁用私有 UBWC | 62.7 | 44.6 | 39.6 | 37.8 | 37.3 |
| ab0735a4 · 允许私有 UBWC | 68.4 | 47.6 | 44.3 | 42.3 | 40.1 |
| 55caccb7 · 再尝试缩小缓存维护范围 | 70.1 | 48.4 | 45.4 | 40.1 | 41.7 |
| d62a08c2 · 允许私有 UBWC 和自动选渲染方式 | 57.6 | 44.3 | 37.5 | 35.1 | 35.3 |

后续版本沿用 ab0735a4 的渲染策略。撤去强制禁用私有 UBWC 的标志，保留 SYSMEM 和两项同步保护。移除 FLUSHALL、SYNCDRAW 任意一项或两项均在登录期间遇到 GPU 挂起。缩小缓存维护范围的试验在负载期间选取的完整批次中未能标记任何完整清单，未纳入本分支。自动选择渲染方式的试验五项均变慢，未证实各帧具体采用哪种模式。

在接入异步队列之前，实验驱动每 256 次成功提交输出一次 `GKTM batch`。ab0735a4 采样区间内 9 个完整批次的每次提交调用、围栏等待平均值的中位数为 1.20、14.47 毫秒。等待包括 GPU 执行、内核和调度开销。D39 在双窗口测试有 1719 次异步上屏许可，TurnipMetal 为 0。下表记录异步提交与上屏分别带来的变化。


## 异步队列与屏幕更新

- `Scheduler.h` 直接编译锁定版本的 TurnipMetal `kernel/GpuScheduler.cpp` 和 `GpuTimeline.h`。GPU_HOST_TEST 仅选用上游可移植的线程锁，实际任务通过 NativeAdreno 提交。每个连接最多保留 16 个任务，其中最多两个已交给原生命令环。CPU 标记不能越过更早的 GPU 任务。
- 前端补报零拷贝导入和驻留集。独立工作线程等到真实围栏完成，才发布队列进度和共享事件。队列、事件和缓冲区关闭时保留未完成的引用。围栏出错后停止该连接，未完成的工作不会计入成功。
- 仅在 WindowServer 的显示更新区间，对单个完整的 2560 × 1600 RGhA 输出请求内核核验。Method 22 只收固定尺寸输入，仍由内核校验最后提交的围栏、映射、所有权、时间和显示描述符。没有获准时，共享表面的写入仍需同步完成。
- 实机 `pipeline` 通过跨队列等待和 256 次顺序复制，`pages` 验证 16 KiB 零拷贝缓冲区边界，`ipc` 在两个独立进程间传递同一个共享事件，依次完成初值 1、父进程 GPU 通知 2、子进程 GPU 通知 3。

| 同一网格测试 | 单窗口 | 双窗口 | 毛玻璃 | 拖动 | 缩放 |
|---|---:|---:|---:|---:|---:|
| ab0735a4 · 旧适配层 | 68.4 | 47.6 | 44.3 | 42.3 | 40.1 |
| fb8495e4 · 新队列，上屏查询未接通 | 77.5 | 48.7 | 46.2 | 42.9 | 43.2 |
| 0eead6ba · 新队列与上屏许可 | 107.0 | 77.8 | 68.2 | 54.6 | 54.0 |
| D39 · NativeMetal M9 | 111.0 | 85.9 | 74.2 | 70.2 | 70.1 |

双窗口有 772 次异步许可，GPU 负载中位数 95.5%。拖动、缩放仍有约四分之一的相邻上屏确认跨越至少三个显示周期。以上是同一设备短时测试，未覆盖所有应用和长时间睡眠。

### A690 硬件专项

[gaokun3/macos #154](https://github.com/gaokun3/macos/pull/154) 的硬件调度和电源管理移植自 KarenKastlana 的 727c50e。仅用于独立启动项，默认不启用。每个专项都要求 `gpu-ttbr=2 gk-ifpc=0`。双环不能与复位或挂起组合。

- `gk-preempt=1` 已实测。在 12ff81f4 的普通队列压力测试中，切换计数由 2582 升至 2768，随后跨进程事件和六帧全尺寸读回通过。这个数字包含同一时间的桌面活动。
- `gk-pm=2` 在启动期间检查一次 GPU 电源域挂起与恢复。整机睡眠还需独立验证。
- `gk-rst=2` 允许专项程序请求一次 GPU 复位，可能中断其他图形任务。不要作为日用参数。

#### 电源域恢复

12ff81f4 在启动专项 `gk-pm=2` 失败。57ae908c 将错误定位到 CM3 已在复位状态时过早读取电源时序控制器的忙标志。参考 [Linux a6xx_rpmh_start](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/adreno/a6xx_gmu.c#L582-L607)，仅在已确认挂起后才改用恢复路径。先确认停机和复位，启动已配置的控制器，等唤醒应答与空闲，再加载固件、重建队列并检查四个新应答。首次冷启动仍先检查空闲。

bb042d93 实机确认 `GaokunGpuSuspends=1`、`GaokunGpuResumes=1`、`GaokunGpuPowerPhase=0`，管理固件到达阶段 8，收到全部启动应答。恢复后 M9 复制与 TurnipMetal 计算、事件、IOSurface 和六帧全尺寸读回通过。开机期间有两次无效的负载差值采样，未出现 GPU 丢失。尚未据此验证整机合盖睡眠。

#### 受控 GPU 复位仍未通过

**不要启用日用复位。** 测试会使整个图形桌面停刷，需要重启。bb042d93 的复位只收到 HFI 性能与带宽应答，29a3cc2b 在复位命令读回阶段停止。参照 [Linux 的复位脉冲顺序](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/adreno/a6xx_gpu.c#L1985-L1999) 调整后，f18b3e6d 在恢复前检查中退出。日志为 `phase=4, reason=4, step=8, detail=0, stage=114`。这里的 step 8 是设备所处的 GMU 阶段，不代表启动协议已结束。测试进程收到错误仅说明它发现了异常。复位计数为 0，未完成其他客户端继续工作的验证。

下一步要单独区分设备健康、已有 GMU 会话、GX 供电状态与两组 SMMU 的检查结果。保留停止提交、隔离 DMA 和同步等待的保护。上游的四个物理环及全局调度仍未移植，已验证的是 A690 双环和每连接的调度器。
