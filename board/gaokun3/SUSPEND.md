# Gaokun3 待机路径对照

## Review scope

This draft adds experimental suspend-to-RAM support for the Gaokun3 D39
development profile. The daily boot arguments stay unchanged. The trials
can stall the machine or lose Wi-Fi. Keep a known-good boot entry available.

- The ArmCpu trial requires an explicit `gkn` timer selection. The CI147
  development slot used `gkn=120 gkr=4` with a separate RTC alarm. The
  reset path keeps interrupt routing on the boot CPU. Ordinary boots
  retain the upstream SPI distribution policy.
- The WCN6855 firmware restart and D3hot trial used
  `GAOKUN_WLFW_RELOAD=1` and `GAOKUN_WIFI_D3=1`. Rebuild the ath11k
  archive and board objects with consistent settings. The release step
  must restore D0 and verify the saved configuration before restarting MHI.
- The NVMe worker defers new SMART requests from sleep preparation through
  wake. Pending requests must complete before admission. Timeouts and
  mismatched completions block the trial until reboot. Read the root-only
  `kern.gaokun_smart_pm` snapshot to distinguish idle (0), pending (1) and
  uncertain (2). The completion counter includes matched command errors.
  Version 2 tracks admin ownership in the same atomic word as block requests
  and the journal. The last CPU must observe that word idle to enter sleep.
  `clean` counts intervals with no new storage request before the first resume
  check. A block or journal arrival increments `interrupted` at resume, even
  if it finished before that check. Panic logging remains available. These
  counters do not establish that controller DMA has stopped.
  APST controls SSD idle states independently. Both PCIe roots stay powered.
- The CI numbers below identify development runs before integration with
  rework. Those tests established RTC wake and device recovery. The new
  combination with SPI spreading, SMART and APST needs a fresh device run.
  DDR low-power residency remains unverified.

The read-only DRV2 snapshot is available to root at `kern.gaokun_rsc_sleep`.
This leaves `kern.gaokun_rsc` available for the RPMh voter in #155.

## 实验范围

范围为 SC8280XP 内存保持待机，比较 Linux s2idle 和 XNU CI130 至 CI154。当前优先补齐设备挂起、失败撤销和恢复。

