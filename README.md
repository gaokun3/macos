# Gaokun3 原生 macOS 27.3

第一次接手请读 [移植与交接指南](HANDOFF.md)，涵盖 D30 至 D36.3 的实现过程、踩坑记录、参考项目、构建输入、验收和回退。

华为 MateBook E Go，SC8280XP，Adreno 690，26C5035r。[D34 实机启动 #3378](evidence/d34.json) 已确认 WindowServer 使用物理 A690 渲染，1,690 次用户态提交，连同两次内核自检共 1,692 次提交和完成。GOP 实际呈现 1,014 帧。首次早期重启没有留下日志头。

p5 单项 **macOS 27.3 - D36.3 USB Survey** 已[更新并回读](evidence/d36.3.json)，待冷启动。[D36.1 两次实测](evidence/d36.1.json) #4477、#4571 均七核上线并进 Finder，A690 分别完成 423/423 和 451/451 次提交。两次都只留下 C1 的详细 USB 记录。D36.3 只调整日志采集和保存，仍在桌面首帧之后读取控制器，未启用 xHCI、磁吸键盘或触控板。

[回退包 D34.3](evidence/d34.3.json) 在 #4378 进入 Finder，完成 461 次拷屏。另一次 #4333 已完成副核启动，随后出现 UPL 映射失败和 launchd 崩溃。两次故障的证据见[启动判读](board/gaokun3/PORTING.md#副核上线与-usb-交接)。

## 实机短测

1. 保存工作后手动关机再开机，接好磁吸键盘盖，选择 D36.3。第一次启动会在 p9 的 `/Library/GPUBundles` 安装 NativeAdrenoMetal 插件和发布标记。D34 系列没有 CPU Metal 兜底，若插件加载失败，可能只看到启动文字、黑屏或自动重启。
2. 看到 Finder 和 Dock 后，检查灰色窗口、壁纸和边框是否仍泛白，轻触图标，连续拖动窗口约 15 秒。保持 2560×1600 横屏和 2 倍缩放。旋转送帧由 CPU 完成，触屏模拟绝对指针。磁吸键盘和触摸板仍待接入。
3. **测试后回到 Ubuntu p12。** 启动使用较高的共享电源和带宽请求，温控和撤票流程尚未完成。明显发热、黑屏卡住或重启时直接回 p12，无需重跑。
4. Mac 上运行 `make logs HOST=平板的IPv4地址`，只读提取 `GK3LOG.BIN`。新克隆缺少部署记录时可能读到旧启动。这次要核对 `summary.json` 中的版本为 D36.3，启动号大于 4571，检查 `usb.complete` 和 `usb.missing_controllers`。原始文件和结果存入 `.local/journal/`，请勿公开上传。

[实机记录和日志判读](board/gaokun3/PORTING.md) 区分 `a690_verified` 离屏自检和 `desktop_gpu.verified` 桌面提交。桌面流畅度还要结合触摸期间的出帧间隔和实机操作体验。

## 独立候选

[候选对照与验收](board/gaokun3/PORTING.md#分开验证输入和显示) 和 [本机能力记录](evidence/desktop-candidates.json) 区分 D34.4 显示唤醒、D34.5 三缓冲、D35 原生触屏、D35.1 软件 SPI。它们均已在本地构建，普通构建和部署不会自动选择实验版。旋转计算核单独编译，尚未接入显示。D35 首次构建按固定摘要取 PianoTouch 头文件。D35.1 还需要 Linux Himax 解算源码和固定版本的 EwokOS 触控协议。

## 构建和部署

| 入口 | 作用 |
| --- | --- |
| `make native` | 构建原生内核并打包，核验 118 个导入地址与 334 个 HID 虚函数槽、固件、卷校验表及 ADT，不访问平板 |
| `make local-digitizer local-spi local-display-irq local-triple local-rotate` | 分别编译候选和旋转对象，保留默认部署指针 |
| `make local-usb-survey local-usb-ordered` | 本地分别构建 D36 和 D36.1 |
| `make local-usb-budget` | 在 D36.1 基础上构建 D36.2，单独限制 A690 启动预留量，保留默认部署指针 |
| `make local-usb-report` | 基于 D36.1 构建 D36.3，分批持久化 USB 采集结果 |
| `make check-candidates` | 本地核对各个包及各自开关，检查转屏对象架构 |
| `make package` | 校验已有本地包，不部署 |
| `make verify` | 用已部署版本的本地清单只读核对 p5 |
| `make update` | 从 p12 更新为默认候选包（D34.3），校验新载荷后切换菜单，重新只读挂载核验后清掉旧测试载荷 |
| `make restore-d361` | 按原内核哈希恢复 #4477 和 #4571 的 D36.1 |
| `make restore-d343` | 恢复 #4378 的 D34.3，按原内核哈希取包 |
| `make restore-d342` | 恢复 #3853 的 D34.2，保留 ASID 修复 |
| `make restore-d341` | 从 p12 恢复 #3512 对应的 D34.1，包含旧 ASID 限制 |
| `make restore-d34` | 从 p12 恢复 #3378 对应的 A690 硬件桌面 |
| `make restore-d334` | 从本机已校验备份恢复 D33.4 单项，沿用 CPU Metal 桌面和离屏 PM4 |
| `make restore-desktop` | 通过 p12 把单项菜单恢复到 D31.1，不启动 A690 |

部署不设置 BootNext，不重启。各版共用 p9 Data，恢复启动项不会还原系统运行时写入。请保留 `.build/native/`、`.local/backups/` 和配套的签名插件。重编的候选包无法代替原安装清单。

构建需要 [固定依赖](sources.json)、签名插件、D30 备份、三份 GPU 固件和对应的原始镜像。源码包不包含系统镜像、专有固件、设备身份或用户卷。早期虚拟机和离屏实验可查 [历史记录](https://github.com/gaokun3/macos/blob/9ff0515b257ea72022ed98b06abde32659ce91d3/README.md)。
