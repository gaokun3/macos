# 从外置 USB-C 盘试启动 macOS 27.3

适用于华为 MateBook E Go（gaokun3）和 26C62 共享 APFS 镜像。内置盘沿用原来的单项菜单。外置盘有自己的 EFI 和一项菜单，开机时用固件的一次性启动菜单选盘。

## 已验证的范围

**从任一侧 USB-C 接口启动后，均已确认能连接 Wi-Fi。** 平板横放、键盘在下时，左侧为 `usb0-c0`，右侧为 `usb1-c1`。关机后直连一个试启动盘，开机按 F12 选 USB。运行期间保持连接，切回内置前请彻底关机。

| 项目 | 26C62 实机结果 |
| --- | --- |
| 右侧 `usb1-c1` | 64 GiB `Shared.raw` 从 `USB ONLY` 启动，到达登录界面和桌面。关机后只读核对，外置 Data 卷的 APFS 事务号已推进，出现了新建的系统日志和 Dock 偏好 |
| 左侧 `usb0-c0` | 同一块盘在新版内核上复测启动成功。旧版曾在磁盘就绪阶段报告 `sense=020401` |
| 恢复内置启动 | 已验证可回到内置 NVMe 桌面。无需修改内置菜单 |
| 外置系统 Wi-Fi | 修正 PCIe 队列初始化顺序后，分别从左侧和右侧启动，WCN6855 两次都成功连接 Wi-Fi |