平板运行 `7.4.0-rc6-gaokun3-desktop`。下文 Linux 链接固定在 [Gaokun3 桌面分支 7.4](https://github.com/gaokun3-dev/linux/tree/1d156293b9c73ad10f3e6d6c0ab0fbb600243266)，另核对 [v7.4-rc6 基线](https://github.com/gaokun3-dev/linux/tree/292ac9b693fa0ccb541abb54c60a8507507ce364) 和 [板级补丁](https://github.com/gaokun3-dev/linux-patches/tree/e09f2dc34de4fe919b18777a0f6f5660cb9321ad)。两棵源码各核对了 40 个文件。桌面分支的十处 PCI/MHI 动态调试点与平板记录的行号吻合。没有平板内核的完整构建提交，不能据此认定二进制一致。XNU 的 [Wi-Fi 模块](https://github.com/UniXNU/Ath12kWifi/blob/61c3fac122ccfdc54c4adc70eae93c545918928c/tools/source-lock.json#L3-L8) 另取 Linux **7.0.14**。

## 同一设备上的观测

| 轮次 | 条件 | 睡眠秒数 | DDR 低功耗秒数 | 关键标志 |
|---|---|---:|---:|---|
| Linux CI124 | 默认 / 入睡前禁用 L1 和子状态 | 45.308 / 45.119 | 45.299 / 45.100 | 两端点、两根端口均报 D3hot |
| Linux CI125 | `pcie_port_pm=off` | 45.454 / 44.770 / 45.084 | 0 / 0 / 0 | 两端点 D3hot，两根端口 D0、Skipped，未见重训 |
| Linux CI129 | 默认，开启十个调试点 | 44.652 / 46.231 | 44.643 / 46.213 | MHI 关闭和复位，两组 D3hot，两个链路恢复，MHI 回到 M0 |
| XNU CI128 | Wi-Fi 开 / 关 | 10.832 / 10.223 | 0 / 0 | 早期恢复时 Wi-Fi MSI 待处理位从 1 变 0，两组仍为 D0 |
| XNU CI130 | 桌面暂停 Wi-Fi 工作线程 5 ms，放行并确认后才休眠 | 9.936 | 0 | 七个副核下线，主核走恢复入口。睡前四个 D0，两个链路仍通 |

只计成功到达 RTC 的样本。CI129 两次 DDR 驻留分别为 99.98% 和 99.96%，AOSD、CXSD 均未增加。DDR 计数不能代表整机功耗。调试消息反映内核记录的 PCI 状态，入睡前快照也无法说明整个睡眠期间的电平。关闭端口 PM 同时影响多项操作，尚未定位到单一寄存器或某个端点。

## Wi-Fi 要先停止接收新工作

1. 普通非 WoW 路径由 [cfg80211](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/net/wireless/sysfs.c#L94-L129) 离开连接。[mac80211](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/net/mac80211/pm.c#L21-L195) 停止队列、同步网络路径、清理队列和延迟工作，移除接口，调用 `ieee80211_stop_device`。[ath11k 的 stop](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/net/wireless/ath/ath11k/mac.c#L6805-L6835) 设置 `ATH11K_STATE_OFF`。这个状态是 [core PM](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/net/wireless/ath/ath11k/core.c#L1141-L1159) 的前置条件。状态不符时，函数能返回 0 且跳过操作。
2. 普通 suspend [分别等待数据帧和管理帧](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/net/wireless/ath/ath11k/mac.c#L8677-L8713)，再停 shadow timers。等待时必须有人处理完成事件。固件崩溃有专门的退出条件，不能当成正常排空。普通阶段预先完成 `restart_completed`，其他设备在晚期之前拒绝睡眠时，撤销流程不会空等一次固件重启。
3. [晚期与恢复](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/net/wireless/ath/ath11k/core.c#L1284-L1349) 非 WoW 路径调用 `ath11k_hif_power_down(ab, true)`。[PCI 驱动](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/net/wireless/ath/ath11k/pci.c#L818-L873) 关 MSI，经 [MHI](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/net/wireless/ath/ath11k/mhi.c#L460-L479) 保留通道设备对象并停机。早期恢复重置完成标志并拉起 HIF，普通恢复等固件重启。WoW 另走保留路径。CI129 的 SHUTDOWN、RESET 和 M0 支持前一种解释，日志没有追踪到每个函数。
4. [桌面分支的防重入处理](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/net/wireless/ath/ath11k/core.c#L1249-L1280) 避免碰崩溃恢复已释放的环。7.0.14 的 [late 回调](https://github.com/gregkh/linux/blob/458c6079fc1d41d564c37679c8ace02cd83ee817/drivers/net/wireless/ath/ath11k/core.c#L1265-L1302) 还显式关闭两类 IRQ。移植时先核对中断启停是否成对，参考 [Gaokun3 防重复关闭补丁](https://github.com/gaokun3-dev/linux-patches/blob/e09f2dc34de4fe919b18777a0f6f5660cb9321ad/patches/wifi/0016-wifi-ath11k-don-t-disable-the-PCI-interrupts-twice.patch)。

### XNU 缺口

- 固定版本的 [PCI 兼容头](https://github.com/UniXNU/Ath12kWifi/blob/61c3fac122ccfdc54c4adc70eae93c545918928c/shim/include/lx_pci.h#L143-L144) 和 [晚期宏](https://github.com/UniXNU/Ath12kWifi/blob/61c3fac122ccfdc54c4adc70eae93c545918928c/shim/include/lx_pci.h#L227) 将两组 PM 回调展开为空，而 [原驱动](https://github.com/gregkh/linux/blob/458c6079fc1d41d564c37679c8ace02cd83ee817/drivers/net/wireless/ath/ath11k/pci.c#L1277-L1292) 用它们注册四个入口。CI130 二进制包含四个 core 函数，未找到指向它们的直接分支。此检查不覆盖间接分派。
- 系统关 Wi-Fi 经 [电源请求](https://github.com/UniXNU/Ath12kWifi/blob/61c3fac122ccfdc54c4adc70eae93c545918928c/src/nw_mainline.c#L266-L273)、[接口关闭](https://github.com/UniXNU/Ath12kWifi/blob/61c3fac122ccfdc54c4adc70eae93c545918928c/src/nw_cfg80211_control.c#L409-L418) 和 [ndo_stop](https://github.com/UniXNU/Ath12kWifi/blob/61c3fac122ccfdc54c4adc70eae93c545918928c/src/nw_netdev.c#L376-L388)。这条路径可以复用来停接口。不能用 [gaokun_wifi_stop](native/GaokunWifiProbe.cpp#L1171) 代替 PM，它设置永久停止标志。
- [工作线程](native/GaokunAthRun.inc#L20) 以外还有 `ethernet_output`、`if_ioctl`、`serviceRequest` 和自动连接。发送线程[先递减 tx_count 再交给 dev_queue_xmit](https://github.com/UniXNU/Ath12kWifi/blob/61c3fac122ccfdc54c4adc70eae93c545918928c/src/nw_mainline.c#L327-L349)。仅看 `nw_mainline_pending() == 0` 会漏掉已取走的包、下层队列和管理帧。

### 桌面排空验证

在首次睡眠前，以 root 写入 `kern.gaokun_wifi_drain`，再读回同一项。低 8 位为阶段，位 8–10 为站点状态，位 11–20 为 [驱动标志](native/GaokunAthState.c)，高 10 位为请求序号。写入成功只代表请求被接收。

- 模式 1 在工作线程取得初始样本，再完成两轮调度。模式 2 注入提交冲突，期望阶段 6。任何外部提交者都可以使本轮结果失效。
- CI132 联网时站点为 6、标志为 7。系统关闭无线后连续四次站点为 0、标志为 9。重新上电后约 70 秒内站点仍为 1，用户介入后确认关联及默认路由恢复。
- CI133 模式 3 限定单无线设备、普通 PM 策略、接口与驱动均关闭且队列为空。在调度线程调用 [ath11k_mac_wait_tx_complete](https://github.com/gregkh/linux/blob/458c6079fc1d41d564c37679c8ace02cd83ee817/drivers/net/wireless/ath/ath11k/mac.c#L8625-L8655)。该函数会清理管理帧，不能在仍有流量时强行调用。阶段 17 表示接口尚未关闭，18 表示调用或复查失败，19 表示完成。此处尚未停止监控定时器、MHI 或 PCIe。
- 对照 [板级 shadow timer 修复](https://github.com/gaokun3-dev/linux-patches/blob/e09f2dc34de4fe919b18777a0f6f5660cb9321ad/patches/wifi/0013-wifi-ath11k-clear-the-started-flag-of-a-stopped-shadow-timer.patch)。固定版本的 `ath11k_dp_shadow_stop_timer` 删除定时器后仍保留 `started`，再次启动可能直接返回。调用完整普通挂起前须检查 CE 和 DP 的定时器状态。

### 接口恢复与关联

- CI134 系统关开 Wi-Fi 后，驱动补发一次就绪通知和一次扫描。65 个样本内系统扫描请求数从 2 增至 10，关联请求总数保持 1。系统日志仅这次重试报告候选被 `Steering6GHzOnly` 排除。手动连接后关联请求增至 2，同一启动中默认路由恢复。计数来自 `GaokunWifiReopen`，不含网络标识。不能由此断定缺失哪一个接口。
- CI135 的桌面模式 4 仅在原接口已关联、无扫描且连续三次队列为空时尝试驱动内关开。临界区内 Apple80211 设置请求返回 `EBUSY`。调用 `nw_wifi_power` 后由同一个线程执行完整调度，停止后核验两次并执行发送检查。重开后再通知系统链路丢失。保留系统开关及网络选择权，不传递密码。
- 阶段 21 表示原接口没有关联，22 和 23 分别表示关闭或排空检查失败，24 表示恢复检查失败，25 表示接口恢复至空闲，26 表示最后一刻放弃。阶段 25 本身不能证明重新关联。检查 `joins` 增加、站点回到 6、默认路由回到 en0，并测试双向通信。模式 4 的站点和标志位是操作前的样本，完成后用模式 1 复查。

### 跨 RTC 睡眠保持接口关闭

在系统开关保持开启、站点已关联、RTC 桌面自检通过时，模式 5 沿用模式 4 的关接口和排空步骤。阶段 27 表示工作线程保持接口关闭。准备失败就撤销，进入睡眠前和恢复后都要复查 27。模式 6 异步释放，等阶段 25 后分别检查重新关联和路由。静默条件丢失或活动时间超过 60 秒会触发恢复。

CI135 的桌面关开和 CI136 的 4 秒保持都自动重新关联。CI136 接电时又完成一次 10.735 秒集群睡眠，RTC 唤醒前后均为 27，释放后 joins 从 2 增到 3，SSH 和默认路由均恢复。三个采样点均无待处理的无线 MSI。两条 PCIe 链路仍在线，DDR 驻留增量为零。直接切换系统 Wi-Fi 开关时仍可能需要手动选网。

### 普通 ath11k 挂起与撤销

CI137 的模式 5 在排空后调用普通 `ath11k_core_suspend`，释放时在开启接口前调用 `ath11k_core_resume`。单工作线程先确认 CE4、TX 和 REO 的 shadow timer 已静止，检查监控定时器从运行到停止再重启、restart 完成计数从 0 到 1 再到 0。没有调用 late、early 或关闭中断。阶段 32 表示准备失败，33 表示恢复失败。`GaokunWifiReopen` 每 5 秒发布一次，等待本轮 `state=0 pm=6` 后再请求睡眠，释放后等 `state=6 pm=9` 并独立检查路由。

CI137 桌面撤销和 10.158 秒 RTC 唤醒均自动重新关联。首次睡前清点的四个 RTC 读数中有一个无效（ok=0），整轮严格验收未通过。后续 40 次只读复查正常。准备阶段应逐条核验原始读数，不得把返回的零当成有效值。

### IPCR 控制通道

CI138 在普通挂起前、挂起成功后、恢复调用前三处只读采样主机侧 MHI 数据结构。`ipcr` 按这三个时点排列，第三项在恢复前为零。各位从低到高分别表示控制器有效、AMSS、M0、M2、无唤醒引用、无待发包、通道配对、通道已启用且有回调、传输环有效、上行空闲、下行满载。两个 64 项环各保留一个空位。桌面撤销与 RTC 唤醒均读到 `7f7/7f7/7f7`。这只能说明采样时的软件状态，不能证明硬件在整个睡眠期间都处于 M0。

Linux [QRTR 客户端的晚期挂起和早期恢复](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/net/qrtr/mhi.c#L165-L216) 对 M3 直接返回。其他情况先撤销传输，恢复时重新准备通道、补齐下行缓冲区、发送 HELLO。当前移植的 `src/nw_qrtr_mhi.c` 只有 probe/remove，不能把删除端点当成休眠。先用 Linux 实机核实通道 21、20 与控制器关闭的先后次序。检查 [通道复位](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/bus/mhi/host/main.c#L1398-L1429) 的错误行，即使打印 successfully reset 也可能没收到完成事件。

### 实机核对与成对复位

在 Linux 7.4.0-rc6-gaokun3-desktop 增加 `mhi_mark_stale_events` 和 `mhi_unprepare_channel` 的两个动态调试点。三轮均先记录下行 21、再记录上行 20、MHI SHUTDOWN、MHI RESET，随后两个端点和根端口进入 D3hot。前两轮提前唤醒。第三轮 RTC 睡眠 41.392 秒，DDR 低功耗驻留 41.383 秒。Wi-Fi 链路等待 L2 超时，恢复仍完成重新训练。采集结束后 12 个调试点均复原。

CI139 模式 5 仅针对固定版本的 `nw_qrtr_mhi` 客户端。确认两次 7f7 且命令环为空，暂停 QRTR 发送，再按 21、20 的顺序复位。每条命令等待最多一秒，完成状态明确且命令环清空后才回收该通道缓冲区。保留 PCIe、MSI、MHI 控制器和已注册服务。恢复时复用该版本的 probe 准备传输、重新填充接收队列并发送 HELLO，然后恢复 ath11k。

- `ipcr` 的第二项改为停通道后采样，第三项改为重新准备后的采样。预期 7f7/77/7f7，M2 时后两项可能为 7b/7fb。还要检查实际重新关联和路由。
- `pm` 为 10 表示拒绝预检，11、12 是下行和上行复位，13 是停机核验，14、15 是重开和队列复查。阶段 33 表示恢复失败，停止试验并正常重启到回退项。此时不能再次复位或释放归属不明的缓冲区。
- 用 `CC=clang python3 -B tests/test_wifi_ipcr.py` 复查发送失败、超时、陈旧完成事件和命令环未清空。主机桩只检查代码的判断与调用顺序。

CI139 第一次桌面试验在调用 `runtime_get` 时崩溃，尚未发出 RESET。增量编译单元和缓存 MHI 核心的 arm64e 函数指针类型鉴别参数不同。CI140 显式统一编译参数。对保留符号的内核运行 `python3 -B tests/check_wifi_pm_abi.py mach.kernel`，比较两处电源回调和一次 probe 的调用点。CI139 被拒绝，CI140 通过。

CI140 首次 RTC 预检有一次 `rt=16 type=1 idle=0`，未写入闹钟。随后 12 次读取及重复预检均正常。桌面撤销和 10.409 秒 RTC 唤醒均在同一次启动通过，停机为 `7f7/77/0`，恢复为 `7f7/77/7f7`。关联次数从 1 到 2 再到 3。两轮在释放后约一分钟才检测到 en0 默认路由，局域网 SSH 提前可用。主核走物理恢复入口，8 个 CPU 定时器及两侧显示计数继续前进，DDR、AOSD、CXSD 均未增加。

### 无线数据处理

CI141 在通道停机后按模块固定版本的 `ath11k_core_suspend_late` 顺序关闭外部数据组和 CE 处理函数。停前检查 CE 待处理任务、NAPI 轮询、调度和收包队列。释放时先开 CE、再开数据组，核验后才恢复 IPCR。仅对该版本的单工作线程适用。适配层通过软件标志控制处理函数，PCIe MSI 和 MHI 控制器仍在运行。

`pm=16` 表示开始检查，17 为停用核验，18 为恢复核验。阶段 27 且 `pm=6` 才能继续。桌面 7 秒撤销和 10.445 秒 RTC 睡眠均恢复到阶段 25、`pm=9`，自动重新关联并恢复默认路由。主核经物理入口恢复，两个 PCIe 链路仍在线，DDR 驻留增量为零。

### 完整断电前的服务生命周期

[Linux QRTR](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/net/qrtr/ns.c#L470-L508) 在替换同一端口的记录后通知匹配的监听者。固定版本的 `src/nw_qrtr.c` 会吞掉相同的服务、实例、节点和端口组合。主机回放确认，仅暂停发送会保留记录，主动调用 `nw_qrtr_endpoint_down` 则会产生删除通知。后者会触发 [ath11k 的恢复处理](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/net/wireless/ath/ath11k/qmi.c#L3228-L3270)。当前只重开通道，继续保留旧服务。

平板 Linux 未启用 ftrace。对本机 QRTR 名称服务注册 WLFW 查询（服务 0x45、实例 0x101），读到初始列表结束标记后保留套接字跨睡眠观察。提前唤醒的 0.344 秒样本和完整 RTC 46.024 秒样本都仅收到一条同地址 NEW，没有 DEL，重新查询仍为同一端点。完整一轮 DDR 驻留 46.007 秒，MHI 经 SHUTDOWN 和 RESET 回到 M0。这里观测的是服务通知，未追踪驱动内部函数。对照 [QRTR 的 HELLO](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/net/qrtr/af_qrtr.c#L663-L674) 和 [QMI 接收通知](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/soc/qcom/qmi_interface.c#L32-L62)。

CI142 在原通道停启试验中检查目标服务是否唯一、QMI 记录是否一致。19 表示控制器或固件预检，20 表示查询服务记录。检查失败就撤销，保留记录。只有完整停机并确认控制器已重置后，才可让下一条真实 NEW 重新通知客户端。实机保持 7 秒，IPCR 采样 7f7/77/7f7，恢复后 66 秒内自动重连并取回默认路由。控制器仍上电。



CI143 的独立构建设置 `GAOKUN_WLFW_RELOAD=1`，桌面保持 7 秒后在放行时连续执行 Linux 的 suspend_late 和 resume_early。MHI 进入 DISABLE 和 RESET，旧上下文释放后才撤销 WLFW 缓存，重新写入上下文、加载固件、重开 IPCR 并等待 restart_completed。平板同次启动返回 pm=27，IPCR 为 7f7/77/7f7，连接次数从 1 到 2，放行后约 3 秒 SSH 可用，67 秒内确认默认路由恢复。此轮未覆盖睡眠期间关停。

### 跨睡眠关停无线控制器

CI144 仍需显式设置 `GAOKUN_WLFW_RELOAD=1` 构建无线核心。模式 5 在原 IPCR 停机后执行 suspend_late，核验 RESET、上下文释放和服务记录撤销，成功才报 `pm=28`。保持期间跳过普通驱动轮询，仍处理放行和超时。模式 6 在原设备上重载固件，先恢复 IPCR 再等 ath11k 完成重建。恢复失败时保留阻塞状态，重启后再试。未打开构建开关时沿用 CI142 路径。

| pm | 检查点 |
|---|---|
| 21–23 | 检查预加载标志和 IRQ 空闲状态，停机，核验关闭状态 |
| 28 | 控制器已停，等待放行 |
| 24–25 | 重建 MHI 上下文，等待 AMSS 和命令环就绪 |
| 26–27 | 复核完成计数、监视定时器、接口和 IRQ，27 表示通过 |

实机第一轮 RTC 预检有一次 `ok=0 raw=0`，中止该次预检。随后 12 次复读、4 次稳定性采样和桌面闹钟自检通过。同次启动先在桌面保持 7 秒，再完成 10.336 秒 RTC 睡眠。两轮均从 `pm=28` 恢复至 `pm=27`，IPCR 为 `7f7/77/7f7`，自动关联次数从 1 到 2 再到 3，默认路由自行恢复，用户在平板上确认 Wi-Fi 正常。八核定时器、双侧显示计数和两条磁盘队列都继续前进。睡前 PCI 快照为 `0x64646460`，四个功能仍处于 D0，DDR、AOSD、CXSD 增量均为零。此处停机指 MHI 和固件生命周期，未证实物理断电。

### 无线端点 D3hot

[Linux PCI 核心](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/pci.c#L1512-L1568) 写入 PMCSR 后等待并核对低两位。[恢复](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/pci.c#L1371-L1405) 时先回 D0，再由 [PCI 总线](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/pci-driver.c#L612-L618) 恢复配置。

额外设置 `GAOKUN_WIFI_D3=1` 构建网络适配层，仍须配合启用 MHI 停机的核心。仅对已停机的 WCN6855 检查 CFG0 路由、NoSoftReset、PME 关闭、MSI 禁用、无待完成事务和两次相同的配置快照。只有 PMCSR 的状态请求为 3 或 0，各等待 20 毫秒。配置变化时不重写 BAR 或重新启动固件。

CI145 误以为 MSI 必须为 64 位，预检返回 `pci=6`，未写 PMCSR。CI146 按 MSI 控制字第 7 位区分数据偏移，核对目标地址。实机桌面读回 D3hot 和 D0，`pci=13` 代表 32 位 MSI 下往返成功，`pm=27` 且自动重新关联。此轮仅在恢复回调内做一次短暂切换。

CI147 将切换拆到停机和恢复两个回调。桌面先验证一次往返，再在接电状态下完成 10.316 秒 RTC 睡眠。同次启动中，独立 PCI 快照从停机前的 `0x64646460` 变成进入 PSCI 前的 `0x67646460`，仅无线端点进入 D3hot。睡前和唤醒后放行前均为 `pci=19`。恢复回调重新读到 PMCSR 为 11，切回 D0 并比对配置后返回 `pci=13`，固件恢复至 `pm=27`。

两轮自动关联次数从 1 增至 3。局域网 SSH 先恢复，RTC 唤醒约 76 秒后复核到 en0 默认路由。八核定时器、双侧显示计数和两条 NVMe 队列均继续前进。DDR、AOSD、CXSD 仍无新增驻留记录，不能据此推断整机功耗。未关闭根端口或系统盘。

## 系统盘必须能从状态丢失中恢复

两版源码的 [高通主桥初始化](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/controller/dwc/pcie-qcom.c#L1573-L1606) 均置 `broken_l1ss_resume`。因此 [PCI 层](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/pci.c#L2966-L2988) 返回不保留上下文，[nvme_suspend](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/nvme/host/pci.c#L4194-L4241) 走 `nvme_disable_prepare_reset(ndev, true)`，无需再猜 NPSS 或 ASPM 状态。这个分支由源码推出，CI129 未直接跟踪 NVMe 函数。

对健康控制器，[停机](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/nvme/host/pci.c#L3556-L3611) 会冻结入口、限时等待在途请求、停发并删除 I/O 队列，发出[正常关闭通知并等待 SHST](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/nvme/host/core.c#L2780-L2804)，再处理剩余完成和取消。唤醒时 `last_ps == U32_MAX` 触发重置调度。

XNU [napPostFlush](native/GaokunNvme.cpp#L1993) 和 [GaokunSleepDrain](native/GaokunSleepDrain.h) 观察静默窗口。CI130 进入 PSCI 前磁盘 Q1 和日志 Q2 的计数分别为 314411/314411 和 203/203。后续请求仍可使静默条件失效。关链前需要同时挡住两条路径，给诊断、超时和失败处理留独立于磁盘的存储。恢复先验链路，再重建控制器和队列，最后放行根卷请求。

### Linux 实机的队列重建记录

在 7.4.0-rc6-gaokun3-desktop 的 9 次历史启动中，按 `PM: suspend entry` 到 `PM: suspend exit` 分组，排除冷启动。33 个区间里有 30 个打印了 `nvme nvme0: 8/0/0 default/read/poll queues`。这条消息位于 [nvme_setup_io_queues](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/nvme/host/pci.c#L3306-L3309) 的成功路径。数字表示三类 I/O 队列数，不含管理队列。其余 3 个区间只有进入和退出标记，不判定为成功休眠。

- 默认根端口策略下，25 次在 PCIe2A 链路恢复消息后打印队列数。其中 15 次还记录了 NVMe 选择 D3hot。
- `pcie_port_pm=off` 下，5 次均记录了 NVMe 选择 D3hot 和队列重建，没有链路重新训练消息。不能从这些消息推断实际驻留时间，也不能确认每条队列删除命令的完成状态。

Linux 的正常关闭等待上限为 5 秒，本机控制器的 RTD3E 也为 5 秒。XNU 的 `identify()` 在块设备服务返回后关闭控制器。直接复用整段入口会重新启动设备服务。唤醒路径应独立恢复队列，保留已发布的根设备。主机用 `tests/gaokun_nvme_apst_host.cpp` 模拟在同一批 DMA 页面上两次初始化、跨越管理队列相位边界和四个删除命令逐一超时。该测试不会操作实机。

### 从空闲检查到控制器停机

CI149 在本地 CI148B 基础上加入管理队列观察。两次接电 RTC 唤醒分别为 10.244 和 85.318 秒，后一次触发了电源键测试的兜底闹钟。两次均记录 `clean=1 interrupted=0 admin=0`，唤醒后 SMART、Q1 和 Q2 都继续前进。长测前通过 `F_FULLFSYNC` 写入 16 MiB 独立文件，醒后用 `F_NOCACHE` 逐字节读回，SHA-256 一致。系统盘仍为 D0，DDR 驻留增量为零。以上仅覆盖本地增量内核。

第三次由电源键在 9.300 秒唤醒。按下和释放各一次，RTC 报告取消兜底，测试文件跨重启和唤醒后的哈希均一致。此次不能计为完整脚本通过。启动初次 RTC 采样无效，上电自检前的复查正常。唤醒后的最后一次闹钟检查未匹配，脚本提前退出。该检查未保存原值，无法定位原因。同次启动另行核验了中断恢复、存储计数、无线网络和默认路由，后续连续 64 次只读采样均显示闹钟空闲。

### 根卷挂载前的 PCI 电源对照

以下结果来自独立的本地实验内核。这个 PR 在待机时仍让系统盘保持 D0。每次实验都在发布块设备之前进行，使用同一批固定的 DMA 页面。

| 实验 | 操作与观测 |
| --- | --- |
| CI150 | 读回 LBA 0 起始的 4 KiB，依次删除 SQ2、SQ1、CQ2、CQ1，正常关闭并重建控制器。核对身份、命名空间、容量和读回数据后才继续 GPT 校验。 |
| CI151、CI152 | 加入 PCI 电源切换后启动停滞。只关闭再恢复 Bus Master Enable、保持 D0 的对照版成功启动。 |
| CI153 | 实测 PMCSR 从 `0x0008` 到 `0x000b` 再回到 `0x0008`。BAR 和 Device Control 一致，Link Control 不一致，驱动在重新启用总线主控前停止。 |
| CI154 | 读到 Link Control 从 `0x0040` 变成 `0x0140`，差异为 CLKREQ_EN。恢复本次启动保存的值并核验，再开启总线主控。控制器和队列重建成功，旧测试文件读回一致。 |

Linux [早期恢复](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/pci-driver.c#L612-L617) 先上电再恢复配置。[pci_restore_pcie_state](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/pci.c#L1712-L1740) 写回保存的 Link Control，[普通配置空间恢复](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/pci.c#L1858-L1900) 先处理 BAR 再恢复 Command。板上的观测值仅用于回归对照，不能固定写入其他设备。恢复时应避免回写 Link Status 中写一清零的位。

CI154 另做了一次电池供电的 RTC 唤醒，停留 10.122 秒。八核计时器、SMART、Q1 和 Q2 继续前进，16 MiB 测试文件强制落盘后跨睡眠逐字节校验通过，默认路由自行恢复。DDR、AOSD 和 CXSD 均无新增驻留。睡前和唤醒脚本内的 RTC 核验通过，稍后两次单独采样无效。两组重复读取共 128 次，有 3 次无效，其余 125 次均为空闲。无效读数不能作为闹钟已清除的证据。

### 运行中系统盘的停机顺序

| 阶段 | Linux 在这块板上的源码路径 | XNU 需要满足的条件 |
| --- | --- | --- |
| 入口冻结 | 等待在途请求，停发块请求 | Q1 的工作线程、Q0 的 SMART 轮询和绕开工作线程的 Q2 日志都要停止访问设备。当前最后一次原子检查只能观察静默 |
| 删除队列 | [先删 SQ 再删 CQ](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/nvme/host/pci.c#L3349-L3381)，各自从高编号向下 | 保留 Q0 等待每条管理命令完成。若只分配到 Q1，不能假设 Q2 存在 |
| 关闭控制器 | 设置正常关闭通知，等待 SHST 完成 | 不能在最后一个核关闭中断后等待磁盘。开始删除队列后，取消休眠也需要先恢复存储 |
| 恢复 | [重建管理队列、控制器和 I/O 队列](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/nvme/host/pci.c#L3644-L3728) 后放行 | 保留原块设备和日志位置，核实命名空间、队列数和 APST 状态。不能再次发布根设备或重新写入日志启动记录 |

`python3 -B tests/test_gaokun_queues.py` 在内存中模拟重建同一组 Q2 页面。旧队列停止 DMA、日志写入互斥和页面清零同步是调用方的前提。检查空环无法证明硬件已停机。实机休眠尚未调用重建逻辑。

## 根端口、互连和集群

- [PCI noirq](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/pci-driver.c#L830-L865) 遇到 D0 子设备会让上游桥跳过电源切换。两条总线之间可异步执行，只要求各自子设备先挂起、父设备先恢复。
- [DesignWare](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/controller/dwc/pcie-designware-host.c#L1267-L1377) 在允许断链时先读 Root Status 的 PME，已收到唤醒请求则报告并返回 `-EBUSY`。发 PME_Turn_Off 后的 L2 等待超时走另一条分支，记录警告后仍可继续停链。CI129 两次 WLAN 都报 LTSSM 0x11，不能宣称已到 L2。也不能从这个警告反推有 PME。[板级竞态记录](https://github.com/gaokun3-dev/linux-patches/blob/e09f2dc34de4fe919b18777a0f6f5660cb9321ad/patches/pcie-pm/0007-PCI-dwc-abort-suspend-when-a-device-has-signalled-PME.patch) 解释了两种情况。
- CI130 [PCI 采样](native/GaokunPciePower.h#L45-L52) 读取 PMCSR 的 PME Enable 和 Device Status 的 Transactions Pending。它们和 Wi-Fi 的 MSI 位都不能代替 Root Status。关链前还要限制 [早期 MSI 采样](native/GaokunRscEdge.inc#L139) 和 [IRQ 路径](native/GaokunAthWorker.inc#L30) 对 DBI 的访问。
- [SC8280XP 补丁](https://github.com/gaokun3-dev/linux-patches/blob/e09f2dc34de4fe919b18777a0f6f5660cb9321ad/patches/pcie-pm/0001-PCI-qcom-keep-an-active-only-PCIe-MEM-vote-in-L2-on-SC8280XP.patch) 记录了两个相反的风险。完全撤销两条 PCIe-MEM 请求会在唤醒附近复位，始终保留请求又会阻碍 DDR 低功耗。[高通驱动](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/controller/dwc/pcie-qcom.c#L2489-L2509) 在链路已停时选 ACTIVE_ONLY，峰值 1 kB/s，供活动和唤醒阶段使用。睡眠集合不保留这笔请求。数值是互连 API 的输入，不能直接当成 TCS 寄存器值。
- [s2idle](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/kernel/power/suspend.c#L431-L458) 在系统下线副核前分流，各核走 [cpuidle 和电源域](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/cpuidle/cpuidle-psci.c#L76-L121)。[设备树](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/arch/arm64/boot/dts/qcom/sc8280xp.dtsi#L6093-L6108) 将 APPS RSC 的 DRV2 挂到 cluster_pd。无硬件 solver 且已挂域时，[关域通知](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/soc/qcom/rpmh-rsc.c#L951-L961) 检查活动请求并 [刷新缓存](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/soc/qcom/rpmh.c#L484-L533)，忙或失败就拒绝。XNU 用 [七副核 CPU_OFF 加主核 PSCI](patches/armcpu/nap.patch#L488-L525)。当前仅采样 DRV2，未实现这套表决和提交。
- [恢复顺序](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/controller/dwc/pcie-qcom.c#L2633-L2677) 先恢复控制器资源与互连，再初始化根端口、训练链路。[板级失败处理](https://github.com/gaokun3-dev/linux/blob/1d156293b9c73ad10f3e6d6c0ab0fbb600243266/drivers/pci/controller/dwc/pcie-designware-host.c#L1394-L1459) 对睡前在线、恢复时等不到链路的端口再试一次。系统盘仍失联时触发 panic，防止上层继续访问失效的 BAR。

## 下一轮验收

下一步对照 Linux 的 NVMe 冻结顺序，先验证磁盘和日志两条提交路径都能在睡前停止接单、唤醒后恢复。SMART 轮询已接入待机准备，旧命令必须收到匹配的完成项，超时或回包不匹配时拒绝入睡。可用 root 读取 `kern.gaokun_smart_pm`，核对待机前后的完成计数和暂停标志。第二版把管理队列、块请求和日志纳入同一次原子检查。最后一个核心入睡至首次恢复检查期间，没有新请求时 `clean` 增加，出现块请求或日志写入时 `interrupted` 增加。该结果无法证明控制器已停止 DMA。保留根端口和系统盘的供电。系统盘重建和时钟关闭期间的 MMIO 隔离仍需单独验证。最终以重复的 RTC 唤醒、同次启动恢复、系统盘读写一致和 DDR 驻留增量验收。
