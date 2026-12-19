# Gaokun3 原生 macOS 27.3 移植与交接

2026-12-19 · 华为 MateBook E Go（SC8280XP / Adreno 690）· 系统版本固定为 `26C5035r`。

**最近实机记录是 [D39 #7607](evidence/d39.json)。** 该次启动为 `6bf34178`。磁吸盖和两个 USB-C 共用 CB6。CB16–120 都未通过引用和属性预筛，没有逐项读取启用位。未启动 USB。

**下一步看[阶段 1 判读](board/gaokun3/STAGE1.md)。** p5 已更新到 `a7a3a1ac`，独立回读 9/9。只测屏幕键盘，授权下次在 Data 创建代理及 LaunchAgent，保留原生触控、EC 与实体键。等候大于 #7607 的实机记录。可使用 `GK3_SSH_IFACE=en0 make logs HOST=192.168.6.188`。独立开关 `gaokun-usb-proof=1` 只检查一个自有页对应的第二级翻译项。只有核验通过才会尝试一条空命令。不能据此启动 Apple 主控或推断键盘可用。保留 #5331 回退，仅在明确授权后使用 `GK3_SSH_IFACE=en0 make restore-d37 HOST=192.168.6.188`，此操作不移除 p9 文件。禁止自动重启。

**对照基准是 [D34 启动 #3378](evidence/d34.json)。** WindowServer 向 A690 提交 1,690 次任务，连同两次内核自检，1,692 次全部完成。桌面进程号连续约 152 秒没变，GOP 拷屏 1,014 次，零拒绝、零 panic。另一次早期重启没留下日志头，原因未明。

**触摸和显示实验独立保存。** 见[具体候选及指标](board/gaokun3/PORTING.md#分开验证输入和显示)。优先用 D37 的 gaokun-digitizer=1 测内屏 UUID 绑定与原生事件，再分开验证 D35.1 的 HX83121A SPI 原始帧。D35.1 是软件 SPI。Linux 当前后端为 QUP0 SE6 加 GPI DMA，专用 SID 为 0x576。不要把这条通道与显示的 0x1000 混用。

## 一帧画面怎样到达内屏

UEFI 从 p5 加载 UniXNU，依次运行 `Gaokun3SlBounce.efi` 和 DarwinBoot。后者把内核、设备树、信任缓存、卷校验表和图形插件包交给 XNU。内核接管 NVMe，挂载系统卷和原有 Data，在 `/Library/GPUBundles` 安装或核对插件，启动 GPU，随后 WindowServer 才能创建设备。

窗口合成走 **WindowServer → NativeAdrenoMetal → metal2vulkan → Mesa Turnip → IOKit → A690**。目前只允许平台签名的 WindowServer 直接提交，使用一个命令环和一个 GPU 地址空间。CPU 仍负责刷新缓存、转换色值，把 2560×1600 横屏画面顺时针转到 1600×2560 的固件帧缓冲，桌面缩放为 2 倍。触屏模拟绝对指针。D34 系列没有 CPU Metal 兜底。

## 从已有桌面到硬件合成

| 阶段 | 现象、处理和验证结果 |
| --- | --- |
| [D30 Screen](evidence/previous.json) | 起点是一套能启动的二进制。#2280 能触摸、能进 Finder，A690 提交为零。先备份 EFI 和日志，按设备树还原七核拓扑（跳过 MPIDR `0x100`）、11.5 GiB 内存窗口和 16 KiB 页，用原内核核对驱动接口。 |
| [本地 XNU](evidence/kernel.json) | 用 UniXNU 的 XNU 12377.121.6 和目标系统的 kernelcache 预链接，修正副核启动、栈对齐及缺失指令模拟。用 QEMU/HVF 逐步接入 NVMe、APFS 和 Data。曾出现 [根卷认证失败](evidence/verified-root.json) 和 [PID 1 在 libobjc 崩溃](evidence/user-va47.json)。前者补卷校验和设备绑定，后者把用户地址扩到 47 位，内核仍用独立的 39 位掩码。再补 `lockdown_mode_state_public`，启动服务才能继续。 |
| [Linux 离屏](evidence/p12-cp.json) | 先在 Ubuntu 上测 AIR 转 SPIR-V、绘图和像素回读。A6xx 缺少 8 位存储访问时改用 32 位读写，离屏路径允许缺少校准时钟。再让 [虚拟机生成 PM4、Linux 执行](evidence/pm4-relay.json)，回传结果核对旋转和越界。此时硬件仍由 Linux 驱动。 |
| [D31 → D31.1](evidence/d31.1.json) | 换回物理 NVMe 和原有 p9 账号、插件。#2485 挂载 SystemOS 报 80，镜像摘要正确。改为按 UUID 和 BSD 名等待 IOMedia 发布，最多 15 秒，再验卷和挂载。#2493 恢复 CPU 桌面。旧日志不足以确定根因。 |
| [D32 → D32.1](evidence/d32.json) | 在桌面出现后单独冷启动 GPU。Linux 寄存器表名中的 2.7 曾被误当成硬件版本，实测 DRV2 为 2.4。按实测配置校验后，电源和带宽的 9 条请求全部应答，接着在 SMR9 停下。 |
| [D33 → D33.2](evidence/d33.json) | 保留固件占用的 SMR9，另选三个空槽，把 GPU 的 SID 0、1 接到 CB0，GMU 的 SID 5 接到 CB1。遇到 IRQ 713 后修正 GMU 固定区权限并补故障采样。恢复 I²C 触摸和 EPSS 调频。低分辨率试验早期重启，退回全分辨率。 |
| [D33.2 → D33.4](gpu/native/GaokunLaunch.cpp) | 后续回读的 D33.2 #2867 和 D33.3 #3094 都已完成命令处理器初始化，却在 PAS 初始化时停下（`step=14 detail=-84`）。实机设备树禁用了 ZAP，改为清除并回读信任位。[#3265](evidence/d33.4.json) 通过 8×8 PM4 填充、旋转和保护区校验，桌面仍靠 CPU。 |
| [D34 → D34.1](evidence/d34.json) | 把 GPU 启动提前到 Data 就绪后，保留命令环，CB0 同时映射内核和桌面缓冲，主机按 16 KiB 隔离，GPU 按 4 KiB 映射。D34.1 在旋转前检查 GPU 写入是否完成，用 IRQ 332 唤醒等待者，按已编码色值处理半浮点帧，软件节拍从 120 调到 60 Hz。 |

## 复现所需材料

以下命令都在 Mac 的 [仓库](https://github.com/gaokun3/macos) 根目录运行。[D34](https://github.com/gaokun3/macos/tree/db5c11e53b13b2e07d6faac6767edf77053a908a) 和 [D34.1](https://github.com/gaokun3/macos/tree/45fc72c2690566cd3e40321d1f38ddbeecc1778a) 分别有源码快照。私有材料按用途交接，保留目录结构。

- **只读日志**需要源码、Python 3.11+ 和 p12 的 SSH、sudo 权限。编译平台库也不需要私有文件。
- **重建内核**需要下表前四项。**核对或回退原机**需要 D30 备份、配套签名插件和最后一项部署记录。

| 材料 | 用途与取得方式 |
| --- | --- |
| `.local/backups/D30-Screen-*` | 用 `python3 -B tools/d30.py --import-copy /path/to/D30-export` 导入含 `EFI/` 和 `GK3LOG.BIN` 的原始导出。工具核对 [8 个文件](board/D30-Screen.sha256) 和日志头。构建仍依赖原内核 ABI、设备身份和 trustcache。已升级的 p5 无法重新采集这套备份。 |
| `.local/firmware/` | 从对应机型的固件包取 `a660_gmu.bin`、`a660_sqe.fw`、`qcdxkmsuc8280.mbn`，按 [板级清单](board/gaokun3.json) 比对解压后 SHA-256。 |
| `.build/gaokun3/ipsw/26C5035r/` | p6 系统用 `141-22233-021.dmg`，p7 SystemOS 用 `141-22145-021.dmg`，p8 AppOS 用 `141-22106-021.dmg`。按 128 KiB 分块校验。保留整个缓存目录，缺少 `kernelcache.decompressed` 或三份 `*.trustcache.json` 时，构建会再次访问 IPSW。 |
| `.build/build/adreno-metal-plugin-macos27/` | 保留已签名的 `NativeAdrenoMetal.bundle` 和 `trust.json`。重新构建时要核对插件与 Turnip 的两个 CDHash。若与 [打包脚本](tools/desktop_addon.py) 不符，先查工具链和签名差异。漏掉 `NativeAdrenoMetal.publish` 会进入自测分支。 |
| `.build/native/` 和 `.local/backups/` | 保留已装版与回退版的散列目录、`packages/`、`installed`、`installed-slot`、`journal-before`、`installed-options.json`（D37 部署后生成）。另备份 p9。内核包含构建路径，换目录后哈希可能变化。新建包还会生成新的设备树随机种子，须保留原包。 |

### 在 Mac 上构建

使用 Apple Silicon、完整 Xcode（macOS 和 iPhoneOS SDK，验证环境为 27.3）、Python 3.11+、Git、Make 和 Homebrew LLVM 21+。准备 cmake、ninja、unifdef、dtc。重建插件另需 rustup、Bison 3.7+、glslang 和 SPIR-V Tools，脚本安装 Rust 1.98.0 和 rust-src。首次拉取依赖需要联网。

```sh
make metadata
python3 -B tools/stack.py prepare
python3 -B tools/platform_a690.py --compile-only
```

只核对原机时，准备好部署材料后执行 `mkdir -p .build/gaokun3` 和 `python3 -B tools/rebuild.py adt` 生成设备树，再转到下一节。若重编时缺插件，执行 `python3 -B tools/stack.py macos`，不要覆盖已验证的插件副本。

若缺三个 DMG，用匹配版本的恢复镜像。可将 `UNIXNU_IPSW` 设为本地 IPSW 的绝对路径，默认使用固定配置中的地址。准备 `ipsw`（`brew install blacktop/tap/ipsw`）和系统自带的 `aea`。普通 `ipsw fetch` 可能只提取到 `.aea`，下面直接调用 UniXNU 的磁盘镜像接口。

```sh
PYTHONPATH=tools:.build/src/UniXNU/scripts python3 -B - <<'PY'
import os
from types import SimpleNamespace
from storage_disk import C, PROFILE
from unixnu.ipsw import Ipsw
src = Ipsw(SimpleNamespace(board=PROFILE, out_root=C),
           spec=os.getenv("UNIXNU_IPSW") or PROFILE["ipsw"]["url"])
for component in ("OS", "Cryptex1,SystemOS", "Cryptex1,AppOS"):
    print(src.disk_image(component))
PY
```

材料齐备后执行 **`make native`**，只在本地构建并打包。读取 `.build/native/candidate` 得到内核 SHA-256，在 `.build/native/<SHA-256>/device.json` 核对 `missing` 和 `prelink_stubs` 均为 0。构建检查 334 个 HID、427 个 xHCI 虚函数槽和 306 个导入地址。用 `make package` 复核 `.build/native/packages/<SHA-256>/` 中的候选包。

## 原机短测、判读与回退

1. **核对设备。** Ubuntu 根卷为 p12，p5 是未挂载的 FAT32 `MAC27EFI`，日志文件连续预分配 4 MiB，p6–p8 只读，p9 为可写 Data。[SSH 脚本](tools/probe.py) 固定了非 root 账号，需密钥登录并核验主机指纹。部署还需远端 Python 3.11+ 和 tmpfs 格式的 `/tmp`。工具要求已有单项菜单和安装清单，不支持从 D30 或空盘首次安装。换板须重新适配 GPT、卷 UUID、日志簇链、固件和设备树。
2. **先读后写。** 设 `export HOST=平板的IPv4地址`，先 `make logs`，再 `make preflight` 核对 p5。若清单不符，停在只读步骤。默认 `make update` 选择已核验的 D39，磁吸键盘另需指定阶段 1 表中的完整参数，回退 D36.3 用 `make restore-d363`，完成后用 `make verify` 核对已装包。工具验证载荷后切换菜单，回读成功后清理旧载荷，不设置 BootNext、不重启。文件名里的 d31、d32 是轮换槽，版本看菜单、哈希和日志头。
3. **手动冷启动。** 接好磁吸盖，关机再开机，选 D39。先看登录界面是否能用磁吸盖移动指针、点击和输入，再看 Finder、Dock 和滚动。共享电源和带宽请求偏高，GPU 温控与撤票未完成，只做短测。遇明显发热、黑屏卡住或重启就回 Ubuntu。
4. **回 p12 再取日志。** 运行 `make logs`。可用 `python3 -B tools/journal.py .local/journal/摘要.bin --d31 --after 4679` 排除 D36.3 及更早的样本，多次启动时追加 `--boot 启动号`。复测时把 4679 换成测试前的最新编号。若无新日志，记录最后可见画面，早于 NVMe 就绪的故障可能没有日志。原始文件留在本地。

| 看哪里 | 如何判断下一步 |
| --- | --- |
| `summary.json`、`critical.json` | 检查记录缺口、CRC、panic 和进程号。若再报挂载错误 80，查 `GK3Mount` 中 p7–p9 发布状态、`mount` 和 `manifest`，先定位失败阶段。 |
| `a690_verified` | 只证明离屏自检。沿 `RSC=9/0 → HFI=c6 → step=17 → errors=0/0/0` 查第一次失败。`TrustCleared` 表示设备树禁用 ZAP 路径下信任位已清零，不能当作 PAS 签名认证成功。 |
| `desktop_gpu.verified` | Finder 和 Dock 已出现，同一 WindowServer 的 `images=6`、`mark=6803`（原始日志为十六进制，JSON 中为 26627）。自检后提交、完成和 GOP 拷贝须连续两个区间增长，无故障。CB0/CB1 的 `0x400` 是格式位，按 `FSR & 0xc00001fe` 判错。 |
| `presentation`、`performance.json` | #3378 在有输入的区间内共 62.112 秒拷贝 946 帧，约 15.23 次/秒。平均每帧缓存刷新 5.03 ms、旋转 8.43 ms。按同样动作比较，60 Hz 软件节拍无法保证面板帧率。 |

**回退时让平板停在 p12，在 Mac 上任选一个目标。** `make restore-d363` 恢复 #4679 的原包。`make restore-d361` 恢复两次进入 Finder 的 D36.1，`make restore-d343` 恢复 #4378 用过的 D34.3，`make restore-d341` 恢复 D34.1（仍有 ASID 限制），`make restore-d34` 回到已验证的硬件桌面，`make restore-d334` 保留离屏自检和 CPU 桌面，`make restore-desktop` 回到不启动 A690 的 D31.1。后两者依赖 p9 原有的 GaokunCpuMetal26。回退只换 p5 启动项，无法还原 p9。执行后再 `make verify`。

## 接下来按什么顺序做

1. **先验证冷启动。** 关注动态 ASID 与两个上下文读回是否一致，以及是否再出现 WindowServer 反复退出。若开机几秒内复位且无新日志头，单独定位 NVMe 就绪前的阶段。不要把没有证据的复位归因于 ASID。
2. **再查等待和旋转。** 对比 `polls_per_request`、`wakeups`、`deadline_wakes`。IRQ 只负责唤醒，完成以命令环时间戳为准。要把旋转移到 GPU，先离屏验证 `(x,y) → (1599-y,x)`、四角、行跨度和写完成信号。现有 `fb-gpu=1` 只支持同尺寸路径。
3. **键盘盖单独推进。** [内部 USB 原型](board/gaokun3/native/GaokunCover.cpp) 在 D39 改为登录前接管，待实测。完整构建后用 `python3 -B tools/cover_abi.py` 检查 427 个槽和 177 个主控导入，再确认内部 xHCI 的固件交接、DMA 与中断归属。键盘和触摸板还没有实机验收。

## 参考项目与修改入口

版本以 [sources.json](sources.json) 和 [unixnu.lock](board/gaokun3/unixnu.lock) 为准。补丁改在仓库内，构建时再应用到临时副本。

- **启动与存储**　[UniXNU](https://github.com/UniXNU/UniXNU) 提供 XNU、DarwinBoot 和预链接工具。[Gaokun3-UniXNU](https://github.com/grayawa/Gaokun3-UniXNU) 提供 SC8280XP、NVMe 与触摸传输参考，[sheng](https://github.com/UniXNU/UniXNU-sheng) 提供设备绑定和显示 ABI。入口在 [device.py](tools/device.py) 和 [原生驱动](board/gaokun3/native/)。
- **GPU**　[Pipa](https://github.com/xVanTuring/UniXNU-pipa)、[Adreno650](https://github.com/xVanTuring/Adreno650)、[Adreno740](https://github.com/UniXNU/Adreno740) 提供 GMU、命令环与页表基础。[EwokOS](https://github.com/MisaZhu/ewokos.hardwares) 和 [Gaokun3 Linux](https://github.com/gaokun3-dev/linux/tree/63f4921e1189c5f6b5686feb732efdaf31d4b557) 用于核对时钟、寄存器和权限。入口在 [GaokunStart.cpp](gpu/native/GaokunStart.cpp) 和 [GaokunDesktop.cpp](gpu/native/GaokunDesktop.cpp)。
- **图形与输入**　[AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)、[metal2vulkan](https://github.com/UniXNU/metal2vulkan) 和 [Turnip](https://gitlab.freedesktop.org/mesa/mesa/-/tree/85fda3b36405bcaea8bffc64aa4f2651dc90770d/src/freedreno/vulkan) 负责图形转译。[Pipa macOS 27](https://github.com/DevEslam1/UniXNU-pipa-macos27) 提供兼容补丁，[GopFramebuffer](https://github.com/UniXNU/GopFramebuffer) 和 [PianoTouch](board/gaokun3/native/PianoTouch/NOTICE) 分别负责显示和手势。入口在 [显示补丁](board/gaokun3/display/) 和 [日志解析](tools/journal.py)。
