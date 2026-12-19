# Gaokun3 阶段 1 · D39 登录输入

[D39 实机记录](../../evidence/d39.json) 的 #6738、#6822 共用 `2f1af431`。保留原生触控、EC 和按键。菜单不带 `ml-timeout-interrupt-masked-b` 和 `gaokun-pmap-slice`。不改 XNU 超时、调度、页表、壁纸和登录策略。背光、外部 USB-C、SPI、三缓冲和两项并行实验保持关闭。

## 当前部署与验证范围

D39 `f018575a` 已在 #7829 执行了一次代理替换。系统键盘短暂出现，进入桌面后锁屏时不可见。锁屏修复 `2292b887` 已切到 p5 唯一启动项 `kernel-d32.macho`，独立回读 9/9 通过。两份 FAT 日志簇链与日志内容未变，p5 已卸载，未自动重启。

当前参数为 `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1 gaokun-osk-lock=1`。下次手动启动才会核对并替换 p9 上匹配的 #7829 代理，保留原 LaunchAgent 配置。锁屏输入待实测。跨阶段排期见[日用路线图](../../ROADMAP.md)。

## #7829 桌面锁屏时键盘消失

实机日志 SHA-256 为 `47236915939d47469b24a896015654f9a540ed748bbcab2bbb166c59b2ed317e`。94 条记录至 97.978 秒，缺失、CRC 错误、panic 均为零。文件结果 `rc=0 changed=1`。34.702 秒首次同时采到代理和 Assistive Control，45.866 秒首次采到 Finder 和 Dock 时两者均不在，52.552 到 97.978 秒的 18 个桌面样本均采到两者。控制台只记录至 32.472 秒。用户看到桌面后锁屏才失去键盘。日志没有旧窗口的位置和锁屏发生时间，不能据此判定窗口被遮挡、隐藏或服务退出。

复核目标系统 26C5035r 的 Assistive Control（arm64e）和共享缓存。程序在 `0x10000d3ac` 和 `0x10000d3cc` 注册屏幕锁定、解锁通知。`ACAPWorkspace _screenLocked:` 只在 Switch Control 启用时调用 gotoHomePanel。UniversalAccessCore 的 `UAVirtualKeyboardSetEnabled` 在 `0x1de1a4884..0x1de1a489c` 比较键盘与停留设置，相同时跳过设置通知。进程已运行时，`UAStartStopAssistiveControlProcessAsNeeded` 在 `0x1de1c95b0` 跳过启动。两个接口都无法单独证明可见性。

锁屏候选保留现有参数并单独增加 `gaokun-osk-lock=1`。和 `gaokun-osk-fix=1` 合用时只接受完整哈希、属主、权限、长度和链接数都匹配的 #7829 旧程序及未修改的 plist。仅在已登录的 Aqua 会话监听锁屏、解锁和屏幕唤醒，用当前用户、控制台和锁定状态复核。辅助程序隐藏时请求取消隐藏。以系统窗口顺序、几何和透明度估计键盘是否缺失，不采集画面、窗口标题或输入。没有实体键盘、无共用辅助功能、已启用且面板缺失时，单次锁屏最多请求一次系统服务重建。使用与目标框架相同的服务停止入口（libUniversalAccess `0x247eb1798`），退出后按原设置启动。不改变锁屏或密码验证策略。窗口几何有误判可能，须由真机确认。日志 `OSK.turns` 只统计桌面期间观测到的辅助程序 PID 更换，不确定是否由代理触发。

**验收** 在桌面锁屏后等数秒，点密码框，试一个无关字符再退格，确认能看到输入点出现和消失。不需要提交密码或拍照。若键盘不可用、卡死或发热就结束短测。仅统计大于 #7829 的新日志。关闭锁屏开关保留原有键盘显示策略。回退 D37 #5331 只恢复引导文件。

## #7713 屏幕键盘启动失败

[实机记录](../../evidence/d39.json) SHA-256 为 `a2a35429fc4a4e6c4a989dcdfd2a89d783528c64f65b32af6ea2581e9f6e1ab7`。116 条记录至 137.140 秒，无丢失、CRC 错误或 panic。七核上线，51.481 秒首次采到 Finder 和 Dock。触屏送出 493 次 HID 报告，按下与抬起各 35 次，未见传输或 HID 错误。电池读取 17 次，错误 0，实体键 7 次事件。USB 只读调查，未启动主控。

六个外部信任模块均加载成功。`OSK mode=1 rc=0 changed=3` 证明程序和配置文件都已写入并回读。控制台记录了 PID 311 的 `gaokun-osk` 执行和退出，状态 0x6，原因为 `missing LC_UUID load command`。49 次定期采样均未见常驻代理或 Assistive Control。控制台截至 32.631 秒，不能推断之后是否再次拉起。生成脚本的 `-Wl,-no_uuid` 造成缺失，原始文件可在本机用 `xcrun dyld_info -validate_only` 复现，退出码 1。

离屏自检和 WindowServer 硬件渲染都通过。用户提交 1938 次、提交错误 0，完成拷屏 1231 次，未采到 SMMU 故障。最后一个完整环计数在 131.135 秒，为 1812/1811，末次采样没有拿到环计数。不能宣称全部提交都已退休。21 个含触摸报告的桌面区间共 45.627 秒，564 次拷屏，12.36 次/秒。每次拷屏分摊 53.86 ms 等待和 13.80 ms 刷新旋转。不同线程的耗时可能重叠。AppCryptex 已挂载且通过设备核验，挂载时 Safari 的 Info.plist 查询仍返回 ENOENT，独立于屏幕键盘的启动错误。

### 单独修复已有代理

已授权并选用 `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1 gaokun-osk-fix=1`。新程序保留链接器生成的 UUID。构建校验命令表、签名、信任条目和 dyld 格式。已安装的旧版本只允许按已知哈希回读，不能再作为新候选部署。

原版只允许新增或逐字节匹配，因此需要独立修复开关。仅当原 plist 保持一致、旧程序的完整 SHA-256 与 #7713 匹配、文件位于同一个已验证的 Data 卷、常规文件属主为 root、权限及硬链接数符合预期时才更新。在同一目录排他创建临时文件，同步后逐字节回读，复核旧文件，再原子替换并回读。若新程序已匹配则不再写入。拒绝未知版本、链接和冲突，不改 plist、账号或密码验证。

下一次判读只认大于 #7713 的新记录。首次成功替换应为 `OSK rc=0 changed=1`，已匹配为 `changed=0`。检查控制台中的执行和退出原因及代理进程采样，最后由实机点击字符及退格确认。不得把缺少退出日志或本地校验通过计为实机输入成功。

## 登录输入 · D39 `a7a3a1ac`

#7713 在 p9 安装两个项目文件，选用 `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-osk=1`。不打开磁吸盖主控或背光。备选 USB 单页检查保留上述开关并追加 `gaokun-cover=2 gaokun-usb-gfsr=1 gaokun-usb-check=1 gaokun-usb-cb=1 gaokun-usb-s2=1 gaokun-usb-proof=1`，不混用旧的 audit/pool。只有获得相应授权后才部署。

