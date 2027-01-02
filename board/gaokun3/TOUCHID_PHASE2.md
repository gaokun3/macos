# Gaokun3 指纹 Phase 2 部署与验收

适用机型为 MateBook E Go、SC8280XP、GDIX5125，系统为裸机 macOS 27.3（26C62）。下文的 Entry #2 指 UniXNU 内部菜单的第二项。

**当前状态（ABI v3）**：已在裸机 macOS 27.3（26C62）上通过真机端到端验证（包括诊断 CLI 采集/录入/比对，以及配合 `biometrickitd` 的系统原生 Touch ID 录入、删除、ACM 匹配与锁屏解锁）。驱动严格保持在 `gk-fp=1` 与独立 Entry #2 后按需启用，不影响默认 Entry #1。若内核未链接可选的 BioUnlock `AppleKeyStoreState` 提供方，默认构建仍可干净链接，`ArmBioUnlock` 返回 `kIOReturnUnsupported`。请保留密码登录方式。

## 1. 在 macOS 构建机准备工作区

在独立的 26C62 构建工作区运行。先按 `REPRODUCE.md` 准备 Xcode、Python 3.11+、上游源码、Wi-Fi 固件、系统镜像、对应平板的 APFS 布局和已验证的 EFI 配套文件。普通构建会更新这个工作区里的 `candidate` 标记。

在仓库根目录运行测试和构建。以下命令默认使用现有的 `.build/26C62/layout.json`。如位置不同，请设置 `GK3_APFS_LAYOUT`。

```sh
set -e
export GK3_OS=26C62
mkdir -p .build/gaokun-fp
D=board/gaokun3/touchid
xcrun clang++ -std=c++17 -O2 -Wall -Wextra -Werror tests/gaokun_fp_host.cpp -o .build/gaokun-fp/protocol
.build/gaokun-fp/protocol
for opt in -O0 -O2; do
  for sign in -fsigned-char -funsigned-char; do
    xcrun clang -std=c11 "$opt" "$sign" -Wall -Wextra -Werror tests/gaokun_matcher_host.c "$D/gaokun3-matcher.c" "$D/gaokun_templates.c" -o .build/gaokun-fp/matcher
    .build/gaokun-fp/matcher
  done
done
python3 -B tests/test_fp_integration.py
python3 -B tests/test_system_keychain.py
python3 tools/build_gaokun_fp.py
file .build/gaokun-fp/gaokun-fp
codesign --verify --strict .build/gaokun-fp/gaokun-fp
make efi-pair
python3 tools/build_kernel.py
```

`gaokun-fp` 是独立的 arm64e 诊断工具，使用 ad-hoc 签名。没有私有权限、后台服务或信任缓存变更。如果目标系统拒绝执行，记录签名和系统日志，停止本轮测试。

## 2. 只写 Entry #2

本节适用于已挂载的 ESP。无法挂载时，可使用 `mtools` 对原始分区读写并做 SHA-256 回读核验。普通安装器会拒绝 `gk-fp=1`。仅使用独立导出与 `fp_entry2.py` 安装诊断项。

先在目标机用 `diskutil list` 和 `diskutil info /Volumes/MAC27EFI` 确认挂载的是本机内置 ESP。不要根据示例猜磁盘编号。下列 `ESP` 指向已挂载的 ESP 根目录，`TCBLAUNCH` 指向原有已验证的文件。构建机与平板分开时，可将整个导出目录和 `tools/fp_entry2.py` 复制到能访问目标 ESP 的 macOS 机器，再执行安装步骤。

```sh
ESP=/Volumes/MAC27EFI
TCBLAUNCH="$ESP/tcblaunch.exe"
EXPORT="$(mktemp -d)/esp"
python3 tools/esp_export.py --efi-dir .build/efi/pair --tcblaunch "$TCBLAUNCH" \
  --output "$EXPORT" --boot-args "$(cat board/gaokun3/configs/rework-daily.args) gk-fp=1"
python3 tools/fp_entry2.py "$EXPORT" "$ESP"
```

**不要把单项导出目录整体覆盖到 ESP。** 预检要求现有默认项是 Entry #1，且指纹关闭。支持新增第二项或更新已有的 `gk-fp=1` XNU 第二项。遇到其他第二项、EFI 文件不匹配或导出摘要错误会停止。先确认菜单有足够的选择时间，备份 ESP 到外部介质，再执行写入。

```sh
MENU="$ESP/EFI/UniXNU/unixnu.toml"
BACKUP="$(mktemp -d)/unixnu.toml"
cp "$MENU" "$BACKUP"
printf '保存此备份路径 %s\n' "$BACKUP"
sudo python3 tools/fp_entry2.py "$EXPORT" "$ESP" --install
sync
cat "$MENU"
```

安装器另存原菜单到同目录的 `pre-fp-*.bak`，使用独立文件名写入内核及其四个配套文件，读回核对后才更新菜单。它保留第一项、原默认项、EFI 驱动、原内核及其配套文件。核对第二项标题为 `macOS 27.3 - Goodix Phase 2`，只有该项带 `gk-fp=1`。保留安装器打印的备份文件名。

## 3. 在目标机准备固件并确认驱动

只使用自己持有的固件。若 Phase 1 的两个文件已在测试 Data 卷，可直接将 `FW` 设置为下方目标目录并只做校验。否则，把 `FW` 改为实际来源目录，再执行带 `--data-root /` 的命令。这里的 `/` 必须是目标测试系统。不要在构建机的系统卷上执行。

