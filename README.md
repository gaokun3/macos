# Gaokun3 原生 macOS 27.3

华为 MateBook E Go，SC8280XP，Adreno 690，26C5035r。目前 p5 只显示 **macOS 27.3 - D33.2 Touch / EPSS / A690**。D30 的原启动载荷已从 p5 移除，Mac 保留已核验备份。可从 Ubuntu p12 恢复已进桌面的 D31.1，仍保持一个启动项。

## 实机短测

1. 手动关机再开机，进入 D33.2。请先保存其他工作。首次硬件接管可能造成卡死、黑屏或复位。
2. 看到 Finder 和 Dock 后，轻触 Dock 图标，尝试拖动窗口或双指滚动约 15 秒。D33.2 使用 2560×1600 全分辨率和 2 倍缩放，用内置 I²C 触屏模拟绝对指针。磁吸键盘和触摸板待接入。内核会自动尝试向独立内存页提交 A690 固定命令。屏幕仍由 CPU Metal 合成。
3. **测试后回到 Ubuntu p12。** 启动使用较高的共享电源和带宽请求，尚无完整的温控、降档或退出流程。请勿长期驻留，异常发热时立即结束。
4. Mac 上运行 `make logs`，仅读取预留文件 `GK3LOG.BIN`。默认主机为 `192.168.26.128`，地址变化时用 `make logs HOST=新地址`。默认只解析部署后新的原生启动。原始文件和解析结果在 `.local/journal/`，日志可能含设备信息，请勿公开上传。

`submitted` 来自硬件命令环的实际提交计数。只有 GMU 应答、PAS 认证、指定 CP fence 和 PM4 读回全部通过，才能确认本次离屏测试成功。不要按屏幕速度判断 GPU 是否工作。[实机进展及故障判读](board/gaokun3/PORTING.md) 和 [D32.1 冷启动实测](evidence/d32.json) 和 [D33 安装记录](evidence/d33.json) 保留了验收条件。

## 构建和部署

| 入口 | 作用 |
| --- | --- |
| `make native` | 构建原生内核并打包，核验 118 个导入地址与 334 个 HID 虚函数槽、固件、卷校验表及 ADT，不访问平板 |
| `make package` | 校验已有本地包，不部署 |
| `make verify` | 用已部署版本的本地清单只读核对 p5 |
| `make update` | 从 p12 更新单个测试项，校验新载荷后切换菜单，重新只读挂载核验后清掉旧测试载荷 |
| `make restore-desktop` | 通过 p12 把单项菜单恢复到 D31.1，不启动 A690 |

部署不设置 BootNext，不重启。各版共用 p9 Data，恢复启动项不会还原系统运行时写入。保留 Mac 上的 `.build/native/` 及 `.local/backups/`，恢复工具要用到已核验的原始文件和安装清单。

本机使用 Xcode、iPhoneOS SDK、Homebrew LLVM、dtc、Python 3.11 以上版本及 [固定依赖](sources.json)。还需本机 D30 备份、`.local/firmware/` 中三份 GPU 固件及 `.build/gaokun3/ipsw/26C5035r/` 中对应原始镜像。源码包不包含系统镜像、专有固件、设备身份或用户卷。历史实验可查 Git 版本 `9450a07`。