[代理](osk/gaokun-osk.m)改编自[一加的屏幕键盘](https://github.com/yzddmr6/onepluspad-2pro-macos/tree/43924be7749f865430edbfbf91ecc5a96e1469f3/userland/osk)，沿用[许可](LICENSE-oneplus)。从 26C5035r 的系统镜像核实 Assistive Control.app，从对应的 arm64e dyld 缓存核实 UniversalAccessCore 的四个接口。只监听 HID 服务状态与辅助功能通知，不读取用户的按键内容。内置按键和触屏不算可打字的键盘。磁吸盖需成功发送普通按键报告才发布就绪状态。启动 Switch Control 时不干预。物理键盘接入时只隐藏本次由代理打开的屏幕键盘。

| 开关 | 行为 |
|---|---|
| 省略或 `gaokun-osk=0` | 不安装、不移除，保持原 GPU 信任缓存。已安装代理检查不到启用参数时退出。 |
| `gaokun-osk=1` | p5 使用附加一条代理 CDHash 的信任缓存。下次目标机启动、验证并挂载 Data 后，在 p9 新建缺少的目录和两个文件。文件已存在时只接受相同内容、模式、root 属主及单链接，拒绝符号链接和冲突。 |
| `gaokun-osk=2` | 经明确授权后用同一内核移除内容和属性仍匹配的两个文件，先移除 LaunchAgent，目录保留。不重置用户的辅助功能偏好。 |

文件为 `/Library/Gaokun3/gaokun-osk` 与 `/Library/LaunchAgents/org.gaokun3.osk.plist`。启用后可能改变目标会话的系统辅助功能键盘偏好。安装失败会写入状态，不阻断图形启动。比较信任缓存时单独核验附加模块，原 GPU 插件、根卷校验和基础信任模块均保持一致。开关切换需要换信任缓存时必须轮换整个载荷槽。回退 #5331 恢复启动载荷，不删除 p9 文件。

**验收** 手动启动，在登录框用屏幕键盘输入一个无关字符再退格，不发送密码。若直接进桌面，可在搜索框做相同测试。约 10 秒后回 p12，若卡住、重启或发热就结束。日志 `OSK rc=0` 表示文件检查完成，`changed` 位 0/1 分别对应程序/配置，`agent` 与 `assist` 是当前进程计数。实际可点击、可输入仍需本人确认。屏幕键盘只覆盖 macOS 的 LoginWindow/Aqua，不覆盖固件和 FileVault 预启动。

当前 Mac 的默认路由曾将目标送入隧道，SSH 握手超时。本轮单独对平板的 SSH 连接绑定 Wi-Fi 接口成功，主机密钥检查保留。回 p12 后可运行 `GK3_SSH_IFACE=en0 make logs HOST=192.168.6.188`。默认不指定接口时沿用系统路由。只判读大于 #7713 的新头。`login_keyboard` 区分安装返回值、首次出现进程，以及 WindowServer 和 loginwindow 在场且 Finder 与 Dock 尚未出现时两个进程同帧出现的时间。进程同帧出现不能证明输入成功。

**USB 变更** [GaokunUsb.h](native/GaokunUsb.h) 与 [GaokunMpCheck.cpp](native/GaokunMpCheck.cpp) 采用本板 [Linux 的常规低位先写](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/usb/host/xhci.h#L1756-L1774)和[仅 ERSTBA 初始化高位先写的处理](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/usb/host/xhci-mem.c#L2353-L2369)。按 Linux 先写 ERSTBA 再写 ERDP。Apple 主控尚未识别 MMIO 基址时保留原顺序。IF2 补上同板 R35 的 29/58 字节报告，保留带 ID 的 30 字节格式。尚未接管端口或验证手势。

[X13s 实测记录](https://github.com/PureDarwin/PureDarwin/blob/ceb7038872110436cafe14ee2a21a4f7d27851d7/src/Kernel/Extensions/PDDRMmsm/spec/sc8280xp-display.md#L1093-L1123) 中的 CB6 第二级直通，不能直接套用到 #7607。先取得一页的命令完成与安全停机证据，再参考 [RavynXHCIPort 的独立中断验证](https://github.com/PureDarwin/PureDarwin/blob/ceb7038872110436cafe14ee2a21a4f7d27851d7/src/Kernel/Extensions/RavynXHCIPort/RavynXHCIPort.cpp#L1347-L1375)和 [Yoga 的轮询主控](https://github.com/ccmd16/UniXNU-yoga-slim7x/blob/2ad5ffd9a88fc9cc5e6eb3a124ef29a65edeb5f5/package/yoga-usb/xhci.c#L412-L552)推进端口 3。单页验证不授予任何额外 DMA 范围。

## #7607 实机结果

[D39 #7607](../../evidence/d39.json) 的 SHA-256 为 `b1a5f1bdc0b1c3ed9a4a61e0bb82af01ccd7d61cc46d9b8558e29a96b8288712`。106 条记录至 64.925 秒，无丢失、CRC 错误或 panic。七核上线，42.404 秒首次采到 Finder 与 Dock。A690 离屏和桌面验证均通过，513 次用户提交、零提交错误、395 次拷屏。最后一次采样硬件计数为提交 515、完成 513，未确认所有命令已退休。

- 30.470 秒，`MPREF unref=98 highest=123` 统计 CB16–125。`MPPOOL s1=0 zero=0 excluded=105` 只统计 CB16–120。高于 120 的未引用项最多 3 个且至少有 123，所以区间内有 95–97 个没有观察到引用，却仍被属性条件排除。无法从这一版日志还原具体 TYPE 分布。
- 30.471 秒，`MPPLAN refs=-251 tables=0 attached=0`。预筛结束，未进入候选 SCTLR 读取。CB6 与两个 USB-C 共用，指向启用的 CB126，`MPGATE host=0 rc=-237`。两级故障位均未置位。单页未启用的页表复核通过，未发 No-Op。
- 13 次采样均为端口 3 已连接、主控停机，无 HSE。没有枚举、IRQ 或 HID 报告。没有证据将此前的重启归因于某个具体地址或中断。

[Arm IHI 0062D.c §2.6.2](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb#page=79) 规定复位不初始化 CBAR。属性既不能证明某项在使用，也不能授予使用权。[本板 Linux 重置流程](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu.c#L1658-L1690) 会重建全局流配置并处理全部上下文，之后由[软件位图](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu.c#L665-L673)分配。现有 XNU 无此所有权交接。保留固件路由，不按编号试写、不重置共享控制器。

下一步要在平台交接时取得可验证的 MP 独占域或有效设备地址，确认映射范围、权限和撤销顺序。首个运行验证只允许一页归 XNU 所有的 WC 缓冲，限制命令页只读，其余三页可回写，完成一次 No-Op 后停机并核对故障。确认映射来源前不进行新一轮主控试启动。

### D39 单页核验 · `00cb3a4e` 仅本地核验

以下是历史单页候选，未部署。`a7a3a1ac` 的当前菜单不包含此开关。完整菜单保留原生触摸、EC 和按键，去掉旧的 `gaokun-usb-audit` 与 `gaokun-usb-pool`。

```text
gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-cover=2 gaokun-usb-gfsr=1 gaokun-usb-check=1 gaokun-usb-cb=1 gaokun-usb-s2=1 gaokun-usb-proof=1
```

普通模式 2 仍停在 HCRST。仅显式加上 `gaokun-usb-proof=1` 后，才可能启动 MP 做一次轮询式 No-Op。只读限制适用于 SMMU 与翻译项。命令测试会操作 MP 主控的寄存器和自有缓冲。不开中断、不启用设备槽、不枚举、不转交 AppleUSBXHCI，不自动重启。

[单页核验](native/GaokunMpProof.inc) 按 [Arm SMMUv2 表 2-9](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb#page=81)、[表 2-11](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb#page=83) 和 [§17.3.8–9](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb#page=359) 解码 AArch64 第二级。寄存器对照[本板 arm-smmu.h](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu.h#L145-L193)，访问权限对照[本板 io-pgtable-arm.c](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/io-pgtable-arm.c#L74-L117)。

- 仅接受内部 MP 的 SID 0x800、槽 8、无额外属性的 CB6 路由，以及 #7607 的 CB6 → CB126 组合。检查 36 位输出、32–36 位输入、4 KiB 或 64 KiB 粒度、SL0=1、小端、无硬件访问位及脏位更新。布局不支持则拒绝。
- 只核对自有 WC 页的同址映射。不会逆向查找其他设备地址。只用 XNU 已有普通内存映射，核对物理边界、排除页、内核映像、缓存属性、当前虚实对应关系与可读性。若根表或下级表在固件保留区、低端非托管 RAM 或其他不可确认区域，宁可停止。不会建立额外物理映射。无故障拷贝不能防止 XPU 复位。
- 每轮只读所需的 1–6 个 64 位翻译项。检查四个 4 KiB 子页都回到原物理页内的正确偏移，均可读，事件区与暂存区可写，内存属性为普通 NC 或 WB，访问标志已设置。原映射可能是大块，不能据此推断独占或限定设备本身只能访问 16 KiB。程序只向主控提供页内地址，不改现有权限。
- 首次核验、写入环寄存器前、RUN 前、门铃前、停机复位后和释放前共核对六次。根、路径和各项必须保持一致。日志仅含状态和计数。无法排除两次检查间发生的瞬时变化，也无法验证未涉及的页。

| 日志 | 判读 |
|---|---|
| `MPONE`、`MPFMT` | 独立核验已开始、控制寄存器布局可识别。仅出现起始标记不能证明复位原因。 |
| `MPPAGE rc` | -259 至 -261 为原路由或稳定性检查未通过，-262 或 -263 为格式或输入地址范围不满足，-264 至 -267 为路径变化、内存边界或读取保护。-268 或 -269 为表结构不支持，-270 至 -272 为属性、权限或物理目标不符。 |
| `MPPAGE passes=1` 和 `passes=6` | 两条都要求 rc=0、sub=4、路径长度和级别一致。 |
| `MPTEST`、`MPSTOP`、`MPGATE` | 一次门铃，完成类型 33、成功码 1、命令指针匹配，停机、完整性检查、两级无故障、pinned=0、host=0。全部具备才能记录 `single_page_verified=true`。完整主控仍为 `gate_passed=false`。 |

实机仅需接好磁吸盖，手动冷启动，登录界面或桌面出现后约 10 秒回 p12。若灰屏、复位或明显发热立即结束，不反复重跑。只判读大于 #7607 的新记录。一次成功也不能给 Apple 驱动的其他缓冲授权。

### 设备地址交接 · `2b329b43` 仅本地核验

核对了与 p5 回读摘要一致的 ADT 和 EFI 文件。19 个 ADT 节点中没有 USB 或 SMMU 节点，也没有 `iommu-parent`。内部 MP 的 IOService 由 `GaokunCover.cpp` 动态创建，未设置此属性。XNU 12377 的 `iokit/Kernel/IOMapper.cpp` 中，`copyMapperForDeviceWithIndex` 在属性缺失时直接返回空值。现有 nub 不能通过这个接口获取设备专用映射。固件的 ConIn 也没有提供运行期 DMA 映射。

安装版 DarwinBoot 在 RVA `0x1509c` 读取 CurrentEL，EL1 分支直接进入内核，EL2 分支先设置 CPU 的 EL2 寄存器再返回 EL1。静态检查只能证明存在两条路径。CPU 的 VTTBR_EL2 与 USB 的 CB126 属于不同地址转换单元，不能由前者推断后者已关闭。

- [GaokunMpCheck.cpp](native/GaokunMpCheck.cpp) 分开保存 CPU 物理地址和设备地址。对照[本板 Linux 的暂存区](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/usb/host/xhci-mem.c#L1646-L1685)及[事件段表](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/usb/host/xhci-mem.c#L1796-L1820)，DCBAA、暂存区数组、Link TRB、事件段表和完成指针比较均使用设备地址。
- 在独立且未启用的页表里使用与 PA 不同的 IOVA。只在私有表中选择首个非零、16 KiB 对齐的页。不能把该 IOVA 用在 CB126 上。`MPPT distinct=1` 仅表示检查了地址不同的布局，仍要求 `active=0` 并核对整张表。
- 命令完成后按[本板 Linux 的事件队列更新逻辑](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/usb/host/xhci-ring.c#L3098-L3126)推进 ERDP。停机复位后核对命令、指针和空白区，允许事件段及两块暂存区变化。发生总线故障、路由变化、内存异常或无法确认停机时保留页，禁止交给 Apple 主控。
- [日志解析器](../../tools/journal.py) 分别记录 `inactive_distinct_iova_verified`、`command_completed`、`probe_retired` 和 `gate_passed`。旧记录没有 `MPSTOP intact=1` 时不能当成本轮停机回收通过。回放 15 份实机记录及 452 个非空 USB 事件前缀，未误报通过。

未读取固件页表或写入 APPS SMMU。原有 `-237` 保护仍有效。无需部署本地候选来重复 #7607。

### 仅本地核验的 `fe3821a1`

- 避免裸 `gaokun-cover=1` 跳过路由检查。安装器在更新时检查 WC、故障采样、路由、CB 和第二级开关，保留历史菜单回读。驱动也拒绝缺失检查的配置。默认或掩码匹配不能触发试命令。现有 -237 拦截不变。
- 参考 [Pipa 同版驱动](https://github.com/DevEslam1/UniXNU-pipa-macos27/blob/e0a4a456327e6bd4473e31fad5fede8803637b80/package/PipaUsbHost.cpp#L815-L842)。在槽 336 调用苹果原始分配器，保留回调和具体命令类型。只为未准备、未绑定内存、无映射器的默认命令启用 XNU 的 `kNonCoherent`。XNU 12377 的 `IODMACommand.cpp` 在 prepare 和 complete 的缓存选项开启时对实际传输区间执行维护。仅给内部 MP 主控设置两个 LPM 策略属性。运行效果待验证。
- `cover_abi.py` 校验槽 336 的 0x6263、苹果方法、工厂入口与释放路径。新增覆盖替代一个旧的间接导入，现为 303 个导入、176 个主控绑定。将来用 `COVER.nc` 和 `COVER.reject` 判读命令配置，另看 HID 和实际报告。缓存维护无法代替地址映射。
- `MPCLASS` 从已有快照区分已引用与各类属性，不增加硬件读。该行在 #7607 中不存在。无需为此单独刷机。

## #7499 实机结果

[D39 #7499](../../evidence/d39.json) 的 SHA-256 为 `1b8bf75ce85d463b4c930388b7aa4401fbb470f77b40d7dad5d7c0d4cceb354d`。共 108 条记录至 66.519 秒，零丢失、零 CRC 错误、零 panic。43.299 秒首次采到 Finder 和 Dock，A690 桌面渲染通过。13 次主控采样均为停机。

- 槽 8 精确匹配 MP 的 0x800。CB6 的另外两条引用分别精确匹配 C0 的 0x820 和 C1 的 0x860，未见其余引用。保留共享 CB6 和有 7 条二级链接的 CB126。
- 在没有直接或嵌套引用的集合中，CB123、CB122、CB121 的 SCTLR.M 全为 1，因此跳过。旧检查达到三个候选的上限，返回 `refs=-246`。这不表示其余候选也已启用。不要倒序再试下一组三个。
- `MPPT complete=1 tables=3 leaves=4 reads=1536 active=0`。单页映射只通过未启用状态的核验。没有向硬件提交命令，不能据此认定有 DMA 权限。

## 一次筛选剩余候选

`gaokun-usb-pool=1` 只允许和 `gaokun-cover=2 gaokun-usb-audit=1` 及完整路由检查同时使用。参考 [Linux 的递增分配顺序](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu.h#L466-L478)。保留固件配置，不套用 Linux 重置后的空闲位图。

1. 确认源槽、两个 USB-C 共用者和二级链接数仍与 #7499 相符。若不同，返回 -253。仅筛选 CB16–120，排除直接或间接被引用的项。按编号优先检查 TYPE=1，再检查 CBAR 全零项。其他属性不进入候选。
2. `MPPOOL` 分类总数应为 105。-251 表示没有符合策略的候选。每个非空区段先存 `MPBAND`。若 EL2 复位，检查点只能定位区段，不能由此认定某一编号触发复位。
3. `MPRESULT` 汇总已启用、全零不可判定和故障状态。遇到首个可观察且重复检查稳定的候选即停。-252 表示通过筛选的条目全部检查完，仍未发现稳定候选。访问无效、路由变化则提前退出。不会切换流、写入 SMMU 或启动 USB。
4. 只在同一次记录完整、`selected` 与 MPBANK 相符、`claimed=0`、`attached=0` 时报告观察到候选。即使成功也仍需确认平台分配权限、ASID、故障处理和独立资源归属。

## #7393 实机结果

[D39 #7393](../../evidence/d39.json) 使用 `21f69417`。日志 SHA-256 为 `4b6d08f85eaaef40e9be990e204594438387096e2293429e351e06dbe546a77c`，106 条记录至 75.751 秒，无丢失、CRC 错误或 panic。52.391 秒首次采到 Finder 和 Dock，A690 桌面渲染通过。14 次主控状态采样均为停机。

- 38.422 秒，槽 8 唯一精确匹配 SID 0x800，掩码为零。51 个有效槽中，3 个槽直接引用 CB6。CB126 有 7 个嵌套引用。共享 CB6 不能原地改写，不能仅凭引用数推断另外两个设备。
- 98 个候选编号无直接或嵌套引用，最高为 123。旧版因 CB6 引用数不为 1 在读取候选前返回 `refs=-244`。本次没有 MPBANK，未判断 CB123 是否启用、正常或可分配。
- 38.423 秒，1 页未启用的 16 KiB 映射通过核验。3 页表、4 叶项、1,536 个描述符，`active=0 attached=0`。没有测试命令或 USB 输入。-237 仍表示原路由的第二级转换开启。

`119d0d2f` 分别审核源槽、原上下文与新候选。依据 [SC8280XP 设备树](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/arch/arm64/boot/dts/qcom/sc8280xp.dtsi#L4082-L4227) 复核另外两路的 SID 0x820 和 0x860。只允许在隔离模式读取，无流表写入或上下文接管。若仅记录到 MPLOOK 后重启，停止进一步探测该编号，不能推断其可用。

## Ubuntu p12 实机对照

[本次采集](../../evidence/d39.json) 的 `mp_linux` 来自 p12 的 sysfs、设备树、内核配置、启动日志和 USB debugfs，未读写 /dev/mem，未读取任何键盘输入内容。

- EL2、Linux 7.4.0-rc7-gaokun3-1、4 KiB CPU 页。MP 独占 IOMMU 组 9，类型 DMA，默认翻译和严格失效，未启用 IOMMU debugfs。流为 0x800，掩码为零。设备树从 MP 到根都未声明 dma-coherent。页表遍历的一致性与 USB 传输的一致性分开判断。
- 鉴别驱动的地址宽度时，[命令环和事件环](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/usb/host/xhci-debugfs.c#L166-L188) 的入队和出队 DMA 地址均使用 36 位。DCBAAP、ERSTBA 和 ERDP 的高字非零。控制器支持高设备地址，不能推断相同数值的 XNU 物理页可达。参见 [Linux DMA 地址说明](https://docs.kernel.org/core-api/dma-api-howto.html#cpu-and-dma-addresses)。
- GIC INTID 165 为电平中断，Linux IRQ 251 的两次计数为 4908 和 5441，不能由此计算帧率。华为 12d1:10b8 在 MP 端口 3，12 Mbps。接口 2 的 0x81、接口 0 的 0x83 均为 64 B、1 ms，分别绑定 hid-multitouch 与 hid-generic。
- [Linux 的 preserved boot mappings 计数](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu.c#L2075-L2113) 在本机为 0，仅统计 IORT RMR。这不能证明固件未使用上下文。[Linux 初始化](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu.c#L1658-L1717) 会重置共享控制器并重设路由，本项目没有复刻该全局操作。

## 隔离检查

[GaokunMpCheck](native/GaokunMpCheck.cpp) 只允许在 `gaokun-cover=2` 下启用 `gaokun-usb-audit=1`。保留 HCRST 后停机和 -237 的保护。仅经只读映射查流表、GR1 属性和筛选后候选的 SCTLR/FSR。没有对 SMMU 编程，没有读取固件页表，访问受保护寄存器仍可能引起复位。

| 记录 | 解释 |
| --- | --- |
| MPDOMAIN、MPSTREAM | 仅接受 #7290 的 212 个槽、127 个上下文及活动 CB6 → CB126 路径。核对目标是否 exact=1、mask=0。cb6refs 是原上下文的引用数。 |
| MPPEER | matches=1 表示匹配 MP 的选择器唯一。c0、c1 只统计精确匹配的其他 USB 流。other 保留未归属和带掩码的引用。 |
| MPREF、MPLOOK、MPSKIP、MPBANK | 排除 0–15、126、存在直接或嵌套引用及 TYPE=3 的候选。未开 pool 时按编号从高到低最多读三个，首个可读、关闭、稳定且无可见故障的候选即结束。读取失败或路由变化即停止。claimed=0，不能据此认定已取得硬件所有权。 |
| MPPT | 复用 ArmSmmu4K。仅映射一个 XNU 专用的 16 KiB WC 页。独立页存储三层 4 KiB 页表。首叶为只读命令环、其余三叶可读写，全部不可执行。期望 complete=1、tables=3、leaves=4、reads=1536、active=0。 |
| MPPLAN | refs=0、tables=0 仅表示两项前置检查通过，attached=0。页表不生效，检查后释放两页。不会发 USB 命令、启动 AppleUSBXHCI 或触发接口枚举。 |

refs=-240 至 -243 表示路径不符、寄存器不可读、状态变化或链接异常。新版 -244 表示匹配或源路由检查不通过，-245 表示无候选，-246 表示候选不可确认。tables=-247 至 -250 分别表示分配、建表、绑定或核验失败。下次必须先确认可用映射及独立所有权，不能将检查成功作为写入授权。

## #7290 实机结果

[D39 #7290](../../evidence/d39.json) 来自 p5 的唯一启动项 `83fbf0ef`。日志 SHA-256 为 `1b5d4465c2956542e70423d8edf3695892354c85d91f6cea03ac2746c0f8be3b`，103 条记录至 73.554 秒，无缺失、CRC 错误或 panic。41.679 秒首次观测到 Finder 和 Dock。七核在线，A690 离屏校验和持续桌面渲染均通过，用户提交 728 次、提交错误 0、完成拷屏 514 次。

30.205 秒磁吸盖在 `stage=-5 rc=-237` 主动停下。没有申请测试环、敲门铃或启动 AppleUSBXHCI，接口 2 未枚举。无需重跑这一版本。

| 核对项 | #7290 结果 | 可以确认的事实 |
|---|---|---|
| 流匹配 | SID 0x800 唯一命中槽 8 → CB6 | 匹配掩码和是否有其他流共用 CB6 尚未核验 |
| 第一级 | TYPE=3，M=0，指向 CB126 | 启用了嵌套配置，第一级不执行地址翻译 |
| 第二级 | TYPE=0，标识匹配，两级 VA64=1，CB126.M=1 | 第二级执行地址翻译。映射覆盖范围和读写权限未知 |
| 故障 | 两级 FSR=0x400，GFSR=0，SS=0 | 采样时无故障或暂停，CFCFG=1 只描述故障策略。没有产生测试 DMA |
| 地址 | AWIDTH=64，AC64=1，lowBase=0 | 控制器能表达高地址。没有可直接复用的低地址页或等址映射证明 |
| 翻译查询 | ID0=0x7c017ed4，ATOSNS=1 | 不能使用 SMMUv2 的标准寄存器翻译查询 |

[Arm IHI 0062D.c 第 49 页](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb#page=49) 说明第一级关闭且第二级开启时仍要查第二级翻译表。[第 126 页](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb#page=126) 和 [Gaokun Linux 的能力判断](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu.c#L1779-L1786) 说明为何不能尝试 ATOS。#7290 没有证明之前的重启由 CB126 引起，也不能用本次结果为 #7010 的地址背书。

### 下一步与已排除路径

- 保持 `-237` 检查。先确认设备地址来源，不能直接把 XNU 的物理页地址写进环。当前内核未实现对活动第二级的 DMA 映射。需要平台提供可核验的映射，或经单独审计取得 USB 专属 DMA 域。第一个验收目标只是一页归 XNU 所有的 WC 内存和一条有界 No-Op。USB 传输、中断和键盘验收仍在其后。
- [Gaokun Linux 控制器接管](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu.c#L1146-L1210) 会安装新的 DMA 域和流路由。p12 的组号、设备地址或上下文编号不能直接用于 XNU。[EL2 设备树覆盖](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/arch/arm64/boot/dts/qcom/sc8280xp-el2.dtso) 改的是 PCIe SMMUv3。MP 连接独立的 APPS MMU-500。
- [高通 Linux 的绕行兼容处理](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c#L819-L853) 在特定条件下选最后一个上下文。#7290 的最后一个上下文恰为在用的 CB126。不能复用它、跳过验证、假定 CB125 空闲，或照搬全内存恒等映射。还需排除保留 CB15，并核对包含嵌套引用在内的域所有权。现有 XNU 路径保持 APPS SMMU 只读。
- `tools/journal.py` 单独报告第二级是否开启、故障掩码、是否在 DMA 前停止及 ATOS 能力。不要根据 `gate_passed=false` 单独判断命令执行失败。

## #7194 实机与下一轮

[实机 D39 #7194](../../evidence/d39.json) 使用 `bf9b5055`。至 67.578 秒共 96 条，零丢失、零 CRC 错误、零 panic。44.253 秒采到 Finder 和 Dock。A690 桌面渲染通过，505 次用户提交、390 次完成拷屏。30.367 秒 `MPGATE.rc=-232`，驱动按设计停止。此次没有 MPTEST、主控接管或 HID 枚举，无法据此判定空命令失败。

[Arm IHI 0062D.c 第 247 页](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb#page=247) 说明 TYPE=3 用 CBAR[15:8] 指向第二级。目标必须为 TYPE=0，VMID 必须匹配。[第 49 页](https://documentation-service.arm.com/static/5f900d34f86e16515cdc08fb#page=49) 将两级转换的启用状态分开定义。#7194 只确认第一级 M=0。ID1.NUMS2CB=0 代表没有专用的第二级上下文，通用上下文仍能承担第二级。

[新检查](native/GaokunMpCheck.cpp) 以 `gaokun-usb-s2=1` 独立启用。仅对已核对的 SID 0x800、槽 8 和 CB6 的 TYPE=3 路径，沿实机链接只读检查第二级。禁止访问 CB15、越界、回指、不匹配的上下文，拒绝不支持的 VMID 模式，不记录标签值或地址。保留第一级检查点。只读仍有触发 EL2 复位的风险。

| 记录 | 判据与后续 |
|---|---|
| `MPS2LINK`、`MPS2ATTR` | 检查目标、布局、TYPE 和标签是否匹配。-234 为链接或平台检查不通过，-235 为属性或匹配异常。 |
| `MPS2` | -236 为无法可靠读回，-237 为转换开启或有故障，-238 为不满足本次保守的双 VA64 限制。任何一项不通过都不会申请测试环。不会读页表或重写流表。 |
| `MPTEST`、`MPSTOP`、`MPS2POST` | 两级转换均关闭且状态稳定时，模式 1 才能发一次 No-Op。要求类型 33、成功码 1、命令指针匹配、停机复位及两级无故障，之后才尝试 Apple 接管。此历史版本的模式 2 不发命令。 |
| `MPS2LIVE` | 若 Apple 接管后 panic，使用已有线程的缓存快照核对第二级故障，异常路径不访问寄存器。 |

## 共享白板 §3b 复核

- [Pipa 的当前源码](https://github.com/DevEslam1/UniXNU-pipa-macos27/blob/e0a4a456327e6bd4473e31fad5fede8803637b80/package/PipaUsbHost.cpp#L380-L405) 接受已有的第一级关闭、第二级直通配置时要求 TYPE=1，不能证明本机 TYPE=3 已直通。高位上下文重绑需要独立审计。Linux 在 p12 的权限不能直接推定为 XNU 的权限。
- [Pipa 的传输目标脚本](https://github.com/DevEslam1/UniXNU-pipa-macos27/blob/e0a4a456327e6bd4473e31fad5fede8803637b80/scripts/patch-xhci-single-ir.py) 的 11 处原指令在 `bf9b5055` 和 `83fbf0ef` 中按符号边界逐项匹配。普通请求 prepare 6 处、addTD 1 处、稀疏请求 1 处、等时请求 3 处。本轮未改指令。它们作用于传输阶段，不会解除 -232。
- [一加 #378](https://github.com/yzddmr6/onepluspad-2pro-macos/issues/378) 的中断上下文问题在本机也有静态依据。槽 361 的 `filterOccurred` 于 0xfffffff00b45fa60 调用 `ml_at_interrupt_context`，非中断线程会跳过虚函数 `signalInterrupt`。该方法在 IOFilterInterruptEventSource 虚表 +600 字节，目标 0xfffffff00c10ba40。若空命令通过而 IMAN1 挂起、ERDP1 不前进，优先对照 [TB710FU #3](https://github.com/limingerf/UniXNU-tb710fu/pull/3) 的硬中断转发，保留来源 0 的清源顺序。不能直接移植外板 GIC 地址。
- 本机镜像没有 `dma-noncoherent` 字符串。槽 336 已核对为 `getDMACommand`。若控制传输开始后出现陈旧数据，再按实际调用检查 IODMACommand 对调用者缓冲的缓存管理。#6646、#6738、#7094、#7194 均记录 `HIDRM_PolicyEnabled = No(0)`，未证明锁屏策略拦截输入，不放宽系统策略。
- [X13s 的 PureDarwin #187](https://github.com/PureDarwin/PureDarwin/pull/187) 采用 RavynXHCIPort。可参考电平中断确认顺序与热插拔。该项目未提供本机 CB6 的配置证明。

## #7094 实机结果与 CB6 检查

[D39 #7094](../../evidence/d39.json) 使用 `36af41bd`。日志至 79.670 秒，100 条记录，零丢失、零 CRC 错误、零 panic。40.493 秒采到 Finder 和 Dock。A690 离屏自检与持续桌面渲染均通过，记录 758 次用户提交、466 次完成拷屏。最后几次 GPU 环采样忙，不能据此声称最后所有命令都已退休。触屏有输入，磁吸盖未枚举。

30.239 秒检查返回 `-215`，此时尚未给 USB 主控安装测试环、发空命令或启动 AppleUSBXHCI。SID 0x800 在 212 个槽中仅命中槽 8，S2CR.TYPE=0，CB=6，SCTLR.M=0，FSR=0x400，GFSR=0。原 `MPCB.stall=1` 为故障处理策略 CFCFG，实际是否暂停看 FSR.SS 位 30。FSR 的 0x400 属于格式位。固件 ERDP 高位非零，DWC3 AWIDTH=64，AC64=1，XNU 的 lowBase=0。均不能作为全地址空间可用的证明。

[高通 Linux 的直通处理](https://github.com/gaokun3-dev/linux/blob/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c#L831-L850) 可将流指向关闭第一级转换、第二级直通的上下文。仅凭 TYPE=0 与 M=0 无法判别第二级。#7094 没有读取 CBAR，不能认定直通已经成立。新内核不复制 Linux 对 SMMU 的探测写入。

- 在 #7094 参数上只加 `gaokun-usb-cb=1`。核对 ID0/1/2、动态匹配、槽 8 与 CB6。只有与实机证据一致时才从 [GR1.CBAR](https://github.com/torvalds/linux/blob/master/drivers/iommu/arm/arm-smmu/arm-smmu.h#L122-L139) 读取该路由的属性。4 KiB 步长下偏移为 0x1018。保留原检查点；若仅记录到 MPCB 就复位，不继续测试未经核验的路由。
- 需要 `MPCBA valid=1 type=1 stalled=0 eligible=1` 且 SCTLR.M=0、FSR 无故障。实际分配前、提交前、停止后复核寄存器。空命令只发一次，`MPCBPOST stable=1 fault=0`、完成指针、成功码和停机复位须同时通过。若 Apple 接管后 panic，`MPCBLIVE` 与 MPBOOT 是同一份缓存样本，异常路径无 MMIO。没有开启新开关时对 CB6 仍返回 -215。
- 若 `MPGATE.rc=0`，还要核实 `cover stage=5`、端口 3 复位、命令和设备门铃、IRQ、接口 2 与键盘和指针的实际输入。若在 No-Op 阶段返回 -226，先检查微帧变化和上下文故障位，不能归咎于 Apple HID。
- 比较版本均保留 #5331 回退。检查不写 SMMU、不读私有页表、不更改中断超时或分区策略。

## #7010 实机结果

[实机记录](../../evidence/d39.json) 来自 D39 `317b234e`。完整记录 84 条，校验通过。34.968 秒 AppleUSBXHCI 返回启动成功，36.846 秒 CPU6 在进程退出清理映射时因禁止抢占净耗时 8.386 ms 超过 5 ms 触发 panic。八个返回地址已按本次内核的 LR−4 解析。最后一个周期帧采样在 34.892 秒，不能由它计算启动主控后的内存带宽。

`MPBUF orig=3 opts=403 seen=ff wcMask=ff other=0 hi=ff unk=0` 确认八个目标寄存器首次指向的页面都有 WC 属性，地址均高于 4 GiB。到 panic 时仅观察到一次命令门铃，零端口 3 复位、设备门铃和 IRQ。MPBOOT 快照早于 panic 1198 ms，RUN=1、HCH=0、CRR=1、GFSR=0。全局故障为零无法排除上下文故障。没有证明重启由高地址、SMMU 或 pmap 本身引起。

暂不切 `gaokun-usb-32bit=1`。[GaokunEntry](package/GaokunEntry.cpp) 的 `low=0` 说明 `vm_first_phys >= 0xff000000`。即使按最小起点计算，到 4 GiB 也仅剩 16 MiB。XNU 12377 的 `osfmk/arm/pmap/pmap.c` 和 `arm64/arm_vm_init.c` 分别以 gPhysBase 和 topOfKernelData 确定起点及初始分配位置。内核映像已远超 16 MiB。ARM64 的 `osfmk/vm/vm_page.h` 也没有 x86 的低页队列。不能靠改变 AC64 给当前内存布局增加低页。新内核遇到此组合以 -208 停止，保持固件保留区不变。

## 可选 MP 启动检查

[GaokunMpCheck.cpp](native/GaokunMpCheck.cpp) 和 [日志解码器](../../tools/journal.py) 用 `gaokun-usb-check=1` 独立控制，不改关中断或抢占阈值。需要 `gaokun-usb-gfsr=1`。两个模式都只读 APPS SMMU，访问本身仍有 EL2 复位风险。不得改流表、清故障或解引用固件 DMA 地址。

1. 检查复位前 `MPFW` 与复位后 `MPAUDIT`。只记录固件指针非零及高位掩码、DWC3 总线地址宽度和状态。CRCR 读零不说明地址低。
2. `MPID` 和 `MPPATH` 只读 GR0 标识、匹配及 SID 0x800 路由。位宽、寄存器页数和掩码按照 [Linux arm-smmu.c](https://github.com/torvalds/linux/blob/master/drivers/iommu/arm/arm-smmu/arm-smmu.c#L1681-L1735) 和 [Gaokun Linux arm-smmu.h](https://github.com/gaokun3-dev/linux/blob/linux-7.4.y-gaokun-android/drivers/iommu/arm/arm-smmu/arm-smmu.h)。默认对单一转换路由只读该上下文 SCTLR 和 FSR 并停止。仅显式开启 CB6 检查才核实第二级属性。未匹配流按 USFCFG 判读。本节记录的旧版本和未开启单页核验的模式 2 到此结束。
3. 模式 1 要求 WC、可判定的直通路由、无故障、总线地址宽度至少 36 位，并核实 MP 时钟、所有权和寄存器状态。只使用一页 16 KiB 专用 WC 内存、两个 4 KiB scratchpad、单段事件环。关闭中断，提交一次 No-Op，限时 25 ms 检查命令完成事件的类型 33、成功码 1 和原命令指针。端口变化事件不算成功。参照 [DWC3 host.c](https://github.com/gaokun3-dev/linux/blob/linux-7.4.y-gaokun-android/drivers/usb/dwc3/host.c)、[core.h](https://github.com/gaokun3-dev/linux/blob/linux-7.4.y-gaokun-android/drivers/usb/dwc3/core.h)、[xhci.h](https://github.com/gaokun3-dev/linux/blob/linux-7.4.y-gaokun-android/drivers/usb/host/xhci.h) 和 [Linux xhci-mem.c](https://github.com/torvalds/linux/blob/master/drivers/usb/host/xhci-mem.c#L2191-L2209)。
4. `MPTEST` 记录完成码和微帧计数变化，`MPSTOP` 的 sts、crcr、gsts 取自停机前。停止、HCRST 及所有环清空通过后才释放专用页。停机无法确认时保留页，禁止 Apple 接管。只有 `mp_qualification.gate_passed=true` 且交接前复查通过才会尝试 Apple 驱动。键盘与指针仍须实测。

| 返回码 | 含义 |
|---|---|
| -209 | 选项冲突 |
| -210…-214 | 映射、路由几何、匹配或上下文检查失败 |
| -215、-216、-217 | 转换路由、故障路由、全局状态或地址宽度不合格 |
| -218…-221 | MP 时钟、能力、页或交接检查不通过 |
| -222、-223、-224 | 环寄存器回读失败、主控未运行、运行中异常 |
| -225、-226 | 完成事件不匹配、超时或事件段耗尽 |
| -227、-228、-229 | 未确认停机、状态异常、Apple 交接前复查失败 |
| -230、-231 | 与 #7094 的路由或几何不符、上下文已开启转换或存在故障 |
| -232、-233 | CBAR 无效或不是第二级直通、交接前路由变化 |

若门铃后无完成且微帧计数不动，核对 UTMI/PIPE 及主控时钟。计数推进但完成缺失时，结合路由、总线错误与地址宽度排查。空命令成功而 Apple 启动仍失败，改查 Apple 与受控环的配置差异及 IRQ 投递。

## #6929 实机结果和下一次判据

[实机 #6929](../../evidence/d39.json) 的 D39 `cbaea463` 在 30.008 秒返回主控启动成功，30.684 秒在 `sched_clutch_thread_update_scan+0xfc` 恢复中断时触发 507 µs 超时。共 81 条记录，无丢失或 CRC 错误。最后的画面计时早于主控启动，无法由本次日志计算启动后的带宽。

崩溃前 5 ms，主控 RUN=1、HCH=0、HSE=0，命令环 CRR=1，IMAN0=2，端口 3 有连接，GFSR=0。到 panic 时，`MPIO.rings=high=0x1f`，命令门铃 1 次，端口 3 复位、设备门铃和中断派发均为 0。不能断言芯片不支持 64 位地址或发生 SMMU 故障。关键发现是 `MPDMA.n=0`，之前给槽 335 设置的 WC 没有覆盖这些环。

[26C5035r ABI 核验](../../tools/cover_abi.py) 在原始控制器及生成的内核上检查以下分配链。

| 路径 | 证据 |
|---|---|
| `AppleUSBHostController::init` | `0xfffffff00b248790` 将 0x3 或 0x703 写入实例 +0x5ac。AppleUSBXHCI::init 在 +0x5b4 设置 USBX 标签。 |
| `AppleUSBXHCI::start` | +0x1aec、+0x2208、+0x23e0 三处直接分配。分配选项均取自 +0x5ac。 |
| `AppleUSBXHCIInterrupter::initWithParameters` | +0xe0 申请事件段表，+0x138 申请 16 KiB 的事件环。 |
| `AppleUSBXHCICommandRing::initWithParameters` | +0xec 读取控制器选项并保存在环对象 +0x18，+0x198 申请 4096 字节命令环。 |
| 六处共同分配函数 | 经 `0xfffffff00b498e6c` 转至 `AppleUSBHostDMABufferMemoryDescriptor::inTaskWithOptions`。另一路 `createIOBuffer` 使用 +0x5b0。 |

[磁吸盖主控](native/GaokunCover.cpp) 在 init 成功、attach 前验证对象布局、USBX 标签和初值。仅为启用 WC 的 MP 实例把环分配选项改为 0x403，保留双向传输。校验不符以 `stage=-2 rc=-207` 停止。未改 Apple 原始代码、系统虚表、XNU 超时或 APPS SMMU。依据当前 XNU 的 `IOKit/IOMapTypes.h`、`IOBufferMemoryDescriptor.cpp`、`IOMemoryDescriptor.cpp` 和 `arm/memory_types.h` 核对缓存属性。

- 首轮只改变实际环分配的缓存策略，沿用 #6929 的参数，默认地址宽度。新启动号应大于 6929。
- `MPBUF` 中 `orig` 和 `opts` 为分配选项。位 0、1 分别为 CRCR 和 DCBAAP，2–4 为三路 ERSTBA，5–7 为三路 ERDP。按寄存器第一次非零写入所指页记录 `seen`、`wcMask`、`other`、`hi`、`unk`。只读 CPU 页属性，不解引用 DMA 指针，不记物理地址。存在 IOMapper 或超出总线地址范围时标记未知。只覆盖观察到的首个页，不代表全部传输已验证。
- 完整主控期望 `opts=403 seen=ff wcMask=ff other=0 unk=0`。若没有这些证据，不能以菜单开关或 `MPDMA.wc=1` 认定环页已通过。再检查是否出现 IRQ、端口复位、设备门铃与接口 2 的输入报告。
- 历史的 `gaokun-usb-32bit=1` 比较还要求可用的低地址内存。#7010 未满足。该开关只对 MP 驱动读取的 HCCPARAMS1 限制 AC64，不写硬件能力寄存器。检查 `ac32=1 hi=0` 和 `MPIO.high=0`，不能只凭槽 335 的 `lowOK` 下结论。

## 为什么引导菜单能用键盘

本地 UniXNU 的 `package/UniXNUPkg/Library/UniXNULib/Menu.c:166–205` 调用固件的 `ConIn->WaitForKey` 和 `ReadKeyStroke`。DarwinBoot 的 `DarwinBootPkg/Driver/DarwinBoot.c:1418` 调用 `ExitBootServices` 后，[UEFI §4.3](https://uefi.org/sites/default/files/resources/UEFI_Spec_2_9_A_final_Aug29.pdf#page=173) 不再保证 ConIn 可用。固件能够读键，不能证明 XNU 已设置好自己的 DMA 环、中断，或接口 2 已收到键盘和触控板输入。不能沿用已释放的固件内存或把旧命令环指针当成仍可用的设备。

## #6822 隔离结果与 #6738 对照

`gaokun-cover=2` 在 32.784 s 到达 `stage=4 host=0`。截至 93.501 s 共 28 次采样，均为 RUN=0、HCH=1、CRR=0、PORTSC3=0x206e1、GFSR=0、MPDMA.n=0。连接位已置位，未启动 AppleUSBXHCI，无 HID 输入符合预期。从首个隔离后周期采样到最后新增 625 次拷屏。采样最大刷新 9.919 ms、拷贝 18.285 ms，未复现 #6646 的数百毫秒耗时。下一步聚焦启动主控后新增的工作，尚未证实 DMA、带宽或中断中的哪一项触发故障。

用户观察到锁屏仅背景闪黑，前景可见。整屏填黑、拒帧、格式错误均为零。壁纸进程组有两次 GPU 拒绝，不能确认与闪黑的因果关系。保留原配置，显示另案处理。

[实机 #6738](../../evidence/d39.json) 的 WC 模式在 30.784 s 和 30.786 s 获得两份快照。两次都显示 `cmd=0 sts=0x11 crcr=0 iman=0 port=0x206e1`，连接位为 1，主控停机，HSE=0。两次只读采样均有效，`GFSR=0`，不能凭 `GFSYNR1=0x7454` 判定故障来源。WC 请求开启，两次分配计数均为 0。最后一份周期数据在 30.708 s，早于主控启动，无法判断启动后速度。

31.181 s，Mach 定时器通过 IPC 唤醒等待线程。在 `osfmk/kern/waitq.c:1642–1652`，`waitq_resume_identified_thread+0x80` 恢复中断时触发 527 µs 超时，阈值为 500 µs。三个向量已注册并启用，IRQ、派发和回调执行中计数均为 0。没有这 395 ms 内的运行态读数，无法断言主控一直停机或 WC 成功或失败。未调整任何超时、抢占或页表选项。

## 主控模式后续验收

仅在切回 `gaokun-cover=1` 后测试键盘打字、触控板移动、点击和双指滚动。

- [启动顺序](native/GaokunSession.cpp) 从 Data、WindowServer、loginwindow 和首帧就绪开始，在 Finder 和 Dock 启动前即可发起磁吸盖匹配。主动模式仅读取 MP 状态并启动内部主控。关闭磁吸盖时保持原三路被动采集。只读记录保留 `released` 含义，不能用它判定最终是否枚举。
- [HID 桥](native/GaokunBoardHid.cpp) 采用 [sheng macOS 描述符](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/package/KeyboardCover.cpp#L16-L30) 和 [Wn8030 的指针算法](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/package/Wn8030.c#L265-L318)。保留华为接口 2 的 USB 端点 0x81。键盘转报告 5，触控板转相对鼠标报告 26。支持机械按下和双指滚动路径，尚未验收原生手势。去除 iPadOS 的 Keyboard Power 持续按下。配置失败会记录非零 `PAD.fail` 位图，仍尝试读取基本键盘。
- [主控](native/GaokunCover.cpp) 将 IRQ 165 固定交给 IM0，单独轮询 IM1/2，参考 [R35 的 IMAN 处理](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/GaokunUsbXhci.cpp#L828-L911)。`COVER.stage=5` 表示主控 start 成功。进一步看启动时的 `startPort` 快照、`hits`、`sec`，`PAD.seen` 与 `HID.ifs` 位 2 表示接口 2 进入匹配或绑定，`kb` 是已送出的键盘报告数，`PAD.raw` 是触控板包数，`HID.pad` 是指针输出数，`wheel` 和 `click` 是滚动与按键变化次数。无按键内容、密码、触点坐标或原始包日志。进程存在和报告计数都不能证明用户已解锁。
- 若磁吸盖不可用，后续可独立采用 macOS 辅助功能键盘。[一加的登录代理](https://github.com/yzddmr6/onepluspad-2pro-macos/blob/eb01b55f4b/userland/osk/org.erhai.osk.plist) 覆盖 LoginWindow 和 Aqua 会话。此轮未安装代理或更改 Data 偏好。

## #6646 与 #6555 的共同现象

两次记录都来自同一份 [GK3LOG 摘要](../../evidence/d39.json) 和旧内核 `ad73407b`。#6646 有 92 条完整记录，末次 58.285 s，未记录 panic 或 Finder。#6555 有 91 条记录，94.268 s 才首次采到 Finder。两次均无 USB 中断、HID 绑定或操作成功的证据。离屏 PM4 校验通过，持续桌面验收未通过。

| #6646 采样 | 刷缓存 | 旋转拷屏 | PMAP 单页批次峰值 |
| --- | ---: | ---: | ---: |
| 30.100 s，启动前 | 5.437 ms | 10.221 ms | 677 ticks，28.2 µs |
| 32.106 s，启动后 | 274.245 ms | 663.273 ms | 40,832 ticks，1.701 ms |
| 58.285 s，末次 | 283.171 ms | 621.261 ms | 77,080 ticks，3.212 ms |

30.106 s 七路供电完成，30.120 s 四路 PHY 就绪，30.173 s 发出 HCRST，30.175 s 主控启动成功。首次前后样本中最近一次刷新与拷屏分别慢 50.4 倍、64.9 倍。相同帧号的重复采样不能算作新帧。26.490–30.100 s 的 31 次提交平均发布用时 3.389 ms，32.106–58.285 s 的 4 次平均 676.47 ms。相应缓存维护量除以累计 CPU 时间为 32.627 和 0.143 GB/s，包含重复范围，不能当作 DDR 硬件带宽。#6555 同口径为 31.868 和 0.134 GB/s。#6646 的 462 ticks 来自 26.490 s。CPU0–5 都留下过长窗口记录，无法证明所有核同时降频。需要对照隔离模式，暂不将前三次历史 panic 归为同一根因。

## MP 寄存器和供电审查

| 路径 | 核对结果和保留边界 |
| --- | --- |
| [DRV2](../../gpu/native/GaokunRsc.cpp) | #6646 显示 RSC 2.4，两个槽空闲。[租约选择](native/GaokunCold.cpp) 按序取首个空闲槽，符合 TCS0 条件。GPU 冷启动的 9 条请求已完成。复用活动槽会改写命令暂存字，不会在代码中撤销先前的 BCM 请求。 |
| [同板 VRM 序列](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/GaokunUsbXhci.cpp#L1349-L1435) | 七个 slave 4 资源按 +0、+8、+4 写入电压、模式 7、启用 1。ldod10/ldoc8/ldod2 为 912/1800/3072 mV，ldob1/ldod8/ldoc1/ldod7 为 912/912/1800/3072 mV。新检查拒绝三字范围相互重叠或触及 MC0、SH0、ACV 等保留地址。 |
| [活动请求](https://github.com/torvalds/linux/blob/master/drivers/soc/qcom/rpmh-rsc.c) | 检查两槽空闲，暂开所选 IRQ 位，清本槽事件，编程 3 条命令与 WAIT/ENABLE 掩码 7，发出 AMC，确认新 IRQ 及逐条 ISSUED/COMPL，清触发、使能、等待和本槽 IRQ，恢复 IRQ 掩码。新检查拒绝旧等待位，复核 21 条完成和最终空闲。失败可能留下部分投票。未取得实际 DDR/BCM 频率。 |
| [GCC](https://github.com/torvalds/linux/blob/master/drivers/clk/qcom/gcc-sc8280xp.c) | [板级初始化](native/GaokunCoverPhy.cpp) 在固件已停机、OS 持有时脉冲 0xab000，开启 0xab010/18/1c/84/88 和 0x8c044–50 九个分支，0xab060/68 只改低两位。共享 NoC 0x5d000/1c/20/24 只读。 |
| [QSCRATCH 与 PHY](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/GaokunUsbXhci.cpp#L1821-L2010) | QSCRATCH +8 依序切位 8、0/3、9、8、24。不复制未接管的唤醒中断 W1C，也不改 PORTSC。GCTL、四路 GUSB2PHYCFG 和两路 GUSB3PIPECTL 保持复位。逐路脉冲 0x12008–14 并核对 0x088e7000–0x088ea000 四组 [SNPS](https://github.com/torvalds/linux/blob/master/drivers/phy/qualcomm/phy-qcom-snps-femto-v2.c) 的覆盖、POR、PLL、参考时钟、VBUS、参数 63/c7/17/03、SUSPEND、SIDDQ 与释放顺序。 |
| DWC3 运行前 | 对照 R35 释放 PHY 和 GCTL，恢复总线、阈值和定时。新 `busDiff` 位 0–6 按顺序核对 c100、c104、c108、c10c、c12c、c11c、c630。c60c 仅改位 16。复核旧主控所有权，HCRST 后检查停机和旧环清空。未向 APPS SMMU 写入或更改 SID。 |

[Linux DT](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/qcom/sc8280xp.dtsi) 的 MP 节点指向 SID 0x800、GIC SPI 133（INTID 165），包含 usb-ddr 与 apps-usb 两条互联路径。两个节点都未声明 dma-coherent，[Linux 的判定](https://github.com/torvalds/linux/blob/master/drivers/of/address.c) 还检查 DMA 父节点和平台默认值。WC 只验证由该分配器返回的内存，不足以证明所有传输路径或旧故障的原因。

## 新内核观测点

- [ABI 校验](../../tools/cover_abi.py) 核对 AppleUSBXHCI 原始 createIOBuffer 地址 `0xfffffff00b458d18`、槽 335、AppleUSBHostController 引入的 PAC 标识 `0xcbe1`、子类覆盖和原始虚表调用。在 `2f1af431` 上为 179 个主控绑定、306 个原生导入。主控与 nub 都声明唤醒和睡眠预算 1500 mA/口、15000 mW/控制器。它们是 USB 框架预算，不改变实际供电能力。
- `MPDMA` 的 n 为分配次数，wcOK 为逐页验证 WC 通过的次数，lowOK 为可选低地址检查通过的次数，fail/attr 为失败与缓存属性异常次数。失败不回落到普通缓存。32 位路径按 16 KiB 对齐，要求物理连续且整段低于 4 GiB。默认不开。
- `cbaea463` 按 [同板 R35 访问顺序](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/GaokunUsbXhci.cpp#L1067-L1146) 补齐 32 位屏障，保留 Apple 原始调用及其 XNU 超时检查。原始槽 418/420 的地址为 `0xfffffff00b46c760` 和 `0xfffffff00b46c778`，PAC 为 `0xf0a1` 和 `0xcf44`。新主控绑定 177 个，原生导入 304 个。参考项目的 U3 忙等、受保护 SMMU 写入和全局 HID 修改均未移植。
- 接口 2 的 64 字节接收缓冲单独申请一页，沿用 WC 和可选地址上限校验，独立于主控分配计数。看 `MPDMA.rx`，0 未尝试，1 验证通过，2 失败，3 未请求策略。仅验证此接收页和经过槽 335 的缓冲。
- `MPIO.base=1` 表示已通过能力寄存器读取识别 Apple 映射。此后累计记录写入，`rings` 位 0/1 为 CRCR/DCBAAP，位 2–4 为 ERSTBA0–2。`high` 同位表示曾写过高于 4 GiB 的值。`runWr`、`reset3`、`db0`、`dbN` 分别统计置 RUN、端口 3 复位、命令与设备门铃写入。写入不能证明硬件收到数据，base=0 时计数不可用于排除操作。
- 现有 IM1/2 线程激活后，前 256 次扫描中最多采集 9 次只读快照。若 panic，在 `panic_reports[].cover_activation` 看 `MPBOOT.ms`、`sample_age_ms` 和最后一次完整读数。MPDMA、MPIO 取自 panic 时的原子计数，二者时间点不同。尚未调度到次级扫描时无 MPBOOT。异常路径不读寄存器、不等待、不记录输入内容。
- [运行态快照](native/GaokunCover.cpp) 在检查点和约两秒一次的会话记录中采集。查看 `summary.json` 的 `cover_runtime` 与 `performance.json`。按 [xHCI 定义](https://github.com/torvalds/linux/blob/master/drivers/usb/host/xhci.h) 解码 USBCMD.RUN、USBSTS.HCH/HSE、CRCR.CRR、IMAN0 和 PORTSC3.CCS。CRCR 只保留低四控制位和指针非零标志，避免把 DMA 地址写入 EFI。CCS=1 只证明有连接，不能凭它识别 12d1:10b8。
- `gaokun-usb-gfsr=1` 使用只读映射，仅读取 [MMU-500](https://github.com/torvalds/linux/blob/master/drivers/iommu/arm/arm-smmu/arm-smmu.h) 全局 0x48、0x54，不清故障。valid=0 表示无有效读数。全局故障可能早已存在，也不能排除其他上下文的故障。对比启停前后的寄存器变化以及同一采样的 EPSS.state、L3、FRAME.n、flushUs 和 copyUs。[同板 EL2 警告](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/GaokunUsbXhci.cpp#L1798-L1804) 说明访问本身也可能复位。若仅到 stage 4 且没有第一份寄存器快照，优先关闭此读数作对照。

## #6474 进程退出时的抢占超时

[D39 #6474](../../evidence/d39.json) 确认启动行包含 `ml-timeout-interrupt-masked-b=35498667000`。31.661 秒记录主控启动成功，31.795 秒 panic。USB 三个中断向量均已启用，未记录回调，尚无键盘输入验收结果。上轮调整的关中断超时和本次的抢占超时是两个独立检查。

CPU4 的禁止抢占窗口与 panic 起止 tick 完全一致。24 MHz 下总耗时 271,511 ticks，减去中断 15,133 ticks，净耗时 256,378 ticks（10.682 ms），超过 120,000 ticks（5 ms）。按 `cd3b64e2` 实机内核核对，进程退出经 `task_terminate_internal`、`vm_map_terminate`、`vm_map_delete_handle_entry` 进入 `pmap_remove_options_internal`。偏移 `+0x88` 禁抢占，`+0x90` 取独占锁，`+0x19c` 调用范围撤销，`+0x1bc` 解锁，`+0x1c0` 恢复抢占时触发检查。单凭该栈无法区分锁等待、反向映射链扫描、记账或硬件暂停各自的耗时。不能根据控制台最后一条退出日志确定进程名。

[页表分段补丁](patches/xnu/pmap-slice.patch) 沿用 UniXNU `arm64-pmap-remove-batch.patch` 的 128 项上限。开关 `gaokun-pmap-slice=1` 仅作用于普通用户页表的撤销操作。每批至少推进一个逻辑页，在下一页之前检查约 1 ms 预算，复用 XNU 紧急抢占时返回的 `eva` 继续处理。保留原来的页表边界、引用计数、记账、TLB 同步和 5 ms 保护。没有在持锁时主动调度。单页处理和取锁都可能超过预算，仍需真机测量。

下一次查看 `summary.json` 的 `pmap_removal`。计数 `batches` 应增长，`cuts` 只在触发时间预算时增加。各时间字段为累计峰值，除以 24 转为微秒。`toLockTicks` 从调用加锁前计到拿到锁，可能包含调度延迟。`scanTicks` 包含拿锁后到范围撤销完成的耗时，截止于页表释放与解锁之前。`singleTicks` 仅统计处理一项的批次。峰值可能来自不同批次，不可相加。旧日志无这些字段。

## #6393 灰屏重启

[本次日志摘要](../../evidence/d39.json) 对应内核 `cd3b64e2`。上次没有新日志头的复位仍单独保留。本次有 81 条完整记录。30.042 秒采到 WindowServer 和 loginwindow，34.111 秒已拷屏 30 次，34.188 秒主控启动成功。34.670 秒触发 826 µs 关中断超时。没有采到 Finder 或输入报告。

按该内核符号表逐个解析 GK3BT 的五个返回地址。下表使用 ARM64 的 LR 减 4，顺序从内层到外层。

| 调用位置 | 符号和偏移 |
| --- | --- |
| `0xfffffff00bb812f0` | `___ml_trigger_interrupts_disabled_handle+0xd8` |
| `0xfffffff00bb809bc` | `_ml_set_interrupts_enabled_with_debug+0x114` |
| `0xfffffff00b9ab230` | `_sched_clutch_thread_update_scan+0xfc` |
| `0xfffffff00c28e08c` | `_sched_timeshare_maintenance_continue+0xd8` |
| `0xfffffff00bb7f16c` | `_Call_continuation+0x6c` |

在该镜像中，`0xfffffff00b9ab228` 调用 `_lck_ticket_unlock`，随后 `0xfffffff00b9ab230` 调用 `_ml_set_interrupts_enabled`。对应 XNU `osfmk/kern/sched_clutch.c:3761–3783` 的第二段处理器组扫描。19,844 ticks 包含等待锁、扫描队列和解锁。各段耗时未知。检查发生在恢复中断处，尚不能断言某个锁持有者或某个队列占用全部时间。

`GK3CoverIRQ reg=7 en=7 irq=0 inside=0 hits=0 sec=0 unhandled=0` 显示三个向量都已启用，快照没有记录回调。调用栈里没有 AppleUSBXHCI。XNU `IOFilterInterruptEventSource.h` 规定过滤器运行在一级中断上下文，`ml_at_interrupt_context()` 同时检查关中断状态和 CPU 的中断状态指针。轮询线程仅围绕回调关中断仍不能建立真实 IRQ 上下文，也不能防止另一核同时进入 IM0。本次保留驱动原样。后续若出现次级派发，再核实实际过滤器与线程同步。

**历史菜单对照，已撤回。** D30 原菜单含 `ml-timeout-interrupt-masked-b=35498667000`，D31 起打包时被过滤。当前 XNU 的 `interrupt-masked` 默认值为 12,000 ticks。按 `bsd/kern/bsd_init.c:1235` 与 `osfmk/kern/machine.c:1488–1707`，后缀 `-b` 在 BSD 初始化末尾生效，单位为皮秒。24 MHz 下预期为 851,968 ticks，约 35.499 ms，与 `osfmk/arm/arm_init.c` 的 macOS 默认值一致。此设置保留 panic 检查，但放宽全系统后期关中断阈值，可能掩盖较短的延迟。它仅用于判断当前启动阻塞是否来自阈值差异。没有缩短锁等待或扫描耗时。

## D39 中断和显示判读

[D39 #6313](../../evidence/d39.json) 使用旧内核 `21fc65fedf28bccb`。33.678 秒取得 21 个电源应答，33.693 秒完成四路 PHY 唤醒，33.745 秒发出 HCRST，33.749 秒记录主控启动成功。34.460 秒因连续关中断 550 µs 超过 500 µs 触发 panic。返回地址减 4 定位到 `_kern_timeout_try_panic+0x294` 调用 `_panic`。XNU 的报文对应 `INT_MASK_BASE`。旧日志未包含更上层调用栈，无法确认超时发生于轮询、Apple 主控或其他线程。最后一次周期采样是 33.671 秒，早于主控启动。

- 修复版内核 `cd3b64e22684b19f` 保留超时保护。SPI 165 直接派发给已启用的源 0，IMAN0 只作诊断。没有可用次级向量时线程休眠。IM1/2 仅在开中断状态下检查已注册且启用的相应向量，IP 和 IE 均为 1 才派发。GIC 屏蔽写入与回调均在槽位锁外执行。观察 `COVER.spurious`、`fallback`、`unhandled`、`hits` 和 HID 报告增长。
- 若再次 panic，`make logs` 用当次安装内核的 SHA-256 校验本地符号表。`panic_reports` 中 `GK3BT` 对应至多八个返回地址，按 LR 减 4 解析最近符号。缺失符号、尾调用、栈损坏或切到中断栈均可影响结果。`GK3CoverIRQ` 是无锁计数快照，`inside` 的第 0、1、2 位分别表示采样时相应中断回调正在执行，不能单独据此归因。
- D39 关闭两项并行实验。即使沿用 D38 的 `gaokun-parallel-present=1`，也只能并行刷新源缓存。正在扫描的 GOP 始终按顺序写入。此次预期 `PAR.mask=0`、`rot=0/0`。单缓冲仍有撕裂风险。
- `summary.json` 的 `scanout` 复用帧缓冲计数。`blank` 是完成整屏填黑的次数，`bgra`、`half`、`bga` 分别是通过校验的 BGRA、RGhA 和压缩 &BGA。`rejected` 包括所有校验拒绝，`reason` 是最近拒绝原因。`badFmt` 和十六进制字段 `fourcc` 对应走到格式校验的非法格式或平面组合，解码后 fourcc 存为整数。全黑的有效像素帧不会增加 `blank`。
- [拷屏观测](display/GaokunScanout.h) 只读单环提交序号。`gated` 为经过生产者检查的成功拷屏数。`ahead` 为放行时已出现更新提交的帧数，`afterGate` 为放行到拷贝结束间有新提交的帧数，`duringCopy` 仅覆盖像素拷贝窗口。`reuse` 单独计数拷贝期间同一 IOSurface 再次通过呈现校验的次数。全局提交可能写向另一表面，重验也不能证明物理页被改写。未添加 GPU 锁、额外刷缓存或像素采集。
- `wallpaper` 汇总 Wallpaper、IdleScreen、ScreenSaver、Aerial 名称前缀的进程数、显式 exit() 次数、其中非零退出数和原生 GPU 插件打开遭桌面身份检查拒绝的次数。信号终止、未调用插件的回退路径及其他名称不在统计内。`first_observed_ms` 是首次采到计数时刻，`performance.json` 提供相邻采样增量。缺项代表未采到，不能当作 0。

## D38 结论与显示方向

[实机 #6129](../../evidence/d38.json) 首次观测到登录进程在 26.759 秒，首个已有拷屏的日志在 30.373 秒，Finder 在 42.362 秒。用户看见锁屏、闪烁、黑屏和撕裂。相较 #5799，平均 CPU 缓存刷新与旋转用时从 13.49 ms 降至 7.36 ms，但 538 次拷屏中 509 次进入等待，峰值 183.48 ms。没有采到 SMMU 故障，不能据此排除图像内容错误。末次栅栏采样未取得，不能推断所有工作都已完成。

从首次观测到 Finder 的 42.362 秒到末次采样的 77.593 秒，共 35.231 秒。硬件时间戳探测未能及时拿到驱动锁的计数增加了 39048 次，显示等待累计增加 19.57 秒，466 次拷屏的缓存刷新与旋转合计增加 2.85 秒。`MEM.MiB` 增加 539610，统计的是所有缓存维护调用中请求处理的字节数，同一片内存可能反复计入。这些计数不能当作物理带宽，也不能把并发耗时直接相加。先明确各 IOSurface 的写入归属和释放时机，再缩减整批缓存维护范围。

#6129 控制台最后写入在 30.373 秒，未匹配壁纸相关进程名。周期采样从 26.759 秒至 77.593 秒一直是 GPU 全局 opens=2、closes=1。现有记录无法判断壁纸扩展有无崩溃或渲染回退。含输入的时段平均每秒拷屏 12.95 次，每次平均等待 28.76 ms，刷新加旋转 5.74 ms。全程 `PROBE.lockBusy=39997`，`MEM.MiB=556305`（543.27 GiB），846 次提交的发布阶段平均 7.25 ms。探测计数包括所有查询方。[启动代码](../../gpu/native/GaokunStart.cpp) 请求 GX 档位 1，[p12 频表](../a690-live.json) 最低档 270 MHz，尚无运行频率采样。

外设与 Wi-Fi 通过后，先加实测频率、负载、TSENS 与撤票，再处理查询锁竞争和按实际写入归属维护缓存。保留非一致性 GPU 的同步要求，关联每个 IOSurface 的最终写入和显示退休，再用同机型 DPU 8.0 的双 VIG 与 VBlank 锁存替代直接写 GOP。保留 60 Hz 作为第一目标，按帧内容完整、无提前复用、无下溢及无异常闪烁验收。当前帧是半浮点，需要验证格式转换和受限的双缓冲目标。仅增加并行线程、换 SPI 或提高软件 vsync 都无法保证消除撕裂。

## 回读与对照

#5799 的启动行含 `ca-triple-buffer=1`，没有记录 QuartzCore 接受该选项的结果。用户反馈体感未明显改善。平均每帧刷新 5.10 ms、旋转 8.39 ms，合计 13.49 ms。有触摸报告的采样段覆盖 20.201 秒，231 次拷贝，平均每次伴随约 22.00 ms 的生产者等待。#5331 同类采样段覆盖 390.409 秒，负载不同。此处不将拷屏频率当作屏幕刷新率。#5799 在最后三次采样中未能读取有效硬件时间戳，但提交计数及拷贝数继续增加，末次实际完成数量未知。

### D38 短测与判读

手动冷启动，进入 Finder 并等 5 秒，在同一列表滚动、拖窗各约 10 秒，查看停手延迟、画面完整性和撕裂。明显发热、花屏或卡住时停止。回 p12 后运行 `make logs HOST=192.168.6.188`，只判读大于 5799 的 D38 新记录。回退使用 `make restore-d37 HOST=192.168.6.188`，目标是 #5331，保留 D36.3 的独立回退入口。

- [工作线程](native/GaokunParallel.cpp) 在桌面和首帧确认后才启动，最多三个辅助线程和一个调用者共享任务。映射引用保留到所有参与者完成。任务池忙、上下文不允许睡眠或开关关闭时走串行路径。
- `gaokun-parallel-present=1` 将缓存刷新切成 512 KiB 段，全部完成后再按源图 16 行一组旋转。写入仍为单缓冲 GOP，未实现 DPU 翻页或 GPU 零拷贝。`gaokun-parallel-cache=1` 仅拆分 4 到 256 MiB 的导入区缓存维护，沿用 A650 每页原始操作及屏障，不跳过缓存同步，不改变 SMMU。
- 预期 `PAR.mask=7`，`flush`、`rot`、`imp` 分别为辅助线程参与的批数和已分发批数。只有分子增长才能证明真正参与。对照 `presentation.active_scanout_us_per_copy`、`active_fence_us_per_copy`、`active_publish_us_per_submit`、`active_sweep_us_per_submit`。不同线程的缓存操作计时可能重叠，不能直接相加推导帧率。
- `PROBE.lockBusy`、`inFlight`、`invalid` 区分锁竞争、全局命令未完成和读取失败。采样无效时保留 `GPU.probeMiss`，不记录虚假的 0/0。`BO.failure` 和 `bytes` 记录分配拒绝码及请求大小。双开适合检查总效果，需要单独归因时只改菜单，保留已验证的输入和 EC 参数。

#5331 记录 7523 份 HID 报告，按下、抬起各 398 次，107 份多触点，峰值两指。用户未能判断缩放手感。EC 读取 158 次，零错误，电源 0→1→0，盖子三次关闭和打开。显示 6145 次拷屏中 6052 次进入等待，峰值 331.317 ms。每帧平均缓存刷新与旋转合计 13.50 ms。含输入的采样段每秒完成 9.22 次拷屏，不能当作面板帧率。另有 72 次 BO 分配失败，首次在 260.237 秒的采样中看到。短测无错误不足以排除长时分配压力。401 个采样中有 24 个温度无效，保持短测。

[实机 #4679](../../evidence/d36.3.json) 在 43.138 秒首次观测到 Finder。窗口服务连续观测 89.973 秒。A690 离屏自检通过，桌面 1142 次用户态提交加 2 次自检全部完成，854 次拷屏，零拒绝，末尾记录了主动重启通知、通知完成和固件复位调用。#4477 和 #4571 同样完成有序 SMP 上线并进入桌面。三份样本不能排除更早发生且不留日志的故障。

三路 xHCI 时钟满足采集条件，主控停机，OS 持有信号置位，DCBAA、ERSTBA、ERDP 有残留。MP 还保留 IMAN=3、ERSTSZ=1。端口 3 采样时有 PP、无 CCS。#4679 未直接测量 SIDDQ 或电源轨。PHY 唤醒依据是[同机型 R35 寄存器序列](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/GaokunUsbXhci.cpp#L1821-L2010)。

## 单项菜单与验收

在 Mac 仓库根目录运行。等平板回到 Ubuntu p12 并确认可以更新后再执行。首次由 D38 切到 D39 使用轮换槽，每次指定完整开关集合。不设置 BootNext，不自动重启。

以下菜单仅供回查。#7290 已测完整模式。当前已装隔离检查，无需重复写入。沿用 D37 #5331 的独立回退包。

```sh
export HOST=192.168.6.188
base='gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1'
# 隔离模式，按 #7499 的实机证据筛选剩余候选，HCRST 后保持停机
# make preflight && make update BOOT_ARGS="$base gaokun-cover=2 gaokun-usb-gfsr=1 gaokun-usb-check=1 gaokun-usb-cb=1 gaokun-usb-s2=1 gaokun-usb-audit=1 gaokun-usb-pool=1" && make verify
# 在 #7194 的选项上增加嵌套上下文检查
# make preflight && make update BOOT_ARGS="$base gaokun-cover=1 gaokun-usb-wc=1 gaokun-usb-gfsr=1 gaokun-usb-check=1 gaokun-usb-cb=1 gaokun-usb-s2=1" && make verify
```

以下步骤仅适用于后续已核验的新方案。新日志须大于 #7607。接好磁吸盖，登录框按一个字母再退格，不提交。试移动指针和点击。进入桌面后再短测双指滚动。模式 1 先核对主控 RUN=1、HCH=0、HSE=0，确认 WC 分配、端口复位、门铃和中断实测。再核对接口 2、键盘与指针输入。若只读检查阶段复位，停止访问 APPS SMMU，保留最后一个检查点。不要关闭检查后继续跑同样的完整主控启动。不要在 #7010 的内存布局上强制 32 位地址。

保持 Ubuntu p12 联网至结束。接好磁吸盖，手动冷启动。每次短测后返回 p12，执行 `make logs`。确认本次日志的版本、启动号和 boot-args。主干默认保留 `gaokun-usb-survey=1 legacy-hw-color=1 gaokun-wc-budget=1`。要对照 D36.3 固定预留量，用 `gaokun-wc-budget=0`。其余新增外设默认关闭。高功耗投票和温控撤票尚未完成，出现异常发热、黑屏、停滞或重启就结束。

| BOOT_ARGS 示例 | 实测动作与验收依据 |
| --- | --- |
| 空 | 核对 `all_secondaries_observed`、`desktop_gpu.verified`、`usb.complete`、无 panic。共享 VA 总量减 512 MiB 后限制在 0 到 768 MiB，检查 `shared_va` 中的预留量、分散分配数和 UPL 失败数。512 MiB 是实验余量目标。 |
| `gaokun-digitizer=1` | 用单指点图标，滑动列表，双指缩放并抬手。应有 `DIGIT bus=1 bound=1 peak>=2`、`TP.match=1`、`TPERR.hid=0`，核对操作结果与抬手。面板 UUID 绑定失败时保留原指针路径。I²C 仍为五触点，未启用软件 SPI。 |
| `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1` | 查看电量、拔插充电器、开合盖、分别轻按音量键。期望 `EC.stage=4`、`read` 增长、`err=0`、`ac` 和 `lid` 随操作变化、`BTN.stage=2`、`HID.btn` 增长。合盖只报告状态，不注入电源键，不启用睡眠。若有异常，将两个开关拆开定位。 |
| `gaokun-bl=1` | 先在中等亮度附近小幅调节，确认两侧一致、无闪屏，`BL.stage=4`、`req` 和 `ok` 增长、`failed=0`。若只有 stage=3，未获得 AppleARMBacklight 类匹配。若 req=0，查 macOS CoreBrightness 路由和权限。 |
| `gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-cover=1` | 主控运行模式默认请求 WC。接好磁吸盖，进桌面后试打字、移动、点按、双指滚动。检查 `cover_steps`、`COVER.stage=5`、`irq` 增长、`HID.reg=1`，`ifs` 的 0x4 位表示接口 2 读线程，0x1 位表示辅助接口。需要 `kb` 和 `pad` 都有增长、`err=0` 和真实交互。没有记录按键内容或触点坐标。 |

**首选回退至 D37 #5331**，保留原生触摸、电池和实体键。仅从原 Ubuntu p12 执行部署。若需更早的 D36.3 #4679，另用 `make restore-d363 HOST=192.168.6.188`。

```sh
make restore-d37 HOST=192.168.6.188
```

## 驱动边界

- [桌面采集](native/GaokunSession.cpp) 在 D37 和 D38 等待 WindowServer、Finder、Dock、Data 和首帧就绪后启动外设。D39 的磁吸盖采用上文登录时机。`BL`、`EC`、`BTN`、`HID`、`COVER`、`DIGIT` 同时记录，避免旧互斥分支吞掉其他模块的诊断。帧等待计数 `FENCE.sumUs` 是 32 位累计值，长时间运行需按回绕计算。
- [构建适配器](../../tools/board_drivers.py) 从固定提交读取背光、EC、按键、SPMI 和键盘盖报告格式，在构建目录使用[补丁](patches/r35)。背光使用双 DSI 0x51 和 [sheng 的 macOS 亮度属性](https://github.com/UniXNU/UniXNU-sheng/blob/d2e65cc112bf0b4d3e9637c8610b33b0e306f77d/package/AppleARMBacklight.cpp#L497-L557)，不添加 Sandbox 授权。EC 仅读电池与合盖状态，保留必要的 GENI 总线配置，不写电池控制命令。按钮使用 SPMI observer 读取 PMIC 状态，不改 PMIC 中断配置。MMIO 访问仍可能导致硬件故障。
- [MP 唤醒](native/GaokunCoverPhy.cpp) 要求已发布的 A690 DRV2 租约、空闲 TCS、七路 cmd-db VRM 地址、停机状态和 OS 所有权。复用 [RSC](../../gpu/native/GaokunRsc.cpp) 的应答检查，执行 MP BCR、QSCRATCH、四个 PHY、DWC3 总线恢复及 HCRST。只在复位后要求旧 DMA 环清空，不读取继承的环内容，也不在 PHY 初始化中映射 APPS SMMU。能否沿用固件 DMA 路由仍须上机确认。失败时停止，不能保证撤回已发出的电源投票。
- [主控](native/GaokunCover.cpp) 采用 AppleUSBXHCI 和初始屏蔽的 IRQ 165。阶段 -1 代表资源、类或线程，-2 代表匹配或 nub，-3 代表供电或复位，-4 代表二次检查或主控启动。-3 下的 rc 负值可对照 `prepareCoverHost` 和 `voteCoverRails`。`released=0` 保留为复位前快照。
- [HID](native/GaokunBoardHid.cpp) 在本机 MP 下匹配 12d1:10b8 的接口 0 和 2，优先匹配专用驱动。接口 2 使用中断端点 0x81。解码[原报告布局](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunR3Support/NativeHidInput.cpp#L490-L595)，不向 EP0 转发 GET_REPORT，清设备远程唤醒，选择 Report 协议和触控板模式。通过默认无 idle policy 和常驻中断 IN 请求防止空闲挂起，不与 Apple 主控抢写 PORTSC。若通用驱动先接管，本方案不改系统虚表。键盘、触控板手势与热插拔均待验证。
- 外部 USB-C 当前只采集。规划 `gaokun-usbc=1` 从固定 Host 的 C1 开始，独立核对 PHY、供电、SID 0x860 与 IRQ 842。C0 再接华为 EC/UCSI 的角色、方向与 VBUS 状态。未实现前工具拒绝这个参数。不能将 MP 的复位序列搬到两个外部口。

## 后续优先级与上游核验

1. 键盘、EC、背光实机通过后再适配板级 PCIe 0006 的 QCNFA765。复用 [R35 ath11k](https://github.com/grayawa/Gaokun3-UniXNU/tree/691328224104a897131ad26764e4edf09c563a2d/UniXNU-gaokun3/drivers/GaokunWifi) 与 [Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) 的网络接口，分开验收固件、MHI、关联、DHCP 和 SSH。R35 标明有缺失依赖。
2. #4679 的半浮点帧平均刷缓存 5.09 ms、旋转 8.28 ms。含输入的采样段平均每秒完成 10.47 次拷屏，817/854 帧首次检查尚未通过，峰值等待 138.239 ms。需要区分生产者等待、锁竞争和 CPU 拷贝。当前 [GOP 颜色开关](display/hw-color.patch) 移植自 [GopFramebuffer 46de784](https://github.com/UniXNU/GopFramebuffer/blob/46de784793bef981aa94b00751e13c836bb9811a/NativeLegacyDisplay.cpp#L2547-L2566)，旧版已对颜色矩阵返回成功，不能据此预测提速。
3. [Gaokun3 旋转补丁 #36](https://github.com/gaokun3-dev/linux-patches/pull/36) 在同款 SoC 的 BOE 样机验证了两条 VIG 管线对 UBWC ABGR/XBGR 8888 的全屏 90° 旋转。它不直接接受现有 RGBA16F。先验证受限缓冲池、格式转换、逐表面 fence、VBlank 锁存和释放，结合 [固件接管](https://github.com/gaokun3-dev/linux/commit/f5b68e32919e40aabf703fed2985e70aa6010608) 与 [DPU 接口](https://github.com/UniXNU/GopFramebuffer/blob/46de784793bef981aa94b00751e13c836bb9811a/NativeDpuBackend.h)。最终让合成器直接输出兼容压缩表面，才可省掉最后一次整帧转换。
4. 本地 [Adreno650 pipa](https://github.com/xVanTuring/Adreno650/tree/01db67e0620fe0e70ab8cbce533cbdb1369f5922) 已包含持久 memory entry 导入及 16384 项 VM 表。多客户端仍受板级发布策略、共享地址空间与资源生命周期约束。继续用现有 Turnip。[一加 0.12.2 的无用临时附件优化](https://github.com/yzddmr6/onepluspad-2pro-macos/commit/1948a00c36faf247b72cffd064324dcce5eb6ebd) 已对当前运行时执行 git apply --check，缺少 render/inline_first.rs 等文件，需要按语义移植。DCVS 和温控撤票仍待实施。
5. 最后分开接入 ADSP、音频、WCN6855 蓝牙、休眠和视频。SC8280XP 的 [VPU2/HFI Gen1 表](https://github.com/gaokun3-dev/linux/blob/b1a45dd2c97be2ba2d826217b6e9490671454590/drivers/media/platform/qcom/iris/iris_platform_vpu2.c) 与 [QcomIris](https://github.com/UniXNU/QcomIris) 的 SM8550 HFI Gen2 实现不同，优先复用上层 VideoToolbox 接口。
