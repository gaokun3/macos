# Gaokun3 实机移植记录

## 1　D31 桌面与抢占

[部署记录](../../evidence/d31.json) 对应 p5 的 `kernel-d31.macho`。D30 的启动参数、七核 MPIDR、11.5 GiB 内存窗口和原有 EFI 文件均保留。D31 继承 D30 的设备身份，重新生成随机种子，把 ADT 的 `GpuAddon` 槽换成 `RootPolicies`。D31 不安装插件，使用 p9 上已有的 GaokunCpuMetal26。应用级 GPU 用户客户端、触屏、实体键盘和触摸板均不在这次验收范围内。

[D31.1 实机记录](../../evidence/d31.1.json) 的启动编号为 2493。首次观测到 Finder 和 Dock 的计数器是 72139 ms。相同桌面 PID 连续观测 115819 ms，距 120 秒观察目标还差约 4 秒。七核定时器均响应。90 次拷贝、零拒绝、零 panic，App cryptex 仍报告 4/2。p7 本次只等待 69 微秒，p9 等待 87108 微秒，上一轮故障不能仅由这一次成功完全归因。

### D31 的实机故障与 D31.1

[第 2485 号记录](../../evidence/d31.1.json) 共 8 条，CRC 全部有效。日志从计数器 18896 ms 开始，18970 ms 写入 `offline owner SystemOS mount failed: 80`，两者相隔 74 ms。这个数字不代表从按下电源键到崩溃的时间。XNU 在 `load_init_program` 的 SystemOS 挂载入口中止，当时还没有执行 launchd。D30 成功启动时也出现过 `hfs_mountroot failed: 13`，之后由 APFS 接手。

此次记录里 p7 只打印出初始化开始，p6 已选为根设备。p12 只读核对了 p7 系统镜像的全部 2,917,138,432 字节，与固定 SHA-256 匹配。D30 旧实现的 `_native_verified_block_volume_device` 位于 `0xfffffff00c21ef80`，有查询和 IOSleep 循环。D31 改用一次性查询，可能在异步卷发布前返回失败。EAUTH 也可能来自根卷复验、挂载核对或清单发布，旧 panic 字段无法区分。记录中没有后续输出也可能受控制台缓冲影响。

D31.1 的 [挂载入口](patches/xnu/boot-media.patch) 在首次使用 SystemOS、AppOS 和 Data 时，通过 [IOKit 匹配通知](native/GaokunBootMedia.cpp) 按 UUID 与 BSD 名等待 IOMedia。已就绪的卷直接返回，未就绪的卷最多等 15 秒。没有循环休眠，也不改变分页路径。通知只确认就绪，之后仍按原有逻辑核对设备唯一性、NVMe 提供者、卷校验和实际挂载结果。

若再次异常，读取 `critical.json` 中的 `GK3Mount`。p7、p8、p9 的 0 至 5 依次代表未请求、等待、已发布、未匹配、属性异常和内存不足。`cache` 的首项为阶段，次项为返回码。阶段 0 为根卷检查，1 为 SystemOS 发现与绑定，2 为挂载参数，3 为 mount，4 为挂载后检查，6 为根卷复验和清单发布。`mount=-1` 代表尚未取得 mount 返回值。`manifest=-1` 代表还未执行清单发布。D31.1 的真机结果只接受第 2485 号之后的新记录。

### 81 秒的超时

[原样本](../../evidence/metal.json) 为本地 120 秒观察中的七核来宾。CPU0 上的 audiomxd，PID 339，计数器从 1947267430 到 1947417111，净耗时 6.233 ms，总耗时 6.236 ms，阈值 5 ms。原内核的 `0xfffffff00beb04f4` 调用 `_kqworkloop_bound_thread_park`，`0xfffffff00beb04fc` 调用 `_lck_spin_unlock`。回溯中的 LR 为 `0xfffffff00beb0500`，即 `_kqueue_scan+0x9d8`。对应 `bsd/kern/kern_event.c` 第 8031 行。此处发现超时，单个返回地址不能分配锁等待、调度和工作循环各自的耗时。其他历史超时出现在不同调用栈。

[抢占记录](patches/xnu/native-journal.patch) 复用 XNU 现有测量和入口回溯，在总耗时达到原阈值一半时记录各核最近一次窗口的起止 tick、中断用时、入口地址和返回地址。临界区内不分配内存、不打印、不发 NVMe 指令。日志线程和 panic 路径读取快照。保留原有抢占判定，不延长超时，不绑核，不加重试。排障时用同一构建的内核符号匹配 tick 与返回地址，勿把本地样本的地址直接套在 D31 上。

