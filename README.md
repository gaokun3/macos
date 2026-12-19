# Gaokun3 原生 macOS 27.3

查看[日用路线图与排期表](ROADMAP.md)了解各模块的进度、修复优先级和验收目标。当前部署及分工见[共享白板](AGENT_BOARD.md)，构建、验收和回退见[移植与交接指南](HANDOFF.md)。

华为 MateBook E Go，SC8280XP，Adreno 690，26C5035r。[D34 实机启动 #3378](evidence/d34.json) 已确认 WindowServer 使用物理 A690 渲染，1,690 次用户态提交，连同两次内核自检共 1,692 次提交和完成。GOP 实际呈现 1,014 帧。首次早期重启没有留下日志头。

**[D39 #7607](evidence/d39.json) 在 42.404 秒首次采到 Finder 和 Dock。** 13 次采样均检测到磁吸盖端口连接。共享 CB6 的第二级转换仍然开启，筛选未找到符合当前条件的独立上下文。主控保持停机，键盘与触控板尚不可用。详见[实机结果与后续条件](board/gaokun3/STAGE1.md)。

D39 使用同一个内核和单项菜单，按需启用原生触摸、屏幕键盘、背光、电池与合盖、实体键、磁吸盖。屏幕键盘 `gaokun-osk=1` 需要授权在目标机 Data 卷新增代理和启动配置，见[阶段 1 开关、短测判据与回退](board/gaokun3/STAGE1.md)。默认保留 D36.3 的七核、Turnip、横屏、I²C 指针和持久日志，新增动态共享 VA 预算，外设开关默认关闭。

[回退包 D34.3](evidence/d34.3.json) 在 #4378 进入 Finder，完成 461 次拷屏。另一次 #4333 已完成副核启动，随后出现 UPL 映射失败和 launchd 崩溃。两次故障的证据见[启动判读](board/gaokun3/PORTING.md#副核上线与-usb-交接)。

## 实机短测

仅在明确要求更新时从 Ubuntu p12 部署。完整参数和对照步骤见[阶段 1 验收表](board/gaokun3/STAGE1.md)。返回 Ubuntu 后用 `make logs HOST=平板地址` 读取新记录。主动 USB 接管有重启风险，应单独测试。所有命令均不自动重启。

[实机记录和日志判读](board/gaokun3/PORTING.md) 区分 `a690_verified` 离屏自检和 `desktop_gpu.verified` 桌面提交。桌面流畅度还要结合触摸期间的出帧间隔和实机操作体验。

## 历史候选

[候选对照与验收](board/gaokun3/PORTING.md#分开验证输入和显示) 和 [本机能力记录](evidence/desktop-candidates.json) 区分 D34.4 显示唤醒、D34.5 三缓冲、D35 原生触屏、D35.1 软件 SPI。它们均已在本地构建，普通构建和部署不会自动选择实验版。旋转计算核单独编译，尚未接入显示。D35 首次构建按固定摘要取 PianoTouch 头文件。D35.1 还需要 Linux Himax 解算源码和固定版本的 EwokOS 触控协议。

## 构建和部署

| 入口 | 作用 |
| --- | --- |
| `make native` | 构建原生内核并打包，核验 303 个导入地址、427 个 xHCI 和 334 个 HID 虚函数槽、固件、卷校验表及 ADT，不访问平板 |
| `make local-digitizer local-spi local-display-irq local-triple local-rotate` | 分别编译候选和旋转对象，保留默认部署指针 |
| `make local-usb-survey local-usb-ordered` | 本地分别构建 D36 和 D36.1 |
| `make local-usb-budget` | 在 D36.1 基础上构建 D36.2，单独限制 A690 启动预留量，保留默认部署指针 |
| `make local-usb-report` | 基于 D36.1 构建 D36.3，分批持久化 USB 采集结果 |
| `make check-candidates` | 本地核对各个包及各自开关，检查转屏对象架构 |
| `make package` | 校验已有本地包，不部署 |
| `make verify` | 用已部署版本的本地清单只读核对 p5 |
| `make update` | 从 p12 更新为已校验候选（D39），校验新载荷后切换菜单，重新只读挂载核验后清掉旧测试载荷 |
| `make restore-d37` | 恢复 #5331 的 D37 触控、电池和按键，移除三缓冲 |
| `make restore-d363` | 恢复 #4679 的 D36.3 原包 |
| `make restore-d361` | 按原内核哈希恢复 #4477 和 #4571 的 D36.1 |
| `make restore-d343` | 恢复 #4378 的 D34.3，按原内核哈希取包 |
| `make restore-d342` | 恢复 #3853 的 D34.2，保留 ASID 修复 |
| `make restore-d341` | 从 p12 恢复 #3512 对应的 D34.1，包含旧 ASID 限制 |
| `make restore-d34` | 从 p12 恢复 #3378 对应的 A690 硬件桌面 |
| `make restore-d334` | 从本机已校验备份恢复 D33.4 单项，沿用 CPU Metal 桌面和离屏 PM4 |
| `make restore-desktop` | 通过 p12 把单项菜单恢复到 D31.1，不启动 A690 |

部署不设置 BootNext，不重启。各版共用 p9 Data，恢复启动项不会还原系统运行时写入。请保留 `.build/native/`、`.local/backups/` 和配套的签名插件。重编的候选包无法代替原安装清单。

构建需要 [固定依赖](sources.json)、签名插件、D30 备份、三份 GPU 固件和对应的原始镜像。源码包不包含系统镜像、专有固件、设备身份或用户卷。早期虚拟机和离屏实验可查 [历史记录](https://github.com/gaokun3/macos/blob/9ff0515b257ea72022ed98b06abde32659ce91d3/README.md)。
