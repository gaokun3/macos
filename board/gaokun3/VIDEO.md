# Gaokun3 视频硬解、H.264 与 HEVC 硬编

SC8280XP 的 Iris VPU2 已在 macOS 27.3（26C62）通过 H.264、HEVC Main 和 Main10 真机验收。VP9 Profile 0 和 Profile 2 需要额外开启[启动参数](#vp9-硬解)。使用 `--iris-vt` 构建，在目标启动项追加 `gk-vfw=1 gk-vt=1` 即可由内核自动注册 VideoToolbox 服务。仅使用 `--iris-vt` 时编码关闭，ARP 域保持原状。系统级 H.264 和 HEVC Main 编码需要另加 [`--iris-encode`](#videotoolbox-编码实验)。

## 真机结果

`82ca9e6f` 的 3840×2160 VP9 8 位和 10 位各跑 10 次，每次 30 帧。600 帧的 VT 硬件属性、VPU 计数、时间戳与可见像素校验全部通过。第一版 8 位同片 7 次里有 5 次像素不一致，错误计数仍为零。XNU 在此机对至少 8 MiB 的整块请求会换用整核缓存操作，Iris 改用最多 1 MiB 一段的 IOKit 范围同步。短片结果不代表持续 4K60。同步失败时立即结束受影响的会话，归还尚未交付的表面并解除映射，避免将失效缓冲重新入队。

10 位 VP9 的 1080p 播放检查原本在主线程等待 GPU 读回和两次校验，四轮中两轮只取到 89/90 帧。改用最多保留四帧的串行校验队列，溢出判失败。相同样片随后连续五轮 90/90，未发现旧帧。单独的 VT 强制硬解仍需核对硬件标记和会话计数。

自动版 `872e766c` 两次重启都自动注册成功。第二次在应用使用前读到 `st=6 pos=23/23 sessions=2 rel=1 off=1`，此时 `runs=0 maps=0 bytes=0`。第一次锁屏期间观察到 `WallpaperAerials` 打开 VT 服务，驱动收到并交付 480 帧。随后 H.264、HEVC Main、Main10 的 1080p 强制硬解各 90 帧通过软解对照。回收后 `in=out=pic=750 sessions=7/7 maps=0 bytes=0`。锁屏计数不包含逐帧视觉检查。

内置 NVMe，8 核、A690 M9、120 Hz、DPU 旋转。以下多轮验收来自内核 SHA-256 前缀 `59d43d7b` 的三次启动。每轮阶段 13–15 都单独给 VPU 上下电，连续打开三个会话，每个会话核对四张图和时间戳。

| 格式 | 多会话 | 强制 VideoToolbox 硬解 | AVPlayer 可见播放及 Metal 回读 |
| --- | --- | --- | --- |
| H.264 → NV12 | 13 通过 15/15 | 968 帧 | 168 帧、168 帧和 90 帧 |
| HEVC Main → NV12 | 14 通过 10/10 | 598 帧 | 144 帧和 90 帧 |
| HEVC Main10 → P010 | 15 通过 10/10 | 598 帧 | 144 帧和 90 帧 |

- 强制硬解只统计独立工具报告 `hardware=1` 且 `in/out/pic` 增量与帧数相等的会话。2,164 帧的 PTS 和可见像素 SHA-256 与 FFmpeg 软解一致，包括 1080p 和 B 帧。
- 播放器读取窗口可见状态以及 AVPlayer 的输出。独立回读 A690 的两张纹理，894 帧均与 CPU 读取的同一像素缓冲和软件参考相符。无重复或旧帧。这个检查不能覆盖面板扫描时的瞬态闪烁。
- 三种格式交替及重复播放的一次启动中，`in=out=pic=1752`，会话 `34/34`，`maps=bytes=0`，错误和丢帧计数均为零。播放器可能额外开预读会话，不能用全局计数代替独立工具逐帧验收。Safari/WebKit、系统壁纸、4K 实时播放和长时间连续播放仍需单测。

## 构建和启用

先按[构建指南](../../REPRODUCE.md)准备锁定版本依赖、固件及匹配的 Shared.raw。下面的命令在仓库根目录执行。构建机需要 FFmpeg 和 ffprobe。

```sh
make fetch
make mesa
make local-nm-rotate
python3 tools/fetch.py --video-planes
make check-candidates
python3 -B tests/check_iris.py
python3 -B tests/iris_vt_suite.py --tsan
python3 tests/verify_iris_samples.py
export GK3_NM_BUNDLE_DIR="$PWD/.build/nm_a690_plugin/m9-$(date +%Y%m%d-%H%M%S)"
python3 tools/_lib/build_nm_a690_plugin.py --ws-gmem --ws-capture-fix \
    --sync-video-planes --work-dir "$GK3_NM_BUNDLE_DIR"
python3 tools/build_kernel.py --iris-vt
```

已有匹配的 Wi-Fi 产物可加 `--skip-wifi`。显卡插件、内核与信任缓存保持同一包。测试槽保留独立恢复入口。对照仓库日用参数，测试配置将 `gkh` 改为 8 并追加下列选项。若已有同名参数只保留一份。

```sh
flags="$(sed 's/gkh=7/gkh=8/g' board/gaokun3/configs/rework-daily.args) gk-dpu-rot=1 gk-vfw=1 gk-vt=1"
python3 tools/esp_export.py --efi-dir .build/efi/pair --tcblaunch /path/to/tcblaunch.exe \
    --output .build/esp-video --boot-args "$flags"
```

`gk-vfw=1` 选择独立固件域，`gk-vt=1` 开启内核自动注册。首次启用前把固件传到目标系统并安装。目录须由 root 拥有。使用[板级固件清单](https://github.com/gaokun3/firmware/blob/922f5fb76687908e2971b4c8880ee4becad9c03e/firmware/SHA256SUMS)的 `qcvss8280.mbn`，2,035,748 字节，SHA-256 为 `06f9ff1fb6f547055bf25b5591feb62b024dff7c9022ac4cd1c628e57f6dbd3f`。内核校验实际读入的固件、ELF32 段和样本。

```sh
sudo install -d -o root -g wheel -m 0755 /private/var/db/gaokun-video
sudo install -o root -g wheel -m 0444 firmware/qcvss8280.mbn /private/var/db/gaokun-video/
```

重启后无需用户态任务或测试片。内核采用 [TB710FU 的一次性工作线程](https://github.com/limingerf/UniXNU-tb710fu/blob/4c507c15b5932aa0f6319bbe3704688d684a1dbd/package/Tb710fuIris/Tb710fuIrisVideo.cpp#L752-L765)和[一加 Pad 2 Pro 的启动参数开关](https://github.com/yzddmr6/onepluspad-2pro-macos/blob/190aa67ffd3069f0e4b33e0123f2e9b8c246e615/drivers/soc/video/Sm8750Video.cpp#L1786-L1789)。Data 已挂载、WindowServer 开始输出且 A690 就绪后，通过上电前检查后只执行一次阶段 6。它包含时钟、SMMU、固件校验和 HFI 握手，开关 H.264、HEVC 空会话后释放映射和电源，再发布解码服务。应用首次解码时按需唤醒 VPU。

```sh
sysctl -n kern.gaokun_vt_boot
sysctl -n kern.gaokun_vt_info
```

- `kern.gaokun_vt_boot` 为 0 表示尚未启动或未开启，1 表示初始化中，2 表示注册成功，负数为失败码。此节点只存在于支持自动初始化的 VT 内核。失败后不会反复上电，先读 `sysctl -n kern.gaokun_video_info`。
- `up=1 mask=7 pv=2` 表示三种格式已开放。这里的 `mask` 是公开的格式集合，自动初始化不生成帧验证记录。播放前 `runs=0` 是正常状态。有些进程会缓存首次查询结果，必要时重新启动播放器。
- 要关闭自动注册，移除 `gk-vt=1` 后重启。要跑完整回归，保留 `gk-vfw=1`，按下文准备样本，在手动模式执行[启用脚本](../../tools/iris_vt_start.sh)。服务注册后独占设备到下次重启。

### VP9 硬解

在现有 `gk-vfw=1 gk-vt=1` 后追加 `gk-vp9=1`，重启后应看到 `up=1 mask=1f pv=2`。去掉 `gk-vp9=1` 重启即可恢复三种原有格式。开机自检与手动诊断的范围不变。核对结果时单独排除其他播放器或系统预览同时开启会话的测试。

复用 QcomIris 的 VP9 原始帧和超帧传递、[一加平板采用的 vpcC 校验](https://github.com/lenzhang/UniXNU-xiaomipad8pro/tree/3365412ecd7bfe63fd7a7c83e309a25c8bec6119)和同机 Linux 的 Gen1 缓冲计算。测试范围为 MP4 中带 `vpcC` 的 4:2:0 Profile 0（8 位 NV12）与 Profile 2（10 位 P010）。应用需在查询能力前调用 `VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9)`。实测跳过注册会返回 `-12906`。注册可能额外产生一帧探测，检查工具在注册完成后才取计数基线。

复测时将下方 FFmpeg 命令的 `-c:v libx265 -tag:v hvc1` 换成 `-c:v libvpx-vp9 -tag:v vp09 -speed 5` 并删除 `-bf 3`。8 位另改用 `yuv420p`，检查和播放时均去掉 `--p010`。浏览器能否选用这一路径需要单独核实。

### 上电前返回 `-102`

先读 `kern.gaokun_video_info` 和 `kern.gaokun_vt_info`。旧版阶段 17 遇到温度拒绝会锁定 `up=0 fault=66`，其中 `66` 是十六进制的 102。旧日志没有保存当时的温度和通道有效位，仅凭稍后读到的温度无法排除采样不完整。

- `tsens=有效位/峰值` 记录本次 GPUSS 采样，`vpu_dC` 是 TSENS2 第 8 路视频温度，温度单位为 0.1°C。`mtpl` 通常是系统热压力。有效位必须为 `ff`，GPUSS 峰值必须为正。
- 手动诊断仍要求 GPUSS 不超过 55°C。自动注册和应用开流要求 GPU、视频单元均低于板级 SoC 首档升温阈值 75°C，热压力低于 3。`gk-therm=0` 时单独对传感器快照套用同一组阈值，`mtpl` 显示本次即时档位，不发布系统热压力。缺视频温度、缺压力或快照不全时，GPU 和已知的视频温度均不得超过 55°C。已知高压档位仍会拦截。频率上限仍为 444 MHz。
- 只有尚未上电、没有活跃会话和 DMA 资源的温度拒绝允许重试。开机阶段由桌面任务在至少 5 秒后重查。运行时服务保持注册，至少 1 秒后由下一次打开重查。已经退到软件解码的播放器可能需要重新开流。固件、映射和时钟故障仍按原策略停止。
- 复测应在温度允许后重新打开同一短片，确认 `runs` 增加、`in/out/pic` 同步增长、`fault=0`，停止播放后 `maps=0 bytes=0`。不要将软件回落或单独的 `up=1` 计作成功。

## 复测应用层

构建机编译下列两个工具，复制到平板。用无音频、逐帧变化的短片，避免其他播放任务干扰计数。示例为 HEVC Main10。Main 改用 `yuv420p` 并去掉两个 `--p010`。H.264 另将 `libx265 -tag:v hvc1` 换为 `libx264`。

```sh
ffmpeg -f lavfi -i testsrc2=s=1920x1080:r=30 -frames:v 90 -c:v libx265 -tag:v hvc1 \
    -pix_fmt yuv420p10le -g 48 -bf 3 -movflags +faststart clip.mp4
xcrun clang -arch arm64 -O2 -fobjc-arc -fblocks tests/gaokun_vt_check.m \
    -framework Foundation -framework AVFoundation -framework VideoToolbox \
    -framework CoreMedia -framework CoreVideo -o gaokun-vt-check
xcrun clang -arch arm64 -O2 -fobjc-arc -fblocks tests/gaokun_vt_play.m \
    -framework Metal -framework Cocoa -framework AVKit -framework QuartzCore -framework IOSurface \
    -framework AVFoundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo -o gaokun-vt-play
```

VP9 4K 强制硬解复测使用如下无音频短片。10 位时将 `yuv420p` 换为 `yuv420p10le`，测试命令加 `--p010`。

```sh
ffmpeg -f lavfi -i testsrc2=s=3840x2160:r=30 -frames:v 30 -an -pix_fmt yuv420p \
    -c:v libvpx-vp9 -threads 6 -row-mt 1 -tile-columns 2 -speed 6 -auto-alt-ref 0 \
    -lag-in-frames 0 -b:v 0 -crf 34 -tag:v vp09 -movflags +faststart clip.mp4
```

在平板已登录桌面执行。先用[强制硬解检查](../../tests/gaokun_vt_check.m)核对 VT 硬件属性、回调和计数，再用[播放检查](../../tests/gaokun_vt_play.m)核对纹理复用。保持窗口可见。播放检查适用于短于 20 秒的动态测试图，静止或重复画面会被标成旧帧。

```sh
./gaokun-vt-check --gaokun --p010 clip.mp4 > decode.log
./gaokun-vt-play clip.mp4 --p010 > playback.log
sysctl -n kern.gaokun_vt_info
```

将两份日志传回构建机，用同一文件进行软件解码对照。播放工具不公开 VT 硬件属性，所以两项验收缺一不可。

```sh
python3 tests/verify_vt_output.py --gaokun clip.mp4 decode.log
python3 tests/verify_vt_output.py --playback clip.mp4 playback.log
```

## 分阶段诊断

仅在没有 `gk-vt=1` 的手动模式下执行。将样本和脚本复制到平板。下面的完整回归依次运行阶段 1–6，阶段 13–15 各三轮，全部通过才执行阶段 16。只测 H.264 时把 `all` 换成 `h264`，期望 `mask=1`。

```sh
sudo install -o root -g wheel -m 0444 tests/fixtures/iris/*.au /private/var/db/gaokun-video/
sudo sh tools/iris_vt_start.sh all
```

若要逐项定位，改为在同一次启动中按下表执行，每步检查 `kern.gaokun_video_info`。任一步失败就停止。遇到 `pin=1`、`live=1`、`hold=1` 或已上电但 `off=0`，正常重启后排查。

| 阶段 | 命令 | 核心检查 |
| --- | --- | --- |
| 1 | `sudo sysctl -w kern.gaokun_video_probe=1` | 只读，固件路由保留，DMA、ARP 与 CB101 空闲。未上电时 `iris=0` 正常。 |
| 2 | `sudo sysctl -w kern.gaokun_video_power=2` | 时钟开关后 `result=0 off=1`。 |
| 3 | `sudo sysctl -w kern.gaokun_video_power=3` | `ver=60100608 pwr=2`，CB102 未使用。 |
| 4 | `sudo sysctl -w kern.gaokun_video_power=4` | `wc=256/6 wr=6 reset=1`，六个窗口初值为零，`api=39f/0`。 |
| 5 | `sudo sysctl -w kern.gaokun_video_power=5` | 固件握手，`pos=7/7 rx=2`，`image` 非空。 |
| 6 | `sudo sysctl -w kern.gaokun_video_power=6` | 两次 INIT、END 都收到匹配确认，`pos=23/23 rx=6 sessions=2 err=0`。 |

阶段 5、6 均需 `result=0 off=1 gf=0 res=1 rel=1 pin=0 live=0 noc=0 back=1 hold=0`。测试内核 `09d22854` 读到 `14:video-firmware.1.1-e736ad69a1da5570e3e99dd81cc5f55075111fe9`。在 gkh=8、120 Hz 下，面板翻页持续增加，`uerr=0`。不满足实测交接条件的固件会被拒绝。

阶段 6 通过后，用 `sudo sysctl -w kern.gaokun_video_power=N` 选择一个测试。7、8、9 分别是 H.264、HEVC Main、Main10 单帧，10、11、12 是对应的四帧序列。开始帧测试后，直到下次开机，都不能再用没有数据域的阶段 3 唤醒硬件。

- 检查 `int206` 中断数及唤醒数，核对 `in/out/pic` 均为 1 或均为 4。成功还需 `exact=1`，`matches` 单帧为 1、四帧为 f。对每张画面按时间戳选择对应的完整 SHA-256 比较。`sum` 仅展示最后一张摘要的前 32 位。释放条件与阶段 5、6 相同。
- `-225` 表示等待回复超时。记录 `boot`、`msg`、`copy`、`missed`、`q` 和 `end`。本机失败时 `copy=2`，CPU 读回的压缩数据保持原样，消息队列读写位置相同，没有积压回复。它不能证明设备侧读到了相同内容。
- 首版完成 H.264 后再次上电出现 `GFSR=0x80000002`、`GFSYNR1=0x2a00`。现在先建立 CB101、绑定两个别名并映射队列与所需工作区，再给 VPU 上电。两路 GDSC、PLL 及相关时钟确认关闭后才拆映射。在后续测试内核上未再观察到该故障。

帧诊断额外复用 [Linux Venus 的调试队列](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/media/platform/qcom/venus/hfi_cmds.c)请求 ERROR 和 FATAL 级消息。超时时也会检查 SFR。仅保留 `fwdiag=请求已发/消息类型/队列关键词/SFR关键词/无效包数`，不打印固件原文。两个关键词字段是十六进制位图，从低到高依次是 hung、BSE WD、VSP 1、VPP 1、CCE 1、timeout、assert、memory、buffer、corrupt、parse、unsupported、fatal、watchdog、slice、page fault。匹配到词只提供线索，零值也不能证明固件正常。常规 VT 播放不开调试队列。

阶段 13–15 按 H.264、Main、Main10 顺序，检查 `sessions=3 verified=12 exact=1 matches=f rebind=2 hwmode=f`。资格位依次为 1、2、4，同一格式后续失败会被撤销。每种格式重复三次通过后才手动执行 `sudo sysctl -w kern.gaokun_video_power=16`。H.264 是必选项。HEVC 要求两个位深都通过。

## VideoToolbox 编码实验

仅面向 SC8280XP、26C62 和仓库锁定的 Iris 固件。保留一个可用的日用内核和独立恢复项。实验构建沿用 `gk-vfw=1 gk-vt=1`。`--iris-encode`（兼容旧名称 `--iris-avc`，两种拼写均注册两种编码器）与合成样本专用的 `--iris-arp-check` 互斥。后者不向应用提供编码接口。构建方法如下。

```sh
python3 -B tests/check_iris.py
python3 -B tests/iris_vt_suite.py --avc --tsan
python3 -B tools/build_kernel.py --iris-vt --iris-encode
```

硬件编码支持 H.264 和 HEVC Main（8 位）。IrisMedia 和 VtHost 沿用固定版本的 [QcomIris](https://github.com/UniXNU/QcomIris)，板级会话使用 [Linux Gen1](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/media/platform/qcom/iris/iris_hfi_gen1_command.c) 的报文和缓冲计算。通过应用自己的 IOSurface 客户端交接 NV12 到驱动的对齐缓冲区。固件编码采用 CB101，ARP 单独绑定 CB15 的 0x2a04 和 0x2e04。同一会话固定为 420v 或 420f，不使用 B 帧。关闭时必须确认固件 END。丢失确认后，只有在复位和总线排空成功时才由工作线程回收。有未完成的 DMA 则保留到重启。

多路编码共用一个 CB15 页表。按照[同机 Linux 的地址布局](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/media/platform/qcom/iris/iris_buffer.c)，每路的 ARP 地址间隔 256 KiB，各映射 208 KiB，余下 48 KiB 不映射。首个编码器启动时预建 8 个槽，最后一个会话退出后撤销。8 是地址槽上限，实际并发还受固件、内存和处理能力约束。只有收到对应的 END 才能归还槽位。

`kern.gaokun_avc_info` 沿用原名。`avc` 与 `hevc` 只计固件输出的有效图像，二者相加应等于 `pic`。`deferred` 计等待工作线程接帧后才确认的请求，`arp` 计占用的工作区。并发时 `fmt` 只反映最近一次表面查询，量化范围按各客户端的输入和各自码流核对。

### 应用验收

在 Mac 上构建[独立客户端](../../tests/gaokun_vt_encode.m)，再复制可执行文件到已启动编码内核的平板。

```sh
xcrun clang -arch arm64 -mmacosx-version-min=13.0 -O2 -fobjc-arc \
    -framework Foundation -framework VideoToolbox -framework CoreMedia -framework CoreVideo \
    tests/gaokun_vt_encode.m -o gaokun-vt-encode
codesign -f -s - gaokun-vt-encode
```

独立测试会生成会移动的灰阶条。测试期间避免其他程序同时编码，以免并入全局计数。先看 `kern.gaokun_avc_info`，再执行下列命令。首次测试用 `video`，全范围另用 `full`。末尾可选参数是强制 IDR 的帧序号，从 0 开始计。

```sh
sysctl -n kern.gaokun_avc_info
./gaokun-vt-encode 1280 720 60 video 12 >sample.h264 2>sample.log
sleep 2
sysctl -n kern.gaokun_avc_info kern.gaokun_vt_info >>sample.log
```

必须核对客户端退出状态并在 Mac 上执行 `python3 -B tests/verify_iris_vt_avc.py sample.h264 sample.log --force 12`。没有强制关键帧时省略 `--force 12`。验证器比对码流量化范围、关键帧位置与固件命令计数。客户端强制硬件、按原始时间戳校验回调，用 AVCC 样本拼成 Annex B。验证器用 FFmpeg 软件解码后按顺序核对灰阶，检查输出帧数和编码器专属计数。`hardware=1` 但 `submitted=0` 表示仍未送入固件，不能作为成功。退出后 `sessions` 两边应相同、`arp=0`，最后一个视频会话结束后 `maps=0 bytes=0`。码流为有损输出，像素允许小幅误差。

HEVC 测试在尺寸前增加 `hevc`，例如 `./gaokun-vt-encode hevc 1920 1080 180 full 17 >sample.hevc 2>sample.log`。用 `--force 17` 验证该文件。双路测试在同一台平板上同时启动两份客户端。先建空目录，在目录里运行。

```sh
sysctl -n kern.gaokun_avc_info >pair.stats
./gaokun-vt-encode 1280 720 900 full >pair.h264 2>pair-a.out & a=$!
./gaokun-vt-encode hevc 1920 1080 900 video >pair.hevc 2>pair-h.out & b=$!
while kill -0 "$a" 2>/dev/null && kill -0 "$b" 2>/dev/null; do
    sysctl -n kern.gaokun_avc_info >>pair.stats
    sleep 0.15
done
ac=0; hc=0
wait "$a" || ac=$?
wait "$b" || hc=$?
echo "exits=$ac,$hc" >>pair.stats
sleep 2
sysctl -n kern.gaokun_avc_info kern.gaokun_vt_info >>pair.stats
```

把文件复制回构建机，分别验证。两条码流应各有 900 帧，且实际重叠时间内两种计数都在增长。

```sh
python3 -B tests/verify_iris_vt_avc.py pair.h264 pair-a.out --pair-stats pair.stats
python3 -B tests/verify_iris_vt_avc.py pair.hevc pair-h.out --pair-stats pair.stats
```

### 低延迟编码与高性能屏幕共享

在支持该选项的 Mac 上选择「高性能」和一台虚拟显示器。先在平板上启用「屏幕共享」或「远程管理」，只授权所需的账号。连接时实体屏幕可能变黑，验收看 Mac 上的共享窗口。[Apple 的连接说明](https://support.apple.com/zh-cn/guide/mac-help/mchl1883115d/mac)列出了所需的 UDP 端口。

如果已登录却没有首帧，在平板的「系统设置 → 隐私与安全性 → 本地网络」查看 `ScreensharingAgent` 和 `avconferenced`。如果系统列出这两个服务，确认是否允许它们访问当前局域网。客户端「屏幕共享」有单独的开关。实测两个服务被拒绝时，独立 UDP 测试已通过，实际会话仍在两个 UDP 端口收发 0 字节。允许这两项后，Mac 收到了首帧。内核修复了 XNU 单独按签名标识匹配应用规则的错误，保留本地网络授权策略，不会替用户授权。

可以单独检查低延迟编码。将下列命令生成的两个文件复制回构建机，用前述验证器加 `--force 17` 核对。去掉 `hevc` 并改用 `.h264` 后缀可验证 H.264。

```sh
./gaokun-vt-encode --low-latency hevc 1280 720 120 video 17 >rt.hevc 2>rt.log
sleep 2
sysctl -n kern.gaokun_avc_info kern.gaokun_vt_info >>rt.log
```

- 低延迟模式使用系统 RTVC 包装器。部分系统的外层硬件属性返回 `-12900`，客户端记作 `hardware=-1`。仅当 RTVC 标识、相同编码格式的 VPU 完成数、参考帧报告数、回调、时间戳和独立像素回解均匹配时才算通过。显式 `hardware=0` 仍失败。普通编码仍要求 `hardware=1`。
- `dpb` 的四个数字分别是 DPB 配置、请求附加、显式设置、输出报告。报告保留有限的参考帧历史。Gen1 硬件只使用最近的可用参考帧。如果应用要求的参考帧已不可用，驱动请求新的关键帧并增加 `refresh`。未启用固件手动长时参考模式。
- 高性能共享使用 HEVC Main 8 位。实测系统将一个桌面拆成四条，`hevc` 计条带，不能直接当桌面帧率。只有全范围、请求 DPB 的 HEVC 宽条带使用受限的量化参数，`quality` 记录设置成功次数。普通录屏不使用该配置。编码不支持 HEVC Main10 或 4:4:4。
- 如果阶段 17 上电前报告 `result=-90`，检查 GPU 供电条件和启动日志里的中断记录。只有尚未投票、会话和 DMA 全空时，运行时才允许冷却一秒后由下次请求重新检查。GPU 故障持续存在时仍会拒绝新会话。

### 断开后的检查

断开共享并等待数秒，在没有其他编解码会话时检查 `kern.gaokun_vt_info` 和 `kern.gaokun_avc_info`。应看到会话两侧相等、`arp=0`、`maps=0 bytes=0`。活跃的高性能共享会占用编码槽，不能在连接时要求它归零。

早期 `309232fe` 在一次长连接结束时出现 `hoststage=83`、两次输出应答超时和一个未释放的编码槽。同时挂载和系统登录都停滞，需要强制重启。日志无法确定整机卡住的原因。主机测试只复现了应答丢失和槽位占用。

后续版本在编码消息发送失败或最终分片超过两秒没有收到应答时终止受影响的编码会话，走正常停流和结束路径。无需等待失去响应的客户端主动关闭。主机回归 `no-reply` 保持客户端存活，检查固件会话、映射和槽位均已归还。此检查不覆盖整机卡死。

修订内核 `b907d46a` 在 26C62 上完成一次高性能共享、动态分辨率切换和两个 60 秒动画窗口测试，实际收到 3840×544、2560×400 两种 HEVC 条带。期间平板多输出 23,008 条。正常断开后编码会话 47/47、VT 会话 65/65、`fault=0 arp=0 maps=0 bytes=0`。开机热压力保护期间已有两次主机接口错误，后续计数没有新增。再开 HEVC 低延迟会话，60 帧全部通过。该版本的并发双编码各 900 帧，录屏各 155 帧，硬解及回放全部通过。未在真机故意阻断应答。

### 系统录屏和回放

[录屏检查](../../tests/gaokun_vt_record.m)通过 ScreenCaptureKit 的 SCRecordingOutput 只录制自己的移动测试条，不读取其他窗口、桌面、光标或音频。先在 Mac 上编译。

```sh
xcrun clang -arch arm64 -mmacosx-version-min=15.0 -O2 -fobjc-arc tests/gaokun_vt_record.m \
    -framework AppKit -framework AVFoundation -framework CoreMedia -framework ScreenCaptureKit -o gaokun-vt-record
codesign -f -s - gaokun-vt-record
```

在平板的已登录图形会话中运行，每次使用新的文件名。`show` 模式只显示 60 秒动态窗口，适合单独检查屏幕共享。

```sh
./gaokun-vt-record hevc "$PWD/record-hevc"
./gaokun-vt-record avc "$PWD/record-avc"
./gaokun-vt-check --gaokun record-hevc.mov >record-hevc.mov.decode
./gaokun-vt-check --gaokun record-avc.mov >record-avc.mov.decode
```

把 MOV、日志和回放检查结果带回 Mac 后执行以下命令。

```sh
for mode in hevc avc; do
    python3 -B tests/verify_vt_record.py "$mode" "record-$mode"
    python3 -B tests/verify_vt_output.py --gaokun "record-$mode.mov" "record-$mode.mov.decode"
done
```

### 高性能共享实测

26C62、内核 SHA-256 前缀 `309232fe`。一台 Mac 通过「高性能」连接平板，动态分辨率开启，一台虚拟显示器，窗口实际大小。客户端收到了 HEVC 画面，平板 `hevc`、`dpb` 和 UDP 发送计数同步增长。对同一个系统设置页面和合成动画进行目视检查，中文小字和移动数字的边缘明显改善。

| 平板发送端，2560×400 HEVC 条带 | `0637909c` | `309232fe` |
| --- | ---: | ---: |
| 视频码率均值 | 7.1 Mbps | 48.2 Mbps |
| 每秒发出的条带 | 226.0 | 208.0 |
| 每秒丢弃的条带 | 1.1 | 10.4 |

两次均运行 `show`，各取 31 个输入超过 30 条带/秒的系统统计样本。两次网络自适应目标码率也有差异，结果只代表本次局域网。条带包含重复画面，不能折算成实际桌面帧率。更清晰的版本占用更多带宽，弱网或需要控制实体屏幕时优先用标准模式。

同版的独立低延迟测试中，720p H.264、HEVC 各收到 120 帧，其中 5 个关键帧，强制第 17 帧生效。另测全范围 2560×400 HEVC 60 帧。普通双路并发各 900 帧，ScreenCaptureKit 录屏 H.264 153 帧、HEVC 156 帧，AVAssetWriter 两种格式各 90 帧。四个文件的硬件回解时间戳和可见像素哈希均与软件回解一致。H.264、HEVC Main、Main10、VP9 Profile 0、2 各通过 90 帧硬解。

### 实机与主机证据

26C62、内核校验和前缀 `8ba75003` 的实测结果如下。

| 项目 | 结果 |
| --- | --- |
| 双路同时编码 | 720p H.264 全范围与 1080p HEVC 视频范围各 900/900。修订前出现队列已满，修订后 106 次延后确认，错误为 0 |
| HEVC 编码和 VP9 解码同时工作 | 1080p HEVC 900 帧，VP9 90 帧，重叠采样确认两路均在推进 |
| 高分辨率及强制关键帧 | 横竖屏 HEVC 及横屏 H.264。3840×2160 各 90 帧，在序号 20 处输出 IDR。未验收长时间 4K 负载 |
| 独立客户端与 AVAssetWriter | PianoVideo 两种格式各 90 帧编码回解。1080p 30 fps MP4 各 90 帧写入并硬解 |
| ScreenCaptureKit 录屏 | 1280×720 H.264 152 帧、HEVC 153 帧，编码计数与文件一致。两段均通过硬解回放及软件解码逐帧时间戳、可见平面哈希对照 |
| 硬解回归 | H.264、HEVC Main、Main10 和 VP9 Profile 0、2 各 90 帧通过 |

标准屏幕共享单独核验远端画面与输入响应。测试期间编码计数未增加，不能据此宣称 Apple 标准共享调用了 Iris。这里的 HEVC Main10 仅指解码。

AVPlayer 播放刚写入的 1080p H.264 和 HEVC MP4 以及独立的 Main10 样片时，每组 90 帧用了 18 个 IOSurface。三组 Metal 可见平面读回及时间戳均与软件解码一致。并发测试、硬解回归和播放完成后，驱动记录 69/69 会话、0 映射、0 流错误、0 丢帧。

### 早期 H.264 单路试验记录

- `d725de99` 通过 `420v` 的 512×256、1280×720、1920×1080、2560×1600 和 1600×2560 真机测试，最长单次 180 帧。独立的 PianoVideo 客户端以 `--props none` 测出 8 帧编码、回解通过。该版本仍有 `420f` 初始化、应用属性和强制关键帧的问题。经端口交接成功的查找也会抬高 `hosterr`。
- 内核 SHA-256 前缀 `99748d25` 在 26C62 真机上按首帧选择量化范围。1280×720 的 `420v` 和 `420f` 各 60 帧，分别在第 12 和 18 帧请求 IDR。两个码流的范围与关键帧位置均经软件回解核对。系统传入的属性名为 `EncoderForceKeyframe`，兼容 `ForceKeyFrame`。`keys` 三项依次统计带帧选项的请求、识别的强制关键帧请求、成功提交的 HFI 同步帧命令。
- 同一版另测 1280×720 连续 180 帧、1920×1080 和 2560×1600 各 60 帧、1600×2560 共 30 帧。PianoVideo 独立客户端 `--props app --force-idr 18 --require-hw` 硬编和回解均为 90/90，`keymiss=0`，部分非必需属性仍不支持。AVAssetWriter 写出 1920×1080、30 fps、90 帧的 H.264 MP4，独立软解顺序正常。随后 H.264、HEVC Main、Main10、VP9 Profile 0 和 2 分别通过 90 帧硬解，逐帧核对 PTS 及可见平面哈希。静置后 `maps=0 bytes=0 hosterr=0 sessionerr=0`。
- 修订版内核 `c0dba94b` 将单路限制提前到会话准备阶段，统一帧率上限为 120，调整间隔时同时遵守帧数和时长限制。常规六组码流与 `99748d25` 逐字节一致。PianoVideo、AVAssetWriter 与上述五种硬解回归再次通过。另用 720p 全范围及 1080p 视频范围各编码 900 帧，期间各启动一次 VP9 硬解。1080p 运行时确认两个会话重叠，编码与解码计数都在增长。
- 第二路强制硬件编码在第一路占用时创建返回 `-12903`，诊断计数新增一次 `hosterr=1 hoststage=91/16`（设备忙），第一路 1080p 的 900 帧通过回解。随后同样的 512×256 请求单独运行，30 帧通过。最终 `sessions=32/32 maps=0 bytes=0 fault=0 sessionerr=0 arp=0`，其中 `arp` 由编码专用计数器提供。
- 编码输出缓存同步失败时停止当前会话收帧并返回错误，故障槽不再交给固件。CB15 与 CB101 的保留槽由各自的有效位计数，ADSP 与 SLPI 复查时校验对应槽号、SID 和路由。主机模拟覆盖四个槽位的 16 种保留组合、同步失败回调、两种停流顺序与资源回收。未在实机主动触发硬件故障。
- 上述应用均输入合成图像，尚未验证屏幕共享会选择此编码器。HEVC 编码和长期多程序负载不在本轮验收范围内。
- 硬件解码服务曾出现 `fault=221006`。只有确认本次 FLUSH 应答丢失、原会话清空、硬件与 DMA 全部关闭且冷却时间已过后才允许新请求重试。没有停机证据或遇到其他硬件故障时仍拒绝重启视频核心。

## 独立内核诊断记录

**以下试验使用独立诊断内核**。不要仅打开 `QCOM_IRIS_ENABLE_ENCODER`。同机 [Linux Iris](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/media/platform/qcom/iris/iris_buffer.c) 的编码器把 ARP 单独映射至 [CP non-pixel 域](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c)，和普通图像缓冲分开。阶段 1 在 SMMU 巡检通过时额外查询 `mpassign`。1 表示固件声明支持内存归属切换，0 表示未声明，-1 表示查询失败。查询不转移页面，不证明实际转移可行。

- `python3 -B tests/check_iris.py` 包含[编码回归](../../tests/video_encode_host.c)。[适配脚本](../../tools/_lib/iris_encode.py)在独立临时目录提取锁定版本的 Gen1 报文、缓冲大小计算和 Linux ARP 回收逻辑。SCM、地址翻译和槽分配由主机模拟。覆盖可见尺寸与对齐尺寸、NV12 两个平面、时间戳、单会话与 8 个槽、映射失败及页面归还失败。单独运行可用 `python3 -B tools/_lib/iris_encode.py`。
- 专用实验内核已验证同机 Linux 的 CB15 独立映射、失效与退出恢复。不能把 ARP 借道 CB101。归还失败的页面不能重新分配。下列记录依次覆盖基础权限、空会话、单帧和多帧回解。

### 仅供本地实验的内存归属检查

`8fe99a10` 在平板上做了一次独立测试。新分配 16 KiB 的空白页模拟页表，另一块 208 KiB 空白内存模拟按 16 KiB 页粒度向上对齐的 ARP 工作区。`grant=6 back=6 hold=0 bridge=1/1` 表示两种权限申请与归还都成功，共享桥已删除，没有隔离残留。前后 `fsr=0`，CB15 与两路视频流路由不变。本次没有启动编码、建立 CB15 映射或开启全局共享桥。

仅在专门的临时内核上，构建时同时传 `--iris-vt --iris-arp-check`，启动参数仅保留视频项 `gk-vfw=1`，移除 `gk-vt` 和 `gk-vp9`。进入桌面应为 `kern.gaokun_vt_boot=0`。先将下次启动恢复为已验证的日用内核。下列命令限 root 和独立实验内核。每次命令后立即读取 `sysctl -n kern.gaokun_video_info`，其他视频探测会覆盖上一行。

- 只查权限时用 `sysctl -w kern.gaokun_video_arp=1`。同次启动不再执行映射试验。
- 做完整映射试验时先用 `sysctl -w kern.gaokun_video_arp=2` 只读检查 CB15，再用 `sysctl -w kern.gaokun_video_arp=3` 做一次挂接和撤销。两次检查之间原寄存器、翻译状态或路由发生变化时停止。原 TTBR 可能非零，只作为不透明值保存和回读，不能用来访问内存。没有获得两路 SID 的独占权时拒绝写入。
- `76666eee` 真机读到 `cb=8/0 seen=52/52 attached=2 restored=1`，`grant=6 back=6 hold=0 bridge=1/1`。只映射 208 KiB 的私有工作区，SID 为 `0x2a04` 和 `0x2e04`。退出后 161 个槽仍空闲，CB15 的 CBAR 恢复到 `0x20000`，全局无故障。同一次启动再测阶段 4、5、6、13，三次 H.264 解码会话共校验 12 帧。此测试未执行编码 DMA。
- 试验中发现切换到 64 位翻译格式后，FSR 的 [FORMAT 位](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/iommu/arm/arm-smmu/arm-smmu.h#L201-L224) 可读成 `0x400`。清理时仅忽略格式位 10 和 9，故障或未知位仍保留资源直至重启。

### H.264 空编码会话

实验内核 `764437e2` 在 CB15 映射及撤销通过后，依次完成阶段 4、5、6。`kern.gaokun_video_arp=4` 使用相同的时钟、电源及固件域检查，重新验证两个解码会话，再单独发送 Gen1 AVC 编码会话 INIT 和 END。真机得到 `probe=enc-avc opened=1 closed=1 pos=31/31 msg=20007 err=0`，`off=1 rel=1 pin=0 gf=0`。随后阶段 13、14、15 各校验 12 帧。要求应答中的会话编号与命令匹配，拒绝旧的解码会话回复。

这一步对应同机 Linux 的 [session_open](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/media/platform/qcom/iris/iris_vb2.c#L136)。尚未执行 STREAMON，没有提交 ARP 或图像，没有产出码流。系统仍只发布解码能力。

### 单帧硬编回解（历史测试）

`4e992f78` 在独立启动中通过映射、阶段 4–6 和空会话后，将 `kern.gaokun_video_arp` 设为 5。它生成 512×256 NV12 灰阶图，普通工作区走 CB101，ARP 的 204800 字节独立走 CB15，且只在固件域就绪后挂接。结束时先确认 VPU 停止和 NoC 排空，再拆映射、还原寄存器和归还内存。任何一步失败均不提供输出。

实测 `in=1 out=2 pic=1 filled=251 eos=1 pts=41000`。两个非空缓冲包含参数集和一帧 IDR。通过 `sudo sysctl -b kern.gaokun_avc_sample > bars.h264` 取出这个固定图样的输出，再在 Mac 用 `python3 -B tests/verify_iris_avc.py --frames 1 bars.h264` 独立软解。八条灰阶平均值在 24 到 220.03 之间，Y 均方根误差 0.231，UV 为 0。退出后 `grant=6 return=6 holdcp=0 cpr=1`，空闲槽回到 161 个。三种解码回归各 12 帧通过。

实验内核曾因固件调试记录长度 123 字节、写索引仅推进 30 个字而中断。编码实验只对底层已丢到已知写指针的诊断记录限次容错，命令、回复、无进度和索引范围仍严格检查。该内核未注册系统编码服务。

### 四帧硬编与重复开关

`8a49d2ac` 使用 `4506fc6` 日用代码和本地 Iris 实验分支构建。`kern.gaokun_video_arp=5` 在独立内核上生成 4 张逐帧移动的 512×256 NV12 灰阶图。每次打开和关闭都独立上下电，同次开机最多成功 3 轮。每轮只向 root 提供已通过清理检查的固定图样码流。单份上限 16 KiB，超过直接失败。功能未接入 VideoToolbox，不接受应用传入的画面。

1. 按上文使用独立实验内核，关闭 VT 自动启动、保留下次启动的日用版。执行 `kern.gaokun_video_arp=2`、`=3`，确认两条路由和 52 页映射通过且已清理。
2. 按顺序运行 `kern.gaokun_video_power` 的 4、5、6 阶段，再写 `kern.gaokun_video_arp=4`。逐步确认 `result=0` 和资源回收，空会话需 `opened=1 closed=1`。
3. 每轮执行 `sudo sysctl -w kern.gaokun_video_arp=5` 后读取 `sysctl -n kern.gaokun_video_info`。要求 `in=4 pic=4 matches=f eos=1`、`avcrc=0 grant=6 return=6 holdcp=0 cpr=1` 以及 `off=1 gf=0 rel=1 pin=0`。任一项失败即终止，重启回日用版。
4. 在下一轮前执行 `sudo sysctl -b kern.gaokun_avc_sample > bars.h264`，确认非空。将文件传到有 FFmpeg 的主机，运行 `python3 -B tests/verify_iris_avc.py --expect-ippp bars.h264` 核对实际帧类型、顺序与灰阶。所有轮次结束后重启回日用版。

同机 Linux 的 [iris_set_intra_period](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/media/platform/qcom/iris/iris_ctrls.c#L1488-L1524) 说明未设置 GOP 时固件会只输出 I 帧。实测默认四帧均为 I，923 字节。显式设为 29 个 P、无 B 帧后，连续 3 轮均为 IPPP，每轮 715 字节，SHA-256 相同。3 轮共 12 帧经独立软件回解，Y 均方根误差不超过 0.251，色度误差为 0。随后 3 种解码回归共 36 帧通过。上述结果不代表实际桌面内容的压缩率、长时间帧率或屏幕共享兼容性。




`st=2` 是临时桥创建失败，3–6 依次是页表共享、工作区交出、工作区收回、页表收回，7 是删除桥，8 是 CB15 映射或回收失败。出于保守考虑，删除也要求两个返回值都为零。`hold` 位 0、1、2 分别对应控制页、页表、工作区。任一位为 1 都须保留相应页直到重启。`tests/check_iris.py` 用模拟固件验证请求布局与各阶段的失败回收。

应用侧复用 [PianoVideo 的 vtenc-probe](https://github.com/lenzhang/UniXNU-xiaomipad8pro/blob/db63836ae7da5cd70731462f93905010d8fcd364/tooling/native/vtenc-probe.c)。在 Mac 上从该版本检出源码，执行以下命令。

```sh
xcrun clang -arch arm64 -O2 -fblocks -framework CoreFoundation -framework CoreMedia \
    -framework CoreVideo -framework VideoToolbox -framework IOSurface \
    tooling/native/vtenc-probe.c -o vtenc-probe
codesign -fs - vtenc-probe
```

复制到平板后在其所在目录执行。它使用合成图像，不采集桌面。

```sh
./vtenc-probe --list
./vtenc-probe --codec avc --size 1280x720 --fps 30 --frames 12 --format 420v --props none --require-hw
./vtenc-probe --codec avc --size 1280x720 --fps 30 --frames 12 --format 420v --props none --no-hw
```

将 `avc` 换成 `hevc` 可复测 HEVC。旧版 26C62 实测两种编码在强制硬件时都返回 `-12908`，软件模式各输出 12 帧并成功回解。探针的 `PASS` 只说明该次往返通过。硬件验收还须核对 `hw=1`、Iris 编码计数、码流和回收情况，不能把回解计数算作编码。

## 关键差异与踩坑

- Ubuntu 运行时设备树有 [video-firmware 子设备](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/arch/arm64/boot/dts/qcom/sc8280xp-huawei-gaokun3-el2-board.dtso)。默认 PAS 流程缺少 MP_VIDEO_VAR 时返回 `-159`。显式选择子设备后，按 [iris_firmware.c](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/media/platform/qcom/iris/iris_firmware.c) 加载同一固件，拒绝在两条路径间自动重试。
- [固件域](native/GaokunVideoDomain.h)只映射保留区 0x86700000 起的 5 MiB 到 IOVA 0。保持 Xtensa 复位，确认独占后切换现有两条固件别名共用的 S2CR。SMR、CB120 和原有页表保持原样。退出时恢复原路由并禁用 CB102。CB101 单独映射 4 MiB 非一致性队列。Gen1 的 SFR 地址不加 1。实测 `fwfsr=400` 不在 ArmSmmu4K 的故障掩码范围内。
- 首两轮能拿到版本，但 VPU3 通用关机流程等待 0xb0060 超时，`noc=2`。先关 MVS0 也未解决。按 `qcom,sm8250-venus` 的 [IRIS2 venus_halt_axi](https://github.com/gaokun3/linux/blob/fc0dc32e1664ed38a7dc94921d571edeb8f6db72/drivers/media/platform/qcom/venus/hfi_venus.c#L565-L608) 在复位后检查 AON，调试桥写 7 再清零并等确认。两处等待均有超时和异常读检查，再依次关闭 MVS0、MVS0C。
- [适配工具](../../tools/_lib/iris.py)从固定提交复用 QcomIris、SM8550 时钟、UniXNU-sheng 和 Linux Gen1 协议。入口依次是[电源](native/GaokunVideo.cpp)、[队列](native/GaokunVideoDma.cpp)、[加载](native/GaokunVideoBoot.cpp)、[会话](native/GaokunVideoHfi.h)。当前核心频率 240 MHz，后续保持在 444 MHz 以内。

[报文适配](../../tools/_lib/iris_decode.py)使用同机 Linux 的 Gen1 命令、缓冲区表及 QcomIris 兼容层。内部缓冲为 PERSIST、BIN、SCRATCH_1，后者合并 COMV、NON_COMV、LINE。参考图走压缩 DPB，显示图走 NV12 或 P010。[帧诊断](native/GaokunVideoDecode.h)经 SPI 174 / INTID 206 唤醒等待线程排空 HFI。

[板级会话和中断处理](native/iris)只接 Gen1 解码，[宿主适配](../../tools/_lib/iris_vt.py)复用 [QcomIris](https://github.com/UniXNU/QcomIris) 的 IrisMedia、VtHost、VtParavirt 和 UniXNU-sheng 的内存接口。`python3 -B tests/iris_vt_suite.py` 通过实际的会话、HFI 队列和中断处理代码向模拟固件发送请求，检查格式限制、分辨率切换、排空、拖动进度、并发关闭和 DMA 回收。加 `--tsan` 可单独复测线程竞争。模拟结果不能替代真实帧校验。

- 旧版 H.264 单帧仅 9/14，四帧 2/5，首次输入偶发 `0x100b`。按同机 Linux 在固件启动后复位 AHB 桥、交接 MVS0 硬件控制、开启帧间门控。首个序列变化等待 BIN 和 SCRATCH_1 释放确认后重绑。组合改动后四个版本共 36 轮阶段 13 未再复现，未对单一改动做归因。核心保持 240 MHz，上限 444 MHz。Main10 先用 NV12，收到 10 位通知再换为 TP10 UBWC 参考图和 P010 输出。
- 第一版 VT 能出四帧，关闭时却报 `fault=30006 mmu=8`，滞留 15 个映射。大块测试区走整 ASID 失效，512 页以内的释放会调用 ArmSmmu4K 的 TLBIVAL。只允许 CB101 对本域 ASID 和 IOVA 执行这条 64 位写入。CB102 仍不能走此路径。
- AVPlayer 在首个序列事件之前就可能要求排空，曾出现 `hoststage=55/22`。复用 [TB710FU 的双队列检查](https://github.com/limingerf/UniXNU-tb710fu/blob/4c507c15b5932aa0f6319bbe3704688d684a1dbd/package/Tb710fuIris/qcom-iris/kernel/VtHost.cpp)，沿用原有截止时间。申请输出面时采用 [PianoVideo 的锁内停止检查](https://github.com/lenzhang/UniXNU-xiaomipad8pro/blob/db63836ae7da5cd70731462f93905010d8fcd364/package/PianoVideo/vt/PianoVideoVTHost.cpp)。`dbufcancel` 单列已关闭会话的请求。超时、缺少表面、发送失败仍记错。
- 插件复用 [TB710FU 补丁 0008](https://github.com/limingerf/UniXNU-tb710fu/blob/4c507c15b5932aa0f6319bbe3704688d684a1dbd/patches/native-metal/0008-refresh-recycled-video-surfaces.patch)，在命中缓存的非一致性双平面 IOSurface 上重新通知后端，避免复用旧内容。