本次验证使用集成 [#24](https://github.com/gaokun3/macos/pull/24) 及后续修复的内核，采用 `gaokun-usb-store=2` 和直连的 `152d:0580` 硬盘盒。其他硬盘盒、BIOS 批次、自动回退和长期负载不在本次验证范围内。

外置启动沿用 USB 专用 EFI。内置扬声器的 `--speaker-efi` 选项和 `AdspTrial.efi` 不用于此路径。

## 内置启动时的高速模式

从内置盘启动时，新内核的日用配置 `gk3=1` 会在左侧 C0 自动尝试 [SuperSpeed](https://github.com/gaokun3/macos/pull/38)，右侧 C1 保持固件 USB 2.0 路径。默认值内置在内核中，`kern.bootargs` 里可以没有 `gk-ssmask`。

- 确认链路时，直连支持 USB 3 的设备和线缆，查看 `system_profiler SPUSBDataType` 的协商速率。用 `ioreg -l -w0 | grep GaokunUsbcStatus` 检查控制器状态。实际速率取决于设备和线缆。
- 如果出现断连，把 `gk-ssmask=0` 加到当前日用启动项的 `args` 后重启。删除覆盖项即可恢复默认。没有 `gk3=1` 的旧菜单仍需显式指定 `gk-ssmask=1` 才会开启 C0。
- `gaokun-usb-store=1` 或 `=2` 时，两侧均保留固件路径。外置启动菜单不要加非零高速掩码。

## 如何选盘

| 启动参数 | 选择系统盘的规则 |
| --- | --- |
| 省略或 `gaokun-usb-store=0` | 只走原有的内置 NVMe 启动流程 |
| `gaokun-usb-store=1` | 先检查内置盘。仅当有效的内置 GPT 没有 macOS 分区时才尝试 USB。链路故障、损坏或不匹配的系统盘都会停止启动 |
| **`gaokun-usb-store=2`** | **只用外置盘**。跳过内置 NVMe 驱动探测。内外盘均有 macOS、只想试外置系统，或没有内置 NVMe 时选这个 |

内外盘同时装有 macOS 时，请使用 `=2`。从外置 EFI 进入 `=1` 仍可能启动内置系统。系统盘发布后不会自动换盘。

## 准备镜像和 EFI

1. 按 [复现指南](../REPRODUCE.md) 准备源码、固件和 IPSW。已有一套匹配的镜像、布局和内核时可以直接导出 EFI。需要新镜像时，先在仓库根目录执行 `python3 tools/make_shared_apfs.py --gib 64`，把 64 改成所需整数 GiB。内核要用同一份 `.build/26C62/layout.json` 重新构建。外置盘的 exFAT 分区 GUID 不需要填入镜像的 `store_guid`。
2. 按复现指南完成内核构建。外置引导器使用上游 UniXNU 的 `PcdUniXNUConfigPath` 单独指定 `EFI/UniXNU/GK3USB.CFG`，避免固件回退扫描时读入内置的 `unixnu.toml`。下面读取仓库日用参数。复现实测的 M9 配置时，先按复现指南构建配套的 M9 插件及内核，再启用下面注释中的那一行。将 `TCBLAUNCH` 设为已验证的配套文件路径，输出目录须为空。

```sh
make check-candidates
python3 tools/build_efi.py --usb
flags="$(cat board/gaokun3/configs/rework-daily.args)"
# flags="$(printf '%s' "$flags" | sed 's/gkh=7/gkh=8/') gk-dpu-rot=1"
python3 tools/esp_export.py --output .build/usb-esp \
  --efi-dir .build/efi/usb-pair --tcblaunch "$TCBLAUNCH" \
  --boot-args "$flags gaokun-usb-store=2"
```

导出工具会校验内核支持外置模式，并覆盖日用配置里默认的 EFI 写入开关。不要使用内部更新器、内置盘的 `--esp-partuuid` 或持久日志文件。

### 已有外置盘如何更新

如果旧版已经能进桌面，仅为修复 Wi-Fi 无需重做 `Shared.raw`。使用制作该盘时保留的镜像和 `layout.json`，按上面的步骤重新构建内核并导出到空目录。关机后在另一台系统上备份外置 EFI，核对目标分区，再更新整套外置引导文件。在外置 EFI 根目录执行 `shasum -a 256 -c SHA256SUMS` 校验。保留 exFAT 数据分区上的现用镜像，避免覆盖已保存的用户数据。

## 外置盘布局

选用支持 USB 大容量存储 BOT、512 字节逻辑扇区和 SCSI 缓存同步的设备。优先直连 USB-C。仅支持 UAS 或 4Kn 的设备不适用。先核对外置盘的类型、容量和分区，备份需要保留的数据。重新分区会清掉原有内容。

用 GPT 建立下面两个分区，避免混合 MBR 和其他分区。

| 分区 | 格式 | 内容 |
| --- | --- | --- |
| EFI System Partition，建议 1 GiB | FAT32，卷标 `MAC27EFI` | 把导出目录的**内容**复制到分区根目录，包括 `EFI/BOOT/BOOTAA64.EFI`、`EFI/UniXNU`、`tcblaunch.exe` 和启用 Wi-Fi 时的 `WIFI_FW` |
| Microsoft Basic Data，剩余空间 | exFAT，建议卷标 `GK3DATA` | 根目录的 `Shared.raw`，容量应超过镜像的逻辑大小，还要给文件系统留空间 |

若磁盘工具只允许格式化普通数据分区，可用 mtools 在本机生成 1 GiB 的 FAT32 分区镜像，再只写入已核对的、同样大小的外置 EFI 分区。这里 `ESP_START` 是该分区的起始 LBA。写入后回读分区比对摘要，确认 GPT 类型仍为 EFI System Partition。

```sh
mformat -i .build/usb-efi.img -C -T 2097152 -F -c 8 -H "$ESP_START" \
  -N 0x9865fa98 -v MAC27EFI ::
mcopy -s -i .build/usb-efi.img .build/usb-esp/* ::/
```

把镜像完整复制到新格式化的 exFAT 卷，避免稀疏占位和过度碎片化。以下命令假设数据分区已挂到 `/Volumes/GK3DATA` 且没有同名文件。复制后安全卸载，再只读挂载并对两个文件执行 `shasum -a 256`。摘要应相同。

```sh
cp -n .build/26C62/Shared.raw /Volumes/GK3DATA/Shared.raw
```

## 核对启动结果

安全弹出后按开头的步骤启动。若通过 Visor 启动，选择 `Gaokun3 USB - macOS 27.3`。外置专用 UniXNU 菜单标有 `USB ONLY`，单项直接启动，无需再按回车。加载器按最多 256 KiB 分段读取文件并报告进度。若仍显示内置日用标题，请重新确认固件选盘。

进桌面后打开终端，核对下面两条命令。第一条应显示 `gaokun-usb-store=2`，第二条应看到 `GaokunUsbSharedStore`，不应出现 `GaokunNVMe`。单看桌面或菜单不能确认系统盘来源。

```sh
sysctl -n kern.bootargs | tr ' ' '\n' | grep '^gaokun-usb-store='
ioreg -p IOService -w0 | grep -E 'Gaokun(UsbSharedStore|NVMe) '
```

### 按最后一行日志排查


- 看不到启动项时，检查 GPT 类型、FAT32 卷标和可移动介质引导文件路径。重试前彻底关机。
- 若反复回到菜单，先看 `returned` 后的状态。读完 `.vroot` 后显示 `COMPROMISED DATA` 时，先核对 DarwinBoot 的 GOP 日志。部分华为固件横屏模式的显存基址为零。USB 引导复用 [Gaokun3-UniXNU 的原生显示模式处理](https://github.com/grayawa/Gaokun3-UniXNU/blob/691328224104a897131ad26764e4edf09c563a2d/integration/DarwinBoot.patch)，仅在匹配原生 1600×2560 模式时使用显示保留区。
- USB 设备树为 DarwinBoot 预留 128 条内存排除记录和 64 条窗口外记录，并保留位于 `0xc6200000` 的 36 MiB 显存区域。日志中的 `memory span 1` 表示可跨越内存空洞。上述步骤发生在内核接管 USB 之前，无需为此重新制作 APFS 镜像。
- `sense=020401` 表示硬盘盒已响应，磁盘还在准备。新版在首次扫描前等待 1 秒，对仍在准备的设备有限重试。若反复出现，先确认已更新外置内核，再关机换口排查，无需重做 APFS。
- 已出现 `[GKUSB]` 表示 XNU 接管了这个端口。按端口看最后停留的阶段，另一个空口出现 `connect` 属于正常现象。卡在 `port-reset`、`address` 或 `device8` 时先看端口状态、`cc` 和 `fsr`。到 `interface` 时检查设备是否提供 BOT。到 `cbw`、`data-in`、`csw` 或 `scsi` 时记录命令 `op` 和设备返回的 `sense`。`ready` 只表示可以读块，仍需看到镜像校验和设备发布成功。
- 找不到镜像时，检查 exFAT 是否干净、文件是否完整分配、根目录位置以及内核和布局是否同批。支持单 FAT、最多 64 个文件区段和连续的分配位图、大小写表。镜像仅允许写入通过 APFS 身份和原有可写范围检查的块。
- 如果能进桌面但 Wi-Fi 开关打不开，先确认已更新配套内核，启动参数含 `gaokun-wifi=5`，外置 EFI 的 `WIFI_FW/` 下有 `amss.bin`、`board-2.bin`、`m3.bin` 和 `regdb.bin`。外置专用模式跳过 NVMe，Wi-Fi 驱动需要先启动 PCIe SMMU 队列，再检查状态并启用无线设备。
