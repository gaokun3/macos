# Gaokun3 阶段 1 · D38 统一内核

**[D38](../../evidence/d38.json) 已回读，待实机短测。** 当前菜单保留 [D37 #5331](../../evidence/d37.json) 原生触控、EC 和按键，追加 `gaokun-parallel-present=1 gaokun-parallel-cache=1`。背光、磁吸盖、SPI 和三缓冲保持关闭。

## 回读与对照

#5799 的启动行含 `ca-triple-buffer=1`，没有记录 QuartzCore 接受该选项的结果。用户反馈体感未明显改善。平均每帧刷新 5.10 ms、旋转 8.39 ms，合计 13.49 ms。有触摸报告的采样段覆盖 20.201 秒，231 次拷贝，平均每次伴随约 22.00 ms 的生产者等待。#5331 同类采样段覆盖 390.409 秒，负载不同。此处不将拷屏频率当作屏幕刷新率。#5799 在最后三次采样中未能读取有效硬件时间戳，但提交计数及拷贝数继续增加，末次实际完成数量未知。

### D38 短测与判读

手动冷启动，进入 Finder 并等 5 秒，在同一列表滚动、拖窗各约 10 秒，查看停手延迟、画面完整性和撕裂。明显发热、花屏或卡住时停止。回 p12 后运行 `make logs HOST=192.168.26.128`，只判读大于 5799 的 D38 新记录。回退使用 `make restore-d37 HOST=192.168.26.128`，目标是 #5331，保留 D36.3 的独立回退入口。

- [工作线程](native/GaokunParallel.cpp) 在桌面和首帧确认后才启动，最多三个辅助线程和一个调用者共享任务。映射引用保留到所有参与者完成。任务池忙、上下文不允许睡眠或开关关闭时走串行路径。
- `gaokun-parallel-present=1` 将缓存刷新切成 512 KiB 段，全部完成后再按源图 16 行一组旋转。写入仍为单缓冲 GOP，未实现 DPU 翻页或 GPU 零拷贝。`gaokun-parallel-cache=1` 仅拆分 4 到 256 MiB 的导入区缓存维护，沿用 A650 每页原始操作及屏障，不跳过缓存同步，不改变 SMMU。
- 预期 `PAR.mask=7`，`flush`、`rot`、`imp` 分别为辅助线程参与的批数和已分发批数。只有分子增长才能证明真正参与。对照 `presentation.active_scanout_us_per_copy`、`active_fence_us_per_copy`、`active_publish_us_per_submit`、`active_sweep_us_per_submit`。不同线程的缓存操作计时可能重叠，不能直接相加推导帧率。
- `PROBE.lockBusy`、`inFlight`、`invalid` 区分锁竞争、全局命令未完成和读取失败。采样无效时保留 `GPU.probeMiss`，不记录虚假的 0/0。`BO.failure` 和 `bytes` 记录分配拒绝码及请求大小。双开适合检查总效果，需要单独归因时只改菜单，保留已验证的输入和 EC 参数。

#5331 记录 7523 份 HID 报告，按下、抬起各 398 次，107 份多触点，峰值两指。用户未能判断缩放手感。EC 读取 158 次，零错误，电源 0→1→0，盖子三次关闭和打开。显示 6145 次拷屏中 6052 次进入等待，峰值 331.317 ms。每帧平均缓存刷新与旋转合计 13.50 ms。含输入的采样段每秒完成 9.22 次拷屏，不能当作面板帧率。另有 72 次 BO 分配失败，首次在 260.237 秒的采样中看到。短测无错误不足以排除长时分配压力。401 个采样中有 24 个温度无效，保持短测。

[实机 #4679](../../evidence/d36.3.json) 在 43.138 秒首次观测到 Finder。窗口服务连续观测 89.973 秒。A690 离屏自检通过，桌面 1142 次用户态提交加 2 次自检全部完成，854 次拷屏，零拒绝，末尾记录了主动重启通知、通知完成和固件复位调用。#4477 和 #4571 同样完成有序 SMP 上线并进入桌面。三份样本不能排除更早发生且不留日志的故障。

三路 xHCI 时钟满足采集条件，主控停机，OS 持有信号置位，DCBAA、ERSTBA、ERDP 有残留。MP 还保留 IMAN=3、ERSTSZ=1。端口 3 采样时有 PP、无 CCS。#4679 未直接测量 SIDDQ 或电源轨。PHY 唤醒依据是[同机型 R35 寄存器序列](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/GaokunUsbXhci.cpp#L1821-L2010)。

## 单项菜单与验收

在 Mac 仓库根目录运行。每次指定**完整**开关集合，省略的开关回到默认值。首次换内核使用原有轮换槽，当前 D37 内核哈希相同时只替换菜单。更换开关不需要重编。以下更新命令仅供明确授权后使用，不会设置 BootNext 或重启。

```sh
export HOST=192.168.26.128
make preflight
make verify
make update BOOT_ARGS='gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-parallel-present=1 gaokun-parallel-cache=1'
make verify
```

保持 Ubuntu p12 联网至结束。接好磁吸盖，手动冷启动。每次短测后返回 p12，执行 `make logs`。确认本次日志的版本、启动号和 boot-args。主干默认保留 `gaokun-usb-survey=1 legacy-hw-color=1 gaokun-wc-budget=1`。要对照 D36.3 固定预留量，用 `gaokun-wc-budget=0`。其余新增外设默认关闭。高功耗投票和温控撤票尚未完成，出现异常发热、黑屏、停滞或重启就结束。

| BOOT_ARGS 示例 | 实测动作与验收依据 |
| --- | --- |
| 空 | 核对 `all_secondaries_observed`、`desktop_gpu.verified`、`usb.complete`、无 panic。共享 VA 总量减 512 MiB 后限制在 0 到 768 MiB，检查 `shared_va` 中的预留量、分散分配数和 UPL 失败数。512 MiB 是实验余量目标。 |
| `gaokun-digitizer=1` | 用单指点图标，滑动列表，双指缩放并抬手。应有 `DIGIT bus=1 bound=1 peak>=2`、`TP.match=1`、`TPERR.hid=0`，核对操作结果与抬手。面板 UUID 绑定失败时保留原指针路径。I²C 仍为五触点，未启用软件 SPI。 |
| `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1` | 查看电量、拔插充电器、开合盖、分别轻按音量键。期望 `EC.stage=4`、`read` 增长、`err=0`、`ac` 和 `lid` 随操作变化、`BTN.stage=2`、`HID.btn` 增长。合盖只报告状态，不注入电源键，不启用睡眠。若有异常，将两个开关拆开定位。 |
| `gaokun-bl=1` | 先在中等亮度附近小幅调节，确认两侧一致、无闪屏，`BL.stage=4`、`req` 和 `ok` 增长、`failed=0`。若只有 stage=3，未获得 AppleARMBacklight 类匹配。若 req=0，查 macOS CoreBrightness 路由和权限。 |
| `gaokun-cover=1` | 单独测试。接好磁吸盖，进桌面后试打字、移动、点按、双指滚动。检查 `cover_steps`、`COVER.stage=5`、`irq` 增长、`HID.reg=1`，`ifs` 的 0x4 位表示接口 2 读线程，0x1 位表示辅助接口。需要 `kb` 和 `pad` 都有增长、`err=0` 和真实交互。没有记录按键内容或触点坐标。 |

**一键回退至 #4679 的 D36.3**，仅从原 Ubuntu p12 执行部署。该命令会用备份对应的完整哈希选包，保留 p9 的运行数据。

```sh
make restore-d363 HOST=192.168.26.128
```

## 驱动边界

- [桌面采集](native/GaokunSession.cpp) 等待 WindowServer、Finder、Dock、Data 和首帧就绪后才启动外设。`BL`、`EC`、`BTN`、`HID`、`COVER`、`DIGIT` 同时记录，避免旧互斥分支吞掉其他模块的诊断。帧等待计数 `FENCE.sumUs` 是 32 位累计值，长时间运行需按回绕计算。
- [构建适配器](../../tools/board_drivers.py) 从固定提交读取背光、EC、按键、SPMI 和键盘盖报告格式，在构建目录使用[补丁](patches/r35)。背光使用双 DSI 0x51 和 [sheng 的 macOS 亮度属性](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/package/AppleARMBacklight.cpp#L497-L557)，不添加 Sandbox 授权。EC 仅读电池与合盖状态，保留必要的 GENI 总线配置，不写电池控制命令。按钮使用 SPMI observer 读取 PMIC 状态，不改 PMIC 中断配置。MMIO 访问仍可能导致硬件故障。
- [MP 唤醒](native/GaokunCoverPhy.cpp) 要求已发布的 A690 DRV2 租约、空闲 TCS、七路 cmd-db VRM 地址、停机状态和 OS 所有权。复用 [RSC](../../gpu/native/GaokunRsc.cpp) 的应答检查，执行 MP BCR、QSCRATCH、四个 PHY、DWC3 总线恢复及 HCRST。只在复位后要求旧 DMA 环清空，不读取继承的环内容，也不映射 APPS SMMU。能否沿用固件 DMA 路由仍须上机确认。失败时停止，不能保证撤回已发出的电源投票。
- [主控](native/GaokunCover.cpp) 采用 AppleUSBXHCI 和初始屏蔽的 IRQ 165。阶段 -1 代表资源、类或线程，-2 代表匹配或 nub，-3 代表供电或复位，-4 代表二次检查或主控启动。-3 下的 rc 负值可对照 `prepareCoverHost` 和 `voteCoverRails`。`released=0` 保留为复位前快照。
- [HID](native/GaokunBoardHid.cpp) 在本机 MP 下匹配 12d1:10b8 的接口 0 和 2，优先匹配专用驱动。接口 2 使用中断端点 0x81。保留[原报告布局](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/NativeHidInput.cpp#L490-L595)，不向 EP0 转发 GET_REPORT，清设备远程唤醒，选择 Report 协议和触控板模式。通过默认无 idle policy 和常驻中断 IN 请求防止空闲挂起，不与 Apple 主控抢写 PORTSC。若通用驱动先接管，本方案不改系统虚表。键盘、触控板手势与热插拔均待验证。
- 外部 USB-C 当前只采集。规划 `gaokun-usbc=1` 从固定 Host 的 C1 开始，独立核对 PHY、供电、SID 0x860 与 IRQ 842。C0 再接华为 EC/UCSI 的角色、方向与 VBUS 状态。未实现前工具拒绝这个参数。不能将 MP 的复位序列搬到两个外部口。

## 后续优先级与上游核验

1. 键盘、EC、背光实机通过后再适配板级 PCIe 0006 的 QCNFA765。复用 [R35 ath11k](https://github.com/grayawa/Gaokun3-UniXNU/tree/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunWifi) 与 [Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) 的网络接口，分开验收固件、MHI、关联、DHCP 和 SSH。R35 标明有缺失依赖。
2. #4679 的半浮点帧平均刷缓存 5.09 ms、旋转 8.28 ms。含输入的采样段平均每秒完成 10.47 次拷屏，817/854 帧首次检查尚未通过，峰值等待 138.239 ms。需要区分生产者等待、锁竞争和 CPU 拷贝。当前 [GOP 颜色开关](display/hw-color.patch) 移植自 [GopFramebuffer 46de784](https://github.com/UniXNU/GopFramebuffer/blob/46de784793bef981aa94b00751e13c836bb9811a/NativeLegacyDisplay.cpp#L2547-L2566)，旧版已对颜色矩阵返回成功，不能据此预测提速。
3. [Gaokun3 旋转补丁 #36](https://github.com/gaokun3-dev/linux-patches/pull/36) 在同款 SoC 的 BOE 样机验证了两条 VIG 管线对 UBWC ABGR/XBGR 8888 的全屏 90° 旋转。它不直接接受现有 RGBA16F。先验证受限缓冲池、格式转换、逐表面 fence、VBlank 锁存和释放，结合 [固件接管](https://github.com/gaokun3-dev/linux/commit/f5b68e32919e40aabf703fed2985e70aa6010608) 与 [DPU 接口](https://github.com/UniXNU/GopFramebuffer/blob/46de784793bef981aa94b00751e13c836bb9811a/NativeDpuBackend.h)。最终让合成器直接输出兼容压缩表面，才可省掉最后一次整帧转换。
4. 本地 [Adreno650 pipa](https://github.com/xVanTuring/Adreno650/tree/01db67e0620fe0e70ab8cbce533cbdb1369f5922) 已包含持久 memory entry 导入及 16384 项 VM 表。多客户端仍受板级发布策略、共享地址空间与资源生命周期约束。继续用现有 Turnip。[一加 0.12.2 的无用临时附件优化](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/1948a00c36faf247b72cffd064324dcce5eb6ebd) 已对当前运行时执行 git apply --check，缺少 render/inline_first.rs 等文件，需要按语义移植。DCVS 和温控撤票仍待实施。
5. 最后分开接入 ADSP、音频、WCN6855 蓝牙、休眠和视频。SC8280XP 的 [VPU2/HFI Gen1 表](https://github.com/gaokun3-dev/linux/blob/b1a45dd2c97be2ba2d826217b6e9490671454590/drivers/media/platform/qcom/iris/iris_platform_vpu2.c) 与 [QcomIris](https://github.com/UniXNU/QcomIris) 的 SM8550 HFI Gen2 实现不同，优先复用上层 VideoToolbox 接口。