### 为什么要用原有 Data

本地样本记录到 WindowServer 和 loginwindow，375 次 JIT 成功，未记录 Finder。它的临时 Data、用户和 AppOS 组合与实机不同。D30 的第 2280 号实机日志中，约 22.457 秒首次观测到 WindowServer 和 loginwindow，63.021 秒首次观测到 Finder。至 372.686 秒共有 205 条记录，零缺失、零 panic。最后一次画面采样为 266 次接受、266 次拷贝、0 拒绝，A690 提交为 0。两者无法直接推导出同一故障原因。

- [物理 NVMe](native/GaokunNvme.cpp) 在固件队列停止后建立独立的 PCIe SMMUv3 映射。GPT、分区范围、类型、GUID、NXSB 和容器标识检查限定普通写入仅到 p9。系统卷 p6–p8 按 128 KiB 验证，内核绑定整份 [校验表](../../tools/native_volumes.py) 的 SHA-256。
- [Data](native/GaokunData.cpp) 用挂在本机 NVMe 提供者下的唯一卷身份定位现有数据。保留原有账号、主目录、桌面偏好和图形插件。D31 继承 `cpu-metal-jit=1` 实验配置，限定到匹配的 26C5035r WindowServer 和 D30 渲染器路径，仍会放宽这个进程的 JIT 映射限制。
- [持久日志](native/GaokunBootLog.h) 仅写 p5 预分配的 4 MiB 文件。检查 BPB、目录、两份 FAT、连续簇和文件标记，再进行开始记录回读。独立队列用 FUA 写入序号和 CRC。控制台约 2 秒刷一次，状态约 10 秒采样一次。若 NVMe 尚未就绪、记录队列正忙或机器直接复位，最后一段可能缺失。
- [会话](native/GaokunSession.cpp) 跟踪 WindowServer、loginwindow、Finder、Dock、认证和目录进程，记录输出接受数、拒绝数和完成拷贝数。PID 可证明进程存在，实际控件和壁纸由内屏确认。D31 通过条件为看见真实桌面，连续观察至少 120 秒，无进程重启、panic、校验失败或日志缺口，且有成功的显示拷贝。若画面停在背景，先查 Data、renderer、JIT、登录链及进程退出状态，再决定单一修正。

## 2　A690 原生冷启动

[原生服务](native/GaokunCold.cpp) 由会话线程在根卷、SystemOS、Data 已就绪，且 Finder、Dock、WindowServer 与一次成功呈现同时可见后触发一次。启动参数是 `gaokun-a690-cold=1`。该流程只测试离屏命令，界面保持原有软件合成。记录由独立 NVMe 队列写入 p5，同步保留控制台输出。

### D32.1 原生读回

[第 2590 号日志](../../evidence/d32.json) 中 DRV2 两个活动槽均空闲，电源与互联合计 9 个应答，命令库与签名镜像文件的摘要正确。CM3 仍在复位，HFI 尚未启动。MMU-500 返回 ID 7c017e0a/3000000a/5511，CR0 为 220406，FSR 为 0。驱动在枚举 SMR9 时以 -128 停止。没有调用 ZAP 认证、CP 提交或 PM4 校验。未运行的检查项即使初值是 0 也不能视为成功。

SMR9 的 8c000003 和 S2CR9 的 03000007 表示 SID 3 及其 0xc00 别名属于 CB7。D33 在锁定三个空槽之前逐个检测有效路由与两个目标上下文的冲突。仅比较双方都未屏蔽的位。保留所有不重叠的固件路由，在设置目标 FAULT 槽后复读旧值。若已有其他路由则不允许修改全局控制寄存器。

### D33 输入、调频和呈现

