# Gaokun3 · TurnipMetal A690

本分支在 26C91 平板上通过了独立 Metal 应用的计算、顶点与片元着色、缓冲复制、IOSurface 双向传输、共享事件和全尺寸离屏绘制测试。桌面使用独立的试验启动项，正式版 M9 和镜像构建路径保持原样。

## 本地构建

用 Apple Silicon Mac 和 Xcode 27.3 运行。需要 Python 3.11 以上、Meson、Ninja、CMake、Mako、PyYAML、LLVM 工具、较新版 Bison 及已安装的 Metal 工具链。将项目的 Mesa 虚拟环境放在 PATH 最前面，从仓库根目录执行。

```sh
python3 -B tools/build_turnipmetal.py
```

脚本在 `.build/turnipmetal` 构建，首次运行获取 [TurnipMetal 1.3.0](https://github.com/yzddmr6/TurnipMetal/tree/0ed185c6b13607e8f5697b3bb485465b33c7b031)、Mesa 41040220 和 LLVM 21.1.8。驱动接口版本取自 [pins/sources.lock.toml](../../pins/sources.lock.toml) 锁定的 Adreno740。上游用到的 Mesa 和 LLVM 版本必须配对，构建目录随补丁、编译器和 SDK 变化重建。应用、编译插件以及驱动均在本机签名。

- 第一阶段的 `query`、`offline`、`transfer`、`image` 针对底层 Darwin 后端。`bounds` 和 `timeline` 用 ASan/UBSan 检查分配、地址边界、包长度、完成通知和事件句柄复用。
- `phase2/test` 使用内存模型。测试只录制并检查命令，不伪造 GPU 围栏。它编译真实 Metal 源码但不向主机 GPU 提交 Adreno 命令。
- `phase2/run` 是普通账户使用的独立应用实验目录。仅在已验证的 Gaokun3 目标机运行。整个目录一并复制，工作目录内须有同次生成的 `metal-app` 和 `TurnipMetal.bundle`。测试程序显式核验设备所属的 bundle，不接受系统默认设备代替。
- `phase2/desktop` 用于桌面实验。保留现有签名和完整性检查，不要把测试文件直接覆盖到日用 EFI 或系统扩展目录。

## 应用实测

在目标机的独立测试目录中顺序执行。每个命令均应退出 0。有图形错误或无响应时停止，保留原版入口。

```sh
set -e
codesign --verify --strict --deep TurnipMetal.bundle
codesign --verify --strict metal-app
for test in compile graphics blit compute triangle surface events desktop
do
    ./metal-app "$test"
done
```

| 验收 | 结果 |
|---|---|
| `compile`、`graphics` | AIR 经本地 TurnipMetal 编译器生成 A690 管线 |
| `blit` | 16 KiB 受保护区填充验证通过 |
| `compute` | GPU 对 4096 个输入执行整数变换，逐项匹配 |
| `triangle` | 自定义顶点和片元着色器绘制全屏三角形，4096 个像素逐项匹配 |
| `surface` | CPU 与 GPU 双向读写同一张 BGRA 共享表面通过 |
| `events` | 通过第二个共享事件句柄等待 CPU 信号，并在 GPU 写入后通知原事件 |
| `desktop` | 连续六次创建 2560×1600 RGhA 共享表面并绘制，每张 4096000 像素均通过 |
| `route` | 仅在同级另放原版 M9 bundle 和发布标记时使用。普通测试进程取得 NMV2MetalDevice，并通过缓冲复制 |

第一次运行完整 Metal API 时，原时间戳路径生成了 A8XX 专有的 CP_BARRIER，平板 GPU 等待失败并卡屏。A6XX 路径按 Mesa 的 tu_query_pool.cc 改为等待空闲，增加顶层命令包检查后通过上述测试。该检查只检测已知不兼容操作和顶层边界，不替代完整的命令校验。

## 桌面试验

在提交后的干净源码树运行 `python3 -B tools/prepare_turnipmetal_desktop.py /path/to/new-tree`，目标必须是新的目录。它仅准备另一份源代码及经过签名验证的测试驱动。按常规 26C91 构建准备该目录的 M9、内核和 APFS 输入，运行构建和 ESP 导出。保持原卷组、设备身份及 M9 回退路径。测试内核要求完全匹配的 GPU addon、信任清单和原版系统卷输入，不能混搭其他内核的文件。

实验内核声明 TurnipMetalDevice。试验插件只对 WindowServer 创建 AdrenoDevice，其他应用通过同目录的原版 NativeAdrenoMetal.bundle 初始化。内核按既有流程在 Data 的 /Library/GPUBundles 安装驱动。回退时原内核继续选择 M9，测试目录可能保留。验证时需同时确认所选内核、WindowServer 实际加载的映像、登录后持续送帧和硬件旋转。注册项或离屏用例通过本身不能证明桌面接管成功。

## 限制与来源

- 应用使用本进程的 TurnipMetal 编译器编译简单的同步管线。系统 MTLCompilerService 不识别临时路径里的插件。尚未覆盖所有异步管线、动态库、反射与编译缓存场景。
- 多条逻辑队列共用一个硬件提交队列，等待围栏后更新完成值。暂不支持任意未来事件依赖、稀疏资源、四环抢占。没有验证高压桌面帧率。
- 地址空间按客户端实际窗口限制，最多 3 GiB，64 KiB 对齐，不跨 4 GiB 边界，内核确认释放后复用。只处理调用方可访问的表面。现有 ABI 的共享内存和上屏路径与原生 TurnipMetal 内核有差异。
- A6XX 命令布局适配参考 [UniXNU-dagu-macos27 的 A650 适配脚本](https://github.com/huakai2253/UniXNU-dagu-macos27/blob/efd0b614c4cd56bb7bf6f47a36aa1de5672f9ab4/scripts/build-dagu-turnip-metal.py)，遵循 BSD-2-Clause-Patent。保留本机的 A690 芯片号和 UCHE 配置。上游的硬件、编译器和驱动许可证见各自源码。

## 桌面接管记录

- 第一轮系统安装了 11 个已校验文件，旧启动条件只识别 6 或 7 个。改为从本轮实际校验的清单生成文件数，同时保留安装状态、写入数、保护状态和摘要检查。对应测试在 `tests/test_turnipmetal.py`。
- 第二轮已核对 WindowServer 实际加载的两份映像。系统编译服务无法从 /Library/GPUBundles 访问编译插件。在实验项中使用 UniXNU 的 `gpu-bundle-system=1`，将相同文件只读提供在 /System/Library/Extensions，保留原来的目录权限和系统签名检查。此项仅适用于独立试验入口。
- 启用系统扩展视图后，WindowServer 可创建设备并初步上屏，登录时发生 GPU 等待失败。该版不适合作为默认入口。后续版本补齐 A690 的 8 个着色器核心数，发生异常时记录实际返回码和内核锁存的中断信息。应用离屏结果不能替代完整登录验证。
