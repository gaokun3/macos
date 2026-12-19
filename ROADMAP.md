# Gaokun3 原生 macOS 27.3 日用路线图

华为 MateBook E Go（SC8280XP、Adreno 690），系统版本 `26C5035r`。目标是在全分辨率下独立完成登录、输入、联网、浏览、音视频和合盖待机，逐步接近同机 Linux 的日常体验。

**2026-12-19 基线**　[最近一次启动 #7829](evidence/d39.json) 使用 D39 `f018575a`。屏幕键盘短暂出现，进入桌面后锁屏时消失。后续锁屏修复 `2292b887` 已写入 p5，独立回读 9/9 通过。机主反馈基本可用，待归档与该镜像对应的新日志。测试步骤见[阶段 1](board/gaokun3/STAGE1.md)，实时版本、任务认领和交接见[共享白板](AGENT_BOARD.md)。

**当前顺序**　优先推进 A1–A2 的 GPU 流畅性，第二优先级为 Wi-Fi（W1 只读探测已接入），第三为无需 SMMU 的 SPI 触摸。统一主线保留七核、16 KiB CPU 页、4 KiB GPU 页表和 Turnip/AdrenoMetal。D39 锁屏改动未提交，保留现状等新日志，独立于 GPU 开发。

## 1. 硬件和系统现状

| 模块 | 状态 | 还要解决什么 | 难度 |
|---|---|---|---|
| 原生启动与关机 | 已实测 | 持续统计冷启动、正常关机和偶发无日志头复位 | 中 |
| CPU 多核 | 七核已实测 | 查明 MPIDR `0x100` 的固件归属后再评估第八核 | 极高 |
| CPU 调频 | 已接入 EPSS | 核对空闲降档、温度与续航，区分频率请求和实际状态 | 中 |
| 内存 | 11.5 GiB 窗口 | 核对固件保留区和可回收内存，避免坏页 | 高 |
| NVMe 与 APFS | 已实测 | 长时读写、休眠恢复及异常断电回归 | 中 |
| GPU 硬件渲染 | WindowServer 已实测 | 普通应用直接提交还缺多进程隔离 | 高 |
| GPU 调频与温控 | 已编译，默认关闭 | 先核对实际计数器与温度，再单测动态调频。共享带宽撤票未实现 | 高 |
| 内屏显示 | 已实测 | 保持 2560×1600 横屏、2 倍缩放及色彩修正 | 低 |
| 交互流畅度 | 偏低 | #7829 触摸活跃期间仅 12.29 次拷屏/秒 | 高 |
| 扫描撕裂 | 待修 | 单缓冲 GOP 缺少与扫描同步的硬件翻页 | 很高 |
| 锁屏动态壁纸 | 背景黑闪 | 分别跟踪壁纸进程、表面复用和整屏输出 | 中高 |
| 背光 | 已编译，待测 | 独立验证 `gaokun-bl=1`，小幅调暗后恢复 | 开发低，实测有风险 |
| 触摸屏 | I²C 手势已实测 | 已接入可选 GPIO SPI 与独立 SE6 只读检查，禁止 GPI DMA | 高 |
| 屏幕键盘 | 机主反馈基本可用 | 等待 2292b887 对应的日志归档 | 低至中 |
| 磁吸键盘 | Parked | 仅保留 USB MP 调查记录 | 很高 |
| 磁吸触控板 | Deferred | 随磁吸键盘一并暂停 | 中高 |
| 两路 USB-C | 未通 | C0、C1 分别核对角色、供电、DMA 和热插拔 | 很高 |
| 电池、充电 | 基本状态已实测 | 剩余时间、低电量策略、实际功率与 PD 协商 | 中高 |
| 实体按键 | 已实测 | 继续验证电源键休眠和音量键实际音频控制 | 低 |
| 合盖检测 | 已实测 | 合盖熄屏、开盖恢复和睡眠联动 | 高 |
| Wi-Fi | W1 已编译，W2 仅主机验证 | 在 PCIe 0006 验证已有链路，随后接入独立映射、MHI、ath11k 和系统网络接口 | 很高 |
| 蓝牙 | 待移植 | WCN6855 UART、固件、键鼠和 Wi-Fi 共存 | 高 |
| macOS 原生 SSH | 待联网 | 当前 SSH 终点为 Ubuntu p12，macOS 占位网卡丢弃发包 | 联网后低 |
| 扬声器与耳机 | 未通 | ADSP、AudioReach 和 IOAudio2 音频路径 | 很高 |
| 麦克风 | 未通 | 输入拓扑、录音和休眠恢复 | 高 |
| 视频硬解 | 未通 | 本机 VPU2 的 HFI Gen1 协议和 VideoToolbox | 很高 |
| 视频硬编码 | 未通 | 编码会话、格式转换、质量和负载验证 | 很高 |
| 休眠唤醒 | 未通 | SoC 电源域、存储及其他设备的保存和恢复顺序 | 很高 |
| 外接显示 | 待调查 | USB-C DP Alt Mode、扩展坞、内外屏切换 | 很高 |
| 摄像头 | 待调查 | 传感器、ISP、固件及应用接口 | 极高 |
| 笔、传感器和身份验证 | 待调查 | 先核对实机配置及 Linux 支持，再分项评估 | 待评估 |
| Safari 和常用应用 | 待实测 | AppCryptex 已挂载，挂载时查询 Safari 信息文件失败，需检查最终启动结果 | 中 |
| 系统更新 | 未验收 | 适配版本相关接口，准备回退并验证升级前后数据 | 很高 |

## 2. 开发排期

按实机结果逐步放行，投入为估算人日。每次只开一个新开关，保留全分辨率、原生 I²C 触控和当前电源参数。功能关闭时走原始路径。

| 优先级 | 阶段 | 预计投入 | 验收条件 |
|---|---|---:|---|
| 1 | A1 频率、负载、TSENS 观测，已编译 | 1–2 | 区分请求与实测。无有效温度时禁止提频 |
| 1 | A1 动态调频，已编译 | 4–8 | 遥测通过后单测，验证升降档、空闲、热保护和正常关机前的最低档应答 |
| 1 | A2a 显示 fence，已编译 | 2–5 | 减少全局锁争用，不得提前放行未完成帧 |
| 1 | A2b 导入缓存维护，已编译 | 3–7 | 按提交引用整块维护，暂不采用脏页提示。缺少所有权或引用证据时保留完整同步 |
| 2 | B0 Wi-Fi 代码、DT 和 ABI 审计 | 同步准备 | 只读核对映射、固件、依赖和驱动边界 |
| 2 | W1–W3 联网 | 10–25 以上 | 逐步验证枚举、MHI、扫描、关联、DHCP，随后实测 SSH |
| 3 | C 触摸 | 5–12 | GPIO SPI 基准与 GENI FIFO/PIO 可行性，保留 I²C 回退 |
| 条件满足后 | A3 显示与多客户端 | 15–40 以上 | A1–A2 确认稳定 30+ 后，依次验证表面保护、GPU 旋转、硬件翻页、多客户端 |
| 后续 | 背光、音频、蓝牙、待机、硬解、更多内存 | 待排 | 按第 1 节逐项验证 |
| Parked | USB MP、磁吸键盘及触控板 | 暂停 | 不安排新的主控启动或映射试验 |

## 3. 优先做哪些调试改进

| 工作项 | 当前限制 | 完成标准 |
|---|---|---|
| 免实体键盘登录 | #7829 进桌面后锁屏丢失键盘 | 点一次字符再退格，密码框圆点出现并消失。进程在场只能证明程序存在 |
| 持久日志自动对比 | 人工逐条比较历史启动耗时 | 自动识别新启动号、日志缺口、首个异常、关键进程和呈现变化 |
| 延长关键进程记录 | #7829 控制台止于 32.472 秒，首次采到 Finder 已是 45.866 秒 | 登录后保留启动、退出及 dyld 错误，禁止记录按键内容 |
| 提前定位复位 | 日志依赖 NVMe 就绪 | 无新头时报告未知，调查可安全读取的早期阶段标记 |
| 图形基准 | 不同启动的操作强度不同 | 固定全分辨率、拖动动作及统计窗口，比较帧间隔分位数、等待、温度和触摸延迟 |
| 真实网络与 SSH | [占位网卡](board/gaokun3/package/GaokunClockEthernet.cpp) 丢弃发包 | 先验证 Wi-Fi 双向收发和重连，再经授权用密钥直连 macOS，采集日志、崩溃报告和性能数据 |
| 低成本画面对照 | 壁纸闪黑时前景仍可见 | 经允许改用静态背景作对照，恢复动态背景后复测，单独记录撕裂 |

**USB MP 已暂停**　CB6 共享且 CB126 第二级转换启用。保留[历史调查](board/gaokun3/STAGE1.md)，停止单页验证、枚举、重新绑定与固件页表检查。

## 4. A690 性能基线与目标

数据来自 [D39 两次实机记录](evidence/d39.json)。两次使用全分辨率横屏。触摸活跃区间的拷屏次数反映输出进度，与面板刷新率、应用自身 FPS 分开统计。线程间耗时可能重叠，不能直接相加。以下目标用于后续验收。

| 指标 | #7713 | #7829 | 第一阶段目标 |
|---|---:|---:|---|
| 用户态提交次数 | 1,938 | 1,057 | 持续增长 |
| 提交错误 | 0 | 0 | 保持 0 |
| 已完成拷屏次数 | 1,231 | 700 | 持续增长 |
| 触摸活跃时长 | 45.627 秒 | 31.406 秒 | 固定测试动作和时长 |
| 活跃期间拷屏次数 | 564 | 386 | 逐帧核对完整性 |
| 活跃拷屏速率 | 12.36 次/秒 | 12.29 次/秒 | ≥30 次/秒 |
| 活跃期间 fence 等待 | 53.86 ms/次 | 42.67 ms/次 | <10 ms/次 |
| 活跃期间刷新加旋转 | 13.80 ms/次 | 13.56 ms/次 | 降低 CPU 占用 |
| 全程平均 CPU 刷新 | 5.12 ms/次 | 5.23 ms/次 | <2 ms/次 |
| 全程平均 CPU 旋转 | 8.56 ms/次 | 8.43 ms/次 | 交给 GPU 或 DPU |
| 活跃期间导入缓存发布 | 18.14 ms/提交 | 16.04 ms/提交 | <3 ms/提交 |
| 全程 PROBE.lockBusy | 201,196 | 95,114 | 结合采样时长与拷屏数判断 |
| 活跃期锁忙次数/拷屏 | 180.693 | 140.415 | 越低越好，分开看首次捕获与后续轮询 |
| 活跃期缓存维护量/拷屏 | 1,351.174 MiB | 1,067.246 MiB | A2a 保留同步，A2b 降低冗余量 |

| 顺序 | 改动 | 验收重点 |
|---|---|---|
| 1 | 采集真实 GX 频率和忙时 | 区分启动请求档位和实测频率 |
| 2 | GMU 动态调频、空闲降档、温控撤票 | 负载响应、温度异常保护、关机撤票 |
| 3 | 减少 fence 查询锁竞争 | 统计等待时间与高分位帧间隔，保留完成检查 |
| 4 | 按本次提交涉及的 BO 维护缓存 | 保留非一致性 DMA 同步，统计处理量，确认无陈旧数据 |
| 5 | 逐个 IOSurface 保护读写和释放 | 显示读完前不复用，排查黑闪、花屏 |
| 6 | A690 旋转及颜色转换 | 验证方向、半浮点颜色、边界和输出缓冲区 |
| 7 | DPU 8.0 双缓冲与 VBlank 翻页 | 全分辨率稳定 60 Hz，无提前复用、下溢和撕裂 |
| 8 | 多进程 Metal | 隔离地址空间与对象，两个应用并发及退出后能回收 |
| 9 | 合成器最后一遍直接输出可扫描表面 | 省掉最后一次整帧读写，再独立评估 120 Hz |

### A1 频率、忙时与温度观测

已核实 [GaokunStart.cpp](gpu/native/GaokunStart.cpp#L263) 冷启动请求索引 1，[GaokunPlan.cpp](gpu/native/GaokunPlan.cpp#L78) 的索引 0 为关闭档。1–8 对应 [270、410、500、547、606、640、655、690 MHz](board/gaokun3.json)。#7829 记录 HFI 应答和 GX 开启，没有运行中频率回读，不能断言全程锁在 270 MHz。

| 计划步骤 | 依据与安全条件 |
|---|---|
| 先只读 | [Linux a6xx_gpu_busy](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/gpu/drm/msm/adreno/a6xx_gpu.c#L2437-L2450) 用 19.2 MHz 的 XOCLK0 计忙时。[msm_gpu.c](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/msm_gpu.c) 以 CP 周期差和常开计时器差求有效频率。本机按日志区间统计，可能包含时钟门控和空闲时间，不据此断言瞬时 OPP |
| 再验证 DCVS | [GaokunRsc.cpp](gpu/native/GaokunRsc.cpp#L149) 核对冷启动资源授权与频率表。270、547、606、640 MHz 的峰值带宽请求依次为 1,804,000、6,220,000、10,944,000、10,944,000 kB/s。参考 [sheng 策略](https://github.com/UniXNU/UniXNU-sheng/blob/969ce47b8defd26a34d783d0138475bfb14223c5/package/GpuDcvsPolicy.h)，使用本机档位 |
| 保护与退出 | 温度无效、过热或 HFI 队列异常时禁止升档。正常关机和重启前停止新升档，工作线程请求回到最低档并记录应答。共享带宽仍保留启动上限 |

**本地候选 `cf1fe684`** 包含 A1 只读遥测、可选 DCVS、A2a、A2b、显存池锁外清零、W1、GPIO SPI 和 SE6 检查，默认均关闭。尚未上机。先归档已安装的 `2292b887` 日志，再按下表分开测。第二、三行分别与第一行比较，避免两个实验同时打开。只有另行授权后才部署。

| 测试 | 完整板级附加参数 |
|---|---|
| A1 只读，A2a 关闭 | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-stats=1` |
| A1 有效后，单独增加 A2a | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-fence=1 gaokun-gpu-stats=1` |
| A1 有效后，单独测 DCVS | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-stats=1 gaokun-gpu-dcvs=1` |

[计数器读取](gpu/native/GaokunGpuTelemetry.inc) 由日志线程在桌面 GPU 发布后执行，不进入提交或 IRQ 路径。使用已有 GPU 和 GMU 映射。核对 GX 供电、AHB fence、计数器使能和选择器，按高、低、高三次读取拒绝撕裂。双端常开计数和 CPU 时钟限制单次读取不超过 1 ms。没有新增寄存器写入、调频、IRQ 应答或保活操作。新增 MMIO 读仍有硬件访问风险。

| 记录 | 判读 |
|---|---|
| `A1 bootKHz` | 启动请求值，预期 270000。来自板级功率请求 |
| `A1 rc` | 0 采样成功，1 设备或 GX 状态不允许，2 GMU 选择器异常，3 CP 选择器异常，4 计数器读取失败或高位发生变化，5 时间窗口异常 |
| `A1 xo / cp / busy` | GMU 常开计数、CP0 周期及 GMU 忙时计数。依据 Linux A6xx XML 和 [GaokunGx](gpu/native/GaokunGx.cpp#L83)。GMU 窗口相对 GPU 的偏移为 0x1a800 个 32 位字 |
| `A1 mask / temp_dC` | [GPUSS 温度读取](board/gaokun3/native/GaokunPerf.cpp) 使用单个只读 16 KiB 映射。TSENS2、TSENS3 的通道 1–4 分别占低、高四位，与 EL2 合并设备树一致。仅 mask=255 才把最大值计入 GPU 峰值。TSENS0 的 EPSS 温度单列 |
| `summary.json → gpu_telemetry` | `all` 与 `touch_active` 按有效 XO 时长加权。有效频率 kHz = ΔCP × 19200 / ΔXO，忙时占比 = Δbusy / ΔXO。记录采样状态、无效区间、完整温度样本数和峰值。无有效区间或老内核不能当作 0 MHz |

短测时先留几秒静止，再拖动同一窗口约 10 秒。至少取得 3 个连续有效区间并覆盖交互，`mask=255`，CP 与忙时随负载有合理变化，原始计数不倒退，`desktop_gpu.verified` 通过，提交错误、SMMU 故障和 panic 均为零。计数器或温度异常时保留原频率，去掉 `gaokun-gpu-stats` 或设为 0 即关闭遥测。通过观测仍需另行验证电源与热保护，不能证明长时间运行安全。

### A1 动态调频候选

仅在 `gaokun-gpu-stats=1 gaokun-gpu-dcvs=1` 时尝试运行，不允许与磁吸盖主控同测。先取得 3 个连续有效的遥测区间，期间至少一次 CP 周期和忙时都增长，八个 GPUSS 通道有效且峰值在 0–55°C（不含 0）。检查 GMU 启动 ACK、队列状态、表中电压档、MX/CX 与带宽预算。未通过时保留启动档。

[工作线程](gpu/native/GaokunDcvs.inc) 是冷启动之后 HFI 的唯一发送者，不占用提交锁或 IRQ。沿用 [Linux a6xx_hfi_set_freq](https://github.com/torvalds/linux/blob/master/drivers/gpu/drm/msm/adreno/a6xx_hfi.c) 和 [sheng 的运行时投票](https://github.com/UniXNU/UniXNU-sheng/blob/969ce47b8defd26a34d783d0138475bfb14223c5/package/GpuPowerProbe.cpp#L2326-L2341)，以命令 30 请求阻塞 ACK，带宽索引固定为本机 GMU 表唯一的 0。[冷启动](board/gaokun3/native/GaokunCold.cpp#L113) 已将共享 MC0/SH0 的平均和峰值请求设到上限，本次不重写 DRV2。缺少其他客户端的实际需求，不能在退出时清零共享带宽或电源轨。

| 条件 | [策略](gpu/native/GaokunDcvs.h)与验收 |
|---|---|
| 有新提交 | 约 100 ms 采样，观察到两次活跃采样后请求 547 MHz。忙时达到 50% 和 75% 时逐级请求 606 和 640 MHz，降档阈值分别为 35% 和 60%。不请求 655 或 690 MHz |
| 无新提交 | 约 400 ms 后请求 270 MHz。即使 CP 忙时很高也不能单独触发升档 |
| 温控 | 试验阈值为 60°C 限 547 MHz、65°C 退至 270 MHz，降到 55°C 及以下才允许重新升档。无效样本要求降至最低档，连续 3 次失败停止控制 |
| 通信失败 | 只承认匹配的成功回执。发生超时、固件拒绝或队列状态不明时不重发，不伪造降频结果。若当前档未知，结束短测 |
| 正常关机或重启 | 在平台通知前请求工作线程退出，允许等待至多约 350 ms。仅 `retire=2 ack=1 err=0` 记为最低档确认。panic、早期复位、未记录退出均不能判为成功 |

记录见 `summary.json → gpu_dcvs`。状态 0/1/2/3 依次为预检、运行、已退回、失败。ack 与 high 为最后和最高已确认档位，votes 为成功切换数，busy=101 表示本次忙时无效。err 为 HFI 返回值或 101（设备状态）、102（预算）、103（应答异常）、104（采样持续无效）、105（工作线程创建失败）。以实际计数器、温度和出帧速率复核，不能把 ACK 直接当作实测 MHz。

### A2a 独立实验

选择显示 fence 复查，避免同时改变功耗和缓存策略。参考 [GopFramebuffer e8cb5e12](https://github.com/UniXNU/GopFramebuffer/commit/e8cb5e125ab7f5e244eda014b838aba735b2088b) 的已捕获目标约束。本机只有一条常驻命令环，横屏拷贝用全局目标。首次捕获仍走原锁路径。仅在提交线程持锁执行 `publishMapped()` 期间，已捕获的目标等于上一笔提交号时，允许走 [GaokunStats.inc](gpu/native/GaokunStats.inc) 的无锁复查。通过原 `fenceValue()` 读取 WC 时间戳，保留健康检查和内存屏障。[发布窗口](gpu/native/GaokunFence.h) 代次变动、时间戳无效或访问失败均退回原路径。禁止用中断次数代替完成，不改变 WaitFence、映射、作业释放或轮询定时器。

首个本地构建为 `51992f13`，已合入当前主线。若需完全排除 A1 观测开销，使用下列两组，同一候选、同一分辨率、同一窗口和拖动动作。每次只短测，明显发热、卡死或黑屏立即结束。

| 组别 | 完整板级附加参数 |
|---|---|
| 对照 | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-fence=0` |
| 实验 | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-fence=1` |

- 对照组省略开关与设为 0 都走原路径，不生成 A2 行。实验组需看到 `A2.hit`（已完成）、`wait`（仍等待）、`reject`（拒绝快路径）、`first`（首次捕获锁忙）、`poll`（复查锁忙）。`PROBE.lockBusy` 仍统计原有所有查询的锁忙，含非显示调用。两组都用 `presentation.active_lock_busy_per_copy`、`active_fence_us_per_copy` 和 `active_copies_per_second` 比较，缺失样本不得填零。
- 要求实际命中且锁忙和等待下降，拷屏速率不倒退。必须保留 `desktop_gpu.verified`、无 GPU 提交错误、无 SMMU 故障、无 panic、无新增花屏和提前复用。若 `first` 占主导，保留首次取锁保护，优先调查提交临界区。若 `hit=0`，不得宣称已提速。达到持续 30+ 次完整更新/秒并验证交互后再开 A3。
- 回退实验先移除新开关或设为 0。整包回退需单独授权，在 Ubuntu p12 联网时从 Mac 执行 `GK3_SSH_IFACE=en0 make restore-d37 HOST=192.168.6.188`，随后 `GK3_SSH_IFACE=en0 make verify HOST=192.168.6.188`。#5331 仅恢复引导载荷。

### 显存池锁外清零与等待复查

[板级补丁](gpu/native/preflight.patch)和[私有显存块管理](gpu/native/GaokunPreflight.h)只用于本地候选。独立短测的完整附加参数为 `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-preflight=1`。与同镜像省略该参数的对照组比较，不同时测缓存省略、提频和触控切换。

- 发布 AGX 后才允许锁外处理。A650 的显存池空闲表没有独立互斥锁。只在全局锁下预留独占的 WC 区间，锁外清零含 16 KiB 尾部填充的整段并完成屏障。重新上锁后检查连接状态、对象槽位、请求和物理范围，失败归还。请求小于 64 KiB、要求物理连续或无法预留时仍按原路径分配。
- 已有 WaitFence 会在锁外睡眠。仅对有剩余时间的非零等待，在 IRQ 未变化且时间戳仍落后时允许延后一次中间轮询。必须经原始锁内路径确认和退休，零超时不变。此处拆分的是 A650 的 `g.lock`，没有更改 XNU 调度、超时或 IOKit 系统锁。
- 看 `summary.json → gpu_preflight`。要求 `adopted`、`KiB` 和 `us` 有增长，空闲后 `balance = take − adopted − back` 回到 0。异步采样可能短时跨越一次清零。检查 `PROBE.lockBusy` 每拷屏、fence 等待和活跃拷屏速率，禁止以命中数单独认定提速。
- A1.2 仅做主机测试，当前表容量为 64，测试共覆盖 256 个生命周期。对每个表面核对最多 8 张在途写入票据，拒绝扫描期间追加写入、重复退休和未知关闭。尚未关联真实 IOSurface 生命周期，未开启硬件翻页。
- A1.3 按 [同机记录](board/a690-live.json) 交叉校验 8 档 OPP、峰值带宽、ACD 值及 10 路故障中断。GPUCC 范围是 `[0x03d90000,0x03d99000)`，禁止据此访问 `0x03d99004`。没有 AOSS 应答或独立映射证据，保留 ACD 构包测试，不向 GMU 发送。

### A2b 缓存归属审计

实际固定版本为 [Adreno650 01db67e0](https://github.com/xVanTuring/Adreno650/blob/01db67e0620fe0e70ab8cbce533cbdb1369f5922/NativeAdrenoVm.cpp#L434-L473)。`NativeAdrenoSubmit::submit` 在全局锁内调用的是 `publishMapped()`，它遍历有效映射，对未豁免项调用全长 `publishForDevice`。释放作业时 `acquireImported()` 再遍历可写导入。#7829 的 `MEM.MiB=723186` 为约 **706.24 GiB** 累计维护范围，含重复覆盖，不能当作独立显存量或总线实测流量。

[提交 ABI](https://github.com/xVanTuring/Adreno650/blob/01db67e0620fe0e70ab8cbce533cbdb1369f5922/NativeAdrenoABI.h#L75-L87) 的旧方法 5 只列命令缓冲区，无法据此识别间接纹理。核对已签名插件，NativeAdrenoMetal 导出 `nmb_device_set_darwin_submit_manifest`，Turnip 导出 `tu_darwin_supports_submit_manifest`，后者在 `0x11b420` 读取 flags 的 bit 3。复用 [Adreno740 的方法 19](https://github.com/UniXNU/Adreno740/blob/fabdf173f4de125f4e5d09c961539658694e95f6/NativeAdrenoABI.h#L177-L205) 和[按清单维护思路](https://github.com/UniXNU/Adreno740/blob/fabdf173f4de125f4e5d09c961539658694e95f6/NativeAdrenoVm.cpp#L706-L840)，保留现有 WindowServer 身份检查和插件字节。未重编 Mesa、Rust 或更换信任缓存。

[内核适配](gpu/native/cache-scope.patch)只在主线构建副本应用。[清单解析](gpu/native/GaokunCache.h)按 4080 字节记录、60 条 16 字节旧格式上限、4 KiB 页区间验证。只声明能力 8，不声明 CPU 标签、设备一致性或跨进程隔离。未知或过期序号、缺失或不完整的清单、拆批、空表、非法条目、映射冲突、多连接和引用预算不足均不缩小同步范围。结构尺寸错误直接拒绝。后续若驱动所有权改变，需重新审计。

| 模式 | 完整板级附加参数 | 行为 |
|---|---|---|
| 默认 | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-cache=0` | 不请求清单，沿用原始全量维护 |
| 观测 | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-cache=1` | 请求并校验清单，全量维护。应有 wire、ok 和 couldKiB 增长，use、skipKiB、savedKiB 始终为 0 |
| 按对象 | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-gpu-cache=2` | 观测通过后另测。只省略完整清单未引用的导入对象。对已列对象保留整块同步，固定其引用直到本作业完成，退休前再查别名和客户端 |

读 `summary.json → gpu_cache_scope`，区分清单尝试、合格提交、实际应用、潜在节省、提交和退休实际省略量。wire 可能包含未被接纳的提交，不能当作完成数。KiB 表示维护范围，不代表实测总线流量。按相同拖动时长比较活跃期 MiB/拷屏、发布耗时/提交、fence 等待和拷屏速率。无清单、别名或异常回退占主导时先调查，保留全量同步。开启模式 2 仍依赖用户态完整标记，不能证明未声明的间接访问一定不存在。出现花屏、陈旧帧、超时、SMMU 错误或提交失败立即结束短测。A2b 未实机验证。

## 5. 可复用的实现

| 模块 | 参考项目 | 复用范围与限制 |
|---|---|---|
| 磁吸盖和背光 | Gaokun3-UniXNU、UniXNU-sheng | 同机供电、PHY、HID、双 DSI，搭配 macOS 27.3 接口 |
| USB 主控 | PureDarwin X13s、UniXNU-pipa-macos27、一加平板 2 Pro | 参考命令环和中断路由。X13s 的第二级直通假设不能套用到本机 |
| Wi-Fi | Gaokun3-UniXNU、PureDarwin X13s、Ath12kWifi、UniXNU-sheng | 结合 ath11k、MHI 和系统网络接口，先补齐依赖 |
| SPI 触摸 | gaokun3-dev/linux | HX83121A 采集与解算、QUP0 SE6 的时钟与 FIFO 能力，仅对照 Linux 传输层 |
| GPU 调频和内存 | UniXNU-sheng、Adreno650 | DCVS 策略、导入页生命周期和客户端隔离。A690 保留 Turnip 与 AdrenoMetal |
| 旋转和翻页 | GopFramebuffer、gaokun3-dev/linux、[本地旋转实现](gpu/display/GaokunRotate.mm) | 验证 DPU 固件接管与格式转换，双 VIG 旋转示例不能直接接收当前 RGBA16F |
| 蓝牙和音频 | Gaokun3-UniXNU、QcaBluetooth、NativeIOA2Audio | WCN6855、ADSP、AudioReach 与 IOAudio2 |
| 视频 | Linux Iris、QcomIris | 参考上层接口，本机 HFI Gen1 与现有 Gen2 驱动有差异 |
| 屏幕键盘 | [一加平板 2 Pro](https://github.com/yzddmr6/onepluspad-2pro-macos/tree/43924be7749f865430edbfbf91ecc5a96e1469f3/userland/osk) | 原生辅助功能键盘，分别验证登录前、桌面和锁屏 |

参考来源和实现细节见[移植记录](board/gaokun3/PORTING.md)与[阶段 1 手册](board/gaokun3/STAGE1.md)。同类项目可供对照，最终以本机日志和实际交互为准。

## 6. Wi-Fi B0 审计与 W1/W2 本地进度

**结论**　同机 Linux EL2 设备树把 Wi-Fi 端点 DMA 路由到 PCIe SMMUv3（`0x14f80000`），避开 USB 和 GPI 使用的 APPS MMU-500（`0x15000000`）。`dma-coherent` 描述缓存一致性，不能证明物理地址直通。本轮未连接 p12，尚未核验当前安装的实时 DT、IOMMU 域类型、设备实际 SID 或 XNU 交接时的寄存器状态。

**证据**　按本地同机 Linux `fc0dc32e1664ed38a7dc94921d571edeb8f6db72` 的 `arch/arm64/boot/dts/qcom/Makefile:331`，在临时目录用 clang、dtc 和 fdtoverlay 依次合并 Gaokun3 EL2 base、[sc8280xp-el2.dtso](https://github.com/gaokun3-dev/linux/blob/linux-7.4.y-gaokun-android/arch/arm64/boot/dts/qcom/sc8280xp-el2.dtso#L36-L42) 和 EL2 board。用 fdtget 按 phandle 解析以下属性。

| 证据 | 判读 |
|---|---|
| `/soc@0/pcie@1c00000`，domain 6，`pcie4_port0/wifi@0` 为 `pci17cb,1103`，reg 首单元 `0x10000` | BDF `0006:01:00.0`，RID `0x0100`。同机历史启动记录 `stage7-live-installer.md:248–263` 确认 ath11k 和 WCN6855 hw2.1，chip_id 0x12、board_id 0xff |
| `iommu-map = <0 &pcie_smmu 0x60000 0x10000>`，目标状态 okay | 推导 SID `0x60100`。基础 dtsi 里该单元由固件保留，EL2 覆盖层才启用。MSI 的 ITS 基址 `0xe0000` 属于另一张映射表 |
| [GaokunNvmeSmmu.h](board/gaokun3/native/GaokunNvmeSmmu.h#L9-L54) | 与 PCIe2A NVMe 共享控制器。NVMe 初始化只填 SID `0x20100` 的 STE。Wi-Fi 需要独立二级流表页、上下文、ASID、IOVA 与故障归属。禁止复用 NVMe 映射、重置 CR0 或整体重建活动流表 |

未来可在 p12 只读核对 `/sys/bus/pci/devices/0006:01:00.0/` 的驱动、iommu_group、域类型及其 iommu 链接，结合实时 DT 和启动日志确认。缺少链接或未见故障不能推出直通。先确认同一 PCIe SMMU 的管理权和 NVMe 并发约束，再允许 W2。

### 固件清单与存放

源目录为 p12 的 `/lib/firmware/ath11k/WCN6855/hw2.1/`，也检查 `/usr/lib/firmware`、软链接及压缩格式。仅在获准采集后把解析后的文件放到本机 Git 忽略目录 `.local/firmware/ath11k/WCN6855/hw2.1/`，在同目录记录来源、长度和 SHA-256。本轮未提取文件。W2 优先从经过校验的独立本地载荷提供固件，R35 的 `/private/var/ngpu/wifi-fw/` 仅作为原有 VFS 参考，写入 p9 另需授权。

| 文件 | 用途和检查 |
|---|---|
| `amss.bin`、`m3.bin` | API 1 主固件与 M3。R35 启动前检查 amss.bin，同机历史记录曾因缺少它导致 MHI 上电失败 |
| `board-2.bin` | 必须核对实机 BDF 名称、`HW_GK3`、`qmi-chip-id=18` 和实际 board ID。不能用只有 chip-id 2 的条目代替。见[板级 DTS](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/arch/arm64/boot/dts/qcom/sc8280xp-huawei-gaokun3.dts#L1134-L1158) |
| `regdb.bin` | 检查 board-2 内置监管数据和独立文件回退。按实际加载路径保留，不绕过地区限制 |
| `firmware-2.bin` | 若存在且当前驱动使用 API 2，同步保留容器及版本。核对目标加载器是否支持。本机 Linux `ath11k/fw.c:151–160` 先试 API 2，R35 的 amss 预检不能直接接受仅带容器的布局 |

### 26C5035r 接口差异和阶段

对照 [R35 驱动](https://github.com/grayawa/Gaokun3-UniXNU/tree/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers)、[Ath12kWifi b5c542ab](https://github.com/UniXNU/Ath12kWifi/blob/b5c542ab11c9341020e7ce4a008fe51d8c6d308c/include/nw_abi.h) 和 [sheng 969ce47b](https://github.com/UniXNU/UniXNU-sheng/blob/969ce47b8defd26a34d783d0138475bfb14223c5/package/WifiNet.cpp)。后两者的子模块版本匹配。Clang 对原头文件做 arm64e 布局检查，`lx_platform` 为 136 B，`nw_board` 为 64 B，`nw_wifi_events` 为 64 B，`rx_packet_ex` 偏移 56 B。扫描结果结构为 2,280 B。仅核对源码和头文件布局，未写 Wi-Fi 代码，尚未完成目标系统驱动链接或真机验证。

| 位置 | 差异与处理 |
|---|---|
| R35 `GaokunAth11k.c:256–281` | 检查 0x1103 和至少 1 MiB BAR，注册 MHI、QRTR 后进入 ath11k。上游 `src/nw_wifi.c:360` 同名入口最终调用 ath12k Wi-Fi 7 PCI 初始化。保留 ath11k 设备端，选用一套入口和公共 shim，补齐 R35 缺失的外部依赖 |
| R35 `GaokunWifiStack.cpp:453–456,866–897` | 原 `pDmaMap` 返回物理基址加偏移。改用 XNU 自有映射和有界 IOVA，校验整段、方向、释放和同步。上游 `nw_pci.c:56` 初始掩码为 32 位，不能据此征用低端固件内存。按新头文件对齐 `lx_platform`、`nw_board`、MSI 与 16 KiB 主机页 |
| R35 `GaokunWifiNet.cpp:73–118,399–411` | 21H461 扫描记录 1,164 字节，旧 modern 关联事件 540 字节。[26C5035r 扫描记录](https://github.com/UniXNU/UniXNU-sheng/blob/969ce47b8defd26a34d783d0138475bfb14223c5/package/WifiScanResult.h) 为 0x8e8 字节，IE 从 0x8c 起，连续时钟时间戳在 0x8d0。关联事件 548 字节，BSSID_CHANGED 为 28 字节。按目标系统验证请求长度、ifnet、mbuf 和事件 ABI |
| 网络回调 | R35 用 7 个事件回调、普通扫描和旧 TX 接口。新接口增加 `rx_packet_ex`、校验和标志、批次唤醒和 `nw_wifi_scan_frequencies`。先验证基础 STA、包所有权和错误回收，延后 AWDL。禁记 SSID、密钥或设备身份 |
| macOS 网络入口 | R35 自建 ifnet 和 IO80211 类。[sheng 的 macOS 分支](https://github.com/UniXNU/UniXNU-sheng/blob/969ce47b8defd26a34d783d0138475bfb14223c5/package/WifiNet.cpp#L46-L58) 通过 [ShengEthernet](https://github.com/UniXNU/UniXNU-sheng/blob/969ce47b8defd26a34d783d0138475bfb14223c5/package/ShengEthernet.cpp#L705) 对接系统 IONetworkingFamily。W3 应在现有 GaokunClockEthernet 的 en0 上接入输出、请求与链路回调，核对 mbuf 归属和 errno，避免两个 en0 或重复类注册。关闭 Wi-Fi 时保留占位接口行为 |

| 阶段 | 允许范围 | 通过条件 |
|---|---|---|
| W1 已链接，默认关闭 `gaokun-wifi=1` | 检查固件已建的 PCIe4 链路、已有 BAR 与 MHI/BHI。R35 `GaokunWifi.cpp:449,515–537` 会打开 RC 和端点 Bus Master 并改写 BAR、ASPM，不能照搬。禁止 DMA、MSI、固件下载和门铃 | 端点 17cb:1103、BME 关闭、BAR 边界与 BHI 偏移有效，版本可读，NVMe 正常。遇到活动设备或未知映射停止 |
| W2 仅独立编译 | 核对 SID、单独映射，验证 MSI 路由和有界 IOVA 后才允许 MHI 固件传输。R35 内部 iMSI 的 SPI 141 和 Linux ITS 分开验证 | MHI 到任务态，QMI 板级配置成功，PCIe SMMU 无新增错误，NVMe 吞吐与数据完整性正常。失败时先停设备再回收 |
| W3 | 接入 ath11k、系统网络接口和 sheng 的扫描与关联布局，处理占位网卡共存 | 扫描、关联、DHCP、DNS、双向数据和断线重连分别通过，再经授权启用密钥 SSH |

### W1 单独验收与 W2 边界

W1 仅本地编译和主机校验。将来单测的完整板级附加参数为 `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-wifi=1`。不同时打开 GPU 实验。移除 `gaokun-wifi` 即关闭。

- [W1 入口](board/gaokun3/native/GaokunWifiProbe.cpp)等 Data、WindowServer、首帧、Finder 和 Dock 全部就绪后才启动一次。只读已有窗口，不通电、不复位、不训练链路、不改 iATU、BAR、BME 或 SMMU。MMIO 读取仍有硬件风险。
- 查 `summary.json → wifi_w1`。无字段表示没有采到 W1。仅当同一条 HUD 含完整四行、`end=ready`、`ready=true`、`id=110317cb`、两端 BME 均为 0、`tempAtu=0` 且 NVMe 日志完整无错时，记录为 W1 读取成功。最多只映射 128 KiB，不能推出完整 BAR 大小、实际 DMA 路由或已联网。
- `power`、`clocks`、`link` 表示当前交接条件未满足。`cfg-atu`、`mem-atu` 表示无可用的现成窗口。`rc-bme`、`ep-bme` 表示已有总线主控。先看停点，再决定是否另做建链。禁止用临时改窗继续探测。
- [W2](board/gaokun3/native/GaokunWifiSmmu.h) 在 [arm64e 编译检查](tests/wifi_w2_compile.cpp)中实例化，构建禁止把挂载和卸载入口链接进系统。`gaokun-wifi=2` 和 `=3` 均不可用。主机 ASan/UBSan 覆盖绕环、拒绝别名、队列归属、超时保留与越权卸载，不能据此判定可以与真机 NVMe 并发。
- `GaokunNvmeSmmu.h::start()` 会把传入的物理缓冲区列表原地换成 IOVA。挂载前必须保留原始 PA，并与 NVMe 的 L3 表逐项核对。还需 NVMe 所有者提供串行队列、持有页面的生命周期管理、ASID 归属、端点停机与故障隔离。发布后同步结果不明时标记 `uncertain`，禁止重试或释放页面。未加载无线固件。

W1 同时采集 `wifi_w1.nvme_inventory`。从已固定的描述符重新获取物理段，只核对内存中的目录、上下文和 L3 叶项，不写 MMIO、不导出地址。要求 `layout`、`leaves` 和 `vacant` 均为真，才可继续审计 W2。该结果不能证明硬件路由、队列独占或端点静止。

[W3a 预检](board/gaokun3/native/GaokunWifiMhi.h) 目前只参与独立编译和主机测试。依照同机 Linux `ath11k/core.c` 和 `hw.h` 解析 16 字节标识、终止零与四字节对齐，从偏移 20 开始读记录。名称精确匹配，chip-id 2 仅供诊断，绝不向请求 18 的设备提供其内容。BHI 校验 32 位窗口、长度、最新执行环境与寄存器边界。尚未读取本机无线固件，也没有将写操作链接进内核。

## 7. SPI 触摸 C 与验收边界

QUP0 SE6 的 GPI DMA（SID `0x576`）挂在 `apps_smmu`（`0x15000000`），当前禁止 GPI DMA。只评估两条路线。

| 顺序 | 完整板级附加参数 | 验收 |
|---|---|---|
| 先查 SE6 | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-se6-probe=1` | 保持 I²C 输入。桌面出现后查 `spi_se6`，时钟停机则只记 GCC 状态。只有 `fifo_candidate=true` 才继续评估 FIFO |
| 再测 GPIO SPI | `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1 gaokun-touch-spi=1` | `DIGIT bus=2 bound=1`、raw 增长、无校验或 HID 错误。验证四角、单击、拖动与双指，记录 us。bus=1 是回退 |

两个实验互斥。GPIO 方案复用 [D35.1 传输](board/gaokun3/native/Himax/GaokunSpi.cpp) 和 Linux hx-algo，先验证首帧再发布 HID。运行中遇固件复位或连续三次无效采集，释放触点并尝试恢复 I²C，仍需实机验证。GPIO 测试会改变触控引脚并复位面板触控芯片，不代表硬件 12 MHz SPI 已经可用。

[SE6 检查](board/gaokun3/native/GaokunGeniSpi.h) 对照同机 `gcc-sc8280xp.c` 的 S6、两个 AHB 和两个 core 分支，按 QUP 主次版本解码 FIFO 深度。DTS 指定 `qcom,force-gsi-mode`，实际硬件能否使用 FIFO 未知。禁止强制绕过 FIFO 禁用位。暂不写 SE6 和 GPI。C2 滤波模块仅做主机校验，面板坐标还需经过横屏变换，不能对已有 `HimaxFrame.c` 输出再反转一次。

当前 GPU 电源和带宽请求较高，温控与撤票完成前仅做短测。每次写 p5 均需明确授权，保留 [D37 #5331 回退](evidence/d37.json)，不自动重启。新结果先归档到 `evidence/`，再同步本表和共享白板。