- [HX83121A](native/GaokunTouch.cpp) 从固定的 Gaokun3-UniXNU 版本取 GENI I²C4 传输和 HID 解析器。验证控制器地址 0x4f、4858:121a、复位 ACK、报告长度和五个触点槽。横屏坐标只转换一次，再由 [PianoTouch](native/PianoTouch/NOTICE) 产生绝对指针、点击、拖动和滚动。记录只含计数和错误码。
- [EPSS](native/GaokunPerf.cpp) 读取两个硬件频率表和 L3 表，按显示、JIT、触摸活动请求三个档位。交互目标为 E 核 2.112 GHz、P 核 2.4 GHz。不请求单核 turbo 或为 MPIDR 0x100 单独写值。TSENS0 的 CPU 和 CPUSS 通道高于 72°C 时降档，低于 63°C 恢复，读数无效时不提频。门限为本版测试选择。参考 [Linux EPSS](https://github.com/torvalds/linux/blob/master/drivers/cpufreq/qcom-cpufreq-hw.c) 与 [L3](https://github.com/torvalds/linux/blob/master/drivers/interconnect/qcom/osm-l3.c)。日志 req 是软件请求值，state 是硬件域状态的 L 值折算，两者都不能当作逐核实测主频。
- [D32 采样](../../evidence/d33.json) 记录的是显示交换次数。第 118412–148434 ms 期间接受和拷贝计数均为 49，拒绝数为 0。D32 未记录输入和拷贝耗时。D33 的 performance.json 按时间窗口计算成功呈现、触摸按下与释放次数、缓存刷新、旋转拷贝及二者合计占用的时间比例。nextUs 是触摸报告到下一次新拷贝完成的间隔，不能证明该帧已包含输入造成的变化。
- p12 的 12d1:10b8 位于 a400000.usb 的端口 3。接口 2 的 IN 0x81 提供 02/07/0c 报告，接口 0 的 IN 0x83 提供 04 鼠标报告。原生 xHCI 需要确认固件交接及独立中断、DMA 状态，保持外部 Type-C 端口不变。D33 未开启旧 xHCI 接管路径。

### 第 2648 号实测与全分辨率配置

[D33 的实机测量](../../evidence/d33.json) 中 24 次按下和释放一一对应，621 份 HID 报告，0 次传输错误。56 次画面拷贝共耗时 570350 微秒，刷新缓存另用 363829 微秒。平均每次分别约 10.18 ms 和 6.50 ms。19 个有 HID 报告的采样窗口中有 13 个没有呈现。102956 至 110963 ms 期间累计 237 份 HID 报告、7 次按下，没有新增显示请求。四个采样点 EPSS 域状态均为 2112000 / 2400000 kHz。最长无新帧的现象发生在显示驱动收到下一帧之前。仅凭这些数据还不能区分应用排队、软件渲染、合成器等待或垂直同步问题。

本次保留 SMR9 成功，已为 CB0/CB1 取得 0、1、2 号流槽。CM3 启动阶段 6 触发 IRQ 713，旧日志未采集 CB1 的故障地址。参考 [本机 Linux GMU 固定地址申请](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/adreno/a6xx_gmu.c#L1562-L1588) 将固定的指令缓存、dummy、debug 三段按特权页映射，日志与 HFI 列为普通访问。失败后由工作线程读出两个上下文的 FSR、FAR、FSYNR0/1 和 GR1 的 CBFRSYNRA，不在主中断中写日志。

低分辨率 D33.1 在白字阶段重启，未留下新日志。D33.2 恢复 D33 的完整 2560×1600 横屏、2 倍缩放和触摸坐标，CPU 温度健康时维持交互档。后续保留全分辨率。p5 上的文件名轮换，版本以菜单标题、哈希及日志开始记录为准。

### 首次原生读回

[D32 第 2539 号记录](../../evidence/d32.json) 已进入 Finder，完成中断预留，读到 DRV2 的 ID `0x20400` 和配置 `0x800c8104`。设备报告 2.4 版，DRV2 有 8 个 TCS，每个可容纳 16 个命令。原实现把 Linux 的表名 `reg_offset_ver_2_7` 误读为 2.7 版白名单，返回 -3。没有投票或提交。D32.1 在获取和发送两处共用一次版本判定，仅对该新实测组合增加支持，并核对控制、状态和命令寄存器步长。仍要求 TCS 空闲及全部应答。

### 本机约束与执行顺序

1. [设备树与命令数据库](../a690-live.json) 确定八个 MMIO 窗口、命令数据库、ZAP 保留区和资源名。D32 在本次启动创建内核 IOService 提供者。[GaokunProvider](package/GaokunProvider.cpp) 独占打开提供者，[BoardAuthority](package/GaokunResources.cpp) 管理存活、静止确认、地址范围和 PAS。ArmCpu 在同一注册锁下检查占用、使能、挂起和活动位，预留 DRV2、SMMU、GMU 与 GPU 的中断。已有使用者、活跃引擎或异常读回会阻止启动。
2. [RSC](../../gpu/native/GaokunRsc.cpp) 读 DRV2 `0x18220000` 和 TCS 偏移 `0xd00`，只使用空闲的 active TCS。先确认 MX、CX、GFX，再按实机命令库提交 MC0、SH0、ACV 和 SCM 路径上的 SN0、SN4、CE0。SN0 和 SN4 共用时钟域 3。九条命令均需 ISSUED、COMPL 及新产生的 IRQ。参考 [Linux RPMh RSC](https://github.com/torvalds/linux/blob/master/drivers/soc/qcom/rpmh-rsc.c) 和 [SCM 带宽路径](https://github.com/torvalds/linux/blob/master/drivers/firmware/qcom/qcom_scm.c)。
3. 电源管理基于本内核是退出 UEFI 后唯一 HLOS 投票方的假设。启动阶段按 [Linux rpmhpd](https://github.com/torvalds/linux/blob/master/drivers/pmdomain/qcom/rpmhpd.c) 和 [互联框架](https://github.com/torvalds/linux/blob/master/drivers/interconnect/core.c) 的同步前策略，CX 和 MX 取命令库上限，MC0 和 SH0 保持较高带宽，GFX 请求最低工作点。未从上一轮 Linux 的寄存器残值推导本次投票。尚未实现共享客户动态汇总、撤票、温控和正常关停，只供短测。
4. 真机 Linux 记录为 10 组流匹配寄存器、10 个上下文、36 位物理输出。旧方案需要 12 组流匹配寄存器，且页表指定了 40 位输出。现在用 [三组掩码匹配](../../gpu/native/sc8280xp-streams.patch)，GPU 两条 SID 0、1，GMU 一条 SID 5，掩码均为 `0xc00`。在电源、时钟及错误中断准备好后，检查 CM3 复位、RSCC 空闲、HFI、全局状态、每个上下文和全部流槽，选择未占用的槽和两个 ASID。只将已确认无效的目标槽置 FAULT，再按 CB0 和 CB1 分别安装映射。实时读回匹配值和屏蔽位。PCIe NVMe 所在 SMMUv3 与此隔离。
5. [冷启动](../../gpu/native/GaokunStart.cpp) 要求 HFI 应答和 GX 开启，确认 SQE 停止且读写指针为空。运行时设备树禁用 zap-shader，本机在 CP 初始化后的信任寄存器读回为 0。D33.4 的 PAS=5 误用了认证状态名，D34 把此路径单独记录为 `TrustCleared`（6）。`Verified`（5）仅用于实际通过签名 PAS 的路径。
6. [命令环](../../gpu/native/GaokunCp.cpp) 要求 `status=0 step=17`、九条投票确认、HFI 应答位图 `c6`、实际提交数与完成 fence 对应、初始化之后的 trial fence 和读回值相等，8×8 像素源区、旋转目标和保护区均无错误。第 16 步还在读回。#3265 有 113 条有效记录，零缺失、零 panic，离屏自检通过，桌面仍由 CPU 合成。最后一次采样的帧间隔达 32.65 秒。

## 3　D34 物理桌面

[打包工具](../../tools/desktop_addon.py) 校验 macOS 27 的两个 arm64e 镜像，复用现有 Turnip 和 metal2vulkan，生成含五个 bundle 文件及 `NativeAdrenoMetal.publish` 的六文件 addon。缺少发布标记会走插件的自测分支。原有四个信任模块保持不变，只追加这两个 CDHash。内核固定整个 addon 的摘要。PID 1 挂载 Data 后，六个文件都已写入或核对一致且保护操作未报错，才启动 GPU 工作线程。启动线程等待完成，设有 30 秒上限。菜单不启用 CPU Metal、匿名 JIT 特例或 GPU 旋转。

[GaokunDesktop](../../gpu/native/GaokunDesktop.cpp) 沿用 CB1 及实测三路流 ID。CB0 的静态表只作启动布局校验。硬件只编程一次，指向 34 位输入、36 位输出的动态表，预先将四段 CP 私有范围的 21 个叶子装入同一 VM，无用户句柄。页表按需分配。用户缓冲区按 16 KiB 主机页隔离，显卡按 4 KiB 映射。请求 768 MiB WC 池，连续内存不足时使用分散 BO。片上 GMEM 根据 [MSM 查询](../a690-msm.json) 取 4 MiB。当前只有一个 GPU 地址空间，直接提交仅给平台签名的 WindowServer，普通应用独立提交尚未开放。

查看 `make logs` 的输出与 `summary.json`，依次检查下列证据。

| 检查点 | 日志证据 |
| --- | --- |
| Data | `owner Data: GPU addon 6 files`，保护无错，GPUBundles stage 5 |
| GPU | `CB0 dynamic rc=0`、21 个叶子、PM4 校验、两个服务注册、`desktop publish=0` |
| 插件 | `GPU WS` 与当前 WindowServer PID 一致，`images=6` 表示 NativeAdrenoMetal 和 Turnip 均已映射。标记 6800 为进入，6801 为找到库，6802 为创建设备，6803 为返回设备。68f1 和 68f2 分别为库未找到、创建设备失败 |
| 渲染 | 检查客户端打开、分配、映射、导入、提交、等待和完成。全局故障和错误 IRQ 应保持零。CB0、CB1 的原始 FSR 保留在样本里，按 `fsr & 0xc00001fe` 判错。格式位 `0x400` 不计入故障。自检 fence 为 2，后续需同时观察提交、完成和 GOP 实际呈现增长 |
| 交互 | 计数连续增长后核对触摸区间的实际帧间隔。桌面静止时无需持续重绘。自动判定保守地要求两个连续增长的采样区间，不能单凭注册或离屏自检推断 FPS |

如果新启动缺少日志头，故障尚未到达 NVMe 记录点，保留先前样本。已部署版本的启动清单保存在 [D34 记录](../../evidence/d34.json)。回滚命令 `make restore-d334` 只切换 p5，保留 p9 上已有文件。GPU 旋转要先打通横屏路径，不能只靠 `fb-gpu=1`。


### D34 实测与 D34.1 对照

[启动 #3378](../../evidence/d34.json) 的 134 条记录连续且 CRC 正确。WindowServer PID 182，插件标记 6803，768 MiB WC 池申请成功。分配 324 次、映射 371 次、导入 47 次、用户态提交 1,690 次，四项均无错误。74 个采样中 CB0、CB1 都是 0x400，[Linux MMU-500 定义](https://github.com/torvalds/linux/blob/master/drivers/iommu/arm/arm-smmu/arm-smmu.h#L184-L206) 将 10 和 9 位定义为 FORMAT，本仓库 ArmSmmu4KProgram 也只使用 `0xc00001fe`。错误 IRQ 为零。日志只覆盖成功的第二次启动。

D34 在 Finder 出现后有 24 个发生输入的采样区间，合计 62.112 秒、946 次拷屏，约 15.23 次每秒。全程 1,014 次拷屏，平均每次缓存刷新 5.03 ms、横屏拷贝 8.43 ms。`COST.nextUs=35510` 是最后一次捕获到的输入到下一次拷屏结束的间隔，不能推断平均触摸延迟。

[D34.1](../../evidence/d34.1.json) 复用相同插件和 trustcache。参考 [sheng 对同版本色彩的记录](https://github.com/UniXNU/UniXNU/blob/46e733132a52b16fb92f12802cfbe244814e6f2b/docs/devices/sheng.md#L424-L435)，`fb-half=2` 用 kEncoded 转换 RGhA，BGRA 不变。`vsync=60 vsync-fixed=1` 只改变软件节拍，不能保证单缓冲 GOP 与面板扫描同步。横屏从前绕过 direct scanout 分支中的 gpuWrote。现在复用它捕获每次 swap 的命令环目标，未到达目标时让出显示工作循环，完成后才执行 CPU 读和旋转。`gate=1` 表示事件源可用，`pending/checked` 记录发生等待和检查的帧数，`half` 统计半浮点帧，`peakUs` 是最长等待，`slow` 记录超过 250 ms 后才完成的次数。若 D34.1 仍闪，需单独检查单缓冲扫描撕裂及部分窗口的纹理更新。

D34 的 `GPU.wait=570864/567447` 汇总内部零超时 fence 查询及非零返回，每次外部请求可能包含多次查询。旧流程只在中断中计数，等待者执行 10 微秒忙等。D34.1 在锁外等待 CACHE_FLUSH_TS，重新检查完成值后才退回引用。比较 `GPU.requests`、`flushIRQ`、`wakes`、`expired` 和 `races`。1 ms 是单次睡眠上限，调用方的剩余时间更短时优先遵循调用方期限。`GPU.irq` 仍只表示首个错误中断。

两个 imported ownership 开关仍为零。macOS 27 的 NativeBridgeMetalFrontend 把 kSurfaceFlush 设成 false，内核不能假设所有只读导入都已由客户端清理。GPU 写入的导入还可能被 CPU 和其他进程读取，不能仅凭单一提交者推导独占权。

D34.1 已由机主实测，色彩和窗口闪烁均有改善。本轮同时改变颜色查表、显示节拍、提交等待和呈现同步，无法单独确定各改动对闪烁的贡献。[启动 #3512](../../evidence/d34.1.json) 记录的 2,996 帧均为半浮点帧，全部经过同步检查，2,892 帧曾等待。4,459 次提交全部完成，3,426 次唤醒来自 IRQ 332。21,329 次外部等待共做了 54,616 次内部查询。记录中没有 panic 或 SMMU 故障。

### D34.2 动态 ASID

同一内核的 #3685 启动运行 146.445 秒，未进入 Finder。三个 WindowServer 进程以信号 6 退出。插件六个文件均核对一致，RSC 九个投票收到确认，MMU 选择了 ASID 2、3。[GaokunCold](native/GaokunCold.cpp) 检查十个上下文的 TTBR 值后选择两个未使用的非零编号。D34 引入的 [programDesktopBank](../../gpu/native/GaokunDesktop.cpp) 只接受 1、2，在 CB0 编程前返回 -201，GPU 未发布。故障寄存器为零，旧版打印的 FAR 和综合征不能用来推断 DMA 错误。

[D34.2](../../evidence/d34.2.json) 保留固定 CB0/CB1 和原有流冲突检查，按本次分配校验 ASID，接入流之前再核对两个 TTBR0 高 16 位。重复启动该驱动返回 -219，分配与上下文不一致返回 -201，硬件读回不一致返回 -220。新版本要求分配与硬件读回匹配才能通过日志验收。原始日志保留在本地，`python3 -B tools/journal.py 日志文件 --d31 --boot 启动号` 可选择历史样本。D34 和 D34.1 都含有旧限制。更早的无日志复位仍未定位。

### 后续 GPU 旋转条件

`fb-gpu=1` 目前没有打开。横屏分支跳过 native_legacy_gpu_offer，现有 GpuScanoutPresenter 要求输入输出等宽高。预编译插件只带同方向拷贝及颜色转换，D34 的接口也不允许映射 GOP。要接入 2560×1600 到 1600×2560 的旋转，先在受限的目标缓冲上用分块计算核完成 `(x,y) -> (1599-y,x)`、kEncoded 和 stride 校验，再验证四角、边界及写完成 fence，最后再交还 IOSurface。直接写单缓冲仍可能撕裂。需独立验证扫描同步或可安全切换的显示缓冲。优先复用 Metal 前端现有计算管线，不改变 Mesa/Rust 版本。

### D34.2 实测和 D34.3 启动修复

[#3853](../../evidence/d34.2.json) GPU 使用 ASID 2、3，两个 TTBR 读回一致。WindowServer 完成 5,686 次硬件提交，GOP 呈现 4,167 帧。876.588 秒处记录 `Halt/Restart Timed Out`，退出前的桌面进程已经消失。内核日志在关机超时前不含足以确定阻塞客户端的信息。启动照片末行的 IOCPUInterruptController 警告在 #3512 和 #3853 也出现。照片对应的早期复位没有独立的 NVMe 日志头。

[D34.3](../../evidence/d34.3.json) 把中断控制器接到 IOService 树，先安装向量，再发布服务。副核先安装处理函数再启用 GIC。待注册 CPU 和引导核标志采用一致的原子顺序。正常电源请求遵循 UniXNU-sheng 的 [BootPower 分派](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/package/BootPower.h)。仅在 SMC 通道且功能探测通过时安装对应关机和重启支持，不覆盖已有回调，不修改看门狗。新日志区分 `notify-restart` 或 `notify-halt`、`notify-complete`、`system-reset` 或 `system-off`。遇到 `firmware-returned` 表明固件请求返回了控制权。电源记录本身无法证明硬件已完成关机。

### 分开验证输入和显示

[本机记录及编译清单](../../evidence/desktop-candidates.json) 中的每个 profile 都相对于 D34.3 单独构建。各候选共用未修改的 Metal 插件和卷校验表，均未把独立的转屏对象加入 WindowServer。编译入口 `make local-digitizer local-spi local-display-irq local-triple local-rotate`，本地核验入口 `make check-candidates`。默认 `make update` 仍读取普通 candidate，候选通过 `tools/device_install.py` 的 `update --variant` 显式选择。每个候选切换都只保留 p5 一个菜单项。

| Profile | 版本和变化 | 实机判据 |
| --- | --- | --- |
| stable | D34.3，原有触控和呈现 | 新编号、SMP 记录、正常桌面、正常关闭，单次成功不代表秒重启已解决 |
| digitizer | D35，I²C 五触点直接进入原生 Digitizer | `DIGIT bus=1 bound=1`、`TP match=1`、双指操作时 `peak>=2`，验证单击、列表滑动、两指缩放和抬手。若获取不到屏幕 UUID，保留旧指针路径 |
| spi | D35.1，GPIO 软件 SPI 和 Linux 十触点解算 | 只有芯片 ID 和首帧校验通过才发布 SPI。要求 `bus=2`，查看 `raw`、`bad`、`us`、`fw` 和 HID 错误。若初始化失败会尝试恢复 I²C。运行阶段的固件重置会中止 SPI 采集 |
| display-irq | D34.4，显示工作循环监听已确认的 GPU 完成中断 | `panelArms`、`panelIRQ`、`panelWake`、`panelTimer` 和等待峰值。同一条路径重新读 fence，收到中断不代表可以提前释放 IOSurface |
| triple | D34.5，仅开启已有前端的 `ca-triple-buffer=1` | 同一拖动动作下比较帧间隔和输入到下一次拷屏的延迟。单缓冲 GOP 仍可能撕裂 |

D35 复用 [PianoTouch 原生触屏](https://github.com/lenzhang/UniXNU-xiaomipad8pro/blob/db63836ae7da5cd70731462f93905010d8fcd364/docs/drivers/touch.md) 的触点槽位分配、掌触取消、抬手和完整报告。把 NativeLegacyDisplay 的 IOMFBUUID 传给 HID 设备和首次发布的事件服务。绑定和接收计数只能证明数据走到内核，应用能否获取手势须单独确认。没有同时向系统发送鼠标拖动和原生触摸。

D35.1 的 [Linux 驱动](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/input/touchscreen/himax-spi-core.c) 每次读取 5,132 字节，前 5,060 字节包含帧头、校验、60×40 矩阵和状态。坏帧不会进入基线学习。由 [hx-algo](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/input/touchscreen/hx-algo.c) 进行检测、掌触过滤和轨迹跟踪。当前传输参照 [EwokOS 同机型](https://github.com/MisaZhu/ewokos.hardwares/tree/865484bf31789dd1777f31230aaf3727c95d2038/qcom/8gen3/3rd/matebook/drivers/himaxd)。软件 SPI 不具备 Linux 的 12 MHz 硬件时钟保证。升级硬件 SPI 需要 SE6、GPI TX/RX 及 apps SMMU 的独立映射。不可把现有 A690 的 CB0 或 NVMe 的 SMMUv3 当作 GPI 使用。

### 转屏和直扫

#3853 每帧平均刷新 4.96 ms 和 CPU 旋转 8.39 ms，合计占 60 Hz 一帧约 80%。p12 的 DRM 只读查询显示主屏为 1600×2560、120 Hz、XR30，8 个平面都未列出 90 度旋转或 RGBA16F。与 [SC8280XP DPU 表](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_8_0_sc8280xp.h) 一致。该结论限于当前驱动公开的能力。

[旋转编码器](../../gpu/display/GaokunRotate.mm) 复用 AdrenoMetal 的 scanout AIR 和 GopFramebuffer 的 kEncoded 查表。它以目标网格调度，将横屏 RGhA/BGRA 的采样、颜色转换和旋转合成一次计算。输入与输出均要求独立、已分配、合法的 IOSurface，只导入共享页，拒绝重叠的内存。生成对象尚未链接入当前插件。下一步是让受限服务提供可复用的面板方向目标池，并在应用 SMMU 配好 MDSS 访问权。命令完成后才能翻页，显示控制器在 vblank 锁存并退休上一页后才能复用它。GPU 后处理仍有一次整帧读写；如果要省掉这次写入，须让合成器的最后一遍绘制直接输出到面板方向、显示控制器可接受的表面。

## 副核上线与 USB 交接

[D36](../../evidence/d36.json) 失败后，与刷入前相同的 GK3LOG 最后一次启动仍为 [D34.3 #4378](../../evidence/d34.3.json)。照片可见 `boot CPU registered, starting secondaries`，无法确定复位时的指令。日志写入依赖 NVMe。没有新的头时，不从旧日志推断本次 panic。

[D36.1](../../evidence/d36.1.json) 的 [ArmCpu](patches/armcpu/ordered-online.patch) 在 CPU0 完成注册、其余六个设备节点全部到齐后才派发一个工作线程。XNU 12377 从 `ml_processor_register` 进入 `processor_boot`，旧工作线程使用的 `processor_start_from_kext` 直接返回失败。现在按逻辑核号启动，借 [XNU 自有等待函数](patches/xnu/ordered-online.patch) 确认每核完成启动。只由主核修改共享 GICD_CTLR。保留原生超时和 MPIDR 0、0x200 到 0x700。

- 先看每个 `GK3SMP: cpu=N mpidr=... register` 与对应的 `online step=7 psci=0`。六个副核都完成后应出现 `scheduler ready, secondary init count=6`。如已进入桌面，再核对七核时钟、A690 提交完成数和拷屏。
- 若出现 `ubc_upl_map kr=0x3`，单独核对共享内核地址区与 WC 池。#4333 记录的共享区为 1061 MiB，GPU 预留 768 MiB。随后 decmpfs 失败、cs_blob 报 85，PID 1 无法载入 libSystem。#4378 共享区为 1328 MiB，未见该错误。两次均有六个副核就绪标记。该差异还不能确定 D36 复位原因。
- [USB 采集](native/GaokunUsb.cpp) 需要 WindowServer、Finder、Dock、Data 就绪和首帧拷贝。检查三路的 `clocks`、`role`、`cmd`、`sts`、`used`、`legacy` 与端口状态。`complete` 只表示各路都有判定。`released` 仅表示当前寄存器符合静止条件，无法证明 DMA 路由可用。时钟不全时不读取控制器，未触碰 APPS SMMU。
- Ubuntu p12 的内置 MP 控制器在 0x0a400000，SID 0x800，GIC INTID 165。磁吸盖 12d1:10b8 位于 USB2 端口 3，PORTSC=0x603。另两路 C0、C1 分别为 0x0a600000 和 0x0a800000，SID 0x820、0x860，INTID 835、842。历史 D28 的 PORTSC3=0x80 缺端口电源标记，No-Op 命令也无完成事件。判定位见 [Gaokun3 Linux xHCI 端口定义](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/usb/host/xhci-port.h#L15-L30)。三路的供电、角色和 DMA 归属需分开验证。

### D36.2 本地候选

#4333 的 `ubc_upl_map` 返回 3，即 `KERN_NO_SPACE`。XNU 12377 的 `bsd/kern/ubc_subr.c` 经 `vm_upl_map(kernel_map, ...)` 进入 `osfmk/vm/vm_pageout.c` 的非向量 UPL 映射，使用 `VM_MAP_KERNEL_FLAGS_DATA_SHARED_ANYWHERE`。A690 预留走 `IOBufferMemoryDescriptor` → `IOKernelAllocateWithPhysicalRestrict` → `kmem_alloc_contig`，同样使用共享数据区。共享区大小是地址空间容量，不能从中直接得到剩余内存。

`make local-usb-budget` 仅在 D36.1 基础上改变 [A690 启动预留](../../gpu/native/GaokunDesktop.cpp)。将原定 768 MiB 限制为共享区总量减 512 MiB，最少为零。512 MiB 是这次实验的余量目标，已存在的内核映射也占用该余量。#4333 的布局将请求 549 MiB，#4378 仍请求 768 MiB。沿用原生分散页分配，保留 36 位 DMA 和原有 CB0 空间。日志 `shared_va` 记录预留请求、实际容量、状态、池用量峰值、分散分配数和 UPL 映射错误次数。重点比较 `upl_no_space`、`first_finder_ms`、`desktop_gpu.verified` 与 GPU 分配错误。此候选未部署，不能用它判断副核启动期间的故障。

### D36.1 实测与 D36.3 采集

[两份实机记录](../../evidence/d36.1.json) 都包含六组顺序上线标记和 `SMP timer=7f wrong=0`。#4477 在 41.356 秒观察到 Finder，#4571 在 43.109 秒观察到 Finder。两次均无 panic、无日志断号、无 SMMU 故障。A690 分别完成 423/423 和 451/451 次提交。结果覆盖两次有日志的启动，过早复位仍可能没有记录。

两次都出现了 `USB done=1 released=0`，只留下 C1 的单独记录。C1 报 `cmd=0 sts=1 iman=2 erst=1 used=e`，控制器停止，DCBAA、ERSTBA、ERDP 非零。没有足够证据接管该控制器。MP 和 C0 的寄存器值未知。旧版先派发采集线程，再写 Finder 首次出现的采样，两个线程都争用同一条持久日志队列。`beginLog()` 忙时会直接丢弃单条 USB 消息，CRC 和序号无法检测在提交前丢失的内容。

`make local-usb-report` 构建 D36.3，沿用 D36.1 的内核配置和 USB 寄存器读序，未合入 D36.2 的显存池实验。先完成桌面采样，再启动采集线程。每个控制器访问前发布已收集的文本，持久日志忙时保留未写部分，在下一次发布或常规采样中写入。验收需要原始日志含三个 `survey begin`、三个 `released`、匹配的 `survey end` 且无截断。检查 `usb.controllers.mp` 的时钟、端口 3 电源、连接状态、控制器和事件环占用情况。未启动 xHCI，不能通过这版测试键盘输入。
