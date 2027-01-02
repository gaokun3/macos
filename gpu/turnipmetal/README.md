# Gaokun3 · TurnipMetal A690 离屏实验

本分支已验证 TurnipMetal 的 Darwin 后端能通过 Gaokun3 现有内核提交固定的离屏任务，并在 GPU 完成后逐字节检查结果。日用桌面继续使用 NativeMetal M9。当前阶段没有可安装的 TurnipMetal.bundle，无需刷写 EFI 或 APFS。

## 实际路径

```text
Smoke.cpp
  ├─ TurnipMetal adreno::open / allocate / makeQueue / begin
  ├─ adreno::fill 或 Vulkan 动态渲染清屏、局部清除、adreno::copy
  └─ adreno::submit → Mesa Turnip A6XX → Darwin 录制的 IB
      → Bridge.cpp → NativeAdrenoAbiSubmit → NativeAdrenoAbiWaitFence
      → CPU 逐字节检查颜色、边界和未写区域
```

测试进程使用单一私有连接和内核为该连接创建的默认队列。仅接受自身已映射缓冲区内的命令，拒绝其他队列、外部表面和跨队列事件。同步等待最多 500 ms，只有内核确认完成才更新队列值。发生错误后停止测试。VA 按 64 KiB 对齐，每次运行预留的总地址空间最多 96 MiB。进程结束时释放映射。

本实验没有实现通用的十二方法 ABI，也没有接通系统 Metal 编译服务。像素测试使用渲染附件清除和矩形清除，未经过应用的 MSL、AIR 或自定义顶点和片元管线。它无法测出桌面帧率、功耗或应用兼容性。

## 构建和检查

在 Apple Silicon Mac 上使用 Xcode 27.3、Python 3.11 以上、Meson、Ninja、Mako、PyYAML、LLVM 工具和新版 Bison。建议把项目的 Mesa 虚拟环境放在 PATH 最前面。用仓库根目录执行以下命令。

```sh
python3 -B tools/build_turnipmetal.py
```

脚本使用 [TurnipMetal 1.3.0](https://github.com/yzddmr6/TurnipMetal/tree/0ed185c6b13607e8f5697b3bb485465b33c7b031) 和它固定的 Mesa 41040220。内核接口定义取自 [pins/sources.lock.toml](../../pins/sources.lock.toml) 锁定的 Adreno740 源码。构建只在本地写入 `.build/turnipmetal`。首次运行需要访问上游。不会打包进日用构建或网络发布。

- `a690.patch` 选择 0x06090000 和 A6XX。脚本检查生成的关键 Vulkan 入口是否使用 A6XX 实例。
- `sdk27.patch` 处理 27.3 SDK 已公开的张量接口、前向进度类型和实验设备名。旧 API 的弃用警告仍可见。
- `bounds` 用 ASan 和 UBSan 检查硬件参数、VA 地址上限、跨 4 GiB、完整 IB 范围、无效队列和不支持的同步操作。
- `host-transfer` 和 `host-image` 使用内存模拟板级资源。主机在录制和校验后退出，不产生虚假 GPU 完成信号。
- `front/link-check` 把 arm64e 前端和后端与禁止 GPU 提交的适配器链接。它只用于发现接口和符号错误。不要把它注册为显示驱动。

## 平板验收顺序

在 Gaokun3 的 macOS 27.3.1（26C91）中，使用普通账户和独立临时目录。可将下列四个同名二进制从构建目录复制过去，核对哈希和签名。依次执行，每步只在前一步成功后进行。测试会共享物理 GPU，先保存工作。若出现掉线、卡屏、回读不符或 GPU 错误，立即停止。

| 文件 | 检查内容 |
|---|---|
| `query` | 核对 ABI、A690、4 MiB GMEM、UBWC4 和客户端地址空间 |
| `offline` | 初始化真实设备，分配并用 CPU 回读 256 KiB，创建和释放队列，无 GPU 提交 |
| `transfer` | 用 GPU 填充中间 248 KiB，比较完整内容和头尾各 4 KiB 保护区 |
| `image` | 创建 128×96 RGBA8 离屏图，红色背景，绿色矩形起点 (17,19)、宽 77、高 49。核验全部 12,288 个像素及前后保护区 |

2027-01-02 在同一台 Gaokun3 上完成两轮实机检查，第二轮用本分支脚本重新构建。两轮的四项检查均通过，两个 GPU 负载分别使用一个 IB。刷新率保持 120 Hz。下表为本次记录，围栏编号随设备负载变化，不能作为下一次测试的固定预期。

| 检查 | 首轮 | 脚本重建复测 |
|---|---:|---:|
| 缓冲区填充完成围栏 | 214249 | 227238 |
| 离屏图完成围栏 | 214491 | 227484 |
| 通过像素数 | 12288 / 12288 | 12288 / 12288 |
| 新增 lost / uerr / rec | 0 / 0 / 0 | 0 / 0 / 0 |
| 新增 expiry / parks | 0 / 0 | 0 / 0 |

该结论只覆盖这两个短任务。

## 后续移植边界

目前只验证了 A690 的固定传输与渲染路径。其他上游路径仍包含 A8XX 专用寄存器和间接命令布局。下一步先处理着色器编译插件及 A6XX 状态，验证离屏三角形和图像采样，再做 IOSurface 导入、跨进程同步、回收、UBWC4 双 VIG 旋转与多任务调度。未完成这些验证前，保留 M9 日用入口。