```sh
FW=/private/var/ngpu/fingerprint
sudo python3 tools/stage_fp_firmware.py "$FW"
# 仅首次部署时使用外部固件目录
# sudo python3 tools/stage_fp_firmware.py "$FW" --data-root /
sudo stat -f '%Su:%Sg %Lp %N' /private/var/ngpu/fingerprint
```

目标目录必须为真实目录、root:wheel、0700。固件和模板不得放入 Git 或导出补丁。重启，手动选择 Entry #2，在平板终端检查。

```sh
sw_vers -buildVersion
sysctl -n kern.bootargs
ioreg -r -c GaokunFingerprint -d 1
sysctl kern.gaokun_fp
```

应看到 `26C62`、`gk-fp=1`、一个服务及 `abi=3`。未初始化时芯片型号可能为零。正常 Entry #1 没有该服务和动态 sysctl。若只见旧的 Phase 1 输出，先核对菜单和内核。

## 4. 连续采集、录入和 1:N 比对

将构建好的 `gaokun-fp` 放在平板上的同一相对路径。每次开始时清空传感器，看到放手指提示后再接触，提示抬起后完全离开。程序启动时先采一张空场图作为背景。以下命令从普通测试账号的终端执行，在 sudo 之前读取 UID。

```sh
FP="$PWD/.build/gaokun-fp/gaokun-fp"
U="$(id -u)"
sudo "$FP" exercise
sysctl kern.gaokun_fp
sudo "$FP" enroll "$U" 1
sudo "$FP" identify "$U"
sudo "$FP" enroll "$U" 2
sudo "$FP" identify "$U"
sudo ls -ld /private/var/ngpu/fingerprint/templates "/private/var/ngpu/fingerprint/templates/$U"
sudo ls -l "/private/var/ngpu/fingerprint/templates/$U"
```

- `exercise` 先取消一次等待，再在一次 INIT 下做 15 次按压和抬起，不写模板。检查每次质量，结束后应为 `status=closed fail=none straps=1/0 chip=0x2510 open=0 abi=3`。另跑一次，在等待时按 Ctrl+C，再查状态并重跑。出现 `quarantined` 时停止测试并重启。
- 录入槽位为 1 到 5。每个槽收集 12 次有效按压，最多尝试 60 次。使用同一根手指，逐次轻微移动、旋转，重复位置或覆盖不足会重试。第二槽用另一根手指。程序不会覆盖已占用的槽位。
- 分别用两根已录入手指测试，确认输出对应槽位。用未录入手指测试，预期 `No unique match.` 且退出码为 3。若之前启用了 `set -e`，使用 `sudo "$FP" identify "$U" || echo "$?"`。退出码 1 表示操作失败。记录失败次数、误识别和拒识，合成样本测试无法估计真机误识率。
- 模板包含归一化的 8 位纹理，仍属敏感生物信息。模板目录和 UID 子目录为 root:wheel 0700，文件为 0600。使用 AES-256-CBC 和 HMAC-SHA256，密钥与记录位于同一个 UID 目录，能读取整个卷或取得 root 权限的人也能取得密钥。没有 Secure Enclave、活体检测或防回滚保证。不要分享目录、密钥或指纹图像。

## 5. 核对系统边界

```sh
sudo launchctl print system/com.apple.biometrickitd
ioreg -r -c AppleKeyStore -d 1
```

这些命令只检查原系统任务和服务注册。任务可能按需启动，服务存在也不能证明 BioUnlock 成功。系统设置中的“触控 ID 与密码”、锁屏、sudo 和应用授权仍沿用原有系统行为。本工具的比对结果不会解锁它们。不要把运行命令时的 sudo 密码缓存当成指纹验证。

- `tools/_lib/release_apfs.py` 从 26C5035r 复制 26C62 配置。固定版本的 UniXNU 已含 `macos-addon-sbin.patch`，其绑定表只有 lib 和 sbin。参考 PR #461 另增 libexec。当前桌面 addon 验证器还会校验文件集合、顺序、摘要和信任缓存。本补丁没有修改这些认证组件。
- `python3 tools/build_kernel.py --system-keychain` 仅用于独立的系统钥匙串实验，生成 `candidate-system-keychain`。当前固定版本为 `22556aee`，构建器只暂存 `NativeKeyStoreEvents.cpp` 和 `NativeKeyStoreRefKey.h`。PR #13 还修改 `NativeKeyStoreKeybag.h` 并依赖调用方识别等接口。这个开关不能启用 BioUnlock。详见 `board/gaokun3/SYSTEM_KEYCHAIN.md`。

## 6. 清理和回退

在 Entry #2 下先按实际录入的槽位删除测试记录。删除操作保留 UID 目录和本地密钥。需要恢复旧菜单时，重新挂载并确认 ESP，指定第 2 步保留的那一份原始备份。下列命令假定仍保留相应的变量，重启后须重新赋值。

```sh
sudo "$FP" delete "$U" 1
sudo "$FP" delete "$U" 2
sudo cp "$BACKUP" "$MENU.restore"
sudo cmp "$BACKUP" "$MENU.restore"
sudo mv "$MENU.restore" "$MENU"
sync
sudo cmp "$BACKUP" "$MENU"
```

若测试内核不能启动，直接选默认的 Entry #1，在可访问 ESP 的系统中恢复原菜单。独立的实验内核文件仍留在 ESP，不再由恢复后的菜单引用。
