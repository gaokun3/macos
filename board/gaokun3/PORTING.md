# Gaokun3 实机移植记录

## 1　D31 桌面与抢占

[部署记录](../../evidence/d31.json) 对应 p5 的 `kernel-d31.macho`。D30 的启动参数、七核 MPIDR、11.5 GiB 内存窗口和原有 EFI 文件均保留。D31 继承 D30 的设备身份，重新生成随机种子，把 ADT 的 `GpuAddon` 槽换成 `RootPolicies`。D31 不安装插件，使用 p9 上已有的 GaokunCpuMetal26。应用级 GPU 用户客户端、触屏、实体键盘和触摸板均不在这次验收范围内。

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

[GaokunProvider](package/GaokunProvider.cpp) 需要来自本次启动的内核资源提供者。[startColdProvider](package/GaokunResources.cpp) 已能把收到的租约转换为 BoardAuthority，检查独占、设备状态、TCS、12 个流槽和两个 ASID。**目前仍缺真实的板级资源持有者与 ColdHandoff 回调实现。** D31 桌面项不调用该入口，不向 GPU 投票或提交命令。

1. 按[实机设备树](../a690-live.json)保留八个 MMIO 窗口、命令数据库和 ZAP 区。由内核平台服务在同一所有权锁下取得 DRV2、SCM 带宽、IRQ 和 GPU MMU-500 的租约。验证固件交接、复位、无在途命令、上下文停止和中断归属。无法证明时保持设备原状，不能从 Linux 上次运行的槽号推断。
2. [RSC](../../gpu/native/GaokunRsc.cpp) 采用 DRV2 基址 `0x18220000` 和 TCS 偏移 `0xd00`。从当前投票管理器取得其他客户的有效聚合值，独占一个 active TCS，检查另一槽无在途工作。先确认 MX、CX、GFX，再打开所需时钟并提交 MC0、SH0、ACV。逐项核对 ISSUED、COMPL 和本次 IRQ，保留其他客户平均带宽及峰值。寄存器定义参考 [Linux RPMh RSC](https://github.com/torvalds/linux/blob/master/drivers/soc/qcom/rpmh-rsc.c)。
3. [SMMU](../../gpu/native/GaokunStart.cpp) 核对显卡 SID 0、1 与 GMU SID 5，掩码 `0xc00` 展开为 12 条路由。按硬件实际的 SMR、S2CR 和上下文状态匹配，选择两个独立 ASID。设备停止且故障中断已接管后才能更改映射。不要复用 NVMe 的 SMMUv3 表。
4. [ZAP](../../gpu/native/GaokunZap.cpp) 在 GMU 应答且电源、时钟、带宽均已确认后，走 [GPU PAS 13](native/GaokunPas.inc) 的 INIT_IMAGE、MEM_SETUP、签名镜像装载、AUTH_AND_RESET。保留区 `0x8bf00000` 长 8 KiB，仅使用该签名固件要求的 4 KiB。按 [Linux SCM SMCCC](https://github.com/torvalds/linux/blob/master/drivers/firmware/qcom/qcom_scm-smc.c) 保留中断返回的 x6 会话，监控器与服务返回值都必须成功。禁止认证失败后回退到未签名加载。
5. 只有真机 XNU 日志包含 GMU/HFI 应答、ZAP Verified、非零提交、匹配的 CP fence 和 PM4 目标页回读一致，才将这一阶段标为通过。任何异常保留诊断，停止提交，保留仍可能被 DMA 使用的资源。

## 3　用户态与性能

先用受限的 IOSurface 导入和完成栅栏接通单个实机表面，再接入 Metal 提交、WindowServer 合成与显示。分别统计 CPU 拷贝、GPU 提交和完成、呈现延迟、温度与降频。验证调频及热保护后再提高运行点。旧的 Linux 测试不计入原生验收。
