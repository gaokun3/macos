# Gaokun3 原生 macOS 27.3

华为 MateBook E Go，SC8280XP，Adreno 690，26C5035r。当前目标是从 UniXNU 启动，在内置屏幕进入 Finder，再把桌面合成交给物理 A690。

## 真机测试

p5 的默认项仍为 **D30 Screen**。手动选第二项 **macOS 27.3 - D31.1 Native / Log**。D31 实机在 SystemOS 挂载阶段返回 EAUTH。D31.1 已改成按卷发布事件启动并通过安装回读，等待上机验证。详见 [启动记录和文件清单](evidence/d31.1.json)。

1. 看 Finder 菜单栏、Dock 和壁纸是否出现。只有彩色背景和指针时也请保留这次记录。
2. 若能进入桌面，让它继续运行至少两分钟。D31.1 先测七核、横屏和桌面会话。没有左上角面板。仍用 CPU Metal，未接回 D30 的触屏、按键和电源驱动。不要用触摸响应判断是否崩溃。
3. 测完回到 Ubuntu p12，保持联网。若已自动重启，直接回 p12 即可。读取日志不需要重跑或拍照。极早期的 EFI 或 NVMe 初始化故障可能来不及写日志，此时请记下屏幕最后一行。

在 Mac 工作区运行 `make logs`。默认主机是 `192.168.26.128`，IP 变化时用 `make logs HOST=新地址`。脚本通过已有的 SSH 主机密钥校验，交互读取 Ubuntu sudo 密码，仅读取 p5 的 `GK3LOG.BIN`。原始记录和解析结果保存在 `.local/journal/`，请勿公开含设备信息的完整日志。

## 当前主干

| 入口 | 作用 |
| --- | --- |
| [内核构建](tools/device.py) | `make native` 编译并打包，使用本机 D30 接口地址和固件，不访问平板 |
| [启动包](tools/device_package.py) | `make package` 核对 46 个导入地址、卷校验表、ADT 和双项菜单 |
| [部署](tools/device_install.py) | `make preflight` 检查首次安装条件，`make verify` 对照已安装版本只读核验 |
| [持久日志](tools/journal.py) | `make logs` 按启动编号识别 D31 系列的新增记录，解析控制台、进程、画面和 panic |
| [实机路线](board/gaokun3/PORTING.md) | 已定位的超时、登录会话对照、SCM/PAS、RSC 和 SMMU 的下一步 |

本机使用 Xcode 的 iPhoneOS SDK、Homebrew LLVM、dtc、Python 3.11 以上版本和 [固定版本的依赖](sources.json)。需要已有的 `.local/backups/D30-Screen-*/`、`.local/firmware/` 中本机三份 GPU 固件，以及 `.build/gaokun3/ipsw/26C5035r/` 中对应的三份原始镜像。源码包不包含系统镜像、专有固件、设备身份、登录资料或用户卷。

`make install-d31` 只适用于原始 D30 菜单下的首次安装。已有 D31 时拒绝覆盖。安装在临时目录校验传输，保留原菜单为 `EFI/UniXNU/unixnu.pre-D31.bak`，最后才切换菜单并重新只读挂载核验。不设置 BootNext，不重启。D30 和 D31 使用同一 p9 Data，选择 D30 可回退内核，无法回退 Data 的运行时写入。

同一测试项的等长更新可用 `make update-d31`。安装器先核对已部署版本、p5 日志布局和 D30 备份。它只在原校验表、信任缓存和内核长度均不变时进行更新。写入期间菜单仅显示 D30，验证成功后才启用第二项。旧版安装包保留在 Mac 的 `.build/native/packages/`。

旧的 HVF、转发和对照实验已移出 Makefile。历史资料可查 Git 版本 `9450a07`。旁路工程和旧本地产物另存于 `.local/retired/`。
