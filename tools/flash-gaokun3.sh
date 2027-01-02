#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Safe Linux flashing helper for Huawei MateBook E Go (gaokun3) macOS 27.3.1 (26C91).
#
# By default this script runs in READ-ONLY PREFLIGHT mode and never modifies GPT
# tables or writes to any disk. Pass --yes explicitly to perform partitioning/flashing.
#
# Examples:
#   # 0. Interactive guided mode (simply run without arguments in a terminal, or pass -i/--interactive):
#   sudo ./flash-gaokun3.sh
#
#   # 1. Auto-partition from unallocated free space anywhere on disk (read-only preview):
#   sudo ./flash-gaokun3.sh --auto-partition --disk /dev/nvme0n1 --dir .
#
#   # 2. Auto-partition + full install (fills the selected gap by default):
#   sudo ./flash-gaokun3.sh --auto-partition --disk /dev/nvme0n1 --dir . --yes
#
#   # 3. Lossless post-install expansion into contiguous free space after macOS (no reflash):
#   sudo ./flash-gaokun3.sh --grow-macos --disk /dev/nvme0n1 --yes
#
#   # 4. Manual partitions (read-only preflight, writes nothing):
#   sudo ./flash-gaokun3.sh --esp-dev /dev/nvme0n1p5 --macos-dev /dev/nvme0n1p6 --dir .
#
#   # 5. Kernel/driver update only (verifies existing APFS container, backs up old EFI):
#   sudo ./flash-gaokun3.sh --esp-dev /dev/nvme0n1p5 --esp-only --dir . --yes

set -euo pipefail

ESP_DEV=""
MACOS_DEV=""
DISK_DEV=""
AUTO_PARTITION=0
LEGACY_FILL_FLAG=0
GROW_MACOS=0
MAX_GIB=""
GAP_CHOICE=""
IMG_DIR="."
ESP_ONLY=0
DO_WRITE=0
EXPLICIT_DRY_RUN=0
RELABEL_GPT=0
BACKUP_DIR=""
NO_BACKUP=0
IDENTITY_FILE=""
NO_IDENTITY=0
INTERACTIVE_MODE=0
INTERACTIVE_CONFIRM=0
EQUIV_CMD=""
FLASH_LANG_OPT="auto"
FLASH_LANG="en"

# Pre-scan for --lang so --help and argument errors respect it immediately.
_prev=""
for _arg in "$@"; do
  if [ "$_prev" = "--lang" ]; then
    FLASH_LANG_OPT="$_arg"
    _prev=""
  elif [ "$_arg" = "--lang" ]; then
    _prev="--lang"
  else
    case "$_arg" in
      --lang=*) FLASH_LANG_OPT="${_arg#--lang=}" ;;
    esac
    _prev=""
  fi
done
unset _prev _arg

detect_lang() {
  case "$FLASH_LANG_OPT" in
    zh|ZH|zh-CN|zh-cn|zh_CN|zh_cn) FLASH_LANG="zh"; return ;;
    en|EN|en-US|en-us|en_US|en_us) FLASH_LANG="en"; return ;;
    auto|AUTO|"") ;;
    *)
      echo "Error: invalid --lang value '$FLASH_LANG_OPT' (use auto, en, or zh)." >&2
      exit 2
      ;;
  esac
  local loc="${LC_ALL:-${LC_MESSAGES:-${LANG:-}}}"
  case "$loc" in
    zh*|ZH*) FLASH_LANG="zh" ;;
    *) FLASH_LANG="en" ;;
  esac
}
detect_lang
export FLASH_LANG

msg() {
  if [ "$FLASH_LANG" = "zh" ]; then
    printf '%s\n' "$2"
  else
    printf '%s\n' "$1"
  fi
}

err() {
  if [ "$FLASH_LANG" = "zh" ]; then
    printf '错误: %s\n' "$2" >&2
  else
    printf 'Error: %s\n' "$1" >&2
  fi
}

usage() {
  if [ "$FLASH_LANG" = "zh" ]; then
    cat <<'EOF'
用法:
  交互向导模式（最省心：终端直接运行脚本不带参数，或显式传 -i / --interactive）:
    sudo flash-gaokun3.sh [-i | --interactive] [--dir <镜像目录>] [--lang <auto|en|zh>]

  方式一（推荐，从未分配空闲空间自动分区并完整刷写，盘首/盘中/盘尾均可）:
    sudo flash-gaokun3.sh --auto-partition [--max-gib N] --disk <整盘设备> [--gap <编号>] [选项]

  方式二（已安装 64 GiB macOS 后，随时无损扩容到紧邻尾部的未分配空闲空间，不重刷）:
    sudo flash-gaokun3.sh --grow-macos [--disk <整盘设备> | --macos-dev <APFS分区>] [--max-gib <GiB>] [--yes]

  方式三（使用已手动建好的分区，或仅更新 EFI 内核）:
    sudo flash-gaokun3.sh --esp-dev <EFI分区> [--macos-dev <APFS分区> | --esp-only] [选项]

默认运行在【只读预检模式】（不会修改 GPT 分区表或写入任何磁盘）。确认方案无误后加 --yes 执行写入。

选项:
  -i, --interactive                 进入交互式刷写向导：自动探测磁盘、分区、空闲区与镜像目录，引导选择并先做只读预检
  --auto-partition                  自动划分 1 GiB MAC27EFI，macOS 默认用满选中的连续未分配空间（上限 1354 GiB）
                                    不触碰现有 Windows/Linux 分区，空闲空间位于盘首、盘中或盘尾均可
  --grow-macos                      独立无损扩容模式：将现有 macOS 分区及 APFS 容器扩展至紧邻其后的未分配空间（不丢数据）
  --max-gib <N>                     配合 --auto-partition 或 --grow-macos 使用：限制 macOS 目标容量上限为 N GiB
  --disk <DEV>                      配合 --auto-partition 或 --grow-macos 使用的目标整盘设备（例如 /dev/nvme0n1）
  --gap <N>                         当磁盘存在多段可用空闲空间时，选择第 N 段（从 1 开始，按预检输出编号）
  --esp-dev <DEV>, --esp <DEV>      手动指定目标 1 GiB FAT32 MAC27EFI 分区（例如 /dev/nvme0n1p5）
  --macos-dev <DEV>, --macos <DEV>  手动指定 Apple_APFS macOS 分区。完整重刷会清除数据，写完扩至分区原容量
  --esp-only                        仅更新 MAC27EFI 内核/驱动（会先严格校验现有 APFS 容器与卷 UUID）
  --dir <DIR>                       包含 MAC27EFI.img.zst、layout.json、SHA256SUMS 及 Shared.raw.zst* 的目录（默认: .）
  --identity <FILE>                 指定已有 64 字节 IDENTITY.BIN v2（默认继承旧 ESP 身份，首次刷写自动生成）
  --no-identity                     仅用于诊断：保留通用占位 ADT，不写入独立序列号/MLB/ROM/ECID
  --yes                             全部预检通过后执行分区/写入
  --dry-run                         显式只读预检（默认行为，不可与 --yes 同用）
  --relabel-gpt                     手动模式下显式授权 sgdisk 修改目标分区的 EF00/MAC27EFI 和 AF0A/macOS 标签
  --backup-dir <DIR>                --esp-only 模式下旧 MAC27EFI 备份目录（默认: ./esp-backup-<时间戳>）
  --no-backup                       --esp-only 模式下跳过旧 MAC27EFI 备份
  --lang <auto|en|zh>               界面语言（默认 auto，按 LC_ALL/LC_MESSAGES/LANG 自动切换中英文）
  -h, --help                        显示此帮助信息
EOF
  else
    cat <<'EOF'
Usage:
  Interactive guided mode (easiest: run with no arguments in a terminal, or pass -i / --interactive):
    sudo flash-gaokun3.sh [-i | --interactive] [--dir <IMAGE_DIR>] [--lang <auto|en|zh>]

  Auto-partition from unallocated free space anywhere on disk (start, middle, or tail):
    sudo flash-gaokun3.sh --auto-partition [--max-gib N] --disk <DISK_DEV> [--gap <N>] [options]

  Lossless post-install expansion into contiguous unallocated space right after macOS:
    sudo flash-gaokun3.sh --grow-macos [--disk <DISK_DEV> | --macos-dev <APFS_PART>] [--max-gib <GiB>] [--yes]

  Manual pre-created partitions or ESP-only update:
    sudo flash-gaokun3.sh --esp-dev <ESP_PART> [--macos-dev <APFS_PART> | --esp-only] [options]

Default mode is READ-ONLY PREFLIGHT (no disk or GPT changes). Pass --yes to write.

Options:
  -i, --interactive                 Launch interactive guided wizard: auto-scans disks, free gaps & images, then runs read-only preflight first
  --auto-partition                  Use the selected gap for 1 GiB MAC27EFI and the rest for macOS (up to 1354 GiB)
                                    on --disk without touching existing partitions (start, middle, or tail of disk)
  --grow-macos                      Standalone lossless mode: extend existing macOS partition & APFS container into contiguous trailing free space
  --max-gib <N>                     With --auto-partition or --grow-macos: cap final macOS size at N GiB
  --disk <DEV>                      Target whole disk for --auto-partition or --grow-macos (e.g. /dev/nvme0n1)
  --gap <N>                         Select 1-indexed qualifying free gap when multiple gaps exist on --disk
  --esp-dev <DEV>, --esp <DEV>      Target 1 GiB FAT32 MAC27EFI partition (e.g. /dev/nvme0n1p5)
  --macos-dev <DEV>, --macos <DEV>  Target macOS partition. Full reflash erases data and fills its existing size
  --esp-only                        Update MAC27EFI only (verifies existing APFS container first)
  --dir <DIR>                       Directory with MAC27EFI.img.zst, layout.json, SHA256SUMS, and Shared.raw.zst* (default: .)
  --identity <FILE>                 Use an existing 64-byte IDENTITY.BIN v2 (default: inherit from old ESP or generate once)
  --no-identity                     Diagnostic only: keep generic placeholder ADT without per-device Serial/MLB/ROM/ECID
  --yes                             Confirm partitioning/writing after all preflight checks pass
  --dry-run                         Explicit read-only preflight (default; conflicts with --yes)
  --relabel-gpt                     Explicitly allow sgdisk to set EF00/MAC27EFI and AF0A/macOS GPT metadata
  --backup-dir <DIR>                Directory for old MAC27EFI backup in --esp-only mode (default: ./esp-backup-<timestamp>)
  --no-backup                       Skip old MAC27EFI backup in --esp-only mode
  --lang <auto|en|zh>               Output language (default: auto from LC_ALL/LC_MESSAGES/LANG)
  -h, --help                        Show this help
EOF
  fi
}

while [ $# -gt 0 ]; do
  case "$1" in
    -i|--interactive) INTERACTIVE_MODE=1; shift ;;
    --auto-partition) AUTO_PARTITION=1; shift ;;
    --expand-tail|--fill-gap) LEGACY_FILL_FLAG=1; shift ;;
    --grow-macos) GROW_MACOS=1; shift ;;
    --max-gib)
      [ $# -ge 2 ] || { err "--max-gib requires a positive integer GiB value." "--max-gib 需要指定一个正整数 GiB 值。"; exit 2; }
      [ -z "$MAX_GIB" ] || { err "duplicate --max-gib option." "重复指定了 --max-gib 参数。"; exit 2; }
      MAX_GIB="$2"; shift 2 ;;
    --disk)
      [ $# -ge 2 ] || { err "--disk requires a whole-disk device path." "--disk 需要指定整盘设备路径。"; exit 2; }
      [ -z "$DISK_DEV" ] || { err "duplicate --disk option." "重复指定了 --disk 参数。"; exit 2; }
      DISK_DEV="$2"; shift 2 ;;
    --gap)
      [ $# -ge 2 ] || { err "--gap requires a positive integer index." "--gap 需要指定一个正整数编号。"; exit 2; }
      [ -z "$GAP_CHOICE" ] || { err "duplicate --gap option." "重复指定了 --gap 参数。"; exit 2; }
      GAP_CHOICE="$2"; shift 2 ;;
    --esp|--esp-dev)
      [ $# -ge 2 ] || { err "$1 requires a device path." "$1 需要指定分区设备路径。"; exit 2; }
      [ -z "$ESP_DEV" ] || { err "duplicate --esp/--esp-dev option." "重复指定了 --esp/--esp-dev 参数。"; exit 2; }
      ESP_DEV="$2"; shift 2 ;;
    --macos|--macos-dev)
      [ $# -ge 2 ] || { err "$1 requires a device path." "$1 需要指定分区设备路径。"; exit 2; }
      [ -z "$MACOS_DEV" ] || { err "duplicate --macos/--macos-dev option." "重复指定了 --macos/--macos-dev 参数。"; exit 2; }
      MACOS_DEV="$2"; shift 2 ;;
    --esp-only) ESP_ONLY=1; shift ;;
    --dir)
      [ $# -ge 2 ] || { err "--dir requires a path." "--dir 需要指定目录路径。"; exit 2; }
      IMG_DIR="$2"; shift 2 ;;
    --identity)
      [ $# -ge 2 ] || { err "--identity requires a file path." "--identity 需要指定文件路径。"; exit 2; }
      [ -z "$IDENTITY_FILE" ] || { err "duplicate --identity option." "重复指定了 --identity 参数。"; exit 2; }
      IDENTITY_FILE="$2"; shift 2 ;;
    --no-identity) NO_IDENTITY=1; shift ;;
    --yes) DO_WRITE=1; shift ;;
    --dry-run) EXPLICIT_DRY_RUN=1; shift ;;
    --relabel-gpt) RELABEL_GPT=1; shift ;;
    --backup-dir)
      [ $# -ge 2 ] || { err "--backup-dir requires a path." "--backup-dir 需要指定目录路径。"; exit 2; }
      BACKUP_DIR="$2"; shift 2 ;;
    --no-backup) NO_BACKUP=1; shift ;;
    --lang)
      [ $# -ge 2 ] || { err "--lang requires a value (auto, en, or zh)." "--lang 需要指定参数值（auto、en 或 zh）。"; exit 2; }
      FLASH_LANG_OPT="$2"; detect_lang; export FLASH_LANG; shift 2 ;;
    --lang=*)
      FLASH_LANG_OPT="${1#--lang=}"; detect_lang; export FLASH_LANG; shift ;;
    -h|--help) usage; exit 0 ;;
    *)
      err "unknown option: $1" "未知选项: $1"
      usage >&2
      exit 2 ;;
  esac
done

# Auto-enter interactive mode when invoked in an interactive terminal with no operation/target flags.
if [ "$INTERACTIVE_MODE" -eq 0 ] && [ "$AUTO_PARTITION" -eq 0 ] && [ "$GROW_MACOS" -eq 0 ] && \
   [ "$ESP_ONLY" -eq 0 ] && [ "$LEGACY_FILL_FLAG" -eq 0 ] && [ "$RELABEL_GPT" -eq 0 ] && [ "$DO_WRITE" -eq 0 ] && \
   [ -z "$DISK_DEV" ] && [ -z "$ESP_DEV" ] && [ -z "$MACOS_DEV" ] && [ -z "$GAP_CHOICE" ] && [ -z "$MAX_GIB" ]; then
  if [ -t 0 ]; then
    INTERACTIVE_MODE=1
  fi
fi

if [ "$INTERACTIVE_MODE" -eq 1 ]; then
  if [ "$DO_WRITE" -eq 1 ]; then
    err "--interactive cannot be combined with --yes (interactive mode always runs read-only preflight first and asks for confirmation)." \
        "--interactive 不能与 --yes 同时使用（交互模式始终先执行只读预检，通过后再交互确认写入）。"
    exit 2
  fi
  if [ "$AUTO_PARTITION" -eq 1 ] || [ "$GROW_MACOS" -eq 1 ] || [ "$ESP_ONLY" -eq 1 ] || \
     [ "$LEGACY_FILL_FLAG" -eq 1 ] || [ "$RELABEL_GPT" -eq 1 ] || \
     [ -n "$DISK_DEV" ] || [ -n "$ESP_DEV" ] || [ -n "$MACOS_DEV" ] || [ -n "$GAP_CHOICE" ] || [ -n "$MAX_GIB" ]; then
    err "--interactive cannot be combined with mode/device flags; pass only --interactive [--dir <DIR>] [--lang <auto|en|zh>] [--dry-run]." \
        "--interactive 不能与其他模式/设备参数混用；可配合使用的参数为 --dir、--lang、--dry-run、--identity、--no-identity、--backup-dir、--no-backup。"
    exit 2
  fi
  command -v python3 >/dev/null 2>&1 || {
    err "missing required tool 'python3'" "缺少必需工具 'python3'。"
    exit 1
  }
  WIZARD_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
  WIZARD_OUT="$(mktemp /tmp/gk3-wizard.XXXXXX)"
  WIZARD_RC=0
  WIZARD_PY="$(mktemp /tmp/gk3-wizard-py.XXXXXX)"
  cat > "$WIZARD_PY" <<'PY'
from __future__ import annotations
import json
import os
import pathlib
import re
import shlex
import struct
import subprocess
import sys
import uuid

out_path = pathlib.Path(sys.argv[1])
init_img_dir = sys.argv[2]
script_dir = sys.argv[3]
init_no_backup = sys.argv[4] == "1"
explicit_dry_run = sys.argv[5] == "1"
lang_opt = sys.argv[6]
identity_file = sys.argv[7]
no_identity = sys.argv[8] == "1"
backup_dir = sys.argv[9]

ZH = os.environ.get("FLASH_LANG") == "zh"
ESP_BYTES = 1 << 30
MAX_APFS_BYTES = 1354 << 30
ESP_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
APFS_TYPE = "7C3457EF-0000-11AA-AA11-00306543ECAC"
MSR_TYPE = "E3C9E316-0B5C-4DB8-817D-F92DF00215AE"
WIN_TYPE = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
LINUX_TYPE = "0FC63DAF-8483-4772-8E79-3D69D8477DE4"
WIN_REC_TYPE = "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC"

def t(en: str, zh: str) -> str:
    return zh if ZH else en

def gib(b: int) -> str:
    return f"{b / (1 << 30):.2f} GiB"

def align_up(v: int, a: int) -> int:
    return ((v + a - 1) // a) * a

def align_down(v: int, a: int) -> int:
    return (v // a) * a

def part_path(disk: str, slot: int) -> str:
    if disk and disk[-1].isdigit():
        return f"{disk}p{slot}"
    return f"{disk}{slot}"

def type_label(tguid: str, name: str) -> str:
    u = tguid.upper()
    if u == ESP_TYPE:
        return "MAC27EFI" if name.upper() == "MAC27EFI" else "EFI"
    if u == APFS_TYPE:
        return "macOS APFS" if name == "macOS" else "APFS"
    if u == MSR_TYPE:
        return "Win-MSR"
    if u == WIN_TYPE:
        return "Win/Data"
    if u == WIN_REC_TYPE:
        return "Win-Rec"
    if u == LINUX_TYPE:
        return "Linux"
    return u[:8]

def probe_img_dir(d_str: str) -> dict:
    d = pathlib.Path(d_str).resolve()
    res = {
        "path": str(d),
        "raw_input": d_str,
        "exists": d.is_dir(),
        "has_layout": False,
        "has_esp": False,
        "has_sums": False,
        "shared_mode": "none",
        "shared_count": 0,
        "has_identity": False,
        "has_grow": False,
        "need_bytes": 64 << 30,
        "container": "",
        "os_build": "",
    }
    if not d.is_dir():
        return res
    lay_p = d / "layout.json"
    if lay_p.is_file():
        try:
            lay = json.loads(lay_p.read_text("utf-8"))
            res["has_layout"] = True
            res["need_bytes"] = int(lay.get("bytes") or (64 << 30))
            res["container"] = str(lay.get("container") or lay.get("container_uuid") or "")
            res["os_build"] = str(lay.get("os") or lay.get("build") or "")
        except Exception:
            pass
    res["has_esp"] = (d / "MAC27EFI.img.zst").is_file()
    res["has_sums"] = (d / "SHA256SUMS").is_file()
    if (d / "Shared.raw.zst").is_file():
        res["shared_mode"] = "single"
        res["shared_count"] = 1
    else:
        parts = sorted(p for p in d.glob("Shared.raw.zst.part-*") if p.is_file())
        if parts:
            res["shared_mode"] = "split"
            res["shared_count"] = len(parts)
    sd = pathlib.Path(script_dir)
    res["has_identity"] = (d / "identity.py").is_file() or (sd / "identity.py").is_file()
    res["has_grow"] = (d / "grow_apfs.py").is_file() or (sd / "grow_apfs.py").is_file()
    return res

def scan_gpt_disk(dev_path: str, model: str, size_bytes: int, need_bytes: int) -> dict:
    info = {
        "dev": dev_path,
        "model": model,
        "usb": False,
        "bytes": size_bytes,
        "gpt_ok": False,
        "gpt_err": "",
        "parts": [],
        "esp_matches": [],
        "macos_matches": [],
        "gaps": [],
        "grow_plan": None,
    }
    try:
        with open(dev_path, "rb") as f:
            if size_bytes <= 0:
                f.seek(0, os.SEEK_END)
                size_bytes = f.tell()
                info["bytes"] = size_bytes
            f.seek(512)
            hdr = f.read(92)
            if len(hdr) < 92 or hdr[:8] != b"EFI PART":
                info["gpt_err"] = t("no GPT header", "非 GPT 分区表")
                return info
            first_u = struct.unpack_from("<Q", hdr, 40)[0]
            last_u = struct.unpack_from("<Q", hdr, 48)[0]
            pe_lba = struct.unpack_from("<Q", hdr, 72)[0]
            pe_cnt = struct.unpack_from("<I", hdr, 80)[0]
            pe_sz = struct.unpack_from("<I", hdr, 84)[0]
            if pe_sz != 128 or pe_cnt == 0 or pe_cnt > 1024:
                info["gpt_err"] = t("invalid GPT entry table", "GPT 表项无效")
                return info
            f.seek(pe_lba * 512)
            raw_ent = f.read(pe_cnt * pe_sz)
    except PermissionError:
        info["gpt_err"] = t("permission denied (run with sudo)", "无读取权限（请使用 sudo 运行）")
        return info
    except OSError as exc:
        info["gpt_err"] = str(exc)
        return info

    info["gpt_ok"] = True
    parts = []
    for i in range(pe_cnt):
        ent = raw_ent[i * pe_sz : (i + 1) * pe_sz]
        if len(ent) < 128 or ent[:16] == b"\x00" * 16:
            continue
        tguid = str(uuid.UUID(bytes_le=ent[:16])).upper()
        lo = struct.unpack_from("<Q", ent, 32)[0]
        hi = struct.unpack_from("<Q", ent, 40)[0]
        if hi < lo:
            continue
        name = ent[56:128].decode("utf-16le", "ignore").rstrip("\x00")
        slot = i + 1
        pbytes = (hi - lo + 1) * 512
        pinfo = {
            "slot": slot,
            "dev": part_path(dev_path, slot),
            "lo": lo,
            "hi": hi,
            "bytes": pbytes,
            "type": tguid,
            "type_label": type_label(tguid, name),
            "name": name,
        }
        parts.append(pinfo)
        if tguid == ESP_TYPE and name.upper() == "MAC27EFI":
            info["esp_matches"].append(pinfo)
        if tguid == APFS_TYPE and name == "macOS":
            info["macos_matches"].append(pinfo)

    parts.sort(key=lambda p: p["lo"])
    info["parts"] = parts

    # Detect qualifying unallocated gaps >= 1 GiB + need_bytes
    min_sectors = (ESP_BYTES + need_bytes) // 512
    raw_gaps = []
    cur = first_u
    for p in parts:
        if p["lo"] > cur:
            raw_gaps.append((cur, p["lo"] - 1))
        if p["hi"] + 1 > cur:
            cur = p["hi"] + 1
    if cur <= last_u:
        raw_gaps.append((cur, last_u))

    gap_idx = 0
    for glo, ghi in raw_gaps:
        alo = align_up(glo, 2048)
        ahi = align_down(ghi + 1, 2048) - 1
        if ahi < alo:
            continue
        avail_s = ahi - alo + 1
        if avail_s < min_sectors:
            continue
        gap_idx += 1
        avail_b = avail_s * 512
        if not parts:
            pos = t("whole disk", "整盘空闲")
        elif ghi < parts[0]["lo"]:
            pos = t("start of disk", "盘首空闲区")
        elif glo > parts[-1]["hi"]:
            pos = t("tail of disk", "盘尾空闲区")
        else:
            pos = t("middle gap", "盘中空闲区")
        max_macos_b = min(avail_b - ESP_BYTES, MAX_APFS_BYTES)
        max_macos_b = (max_macos_b // 4096) * 4096
        info["gaps"].append({
            "index": gap_idx,
            "lo": alo,
            "hi": ahi,
            "bytes": avail_b,
            "max_macos_bytes": max_macos_b,
            "pos": pos,
        })

    # Detect contiguous trailing free space right after unique existing macOS partition
    if len(info["macos_matches"]) == 1:
        mp = info["macos_matches"][0]
        next_lo = last_u + 1
        for p in parts:
            if p["slot"] != mp["slot"] and p["lo"] > mp["hi"]:
                next_lo = min(next_lo, p["lo"])
        max_hi = align_down(next_lo, 8) - 1
        cap_hi = mp["lo"] + (MAX_APFS_BYTES // 512) - 1
        eff_hi = min(max_hi, cap_hi)
        if eff_hi > mp["hi"]:
            added_b = (eff_hi - mp["hi"]) * 512
            if added_b >= (16 << 20):
                info["grow_plan"] = {
                    "part": mp,
                    "old_bytes": mp["bytes"],
                    "new_bytes": (eff_hi - mp["lo"] + 1) * 512,
                    "added_bytes": added_b,
                }
    return info

def discover_disks(need_bytes: int) -> list[dict]:
    disks = []
    override = os.environ.get("GK3_FLASH_SCAN_DISKS", "").strip()
    if override:
        for item in re.split(r"[:,]", override):
            p = item.strip()
            if not p or not os.path.exists(p):
                continue
            sz = 0
            try:
                sz = int(subprocess.check_output(["blockdev", "--getsize64", p], text=True, stderr=subprocess.DEVNULL).strip())
            except Exception:
                try:
                    sz = os.path.getsize(p)
                except OSError:
                    sz = 0
            disks.append(scan_gpt_disk(p, "test-disk", sz, need_bytes))
        return disks

    sys_block = pathlib.Path("/sys/block")
    if sys_block.is_dir():
        names = []
        for entry in sorted(sys_block.iterdir()):
            n = entry.name
            if re.match(r"^(loop|ram|zram|sr|dm-|md|fd)", n):
                continue
            if not (pathlib.Path("/dev") / n).exists():
                continue
            names.append(n)
        names.sort(key=lambda n: (0 if n.startswith("nvme") else 1, n))
        for n in names:
            dev = f"/dev/{n}"
            sz = 0
            try:
                sz = int((sys_block / n / "size").read_text().strip()) * 512
            except Exception:
                pass
            if sz <= 0:
                continue
            model = ""
            for mp in (sys_block / n / "device/model", sys_block / n / "device/name"):
                if mp.is_file():
                    model = mp.read_text(errors="ignore").strip()
                    if model:
                        break
            info = scan_gpt_disk(dev, model, sz, need_bytes)
            info["usb"] = any(re.fullmatch(r"usb[0-9]+", part)
                              for part in (sys_block / n).resolve().parts)
            disks.append(info)
    return disks

def _read_line_unbuffered() -> str | None:
    # Read byte-by-byte so no input beyond this line is consumed; the shell
    # confirmation prompt after the wizard must still see the remaining stdin.
    buf = bytearray()
    while True:
        ch = os.read(0, 1)
        if not ch:
            return bytes(buf).decode("utf-8", "replace") if buf else None
        if ch == b"\n":
            return bytes(buf).decode("utf-8", "replace")
        buf += ch

def ask(prompt: str, default: str = "") -> str:
    sys.stdout.write(prompt)
    sys.stdout.flush()
    raw = _read_line_unbuffered()
    if raw is None:
        print(t("Cancelled. No changes made.", "已退出，未对磁盘做任何修改。"))
        sys.exit(10)
    raw = raw.strip()
    return raw if raw != "" else default

def ask_choice(prompt: str, valid: list[str], default: str) -> str:
    valid_set = {v.lower() for v in valid}
    while True:
        ans = ask(prompt, default).lower()
        if ans in valid_set:
            return ans
        print(t(f"  Invalid choice '{ans}'. Enter one of: {', '.join(valid)}",
                f"  无效选项 '{ans}'，请输入以下之一: {', '.join(valid)}"))

def build_equiv_cmd(sel: dict) -> str:
    parts = ["sudo", "./flash-gaokun3.sh"]
    mode = sel["mode"]
    if mode == "auto":
        parts.append("--auto-partition")
        parts += ["--disk", sel["disk_dev"]]
        if sel.get("gap_choice"):
            parts += ["--gap", str(sel["gap_choice"])]
        if sel.get("max_gib"):
            parts += ["--max-gib", str(sel["max_gib"])]
        parts += ["--dir", sel["img_dir"]]
    elif mode == "esp-only":
        parts += ["--esp-dev", sel["esp_dev"], "--esp-only", "--dir", sel["img_dir"]]
        if sel.get("macos_dev"):
            parts += ["--macos-dev", sel["macos_dev"]]
        if sel.get("no_backup"):
            parts.append("--no-backup")
        elif backup_dir:
            parts += ["--backup-dir", backup_dir]
    elif mode == "grow":
        parts.append("--grow-macos")
        if sel.get("disk_dev"):
            parts += ["--disk", sel["disk_dev"]]
        elif sel.get("macos_dev"):
            parts += ["--macos-dev", sel["macos_dev"]]
        if sel.get("max_gib"):
            parts += ["--max-gib", str(sel["max_gib"])]
    elif mode == "manual":
        parts += ["--esp-dev", sel["esp_dev"], "--macos-dev", sel["macos_dev"], "--dir", sel["img_dir"]]
        if sel.get("relabel_gpt"):
            parts.append("--relabel-gpt")
    if identity_file and mode in ("auto", "esp-only", "manual"):
        parts += ["--identity", identity_file]
    if no_identity and mode in ("auto", "esp-only", "manual"):
        parts.append("--no-identity")
    if lang_opt and lang_opt != "auto":
        parts += ["--lang", lang_opt]
    return " ".join(shlex.quote(p) for p in parts)

# Probe image directory (prefer init_img_dir; fall back to script_dir if init_img_dir lacks layout.json)
img_info = probe_img_dir(init_img_dir)
if not img_info["has_layout"] and os.path.abspath(init_img_dir) != os.path.abspath(script_dir):
    alt = probe_img_dir(script_dir)
    if alt["has_layout"]:
        img_info = alt
        init_img_dir = script_dir

disks = discover_disks(img_info["need_bytes"])
need_bytes = img_info["need_bytes"]

print("========================================================================")
print(t("  Gaokun3 macOS 27.3.1 (26C91) Interactive Flash Wizard  [Preflight First]",
        "  Gaokun3 macOS 27.3.1 (26C91) 交互式刷写向导  [默认先执行只读预检]"))
print("========================================================================")
if os.geteuid() != 0 and os.environ.get("GK3_FLASH_ALLOW_NONROOT") != "1":
    print(t("Note: Running as non-root. GPT scan & actual writing require root (sudo ./flash-gaokun3.sh).",
            "提示: 当前为非 root 用户，底层 GPT 空闲区探测与实际写入需要 sudo（建议用 sudo ./flash-gaokun3.sh 运行）。"))

# 1. Show image directory probe
print()
print(t("Step 1 · Check images", "第 1 步 · 检查镜像"))
print(f"    {img_info['path']}")
if img_info["has_layout"]:
    esp_st = "OK" if img_info["has_esp"] else t("MISSING", "缺失")
    if img_info["shared_mode"] == "single":
        sh_st = "Shared.raw.zst (OK)"
    elif img_info["shared_mode"] == "split":
        sh_st = t(f"Shared.raw.zst.part-* ({img_info['shared_count']} parts)",
                  f"分片 {img_info['shared_count']} 个（待校验）")
    else:
        sh_st = t("not found (OK for --esp-only / --grow-macos)", "未找到（仅 --esp-only / --grow-macos 无需此文件）")
    id_st = "OK" if img_info["has_identity"] else t("missing", "缺失")
    gr_st = "OK" if img_info["has_grow"] else t("missing", "缺失")
    print(t(f"    layout.json : {gib(need_bytes)} container {img_info['container']}",
            f"    基础镜像 {gib(need_bytes)}"))
    print(f"    MAC27EFI    : {esp_st}  |  Shared.raw : {sh_st}")
    print(f"    identity.py : {id_st}  |  grow_apfs.py : {gr_st}")
else:
    print(t("    layout.json not found here (you can enter the release folder path below; --grow-macos does not need images).",
            "    未在当前目录找到 layout.json（稍后可手动输入镜像目录；若只做 --grow-macos 无损扩容则无需镜像文件）。"))

# 2. Show detected disks & partitions & free gaps
print()
print(t("Step 2 · Review disks and unallocated space", "第 2 步 · 查看磁盘与未分配空间"))
all_parts: list[dict] = []
qualifying_disks: list[dict] = []
esp_candidates: list[dict] = []
grow_candidates: list[dict] = []

if not disks:
    print(t("    (No Linux block disks auto-detected; you can still type device paths manually.)",
            "    （未自动探测到 Linux 块设备；仍可在下方手动输入设备路径。）"))
else:
    for d in disks:
        tag = "  USB" if d["usb"] else ""
        print(f"    {d['dev']}  {gib(d['bytes'])}{tag}  {d['model']}".rstrip())
        if not d["gpt_ok"]:
            print(f"        ! {d['gpt_err']}")
            continue
        if d["parts"]:
            for p in d["parts"]:
                all_parts.append(p)
                nm = f" '{p['name']}'" if p["name"] else ""
                print(f"        - {p['dev']}  ({p['type_label']:<10} {gib(p['bytes']):>10}){nm}")
        else:
            print(t("        - (empty GPT disk)", "        - （空 GPT 磁盘，尚无分区）"))
        if d["gaps"]:
            qualifying_disks.append(d)
            for g in d["gaps"]:
                print(t(
                    f"        * FREE GAP #{g['index']}: {g['pos']} — {gib(g['bytes'])} available (macOS up to {gib(g['max_macos_bytes'])})",
                    f"        * 可用空闲区 #{g['index']}: {g['pos']} — 共 {gib(g['bytes'])}（可划给 macOS 最高 {gib(g['max_macos_bytes'])}）",
                ))
        else:
            print(t(
                f"        * No unallocated gap >= {gib(ESP_BYTES + need_bytes)} found.",
                f"        * 未检测到 >= {gib(ESP_BYTES + need_bytes)} 的未分配空闲区。",
            ))
        for ep in d["esp_matches"]:
            esp_candidates.append((d, ep))
        if d["grow_plan"] is not None:
            gp = d["grow_plan"]
            grow_candidates.append((d, gp))
            print(t(
                f"        * GROWABLE macOS: {gp['part']['dev']} {gib(gp['old_bytes'])} -> {gib(gp['new_bytes'])} (+{gib(gp['added_bytes'])})",
                f"        * 可无损扩容 macOS: {gp['part']['dev']} 当前 {gib(gp['old_bytes'])} -> 可扩至 {gib(gp['new_bytes'])}（+{gib(gp['added_bytes'])}）",
            ))

# 3. Choose operation mode
print()
print(t("Step 3 · Choose an operation", "第 3 步 · 选择操作"))
print(t("    [1] Install in unallocated space",
        "    [1] 全新安装到未分配空间"))
print(t("    [2] Update MAC27EFI only, keep macOS data",
        "    [2] 只更新 MAC27EFI，保留 macOS 数据"))
print(t("    [3] Grow macOS into adjacent unallocated space after it",
        "    [3] 扩容已有 macOS，使用紧邻其后的未分配空间"))
print(t("    [4] Overwrite two existing partitions, erasing their contents",
        "    [4] 覆盖指定的两个已有分区，会清空目标数据"))
print(t("    [0] Quit", "    [0] 退出"))

mode_choice = ask_choice(
    t("Choose an operation (Enter to quit): ", "请选择操作编号（回车退出）："),
    ["0", "1", "2", "3", "4", "q"],
    "0",
)
if mode_choice in ("0", "q"):
    print(t("Cancelled. No changes made.", "已退出，未对磁盘做任何修改。"))
    sys.exit(10)

def prompt_img_dir(require_shared: bool) -> str:
    cur = init_img_dir
    while True:
        info = probe_img_dir(cur)
        ok = info["has_layout"] and info["has_esp"] and (not require_shared or info["shared_mode"] != "none")
        hint = t("OK", "文件齐全") if ok else t("incomplete", "文件不完整")
        ans = ask(
            t(f"Image directory (--dir) [{cur} ({hint})]: ",
              f"镜像目录 (--dir) [{cur}（{hint}）]: "),
            cur,
        )
        info2 = probe_img_dir(ans)
        if not info2["exists"]:
            print(t(f"  Directory not found: {ans}", f"  目录不存在: {ans}"))
            cur = ans
            continue
        if not info2["has_layout"] or not info2["has_esp"]:
            print(t(f"  Warning: {ans} is missing layout.json or MAC27EFI.img.zst.",
                    f"  提示: {ans} 缺少 layout.json 或 MAC27EFI.img.zst。"))
        if require_shared and info2["shared_mode"] == "none":
            print(t(f"  Warning: {ans} is missing Shared.raw.zst (or Shared.raw.zst.part-*).",
                    f"  提示: {ans} 缺少 Shared.raw.zst（或分卷 Shared.raw.zst.part-*）。"))
        return ans

def prompt_disk(preferred: list[dict]) -> tuple[str, dict | None]:
    # A USB live system can itself have the only large gap. Do not
    # recommend it or preselect any drive, even if the list has one entry.
    pool = [d for d in (preferred or disks) if not d["usb"]]
    print()
    print(t("Select target disk", "选择目标磁盘"))
    print(t("    Do not select the USB boot disk.", "    USB 启动盘请勿选作目标。"))
    if pool:
        for i, d in enumerate(pool, 1):
            print(f"    [{i}] {d['dev']}  {gib(d['bytes'])}  {d['model']}".rstrip())
        while True:
            ans = ask(t("Select disk number or type a device path (Enter to cancel): ",
                        "请选择磁盘编号或输入设备路径（回车取消）："))
            if not ans:
                print(t("Cancelled. No changes made.", "已退出，未对磁盘做任何修改。"))
                sys.exit(10)
            if ans.isdigit() and 1 <= int(ans) <= len(pool):
                d = pool[int(ans) - 1]
                return d["dev"], d
            if ans.startswith("/"):
                matched = next((x for x in disks if x["dev"] == ans), None)
                return ans, matched
            print(t("  Enter a valid number or /dev/... path.", "  请输入有效编号或 /dev/... 设备路径。"))
    while True:
        ans = ask(t("Enter target whole-disk path (e.g. /dev/nvme0n1): ",
                    "请输入目标整盘路径（例如 /dev/nvme0n1）: "))
        if not ans:
            sys.exit(10)
        if ans.startswith("/"):
            return ans, None
        print(t("  Please enter a valid device path starting with '/'.", "  请输入以 '/' 开头的有效设备路径。"))

def prompt_partition(label_en: str, label_zh: str, preferred_dev: str = "") -> tuple[str, dict | None]:
    if all_parts:
        print()
        print(t(f"Available partitions for {label_en}:", f"可选分区（用于 {label_zh}）:"))
        default_idx = ""
        for i, p in enumerate(all_parts, 1):
            mark = ""
            if preferred_dev and p["dev"] == preferred_dev:
                default_idx = str(i)
                mark = t("  <-- recommended", "  <-- 推荐")
            nm = f" '{p['name']}'" if p["name"] else ""
            print(f"    [{i}] {p['dev']} ({p['type_label']}, {gib(p['bytes'])}){nm}{mark}")
        def_hint = f" (default {default_idx} = {preferred_dev})" if default_idx else ""
        def_hint_zh = f"（默认 {default_idx} = {preferred_dev}）" if default_idx else ""
        while True:
            ans = ask(
                t(f"Select {label_en} [1-{len(all_parts)}] or type path{def_hint}: ",
                  f"选择 {label_zh} 编号 [1-{len(all_parts)}] 或直接输入路径{def_hint_zh}: "),
                default_idx,
            )
            if ans.isdigit() and 1 <= int(ans) <= len(all_parts):
                p = all_parts[int(ans) - 1]
                return p["dev"], p
            if ans.startswith("/"):
                matched = next((x for x in all_parts if x["dev"] == ans), None)
                return ans, matched
            print(t("  Enter a valid number or /dev/... path.", "  请输入有效编号或 /dev/... 分区路径。"))
    while True:
        ans = ask(t(f"Enter {label_en} path (e.g. /dev/nvme0n1p7): ",
                    f"请输入 {label_zh} 分区路径（例如 /dev/nvme0n1p7）: "), preferred_dev)
        if not ans:
            sys.exit(10)
        if ans.startswith("/"):
            return ans, None
        print(t("  Please enter a valid partition path starting with '/'.", "  请输入以 '/' 开头的有效分区路径。"))

sel: dict = {
    "mode": "",
    "disk_dev": "",
    "esp_dev": "",
    "macos_dev": "",
    "gap_choice": "",
    "max_gib": "",
    "relabel_gpt": False,
    "no_backup": init_no_backup,
    "img_dir": init_img_dir,
}

if mode_choice == "1":
    sel["mode"] = "auto"
    sel["img_dir"] = prompt_img_dir(require_shared=True)
    new_info = probe_img_dir(sel["img_dir"])
    if new_info["has_layout"] and new_info["need_bytes"] != need_bytes:
        need_bytes = new_info["need_bytes"]
        disks = discover_disks(need_bytes)
        qualifying_disks = [d for d in disks if d["gaps"]]
    disk_dev, disk_obj = prompt_disk(qualifying_disks)
    sel["disk_dev"] = disk_dev
    chosen_gap = None
    if disk_obj and disk_obj["gaps"]:
        if len(disk_obj["gaps"]) == 1:
            chosen_gap = disk_obj["gaps"][0]
            print(t(f"  Auto-selected free gap #1: {chosen_gap['pos']} ({gib(chosen_gap['bytes'])})",
                    f"  已自动选中唯一可用空闲区 #1: {chosen_gap['pos']}（{gib(chosen_gap['bytes'])}）"))
        else:
            print()
            print(t("Multiple qualifying free gaps found:", "检测到多段可用空闲区:"))
            for g in disk_obj["gaps"]:
                print(t(f"    [{g['index']}] {g['pos']} — {gib(g['bytes'])} (macOS up to {gib(g['max_macos_bytes'])})",
                        f"    [{g['index']}] {g['pos']} — 共 {gib(g['bytes'])}（macOS 最高可用 {gib(g['max_macos_bytes'])}）"))
            g_ans = ask_choice(
                t(f"Select free gap [1-{len(disk_obj['gaps'])}] (Enter to cancel): ",
                  f"请选择空闲区编号 [1-{len(disk_obj['gaps'])}]（回车取消）："),
                ["", *[str(g["index"]) for g in disk_obj["gaps"]]],
                "",
            )
            if not g_ans:
                print(t("Cancelled. No changes made.", "已退出，未对磁盘做任何修改。"))
                sys.exit(10)
            sel["gap_choice"] = g_ans
            chosen_gap = disk_obj["gaps"][int(g_ans) - 1]
    print(t("  macOS will use the selected gap after the 1 GiB EFI partition (up to 1354 GiB).",
            "  扣除 1 GiB EFI 后，macOS 将用满所选空闲区（上限 1354 GiB）。"))

elif mode_choice == "2":
    sel["mode"] = "esp-only"
    sel["img_dir"] = prompt_img_dir(require_shared=False)
    pref_esp = esp_candidates[0][1]["dev"] if len(esp_candidates) == 1 and not esp_candidates[0][0]["usb"] else ""
    esp_dev, _ = prompt_partition("MAC27EFI partition", "MAC27EFI 分区", pref_esp)
    sel["esp_dev"] = esp_dev
    if not init_no_backup:
        bk = ask_choice(
            t("Backup existing MAC27EFI before overwriting? [Y/n] (default Y): ",
              "覆盖前是否先备份旧 MAC27EFI？[Y/n]（默认 Y）: "),
            ["y", "yes", "n", "no"],
            "y",
        )
        sel["no_backup"] = bk in ("n", "no")

elif mode_choice == "3":
    sel["mode"] = "grow"
    grow_disks = [d for d, _ in grow_candidates]
    disk_dev, disk_obj = prompt_disk(grow_disks)
    sel["disk_dev"] = disk_dev
    if disk_obj and disk_obj["grow_plan"]:
        gp = disk_obj["grow_plan"]
        print(t(
            f"  Detected growable macOS: {gp['part']['dev']} {gib(gp['old_bytes'])} -> {gib(gp['new_bytes'])} (+{gib(gp['added_bytes'])})",
            f"  检测到可扩容分区: {gp['part']['dev']} 当前 {gib(gp['old_bytes'])} -> 扩满可达 {gib(gp['new_bytes'])}（+{gib(gp['added_bytes'])}）",
        ))
    mg = ask(
        t("Cap target macOS size at N GiB (--max-gib), or press Enter to fill all trailing space: ",
          "是否限制扩容上限（整数 GiB，直接回车默认扩满全部紧邻尾部空闲区）: "),
        "",
    )
    while mg != "" and (not mg.isdigit() or int(mg) < 1 or int(mg) > 1354):
        print(t("  Enter an integer between 1 and 1354, or press Enter for no cap.",
                "  请输入 1 到 1354 之间的整数，或直接回车不限制。"))
        mg = ask(t("Max GiB (Enter = fill all): ", "目标上限 GiB（回车=扩满）: "), "")
    sel["max_gib"] = mg

elif mode_choice == "4":
    sel["mode"] = "manual"
    sel["img_dir"] = prompt_img_dir(require_shared=True)
    esp_dev, esp_obj = prompt_partition("MAC27EFI partition", "MAC27EFI 分区")
    mac_dev, mac_obj = prompt_partition("macOS APFS partition", "macOS APFS 分区")
    sel["esp_dev"] = esp_dev
    sel["macos_dev"] = mac_dev
    need_relabel = False
    if esp_obj and (esp_obj["type"] != ESP_TYPE or esp_obj["name"].upper() != "MAC27EFI"):
        need_relabel = True
    if mac_obj and (mac_obj["type"] != APFS_TYPE or mac_obj["name"] != "macOS"):
        need_relabel = True
    if need_relabel:
        rl = ask_choice(
            t("Selected partitions do not yet have EF00/'MAC27EFI' + AF0A/'macOS' GPT labels. Authorize --relabel-gpt? [y/N]: ",
              "所选分区当前 GPT 类型或名称还不是 EF00/'MAC27EFI' + AF0A/'macOS'。是否授权 --relabel-gpt 自动修正标签？[y/N]: "),
            ["y", "yes", "n", "no"],
            "n",
        )
        sel["relabel_gpt"] = rl in ("y", "yes")

equiv = build_equiv_cmd(sel)
sel["equiv_cmd"] = equiv
print()
print("------------------------------------------------------------------------")
print(t("Equivalent CLI command (read-only preflight):", "等效命令行（只读预检）:"))
print(f"  {equiv}")
print(t("Starting READ-ONLY PREFLIGHT now (no disk or GPT changes yet)...",
        "正在启动【只读预检】（此时不会对磁盘或 GPT 做任何修改）..."))
print("------------------------------------------------------------------------")
out_path.write_text(json.dumps(sel), encoding="utf-8")
PY
  python3 -B "$WIZARD_PY" "$WIZARD_OUT" "$IMG_DIR" "$WIZARD_SCRIPT_DIR" "$NO_BACKUP" "$EXPLICIT_DRY_RUN" "$FLASH_LANG_OPT" "$IDENTITY_FILE" "$NO_IDENTITY" "$BACKUP_DIR" || WIZARD_RC=$?
  rm -f "$WIZARD_PY"
  if [ "$WIZARD_RC" -eq 10 ]; then
    rm -f "$WIZARD_OUT"
    exit 0
  elif [ "$WIZARD_RC" -ne 0 ]; then
    rm -f "$WIZARD_OUT"
    exit "$WIZARD_RC"
  fi
  _WMODE="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["mode"])' "$WIZARD_OUT")"
  IMG_DIR="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["img_dir"])' "$WIZARD_OUT")"
  DISK_DEV="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["disk_dev"])' "$WIZARD_OUT")"
  ESP_DEV="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["esp_dev"])' "$WIZARD_OUT")"
  MACOS_DEV="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["macos_dev"])' "$WIZARD_OUT")"
  GAP_CHOICE="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["gap_choice"])' "$WIZARD_OUT")"
  MAX_GIB="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["max_gib"])' "$WIZARD_OUT")"
  EQUIV_CMD="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["equiv_cmd"])' "$WIZARD_OUT")"
  [ "$(python3 -c 'import json,sys; print(1 if json.load(open(sys.argv[1]))["relabel_gpt"] else 0)' "$WIZARD_OUT")" -eq 1 ] && RELABEL_GPT=1
  [ "$(python3 -c 'import json,sys; print(1 if json.load(open(sys.argv[1]))["no_backup"] else 0)' "$WIZARD_OUT")" -eq 1 ] && NO_BACKUP=1
  rm -f "$WIZARD_OUT"
  case "$_WMODE" in
    auto) AUTO_PARTITION=1 ;;
    esp-only) ESP_ONLY=1 ;;
    grow) GROW_MACOS=1 ;;
    manual) ;;
  esac
  unset _WMODE WIZARD_OUT WIZARD_RC WIZARD_SCRIPT_DIR WIZARD_PY
  if [ "$EXPLICIT_DRY_RUN" -eq 0 ]; then
    INTERACTIVE_CONFIRM=1
  fi
fi

interactive_confirm_write() {
  local action_en="$1"
  local action_zh="$2"
  if [ "$DO_WRITE" -ne 0 ]; then
    return 0
  fi
  if [ "$INTERACTIVE_CONFIRM" -eq 1 ] && [ "$EXPLICIT_DRY_RUN" -eq 0 ]; then
    if [ "$(id -u)" -ne 0 ] && [ "${GK3_FLASH_ALLOW_NONROOT:-0}" != "1" ]; then
      msg "[preflight] Read-only check passed, but root (sudo) is required to write. Run:" \
          "[预检] 只读预检已通过，但写入块设备需要 root 权限。请使用 sudo 运行:"
      [ -n "$EQUIV_CMD" ] && printf '  %s --yes\n' "$EQUIV_CMD"
      exit 0
    fi
    printf '\n'
    if [ "$FLASH_LANG" = "zh" ]; then
      printf '以上只读预检已全部通过。确认立即执行【%s】？\n' "$action_zh"
      printf '输入 yes 才会写入，直接回车取消：'
    else
      printf 'All read-only preflight checks PASSED. Proceed with [%s] now?\n' "$action_en"
      printf "Type 'yes' to confirm, or press Enter to cancel [N]: "
    fi
    local _ans=""
    read -r _ans || _ans=""
    case "$_ans" in
      yes|YES|Yes)
        DO_WRITE=1
        return 0
        ;;
      *)
        msg "[cancelled] Aborted by user. No disk or GPT changes were made." \
            "[已取消] 用户已取消操作，未对磁盘或 GPT 做任何修改。"
        if [ -n "$EQUIV_CMD" ]; then
          msg "To execute later without interactive prompts, run:" "如需稍后直接执行，可运行:"
          printf '  %s --yes\n' "$EQUIV_CMD"
        fi
        exit 0
        ;;
    esac
  fi
  return 1
}

if [ "$DO_WRITE" -eq 1 ] && [ "$EXPLICIT_DRY_RUN" -eq 1 ]; then
  err "--yes and --dry-run cannot be used together." "--yes 与 --dry-run 不能同时使用。"
  exit 2
fi
if [ "$NO_IDENTITY" -eq 1 ] && [ -n "$IDENTITY_FILE" ]; then
  err "--identity and --no-identity cannot be used together." "--identity 与 --no-identity 不能同时使用。"
  exit 2
fi
if [ -n "$GAP_CHOICE" ]; then
  case "$GAP_CHOICE" in
    ""|*[!0-9]*|0)
      err "--gap must be a positive integer (1, 2, ...), got '$GAP_CHOICE'." "--gap 必须为正整数（1、2、...），当前输入为 '$GAP_CHOICE'。"
      exit 2 ;;
  esac
fi

if [ -n "$MAX_GIB" ]; then
  case "$MAX_GIB" in
    ""|*[!0-9]*|0)
      err "--max-gib must be a positive integer (<= 1354), got '$MAX_GIB'." "--max-gib 必须为正整数（<= 1354），当前输入为 '$MAX_GIB'。"
      exit 2 ;;
  esac
  if [ "$MAX_GIB" -gt 1354 ]; then
    err "--max-gib cannot exceed 1354 GiB (APFS single-page internal-pool limit)." "--max-gib 不能超过 1354 GiB（APFS 单页内部池上限）。"
    exit 2
  fi
fi

if [ "$GROW_MACOS" -eq 1 ]; then
  if [ "$AUTO_PARTITION" -eq 1 ] || [ "$ESP_ONLY" -eq 1 ] || [ "$LEGACY_FILL_FLAG" -eq 1 ] || [ "$RELABEL_GPT" -eq 1 ] || [ -n "$ESP_DEV" ] || [ -n "$GAP_CHOICE" ]; then
    err "--grow-macos cannot be combined with --auto-partition, --expand-tail, --esp-only, --esp-dev, --gap, or --relabel-gpt." \
        "--grow-macos 不能与 --auto-partition、--expand-tail、--esp-only、--esp-dev、--gap 或 --relabel-gpt 同时使用。"
    exit 2
  fi
  if [ -z "$DISK_DEV" ] && [ -z "$MACOS_DEV" ]; then
    err "--grow-macos requires --disk <DISK_DEV> (e.g. /dev/nvme0n1) or --macos-dev <APFS_PART>." \
        "--grow-macos 需要指定 --disk <整盘设备>（如 /dev/nvme0n1）或 --macos-dev <macOS 分区>。"
    exit 2
  fi
  if [ -n "$DISK_DEV" ] && [ -n "$MACOS_DEV" ]; then
    err "pass either --disk or --macos-dev with --grow-macos, not both." \
        "--grow-macos 请只传 --disk 或 --macos-dev 其中之一，不要同时指定。"
    exit 2
  fi
elif [ "$AUTO_PARTITION" -eq 1 ]; then
  if [ -z "$DISK_DEV" ]; then
    err "--auto-partition requires --disk <DISK_DEV> (e.g. --disk /dev/nvme0n1)." "--auto-partition 必须配合 --disk <整盘设备> 使用（例如 --disk /dev/nvme0n1）。"
    usage >&2
    exit 2
  fi
  if [ -n "$ESP_DEV" ] || [ -n "$MACOS_DEV" ]; then
    err "--auto-partition cannot be combined with --esp-dev or --macos-dev." "--auto-partition 不能与 --esp-dev 或 --macos-dev 同时使用。"
    exit 2
  fi
  if [ "$ESP_ONLY" -eq 1 ]; then
    err "--auto-partition cannot be combined with --esp-only." "--auto-partition 不能与 --esp-only 同时使用。"
    exit 2
  fi
  if [ "$RELABEL_GPT" -eq 1 ]; then
    err "--auto-partition cannot be combined with --relabel-gpt (new partitions are labeled automatically)." "--auto-partition 不能与 --relabel-gpt 同时使用（新建分区会自动设置正确的 GPT 类型与名称）。"
    exit 2
  fi
else
  if [ "$LEGACY_FILL_FLAG" -eq 1 ] || [ -n "$MAX_GIB" ]; then
    err "--expand-tail and --max-gib require --auto-partition or --grow-macos." "--expand-tail 和 --max-gib 需配合 --auto-partition 或 --grow-macos 使用。"
    exit 2
  fi
  if [ -n "$DISK_DEV" ] || [ -n "$GAP_CHOICE" ]; then
    err "--disk and --gap are only valid together with --auto-partition." "--disk 和 --gap 仅在启用 --auto-partition 时有效。"
    exit 2
  fi
  if [ -z "$ESP_DEV" ]; then
    err "--esp-dev (or --esp) is required, or use --auto-partition --disk <DISK_DEV>." "必须指定 --esp-dev（或 --esp），或改用 --auto-partition --disk <整盘设备>。"
    usage >&2
    exit 2
  fi
  if [ "$ESP_ONLY" -eq 0 ] && [ -z "$MACOS_DEV" ]; then
    err "specify --macos-dev <DEV> (or --macos <DEV>) or pass --esp-only." "请指定 --macos-dev <DEV>（或 --macos <DEV>），或传入 --esp-only。"
    usage >&2
    exit 2
  fi
fi

if [ "$DO_WRITE" -eq 1 ] && [ "$(id -u)" -ne 0 ] && [ "${GK3_FLASH_ALLOW_NONROOT:-0}" != "1" ]; then
  err "run as root (sudo) with --yes to write block devices." "使用 --yes 写入块设备时必须以 root（sudo）权限运行。"
  exit 1
fi

REQ_TOOLS=(python3 lsblk blockdev findmnt dd sha256sum)
if [ "$GROW_MACOS" -eq 0 ]; then
  REQ_TOOLS+=(zstd)
fi
if [ "$RELABEL_GPT" -eq 1 ] || [ "$AUTO_PARTITION" -eq 1 ] || [ "$GROW_MACOS" -eq 1 ]; then
  REQ_TOOLS+=(sgdisk)
fi
for cmd in "${REQ_TOOLS[@]}"; do
  command -v "$cmd" >/dev/null 2>&1 || {
    err "missing required tool '$cmd'" "缺少必需工具 '$cmd'（请先安装对应软件包，如 gdisk / zstd / util-linux）。"
    exit 1
  }
done

if [ "$GROW_MACOS" -eq 0 ] && ! dd if=/dev/null iflag=fullblock bs=4M status=none >/dev/null 2>&1; then
  err "dd lacks iflag=fullblock. Install coreutils." "dd 不支持 iflag=fullblock，请安装 coreutils。"
  exit 1
fi

# Check device numbers so aliases cannot hide an active target. Sibling
# partitions, including a live Linux root or swap, are not write targets.
check_linux_usage() {
  if [ "${GK3_FLASH_TEST_MOCK_DEV:-0}" = 1 ] && [ -f "$1" ]; then return; fi
  python3 - "$1" <<'PY'
import os, re, stat, sys
from pathlib import Path

def busy_reason(number, holders, swaps, mounts):
    key = f"{os.major(number)}:{os.minor(number)}"
    if any(holders.iterdir()):
        return "active device mapping / 设备映射占用"
    if any(row.split()[2] == key for row in mounts.splitlines()):
        return "mounted / 已挂载"
    lines = swaps.splitlines()
    if not lines or lines[0].split()[:2] != ["Filename", "Type"]:
        raise ValueError("invalid /proc/swaps")
    for row in lines[1:]:
        path, kind, *_ = row.split()
        if kind == "file":
            continue
        path = re.sub(r"\\([0-7]{3})", lambda m: chr(int(m[1], 8)), path)
        info = os.stat(path)
        if kind != "partition" or not stat.S_ISBLK(info.st_mode):
            raise ValueError("unknown swap device")
        if info.st_rdev == number:
            return "active swap / 正在用作交换分区"
    return None

if __name__ == "__main__":
    dev = sys.argv[1]
    try:
        info = os.stat(dev)
        if not stat.S_ISBLK(info.st_mode):
            raise ValueError("not a block device")
        n = info.st_rdev
        path = Path("/sys/dev/block") / f"{os.major(n)}:{os.minor(n)}"
        reason = busy_reason(n, path / "holders", Path("/proc/swaps").read_text(),
                             Path("/proc/self/mountinfo").read_text(errors="surrogateescape"))
    except (OSError, ValueError, IndexError) as exc:
        reason = f"cannot verify device usage / 无法确认设备占用状态 ({exc})"
    if reason:
        sys.exit(f"Error / 错误: {dev} — {reason}")
PY
}

check_whole_disk() {
  local disk="$1"
  if [ "${GK3_FLASH_TEST_MOCK_DEV:-0}" = "1" ]; then
    [ -e "$disk" ] || { err "mock disk $disk does not exist." "模拟磁盘 $disk 不存在。"; exit 1; }
  else
    [ -b "$disk" ] || { err "$disk is not a block device." "$disk 不是块设备。"; exit 1; }
  fi
  local dtype
  check_linux_usage "$disk"
  dtype="$(lsblk -ndo TYPE "$disk" 2>/dev/null | head -n 1 || true)"
  if [ "$dtype" != "disk" ] && [ "$dtype" != "loop" ]; then
    err "$disk must be a whole disk (lsblk TYPE='disk' or 'loop'), got '${dtype:-unknown}'." \
        "$disk 必须是整盘设备（lsblk TYPE 应为 'disk' 或 'loop'），当前为 '${dtype:-unknown}'。"
    exit 1
  fi
}

check_block_and_unmounted() {
  local dev="$1"
  if [ "${GK3_FLASH_TEST_MOCK_DEV:-0}" = "1" ]; then
    [ -e "$dev" ] || { err "mock target $dev does not exist." "模拟目标设备 $dev 不存在。"; exit 1; }
  else
    [ -b "$dev" ] || { err "$dev is not a block device." "$dev 不是块设备。"; exit 1; }
  fi
  local dtype
  dtype="$(lsblk -ndo TYPE "$dev" 2>/dev/null | head -n 1 || true)"
  if [ "$dtype" != "part" ]; then
    err "$dev must be a partition (lsblk TYPE='part'), got '${dtype:-unknown}'." \
        "$dev 必须是分区设备（lsblk TYPE='part'），当前为 '${dtype:-unknown}'。"
    exit 1
  fi
  local rc=0
  findmnt -rn -S "$dev" >/dev/null 2>&1 || rc=$?
  if [ "$rc" -eq 0 ]; then
    err "$dev is currently mounted. Unmount it first." "$dev 当前已挂载，请先卸载（umount）后再操作。"
    exit 1
  elif [ "$rc" -ne 1 ]; then
    err "findmnt failed (exit $rc) checking $dev; refusing to continue." "findmnt 检查 $dev 失败（退出码 $rc），拒绝继续。"
    exit 1
  fi
  check_linux_usage "$dev"
}

part_dev_path() {
  local disk="$1"
  local num="$2"
  case "$disk" in
    *[0-9]) printf '%sp%s\n' "$disk" "$num" ;;
    *)      printf '%s%s\n' "$disk" "$num" ;;
  esac
}

part_parent_disk() {
  local dev="$1"
  local pk
  pk="$(lsblk -ndo PKNAME "$dev" 2>/dev/null | head -n 1 || true)"
  [ -n "$pk" ] || { err "cannot resolve parent disk for $dev." "无法解析 $dev 所属的父磁盘。"; exit 1; }
  if [ "${GK3_FLASH_TEST_MOCK_DEV:-0}" = "1" ] && [ -e "$pk" ]; then
    printf '%s\n' "$pk"
  else
    printf '/dev/%s\n' "$pk"
  fi
}

part_number() {
  local dev="$1"
  if [ -r "/sys/class/block/$(basename "$dev")/partition" ]; then
    cat "/sys/class/block/$(basename "$dev")/partition"
    return
  fi
  local pn
  pn="$(lsblk -ndo PARTN "$dev" 2>/dev/null | head -n 1 || true)"
  [ -n "$pn" ] || { err "cannot determine GPT partition number for $dev." "无法确定 $dev 的 GPT 分区号。"; exit 1; }
  printf '%s\n' "$pn"
}

ESP_IMG="$IMG_DIR/MAC27EFI.img.zst"
LAYOUT_JSON="$IMG_DIR/layout.json"
SUMS_FILE="$IMG_DIR/SHA256SUMS"
SHARED_SUMS_FILE="$IMG_DIR/Shared.raw.zst.sha256"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IDENTITY_TOOL=""
if [ -f "$IMG_DIR/identity.py" ]; then
  IDENTITY_TOOL="$IMG_DIR/identity.py"
elif [ -f "$SCRIPT_DIR/identity.py" ]; then
  IDENTITY_TOOL="$SCRIPT_DIR/identity.py"
fi

GROW_TOOL=""
if [ -f "$IMG_DIR/grow_apfs.py" ]; then
  GROW_TOOL="$IMG_DIR/grow_apfs.py"
elif [ -f "$SCRIPT_DIR/grow_apfs.py" ]; then
  GROW_TOOL="$SCRIPT_DIR/grow_apfs.py"
fi

if [ "$GROW_MACOS" -eq 1 ]; then
  [ -n "$GROW_TOOL" ] || {
    err "missing grow_apfs.py alongside $IMG_DIR or $SCRIPT_DIR." \
        "在 $IMG_DIR 或 $SCRIPT_DIR 中未找到 grow_apfs.py。"
    exit 1
  }
  if [ -n "$DISK_DEV" ]; then
    check_whole_disk "$DISK_DEV"
    GROW_DISK="$DISK_DEV"
    GROW_NUM=""
  else
    check_block_and_unmounted "$MACOS_DEV"
    GROW_DISK="$(part_parent_disk "$MACOS_DEV")"
    GROW_NUM="$(part_number "$MACOS_DEV")"
  fi

  msg "[preflight] Inspecting GPT and APFS container on $GROW_DISK for lossless macOS expansion..." \
      "[预检] 正在检查 $GROW_DISK 的 GPT 分区表与现有 macOS APFS 容器（无损扩容模式）..."

  GROW_PLAN="$(python3 - "$GROW_DISK" "${GROW_NUM:-}" "${MAX_GIB:-}" "$GROW_TOOL" <<'PY'
from __future__ import annotations
import importlib.util, json, os, stat, struct, subprocess, sys, uuid, zlib
from pathlib import Path

ZH = os.environ.get("FLASH_LANG") == "zh"
def fail(en: str, zh: str) -> None:
    print(f"错误: {zh}" if ZH else f"Error: {en}", file=sys.stderr)
    sys.exit(1)

disk = Path(sys.argv[1])
slot_arg = int(sys.argv[2]) if sys.argv[2] else None
max_gib = int(sys.argv[3]) if sys.argv[3] else None
grow_tool_path = Path(sys.argv[4])

APFS_TYPE = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC").bytes_le
MAX_APFS_BYTES = 1354 << 30
ALIGN_SECTORS = 2048

if stat.S_ISBLK(disk.stat().st_mode):
    ss = int(subprocess.check_output(["blockdev", "--getss", str(disk)], text=True).strip())
    if ss != 512:
        fail(f"unsupported logical sector size {ss}", f"不支持的逻辑扇区大小 {ss}")
    disk_bytes = int(subprocess.check_output(["blockdev", "--getsize64", str(disk)], text=True).strip())
else:
    disk_bytes = disk.stat().st_size
disk_blocks = disk_bytes // 512

try:
    with disk.open("rb") as f:
        def read_at(lba: int, size: int = 512) -> bytes:
            f.seek(lba * 512)
            d = f.read(size)
            if len(d) != size:
                fail(f"short GPT read at LBA {lba}", f"读取 LBA {lba} 处 GPT 失败")
            return d
        mbr = read_at(0)
        if mbr[510:512] != b"\x55\xaa" or not any(
            mbr[i + 4] == 0xEE and struct.unpack_from("<I", mbr, i + 8)[0] == 1 for i in range(446, 510, 16)
        ):
            fail(f"missing protective MBR on {disk}", f"{disk} 缺少保护性 MBR")

        def read_gpt(cur_lba: int, alt_lba: int):
            h = bytearray(read_at(cur_lba))
            if h[:8] != b"EFI PART":
                fail("missing GPT signature", "缺少 GPT 签名")
            hsz, hcrc = struct.unpack_from("<II", h, 12)
            h[16:20] = b"\0\0\0\0"
            if (zlib.crc32(h[:hsz]) & 0xFFFFFFFF) != hcrc:
                fail("corrupt GPT header CRC", "GPT 头 CRC 校验损坏")
            cl, al, first, last, dguid, tbl, cnt, stride, acrc = struct.unpack_from("<QQQQ16sQIII", h, 24)
            if (cl, al) != (cur_lba, alt_lba) or stride != 128 or not (0 < cnt <= 1024):
                fail("invalid GPT header geometry", "GPT 头布局无效")
            ents = read_at(tbl, cnt * stride)
            if (zlib.crc32(ents) & 0xFFFFFFFF) != acrc:
                fail("corrupt GPT array CRC", "GPT 分区数组 CRC 校验损坏")
            return first, last, cnt, ents

        pri = read_gpt(1, disk_blocks - 1)
        bak = read_gpt(disk_blocks - 1, 1)
        if pri != bak:
            fail("primary and backup GPT copies disagree", "主/备 GPT 不一致")
        first_usable, last_usable, part_count, ents = pri
except PermissionError:
    fail(f"cannot read GPT from {disk} (run with sudo)", f"无权读取 {disk} 的 GPT（请使用 sudo 运行）")

parts = []
by_slot = {}
for idx in range(part_count):
    ent = ents[idx * 128 : (idx + 1) * 128]
    pt = ent[:16]
    if pt == b"\0" * 16:
        continue
    pguid = str(uuid.UUID(bytes_le=ent[16:32])).upper()
    lo, hi = struct.unpack_from("<QQ", ent, 32)
    nm = ent[56:128].decode("utf-16le", "ignore").rstrip("\0")
    slot = idx + 1
    parts.append((slot, lo, hi, pt, nm, pguid))
    by_slot[slot] = (lo, hi, pt, nm, pguid)

parts_sorted = sorted(parts, key=lambda x: x[1])
for a, b in zip(parts_sorted, parts_sorted[1:]):
    if a[2] >= b[1]:
        fail(f"overlapping GPT partitions p{a[0]} and p{b[0]}", f"GPT 分区 p{a[0]} 与 p{b[0]} 存在重叠")

if slot_arg is None:
    apfs_slots = [s for s, _, _, pt, nm, _ in parts if pt == APFS_TYPE and nm == "macOS"]
    if len(apfs_slots) != 1:
        fail(
            f"expected exactly 1 Apple_APFS 'macOS' partition on {disk}, found {len(apfs_slots)} (slots={apfs_slots})",
            f"{disk} 上预期恰好存在 1 个名为 'macOS' 的 Apple_APFS 分区，实际找到 {len(apfs_slots)} 个（槽位={apfs_slots}）",
        )
    slot = apfs_slots[0]
else:
    if slot_arg not in by_slot:
        fail(f"partition slot p{slot_arg} not found on {disk}", f"{disk} 上未找到分区槽位 p{slot_arg}")
    slot = slot_arg

m_lo, m_hi, m_type, m_name, m_pguid = by_slot[slot]
if m_type != APFS_TYPE or m_name != "macOS":
    fail(
        f"p{slot} is not an Apple_APFS 'macOS' partition (name={m_name!r})",
        f"p{slot} 不是名为 'macOS' 的 Apple_APFS 分区（当前名称={m_name!r}）",
    )

cur_sectors = m_hi - m_lo + 1
cur_bytes = cur_sectors * 512

# Find contiguous unallocated space immediately following p{slot}
next_lo = last_usable + 1
for s, lo, hi, _, _, _ in parts_sorted:
    if lo > m_hi:
        next_lo = lo
        break

max_hi_free = next_lo - 1
# Align end sector down so partition length is a clean 1 MiB (or 4 KiB) multiple
avail_total_sectors = max_hi_free - m_lo + 1
aligned_sectors = (avail_total_sectors // ALIGN_SECTORS) * ALIGN_SECTORS
if aligned_sectors <= cur_sectors:
    aligned_sectors = (avail_total_sectors // 8) * 8

cap_bytes = min(MAX_APFS_BYTES, (max_gib << 30) if max_gib is not None else MAX_APFS_BYTES)
cap_sectors = cap_bytes // 512
target_sectors = min(aligned_sectors, cap_sectors)
if target_sectors <= cur_sectors:
    free_tail_mib = max(0, (max_hi_free - m_hi) * 512) / (1 << 20)
    fail(
        f"no growable contiguous free space after p{slot} (current {cur_bytes / (1<<30):.2f} GiB, trailing free {free_tail_mib:.1f} MiB)",
        f"p{slot} 之后没有可供扩容的连续未分配空间（当前 {cur_bytes / (1<<30):.2f} GiB，紧邻空闲 {free_tail_mib:.1f} MiB）",
    )

new_hi = m_lo + target_sectors - 1
target_bytes = target_sectors * 512
leftover_bytes = (max_hi_free - new_hi) * 512

print(json.dumps({
    "disk": str(disk),
    "disk_bytes": disk_bytes,
    "slot": slot,
    "pguid": m_pguid,
    "lo": m_lo,
    "old_hi": m_hi,
    "new_hi": new_hi,
    "old_bytes": cur_bytes,
    "new_bytes": target_bytes,
    "added_bytes": target_bytes - cur_bytes,
    "leftover_bytes": leftover_bytes,
    "untouched": [
        {"slot": s, "lo": lo, "hi": hi, "bytes": (hi - lo + 1) * 512, "name": nm or "(unnamed)"}
        for s, lo, hi, _, nm, _ in parts_sorted if s != slot
    ],
}))
PY
)"

  GROW_SLOT="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["slot"])' "$GROW_PLAN")"
  GROW_LO="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["lo"])' "$GROW_PLAN")"
  GROW_OLD_HI="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["old_hi"])' "$GROW_PLAN")"
  GROW_NEW_HI="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["new_hi"])' "$GROW_PLAN")"
  GROW_PGUID="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["pguid"])' "$GROW_PLAN")"
  GROW_NEW_BYTES="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["new_bytes"])' "$GROW_PLAN")"
  if [ -z "$MACOS_DEV" ]; then
    MACOS_DEV="$(part_dev_path "$GROW_DISK" "$GROW_SLOT")"
  fi
  check_block_and_unmounted "$MACOS_DEV"

  # Dry-run APFS internal-pool/spaceman validation BEFORE touching GPT!
  GROW_DRY="$(python3 -B "$GROW_TOOL" grow "$MACOS_DEV" --target-bytes "$GROW_NEW_BYTES" --dry-run --json)"
  GROW_CONTAINER="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["container_uuid"])' "$GROW_DRY")"

  python3 - "$GROW_PLAN" "$GROW_DRY" "$MACOS_DEV" <<'PY'
import json, os, sys
ZH = os.environ.get("FLASH_LANG") == "zh"
plan = json.loads(sys.argv[1])
dry = json.loads(sys.argv[2])
dev = sys.argv[3]
def gib(b: int) -> str:
    return f"{b / (1 << 30):.2f} GiB"

print("无损扩容预检汇总（所有校验均已通过）:" if ZH else "Lossless APFS grow preflight (ALL CHECKS PASSED):")
if ZH:
    print(f"  目标整盘  : {plan['disk']}（总容量 {gib(plan['disk_bytes'])}）")
    print("  保持不动  :")
    for u in plan["untouched"]:
        print(f"              - p{u['slot']} '{u['name']}' | LBA {u['lo']}..{u['hi']} ({gib(u['bytes'])})")
    print(f"  扩容分区  : {dev} (p{plan['slot']}, GUID {plan['pguid']})")
    print(f"  扇区变化  : LBA {plan['lo']}..{plan['old_hi']} -> {plan['lo']}..{plan['new_hi']}（起点不变，仅向后延伸）")
    print(f"  容量变化  : {gib(plan['old_bytes'])} -> {gib(plan['new_bytes'])}（新增 +{gib(plan['added_bytes'])}，剩余未分配 {gib(plan['leftover_bytes'])}）")
    print(f"  APFS 容器 : {dry['container_uuid']}（共 {len(dry['volumes'])} 卷，chunks {dry['old_chunks']}->{dry['new_chunks']}，数据无损保留）")
else:
    print(f"  Disk      : {plan['disk']} ({gib(plan['disk_bytes'])})")
    print("  Untouched :")
    for u in plan["untouched"]:
        print(f"              - p{u['slot']} '{u['name']}' | LBA {u['lo']}..{u['hi']} ({gib(u['bytes'])})")
    print(f"  Target    : {dev} (p{plan['slot']}, GUID {plan['pguid']})")
    print(f"  Sectors   : LBA {plan['lo']}..{plan['old_hi']} -> {plan['lo']}..{plan['new_hi']} (start unchanged)")
    print(f"  Capacity  : {gib(plan['old_bytes'])} -> {gib(plan['new_bytes'])} (+{gib(plan['added_bytes'])}, leftover {gib(plan['leftover_bytes'])})")
    print(f"  Container : {dry['container_uuid']} ({len(dry['volumes'])} volumes, chunks {dry['old_chunks']}->{dry['new_chunks']}, lossless)")
PY

  if [ "$DO_WRITE" -eq 0 ]; then
    if ! interactive_confirm_write "lossless APFS expansion" "无损扩容 macOS 分区与 APFS 容器"; then
      msg "[preflight] Read-only grow check passed. No disk or GPT changes were made. Re-run with --yes to expand." \
          "[预检] 无损扩容只读预检已通过，未对磁盘或 GPT 做任何修改。确认无误后请加传 --yes 执行扩容。"
      exit 0
    fi
  fi

  check_block_and_unmounted "$MACOS_DEV"
  msg "[gpt] Extending $MACOS_DEV (p${GROW_SLOT}) end sector ${GROW_OLD_HI} -> ${GROW_NEW_HI} (preserving start LBA and GUID)..." \
      "[GPT] 正在向后扩展 $MACOS_DEV（p${GROW_SLOT}）结束扇区 ${GROW_OLD_HI} -> ${GROW_NEW_HI}（保持起始 LBA 与分区 GUID 不变）..."
  sgdisk \
    -d "${GROW_SLOT}" \
    -n "${GROW_SLOT}:${GROW_LO}:${GROW_NEW_HI}" \
    -u "${GROW_SLOT}:${GROW_PGUID}" \
    -t "${GROW_SLOT}:af0a" \
    -c "${GROW_SLOT}:macOS" \
    "$GROW_DISK" >/dev/null

  if command -v partprobe >/dev/null 2>&1; then
    partprobe "$GROW_DISK" >/dev/null 2>&1 || true
  fi
  if [ "${GK3_FLASH_TEST_MOCK_DEV:-0}" != "1" ]; then
    if command -v partx >/dev/null 2>&1; then
      partx -u "$GROW_DISK" >/dev/null 2>&1 || true
    fi
    if command -v udevadm >/dev/null 2>&1; then
      udevadm settle --timeout=10 >/dev/null 2>&1 || true
    fi
    # Wait up to 10s for kernel blockdev size to reflect the extended GPT partition
    tries=0
    while [ "$tries" -lt 40 ]; do
      got_sz="$(blockdev --getsize64 "$MACOS_DEV" 2>/dev/null || echo 0)"
      [ "$got_sz" -eq "$GROW_NEW_BYTES" ] && break
      sleep 0.25
      tries=$((tries + 1))
    done
    got_sz="$(blockdev --getsize64 "$MACOS_DEV")"
    if [ "$got_sz" -ne "$GROW_NEW_BYTES" ]; then
      err "kernel still sees $MACOS_DEV as $got_sz bytes after GPT resize (expected $GROW_NEW_BYTES); reboot Linux and re-run --grow-macos." \
          "GPT 扩展后内核仍显示 $MACOS_DEV 为 $got_sz 字节（预期 $GROW_NEW_BYTES）；请重启 Linux 后重试。"
      exit 1
    fi
  fi

  check_block_and_unmounted "$MACOS_DEV"
  msg "[apfs] Growing APFS container on $MACOS_DEV in place..." \
      "[APFS] 正在原地无损扩展 $MACOS_DEV 上的 APFS 容器..."
  python3 -B "$GROW_TOOL" grow "$MACOS_DEV" --target-bytes "$GROW_NEW_BYTES" --expect-container "$GROW_CONTAINER"
  sync
  blockdev --flushbufs "$GROW_DISK" >/dev/null 2>&1 || true
  msg "[done] Lossless macOS partition & APFS container expansion succeeded! Reboot into macOS to use the new capacity." \
      "[完成] macOS 分区与 APFS 容器无损扩容成功！重启进入 macOS 即可直接使用新容量。"
  exit 0
fi

[ -f "$ESP_IMG" ] || { err "missing $ESP_IMG" "缺少文件 $ESP_IMG"; exit 1; }
[ -f "$LAYOUT_JSON" ] || { err "missing $LAYOUT_JSON" "缺少文件 $LAYOUT_JSON"; exit 1; }
[ -f "$SUMS_FILE" ] || { err "missing $SUMS_FILE (required for integrity verification)." "缺少文件 $SUMS_FILE（完整性校验必需）。"; exit 1; }

WORK_TMP="$(mktemp -d "${TMPDIR:-/tmp}/gk3-flash.XXXXXX")"

safe_umount() {
  local mnt="$1"
  local rc=0
  findmnt -rn "$mnt" >/dev/null 2>&1 || rc=$?
  if [ "$rc" -eq 1 ]; then
    return 0
  elif [ "$rc" -ne 0 ]; then
    err "findmnt failed (exit $rc) checking $mnt; refusing to continue." "findmnt 检查 $mnt 失败（退出码 $rc），拒绝继续。"
    return 1
  fi
  sync
  if ! umount "$mnt"; then
    err "failed to unmount $mnt; refusing to continue or delete mount directory." "无法卸载 $mnt，拒绝继续或删除挂载目录。"
    return 1
  fi
  rc=0
  findmnt -rn "$mnt" >/dev/null 2>&1 || rc=$?
  if [ "$rc" -ne 1 ]; then
    err "$mnt is still mounted or mount state uncertain after umount (findmnt exit $rc)." "umount 后 $mnt 仍处于挂载状态或状态未知（findmnt 退出码 $rc）。"
    return 1
  fi
  return 0
}

cleanup() {
  if [ -n "${WORK_TMP:-}" ] && [ -d "$WORK_TMP/mnt" ]; then
    local rc=0
    findmnt -rn "$WORK_TMP/mnt" >/dev/null 2>&1 || rc=$?
    if [ "$rc" -eq 0 ]; then
      local um_rc=0
      umount "$WORK_TMP/mnt" 2>/dev/null || um_rc=$?
      if [ "$um_rc" -ne 0 ]; then
        echo "Warning: failed to unmount $WORK_TMP/mnt; preserving $WORK_TMP to protect mounted files." >&2
        return 0
      fi
      rc=0
      findmnt -rn "$WORK_TMP/mnt" >/dev/null 2>&1 || rc=$?
    fi
    if [ "$rc" -ne 1 ]; then
      echo "Warning: mount state of $WORK_TMP/mnt is uncertain (findmnt exit $rc); preserving $WORK_TMP." >&2
      return 0
    fi
  fi
  if [ -n "${WORK_TMP:-}" ]; then
    rm -rf "$WORK_TMP"
  fi
}
trap cleanup EXIT

# Inspect an existing ESP (device or image) for IDENTITY.BIN + active-slot ADT.
# Exit codes:
#   0  = valid identity written to $out_id
#   10 = generic / empty ESP (no identity present; safe to generate fresh)
#   2  = corrupt, conflicting, partial/ECID-only identity, or unmount failure (MUST ABORT)
#   other (including 1) = unexpected tool/Python error (MUST ABORT)
probe_existing_identity() {
  local dev="$1"
  local out_id="$2"
  local require_pair="${3:-0}"
  rm -f "$out_id"
  local stage="$WORK_TMP/probe_esp"
  rm -rf "$stage"
  mkdir -p "$stage"
  local mode="none"

  if command -v mcopy >/dev/null 2>&1; then
    mode="mtools"
    # Extract unixnu.toml, IDENTITY.BIN, and candidate/listed ADTs via mtools
    mcopy -n -i "$dev" "::/EFI/UniXNU/unixnu.toml" "$stage/unixnu.toml" >/dev/null 2>&1 || true
    mcopy -n -i "$dev" "::/EFI/UniXNU/IDENTITY.BIN" "$stage/IDENTITY.BIN" >/dev/null 2>&1 || true
    local adt_list
    adt_list="$(python3 - "$stage" <<'PY'
import pathlib, re, sys
stage = pathlib.Path(sys.argv[1])
cands = []
toml_p = stage / "unixnu.toml"
if toml_p.is_file():
    txt = toml_p.read_text("utf-8", "ignore")
    m_def = re.search(r'^\s*default\s*=\s*"([^"]+)"', txt, re.M)
    def_id = m_def.group(1) if m_def else None
    blocks = txt.split("[[entry]]")[1:]
    chosen = None
    for b in blocks:
        mid = re.search(r'^\s*id\s*=\s*"([^"]+)"', b, re.M)
        if def_id and mid and mid.group(1) == def_id:
            chosen = b
            break
    if chosen is None and blocks:
        chosen = blocks[0]
    if chosen:
        mp = re.search(r'^\s*path\s*=\s*"([^"]+)"', chosen, re.M)
        if mp:
            p = mp.group(1).lstrip("/")
            if p == "Payloads/AdspTrial.efi":
                cands.append("EFI/UniXNU/Payloads/kernel-rw2.macho.adt")
            elif p.endswith(".macho"):
                cands.append(f"EFI/UniXNU/{p}.adt")
for fallback in ("EFI/UniXNU/Payloads/kernel-rw2.macho.adt", "EFI/UniXNU/Payloads/kernel-d31.macho.adt"):
    if fallback not in cands:
        cands.append(fallback)
for c in cands:
    print(c)
PY
)"
    local cand idx=0
    while IFS= read -r cand; do
      [ -n "$cand" ] || continue
      if mcopy -n -i "$dev" "::/$cand" "$stage/adt_${idx}.bin" >/dev/null 2>&1; then
        printf '%s\n' "$cand" > "$stage/adt_${idx}.name"
        idx=$((idx + 1))
        break
      fi
    done <<< "$adt_list"
    # If none of menu/rw2/d31 matched, scan ::/EFI/UniXNU/Payloads for any *.adt via mdir
    if [ "$idx" -eq 0 ] && command -v mdir >/dev/null 2>&1; then
      local found_adt
      found_adt="$(mdir -b -i "$dev" "::/EFI/UniXNU/Payloads" 2>/dev/null | tr -d '\r' | grep -i '\.adt$' | head -n 1 || true)"
      if [ -n "$found_adt" ]; then
        found_adt="${found_adt#::/}"
        if mcopy -n -i "$dev" "::/$found_adt" "$stage/adt_0.bin" >/dev/null 2>&1; then
          printf '%s\n' "$found_adt" > "$stage/adt_0.name"
        fi
      fi
    fi
  elif { [ "$(id -u)" -eq 0 ] || [ "${GK3_FLASH_ALLOW_NONROOT:-0}" = "1" ]; } && command -v mount >/dev/null 2>&1; then
    mkdir -p "$WORK_TMP/mnt"
    if mount -t vfat -o ro "$dev" "$WORK_TMP/mnt" >/dev/null 2>&1; then
      mode="mount"
      [ -f "$WORK_TMP/mnt/EFI/UniXNU/unixnu.toml" ] && cp "$WORK_TMP/mnt/EFI/UniXNU/unixnu.toml" "$stage/unixnu.toml"
      [ -f "$WORK_TMP/mnt/EFI/UniXNU/IDENTITY.BIN" ] && cp "$WORK_TMP/mnt/EFI/UniXNU/IDENTITY.BIN" "$stage/IDENTITY.BIN"
      python3 - "$WORK_TMP/mnt" "$stage" <<'PY'
import pathlib, re, shutil, sys
mnt, stage = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
cands = []
toml_p = stage / "unixnu.toml"
if toml_p.is_file():
    txt = toml_p.read_text("utf-8", "ignore")
    m_def = re.search(r'^\s*default\s*=\s*"([^"]+)"', txt, re.M)
    def_id = m_def.group(1) if m_def else None
    blocks = txt.split("[[entry]]")[1:]
    chosen = None
    for b in blocks:
        mid = re.search(r'^\s*id\s*=\s*"([^"]+)"', b, re.M)
        if def_id and mid and mid.group(1) == def_id:
            chosen = b
            break
    if chosen is None and blocks:
        chosen = blocks[0]
    if chosen:
        mp = re.search(r'^\s*path\s*=\s*"([^"]+)"', chosen, re.M)
        if mp:
            p = mp.group(1).lstrip("/")
            if p == "Payloads/AdspTrial.efi":
                cands.append("EFI/UniXNU/Payloads/kernel-rw2.macho.adt")
            elif p.endswith(".macho"):
                cands.append(f"EFI/UniXNU/{p}.adt")
for fb in ("EFI/UniXNU/Payloads/kernel-rw2.macho.adt", "EFI/UniXNU/Payloads/kernel-d31.macho.adt"):
    if fb not in cands:
        cands.append(fb)
payload_dir = mnt / "EFI/UniXNU/Payloads"
if payload_dir.is_dir():
    for p in sorted(payload_dir.glob("*.adt")):
        rel = p.relative_to(mnt).as_posix()
        if rel not in cands:
            cands.append(rel)
for rel in cands:
    src = mnt / rel
    if src.is_file():
        shutil.copyfile(src, stage / "adt_0.bin")
        (stage / "adt_0.name").write_text(rel + "\n", encoding="utf-8")
        break
PY
      if ! safe_umount "$WORK_TMP/mnt"; then
        return 2
      fi
    fi
  fi

  if [ "$mode" = "none" ]; then
    return 10
  fi

  local py_rc=0
  python3 - "$IDENTITY_TOOL" "$stage" "$out_id" "$require_pair" <<'PY' || py_rc=$?
import importlib.util, os, pathlib, struct, sys

ZH = os.environ.get("FLASH_LANG") == "zh"
def fail_id(en: str, zh: str) -> None:
    print(f"错误: {zh}" if ZH else f"Error: {en}", file=sys.stderr)
    sys.exit(2)

id_path, stage, out_id = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])
require_pair = sys.argv[4] == "1"
spec = importlib.util.spec_from_file_location("identity_mod", id_path)
assert spec and spec.loader
id_mod = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = id_mod
spec.loader.exec_module(id_mod)

bin_path = stage / "IDENTITY.BIN"
adt_path = stage / "adt_0.bin"
adt_name = (stage / "adt_0.name").read_text().strip() if (stage / "adt_0.name").is_file() else "active ADT"

bin_prof = None
if bin_path.is_file():
    raw_bin = bin_path.read_bytes()
    try:
        id_mod.unpack(raw_bin)
        bin_prof = raw_bin
    except Exception as exc:
        fail_id(
            f"existing EFI/UniXNU/IDENTITY.BIN is corrupt ({exc}); refusing to silently overwrite. Pass --identity <file> or --no-identity explicitly.",
            f"现有 EFI/UniXNU/IDENTITY.BIN 已损坏（{exc}），拒绝静默覆盖。请显式传入 --identity <文件> 或 --no-identity。",
        )

adt_prof = None
adt_partial = False
adt_ecid = None
if adt_path.is_file():
    raw_adt = adt_path.read_bytes()
    try:
        adt_prof = id_mod.extract_from_adt(raw_adt)
        if adt_prof is None:
            adt_partial = id_mod.has_partial_identity(raw_adt)
            tree = id_mod.parse_adt(raw_adt)
            chosen = next((c for c in tree.children if c.node_name() == "chosen"), None)
            if chosen is not None:
                ec = chosen.get_prop("unique-chip-id")
                if ec and len(ec) == 8 and struct.unpack("<Q", ec)[0] not in (0, 1):
                    adt_ecid = ec
    except Exception as exc:
        fail_id(
            f"failed to parse existing {adt_name} ({exc}); refusing to silently regenerate identity.",
            f"解析现有 {adt_name} 失败（{exc}），拒绝静默重新生成设备身份。",
        )

if bin_prof is not None and adt_prof is not None:
    if bin_prof != adt_prof:
        fail_id(
            f"existing EFI/UniXNU/IDENTITY.BIN (fp={id_mod.fingerprint(bin_prof)}) conflicts with "
            f"{adt_name} (fp={id_mod.fingerprint(adt_prof)}); pass --identity <file> to choose explicitly.",
            f"现有 EFI/UniXNU/IDENTITY.BIN（fp={id_mod.fingerprint(bin_prof)}）与 "
            f"{adt_name}（fp={id_mod.fingerprint(adt_prof)}）冲突；请使用 --identity <文件> 显式指定。",
        )
    id_mod.write_private_file(out_id, bin_prof)
    sys.exit(0)

if bin_prof is not None:
    if require_pair:
        fail_id(
            f"input ESP image has EFI/UniXNU/IDENTITY.BIN but {adt_name} is not personalized to match it.",
            f"输入 ESP 镜像包含 EFI/UniXNU/IDENTITY.BIN，但 {adt_name} 未与之匹配个性化。",
        )
    if adt_ecid is not None and id_mod.unpack(bin_prof)[0] != adt_ecid:
        fail_id(
            f"existing EFI/UniXNU/IDENTITY.BIN ECID conflicts with {adt_name} unique-chip-id; "
            "pass --identity <file> to choose explicitly.",
            f"现有 EFI/UniXNU/IDENTITY.BIN 的 ECID 与 {adt_name} 的 unique-chip-id 冲突；请使用 --identity <文件> 显式指定。",
        )
    id_mod.write_private_file(out_id, bin_prof)
    sys.exit(0)

if adt_prof is not None:
    if require_pair:
        fail_id(
            f"input ESP image has personalized {adt_name} without a matching EFI/UniXNU/IDENTITY.BIN.",
            f"输入 ESP 镜像包含已个性化的 {adt_name}，但缺少匹配的 EFI/UniXNU/IDENTITY.BIN。",
        )
    id_mod.write_private_file(out_id, adt_prof)
    sys.exit(0)

if adt_partial:
    fail_id(
        f"existing {adt_name} carries a partial identity or device ECID without a full IDENTITY.BIN; "
        "refusing to silently regenerate and replace it. Pass --identity <file> or --no-identity explicitly.",
        f"现有 {adt_name} 含有部分设备身份或 ECID 但缺少完整 IDENTITY.BIN，拒绝静默重置。请显式传入 --identity <文件> 或 --no-identity。",
    )

sys.exit(10)
PY
  return "$py_rc"
}

ESP_DISK=""
ESP_NUM=""
MACOS_NUM=""
ESP_BYTES=1073741824

if [ "$AUTO_PARTITION" -eq 1 ]; then
  msg "[preflight] Checking target whole disk $DISK_DEV for --auto-partition..." \
      "[预检] 正在检查目标整盘 $DISK_DEV（自动分区模式）..."
  check_whole_disk "$DISK_DEV"
  ESP_DISK="$DISK_DEV"
else
  msg "[preflight] Checking target devices and mount state..." \
      "[预检] 正在检查目标分区设备与挂载状态..."
  check_block_and_unmounted "$ESP_DEV"
  ESP_DISK="$(part_parent_disk "$ESP_DEV")"
  ESP_NUM="$(part_number "$ESP_DEV")"
  ESP_BYTES="$(blockdev --getsize64 "$ESP_DEV")"
  if [ "$ESP_BYTES" -ne 1073741824 ]; then
    err "$ESP_DEV size is $ESP_BYTES bytes; expected exactly 1073741824 bytes (1 GiB)." \
        "$ESP_DEV 大小为 $ESP_BYTES 字节；必须恰好为 1073741824 字节（1 GiB）。"
    exit 1
  fi

  if [ -n "$MACOS_DEV" ]; then
    check_block_and_unmounted "$MACOS_DEV"
    [ "$(readlink -f "$ESP_DEV")" != "$(readlink -f "$MACOS_DEV")" ] || {
      err "--esp-dev and --macos-dev must be different partitions." "--esp-dev 与 --macos-dev 必须是不同的分区。"
      exit 1
    }
    MACOS_DISK="$(part_parent_disk "$MACOS_DEV")"
    MACOS_NUM="$(part_number "$MACOS_DEV")"
    if [ "$(readlink -f "$ESP_DISK")" != "$(readlink -f "$MACOS_DISK")" ]; then
      err "--esp-dev ($ESP_DISK) and --macos-dev ($MACOS_DISK) must be on the same NVMe disk." \
          "--esp-dev（$ESP_DISK）与 --macos-dev（$MACOS_DISK）必须位于同一块磁盘上。"
      exit 1
    fi
  fi
fi

# Run strict Python preflight for layout.json, SHA256SUMS, Shared.raw.zst.sha256,
# split part sequence, zstd stream integrity, FAT32 BPB, APFS NXSB superblock,
# and GPT non-overlap / free-gap planning / type / label checks.
msg "[preflight] Verifying checksums, compressed streams, APFS NXSB, and GPT metadata..." \
    "[预检] 正在校验 SHA-256、压缩镜像流、APFS NXSB 与 GPT 分区表..."
PREFLIGHT_INFO="$(python3 - "$IMG_DIR" "${ESP_DEV:-}" "${MACOS_DEV:-}" "$ESP_DISK" "${ESP_NUM:-}" "${MACOS_NUM:-}" "$ESP_ONLY" "$RELABEL_GPT" "$AUTO_PARTITION" "${GAP_CHOICE:-}" "${MAX_GIB:-}" <<'PY'
from __future__ import annotations
import hashlib
import json
import os
import re
import stat as _stat
import struct
import subprocess
import sys
import uuid
import zlib
from pathlib import Path

ZH = os.environ.get("FLASH_LANG") == "zh"

img_dir = Path(sys.argv[1])
esp_dev = Path(sys.argv[2]) if sys.argv[2] else None
macos_dev = Path(sys.argv[3]) if sys.argv[3] else None
esp_disk = Path(sys.argv[4])
esp_num = int(sys.argv[5]) if sys.argv[5] else None
macos_num = int(sys.argv[6]) if sys.argv[6] else None
esp_only = sys.argv[7] == "1"
relabel_gpt = sys.argv[8] == "1"
auto_partition = sys.argv[9] == "1"
gap_choice = int(sys.argv[10]) if sys.argv[10] else None
max_gib_cap = int(sys.argv[11]) if sys.argv[11] else None

ESP_TYPE = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
APFS_TYPE = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC").bytes_le
ESP_BYTES = 1073741824
ESP_SECTORS = ESP_BYTES // 512
ALIGN_SECTORS = 2048  # 1 MiB alignment
MAX_APFS_BYTES = 1354 << 30

def T(en: str, zh: str) -> str:
    return zh if ZH else en

def fail(en: str, zh: str | None = None) -> None:
    text = zh if (ZH and zh is not None) else en
    prefix = "错误: " if ZH else "Error: "
    print(f"{prefix}{text}", file=sys.stderr)
    sys.exit(1)

def fmt_gib(nbytes: int) -> str:
    return f"{nbytes / (1 << 30):.2f} GiB"

def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()

def parse_sha256_file(path: Path) -> dict[str, str]:
    entries: dict[str, str] = {}
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        if not line:
            continue
        m = re.fullmatch(r"([0-9a-fA-F]{64})\s+\*?(.+)", line)
        if not m:
            fail(f"malformed checksum line {lineno} in {path}", f"{path} 第 {lineno} 行校验格式无效")
        digest, name = m.group(1).lower(), m.group(2).strip()
        if "/" in name or "\\" in name:
            fail(
                f"checksum file {path} line {lineno} contains unsafe path prefix: {name}",
                f"校验文件 {path} 第 {lineno} 行包含不安全路径前缀: {name}",
            )
        if name in entries:
            fail(f"duplicate entry '{name}' in {path}", f"{path} 中存在重复条目 '{name}'")
        entries[name] = digest
    if not entries:
        fail(f"empty checksum file: {path}", f"校验文件为空: {path}")
    return entries

def apfs_fletcher64_ok(block: bytes) -> bool:
    if len(block) != 4096:
        return False
    c1, c2 = struct.unpack_from("<II", block, 0)
    a = b = 0
    for w in struct.unpack_from("<1022I", block, 8):
        a += w
        b += a
    mask = 0xFFFFFFFF
    lo = mask - (a + b) % mask
    hi = mask - (a + lo) % mask
    return (c1, c2) == (lo, hi)

def check_nxsb(block: bytes, expected_bytes: int, expected_container: str, label: str) -> None:
    if len(block) != 4096:
        fail(f"{label}: could not read 4096-byte APFS superblock", f"{label}: 无法读取 4096 字节 APFS 超级块")
    if not apfs_fletcher64_ok(block):
        fail(f"{label}: invalid APFS NXSB Fletcher-64 checksum", f"{label}: APFS NXSB Fletcher-64 校验无效")
    magic, blk_size, blk_count = struct.unpack_from("<4sIQ", block, 32)
    if magic != b"NXSB" or blk_size != 4096:
        fail(
            f"{label}: missing APFS NXSB magic or wrong block size ({magic!r}, {blk_size})",
            f"{label}: 缺少 APFS NXSB 魔数或块大小错误 ({magic!r}, {blk_size})",
        )
    if blk_count != expected_bytes // 4096:
        fail(
            f"{label}: APFS container blocks {blk_count} != expected {expected_bytes // 4096}",
            f"{label}: APFS 容器块数 {blk_count} 与预期 {expected_bytes // 4096} 不一致",
        )
    got_uuid = str(uuid.UUID(bytes=block[72:88])).upper()
    if got_uuid != expected_container.upper():
        fail(
            f"{label}: APFS container UUID {got_uuid} != layout.json {expected_container.upper()}",
            f"{label}: APFS 容器 UUID {got_uuid} 与 layout.json 中的 {expected_container.upper()} 不一致",
        )

def check_apfs_volumes(dev_path: Path, offset_bytes: int, layout_obj: dict, label: str, *, container_bytes: int | None = None) -> None:
    """Strictly verify all 4 APFS volume UUIDs (os, data, app, systemos) via container checkpoint + OMAP + APSB."""
    total_blocks = (layout_obj["bytes"] if container_bytes is None else container_bytes) // 4096
    with dev_path.open("rb") as f:
        def read_blk(paddr: int) -> bytes:
            if paddr < 0 or paddr >= total_blocks:
                return b""
            f.seek(offset_bytes + paddr * 4096)
            return f.read(4096)

        sb0 = read_blk(0)
        if len(sb0) != 4096 or not apfs_fletcher64_ok(sb0):
            fail(f"{label}: invalid APFS NXSB block 0", f"{label}: APFS NXSB 块 0 无效")
        desc_blocks = struct.unpack_from("<I", sb0, 104)[0]
        desc_base = struct.unpack_from("<Q", sb0, 112)[0]
        if desc_base == 0 or desc_blocks == 0 or desc_blocks >= (1 << 31) or desc_base + desc_blocks > total_blocks:
            fail(
                f"{label}: missing or unsupported APFS checkpoint descriptor area (base={desc_base}, blocks={desc_blocks})",
                f"{label}: 缺少或不支持的 APFS 检查点描述区 (base={desc_base}, blocks={desc_blocks})",
            )
        best_sb = sb0
        best_xid = struct.unpack_from("<Q", sb0, 16)[0]
        for i in range(min(desc_blocks, 4096)):
            blk = read_blk(desc_base + i)
            if len(blk) != 4096 or not apfs_fletcher64_ok(blk):
                continue
            if blk[32:36] == b"NXSB":
                xid = struct.unpack_from("<Q", blk, 16)[0]
                if xid >= best_xid:
                    best_xid = xid
                    best_sb = blk
        omap_oid = struct.unpack_from("<Q", best_sb, 160)[0]
        omap_blk = read_blk(omap_oid)
        if omap_oid == 0 or len(omap_blk) != 4096 or not apfs_fletcher64_ok(omap_blk):
            fail(
                f"{label}: invalid or missing APFS container OMAP block (oid={omap_oid})",
                f"{label}: 缺少或无效的 APFS 容器 OMAP 块 (oid={omap_oid})",
            )
        tree_oid = struct.unpack_from("<Q", omap_blk, 48)[0]
        roles = ("os", "data", "app", "systemos") + (("preboot",) if "preboot" in layout_obj else ())
        fs_oids = [struct.unpack_from("<Q", best_sb, 184 + i * 8)[0] for i in range(len(roles))]
        if not all(fs_oids):
            fail(
                f"{label}: APFS container does not contain all expected volumes (fs_oids={fs_oids})",
                f"{label}: APFS 容器未包含全部预期卷 (fs_oids={fs_oids})",
            )

        def omap_lookup(node_paddr: int, target_oid: int, depth: int = 0) -> int | None:
            if depth > 8:
                return None
            nb = read_blk(node_paddr)
            if len(nb) != 4096 or not apfs_fletcher64_ok(nb):
                return None
            btn_flags, btn_level, btn_nkeys = struct.unpack_from("<HHI", nb, 32)
            toc_off, toc_len = struct.unpack_from("<HH", nb, 40)
            key_base = 56 + toc_off + toc_len
            val_base = 4096 - (40 if (btn_flags & 1) else 0)
            fixed = bool(btn_flags & 4)
            best_paddr = None
            best_key_xid = -1
            child_paddr = None
            for idx in range(btn_nkeys):
                if fixed:
                    k_off, v_off = struct.unpack_from("<HH", nb, 56 + toc_off + idx * 4)
                else:
                    k_off, _k_len, v_off, _v_len = struct.unpack_from("<HHHH", nb, 56 + toc_off + idx * 8)
                k_oid, k_xid = struct.unpack_from("<QQ", nb, key_base + k_off)
                if btn_level == 0:
                    if k_oid == target_oid and k_xid <= best_xid and k_xid >= best_key_xid:
                        v_flags, _size, paddr = struct.unpack_from("<IIQ", nb, val_base - v_off)
                        best_key_xid = k_xid
                        best_paddr = None if (v_flags & 2) else paddr
                else:
                    if (k_oid, k_xid) <= (target_oid, best_xid):
                        child_paddr = struct.unpack_from("<Q", nb, val_base - v_off)[0]
            if btn_level == 0:
                return best_paddr
            return omap_lookup(child_paddr, target_oid, depth + 1) if child_paddr is not None else None

        for role, foid in zip(roles, fs_oids):
            vpaddr = omap_lookup(tree_oid, foid)
            if vpaddr is None:
                fail(
                    f"{label}: could not resolve APFS volume '{role}' (oid={foid}) in container OMAP",
                    f"{label}: 无法在容器 OMAP 中解析 APFS 卷 '{role}' (oid={foid})",
                )
            apsb = read_blk(vpaddr)
            if len(apsb) != 4096 or not apfs_fletcher64_ok(apsb) or apsb[32:36] != b"APSB":
                fail(
                    f"{label}: invalid APSB superblock for volume '{role}'",
                    f"{label}: 卷 '{role}' 的 APSB 超级块无效",
                )
            if role == "preboot" and struct.unpack_from("<H", apsb, 964)[0] != 0x10:
                fail(f"{label}: invalid Preboot role", f"{label}: Preboot 卷角色不符")
            got_vuuid = str(uuid.UUID(bytes=apsb[240:256])).upper()
            want_vuuid = layout_obj[role].upper()
            if got_vuuid != want_vuuid:
                fail(
                    f"{label}: existing APFS volume '{role}' UUID {got_vuuid} != layout.json {want_vuuid}",
                    f"{label}: 现有 APFS 卷 '{role}' 的 UUID {got_vuuid} 与 layout.json 中的 {want_vuuid} 不一致",
                )

def mtools_active_kernel_binding(img_path: Path) -> str | None:
    """Inspect active kernel inside a FAT32 ESP image/device for a GK3LAY01-<64hex> binding."""
    import shutil as _sh
    if not _sh.which("mcopy"):
        return None
    import tempfile as _tf
    with _tf.TemporaryDirectory(prefix="gk3-bind-") as td:
        td_p = Path(td)
        toml_p = td_p / "unixnu.toml"
        subprocess.run(["mcopy", "-n", "-i", str(img_path), "::/EFI/UniXNU/unixnu.toml", str(toml_p)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        cands = []
        if toml_p.is_file():
            txt = toml_p.read_text("utf-8", "ignore")
            m_def = re.search(r'^\s*default\s*=\s*"([^"]+)"', txt, re.M)
            def_id = m_def.group(1) if m_def else None
            blocks = txt.split("[[entry]]")[1:]
            chosen = next((b for b in blocks if def_id and re.search(rf'^\s*id\s*=\s*"{re.escape(def_id)}"', b, re.M)), blocks[0] if blocks else None)
            if chosen:
                mp = re.search(r'^\s*path\s*=\s*"([^"]+)"', chosen, re.M)
                if mp:
                    p = mp.group(1).lstrip("/")
                    if p == "Payloads/AdspTrial.efi":
                        cands.append("EFI/UniXNU/Payloads/kernel-rw2.macho")
                    elif p.endswith(".macho"):
                        cands.append(f"EFI/UniXNU/{p}")
        for fb in ("EFI/UniXNU/Payloads/kernel-rw2.macho", "EFI/UniXNU/Payloads/kernel-d31.macho"):
            if fb not in cands:
                cands.append(fb)
        for cand in cands:
            kp = td_p / "kernel.macho"
            kp.unlink(missing_ok=True)
            r = subprocess.run(["mcopy", "-n", "-i", str(img_path), f"::/{cand}", str(kp)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if r.returncode == 0 and kp.is_file():
                m = re.search(rb"GK3LAY01-[0-9a-f]{64}", kp.read_bytes())
                if m:
                    return m.group(0).decode("ascii")
                return None
    return None

# 1. Validate layout.json structure and compute exact GK3LAY01 layout binding
try:
    layout = json.loads((img_dir / "layout.json").read_text(encoding="utf-8"))
except Exception as exc:
    fail(f"invalid layout.json: {exc}", f"layout.json 无效: {exc}")

if layout.get("build", "26C91") != "26C91":
    fail(
        f"layout.json build {layout.get('build')!r} is incompatible with this 26C91 flasher",
        f"layout.json 构建版本 {layout.get('build')!r} 与当前 26C91 刷写脚本不兼容",
    )

norm_layout: dict = {"build": "26C91"}
seen_uuids: set[str] = set()
keys = ("os", "data", "app", "systemos", "container", "esp_guid", "store_guid")
for key in keys + (("preboot",) if "preboot" in layout else ()):
    val = layout.get(key)
    if not isinstance(val, str):
        fail(f"layout.json missing string field '{key}'", f"layout.json 缺少字符串字段 '{key}'")
    try:
        u = uuid.UUID(val)
    except ValueError:
        fail(f"layout.json invalid UUID for '{key}': {val}", f"layout.json 字段 '{key}' 的 UUID 无效: {val}")
    if u.int == 0:
        fail(f"layout.json zero UUID for '{key}'", f"layout.json 字段 '{key}' 不能为全零 UUID")
    up = str(u).upper()
    if up in seen_uuids:
        fail(f"layout.json duplicate UUID for '{key}': {up}", f"layout.json 字段 '{key}' 存在重复 UUID: {up}")
    seen_uuids.add(up)
    norm_layout[key] = up

need_bytes = layout.get("bytes")
if type(need_bytes) is not int or need_bytes <= 0 or need_bytes > (1 << 44) or need_bytes % 4096 != 0:
    fail(f"layout.json invalid bytes value: {need_bytes!r}", f"layout.json bytes 字段无效: {need_bytes!r}")
norm_layout["bytes"] = need_bytes
macos_sectors = need_bytes // 512

esp_serial_hex = layout.get("esp_serial")
if not isinstance(esp_serial_hex, str) or not re.fullmatch(r"[0-9a-fA-F]{8}", esp_serial_hex) or int(esp_serial_hex, 16) == 0:
    fail(f"layout.json invalid esp_serial: {esp_serial_hex!r}", f"layout.json esp_serial 无效: {esp_serial_hex!r}")
esp_serial = int(esp_serial_hex, 16)
norm_layout["esp_serial"] = esp_serial_hex.upper()
expected_binding = "GK3LAY01-" + hashlib.sha256(
    json.dumps(norm_layout, sort_keys=True, separators=(",", ":")).encode("ascii")
).hexdigest()

# 2. Validate SHA256SUMS (required for MAC27EFI.img.zst and layout.json)
sums = parse_sha256_file(img_dir / "SHA256SUMS")
for req_name in ("MAC27EFI.img.zst", "layout.json"):
    if req_name not in sums:
        fail(f"SHA256SUMS is missing required entry '{req_name}'", f"SHA256SUMS 缺少必需条目 '{req_name}'")
for name, expected in sums.items():
    target = img_dir / name
    if not target.is_file():
        if name in ("MAC27EFI.img.zst", "layout.json"):
            fail(f"missing file referenced by SHA256SUMS: {target}", f"缺少 SHA256SUMS 引用的文件: {target}")
        continue
    actual = sha256_file(target)
    if actual != expected:
        fail(
            f"SHA-256 mismatch for {name}: expected {expected}, got {actual}",
            f"{name} 的 SHA-256 校验不匹配: 预期 {expected}，实际 {actual}",
        )

# 3. Stream-verify MAC27EFI.img.zst decompression, exact 1 GiB size, and FAT32 BPB
esp_img = img_dir / "MAC27EFI.img.zst"
p = subprocess.Popen(["zstd", "-dc", str(esp_img)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
esp_hash = hashlib.sha256()
esp_total = 0
bpb = bytearray()
assert p.stdout is not None and p.stderr is not None
while chunk := p.stdout.read(1 << 20):
    if len(bpb) < 512:
        bpb.extend(chunk[: 512 - len(bpb)])
    esp_hash.update(chunk)
    esp_total += len(chunk)
err_msg = p.stderr.read().decode("utf-8", "replace").strip()
if p.wait() != 0:
    fail(f"MAC27EFI.img.zst decompression failed: {err_msg}", f"MAC27EFI.img.zst 解压失败: {err_msg}")
if esp_total != ESP_BYTES:
    fail(
        f"decompressed MAC27EFI.img size is {esp_total} bytes; expected {ESP_BYTES} bytes",
        f"解压后的 MAC27EFI.img 大小为 {esp_total} 字节；必须为 {ESP_BYTES} 字节",
    )
if len(bpb) != 512 or bpb[510:512] != b"\x55\xaa" or bpb[71:90] != b"MAC27EFI   FAT32   ":
    fail(
        "decompressed MAC27EFI.img does not have a valid MAC27EFI FAT32 BPB",
        "解压后的 MAC27EFI.img 缺少有效的 MAC27EFI FAT32 BPB 引导头",
    )
if struct.unpack_from("<I", bpb, 67)[0] != esp_serial:
    fail(
        "decompressed MAC27EFI.img FAT serial does not match layout.json esp_serial",
        "解压后的 MAC27EFI.img FAT 卷序列号与 layout.json 的 esp_serial 不一致",
    )
esp_raw_sha = esp_hash.hexdigest()

# 4. Strict GPT validation on parent disk (matches storage.gpt() and kernel GaokunNvmeGpt.h)
if not esp_disk.exists():
    fail(f"parent disk {esp_disk} does not exist", f"目标整盘 {esp_disk} 不存在")

disk_mode = esp_disk.stat().st_mode
if _stat.S_ISBLK(disk_mode):
    disk_ss = int(subprocess.check_output(["blockdev", "--getss", str(esp_disk)], text=True).strip())
    if disk_ss != 512:
        fail(
            f"unsupported logical sector size {disk_ss} on {esp_disk}; need 512-byte sectors",
            f"{esp_disk} 逻辑扇区大小为 {disk_ss} 字节；仅支持 512 字节扇区",
        )
    disk_bytes = int(subprocess.check_output(["blockdev", "--getsize64", str(esp_disk)], text=True).strip())
else:
    disk_bytes = esp_disk.stat().st_size
if disk_bytes < 68 * 512 or disk_bytes % 512 != 0:
    fail(f"invalid parent disk size {disk_bytes} bytes on {esp_disk}", f"{esp_disk} 磁盘容量 {disk_bytes} 字节无效")
disk_blocks = disk_bytes // 512

gpt_needs_relabel = False
discovered_macos_slot = None
existing_macos_bytes = None
auto_plan: dict | None = None

try:
    with esp_disk.open("rb") as f:
        def read_at(lba: int, size: int = 512) -> bytes:
            f.seek(lba * 512)
            data = f.read(size)
            if len(data) != size:
                fail(f"short GPT read at LBA {lba} on {esp_disk}", f"读取 {esp_disk} LBA {lba} 处的 GPT 数据不完整")
            return data

        mbr = read_at(0)
        has_pmbr = mbr[510:512] == b"\x55\xaa" and any(
            mbr[i + 4] == 0xEE and struct.unpack_from("<I", mbr, i + 8)[0] == 1
            for i in range(446, 510, 16)
        )
        if not has_pmbr:
            fail(f"missing or invalid protective MBR on {esp_disk}", f"{esp_disk} 缺少有效的保护性 MBR（非标准 GPT 磁盘）")

        if auto_partition and sum(mbr[i + 4] != 0 for i in range(446, 510, 16)) != 1:
            fail("refusing to edit a hybrid MBR", "检测到混合 MBR，拒绝自动改写分区表")

        def read_gpt_copy(cur_expected: int, alt_expected: int, label: str):
            head = bytearray(read_at(cur_expected))
            if head[:8] != b"EFI PART":
                fail(f"missing {label} GPT signature on {esp_disk}", f"{esp_disk} 缺少 {label} GPT 签名")
            hdr_size, hdr_crc = struct.unpack_from("<II", head, 12)
            if not (92 <= hdr_size <= 512):
                fail(f"invalid {label} GPT header size {hdr_size} on {esp_disk}", f"{esp_disk} 的 {label} GPT 头大小 {hdr_size} 无效")
            head[16:20] = b"\0\0\0\0"
            if (zlib.crc32(head[:hdr_size]) & 0xFFFFFFFF) != hdr_crc:
                fail(f"corrupt {label} GPT header CRC on {esp_disk}", f"{esp_disk} 的 {label} GPT 头 CRC 校验损坏")
            cur_lba, alt_lba, first, last, disk_guid, table_lba, count, stride, arr_crc = struct.unpack_from(
                "<QQQQ16sQIII", head, 24
            )
            if (cur_lba, alt_lba) != (cur_expected, alt_expected):
                fail(
                    f"invalid {label} GPT header LBA pointers ({cur_lba}, {alt_lba}) on {esp_disk}",
                    f"{esp_disk} 的 {label} GPT LBA 指针无效 ({cur_lba}, {alt_lba})",
                )
            if not (0 < count <= 1024 and stride == 128):
                fail(
                    f"unsupported {label} GPT entry layout ({count} x {stride}) on {esp_disk}",
                    f"{esp_disk} 的 {label} GPT 分区表项布局不支持 ({count} x {stride})",
                )
            sectors = (count * stride + 511) // 512
            if not (2 + sectors <= first <= last < disk_blocks - 1 - sectors):
                fail(
                    f"invalid {label} GPT usable LBA bounds ({first}..{last}) on {esp_disk}",
                    f"{esp_disk} 的 {label} GPT 可用 LBA 范围无效 ({first}..{last})",
                )
            if cur_expected == 1:
                if not (2 <= table_lba <= first - sectors):
                    fail(f"invalid primary GPT array LBA {table_lba} on {esp_disk}", f"{esp_disk} 的主 GPT 分区数组位置无效 ({table_lba})")
            else:
                if table_lba != disk_blocks - 1 - sectors:
                    fail(f"invalid backup GPT array LBA {table_lba} on {esp_disk}", f"{esp_disk} 的备份 GPT 分区数组位置无效 ({table_lba})")
            entries = read_at(table_lba, count * stride)
            if (zlib.crc32(entries) & 0xFFFFFFFF) != arr_crc:
                fail(f"corrupt {label} GPT partition array CRC on {esp_disk}", f"{esp_disk} 的 {label} GPT 分区表数组 CRC 损坏")
            return hdr_size, first, last, disk_guid, count, entries

        primary = read_gpt_copy(1, disk_blocks - 1, "primary")
        backup = read_gpt_copy(disk_blocks - 1, 1, "backup")
        if primary != backup:
            fail(f"primary and backup GPT copies disagree on {esp_disk}", f"{esp_disk} 的主/备 GPT 分区表不一致")
        _, first_usable, last_usable, _, part_count, entries = primary

        parts = []
        by_slot = {}
        seen_pguids: set[bytes] = set()
        for idx in range(part_count):
            ent = entries[idx * 128 : (idx + 1) * 128]
            ptype = ent[:16]
            if ptype == b"\0" * 16:
                continue
            pguid = ent[16:32]
            lo, hi = struct.unpack_from("<QQ", ent, 32)
            if not (first_usable <= lo <= hi <= last_usable):
                fail(
                    f"GPT partition {idx + 1} bounds ({lo}..{hi}) outside usable range on {esp_disk}",
                    f"{esp_disk} 的 GPT 分区 p{idx + 1} 范围 ({lo}..{hi}) 超出可用区域",
                )
            if pguid == b"\0" * 16 or pguid in seen_pguids:
                fail(
                    f"duplicate or empty GPT partition GUID on slot {idx + 1} of {esp_disk}",
                    f"{esp_disk} 分区槽位 {idx + 1} 的 GUID 为空或重复",
                )
            seen_pguids.add(pguid)
            name = ent[56:128].decode("utf-16le", "ignore").rstrip("\0")
            slot = idx + 1
            parts.append((slot, lo, hi, ptype, name))
            by_slot[slot] = (lo, hi, ptype, name)

        if len(parts) > 32:
            fail(f"too many GPT partitions ({len(parts)} > 32) on {esp_disk}", f"{esp_disk} 分区数量过多 ({len(parts)} > 32)")
        parts_sorted = sorted(parts, key=lambda x: x[1])
        for a, b in zip(parts_sorted, parts_sorted[1:]):
            if a[2] >= b[1]:
                fail(
                    f"overlapping GPT partitions {a[0]} and {b[0]} on {esp_disk}",
                    f"{esp_disk} 上的 GPT 分区 p{a[0]} 与 p{b[0]} 存在重叠",
                )

        if auto_partition:
            # Guard 1: Kernel portable GPT parser supports at most 32 partitions total.
            if len(parts) + 2 > 32:
                fail(
                    f"cannot add 2 macOS partitions: {esp_disk} already has {len(parts)} partitions (kernel limit is 32)",
                    f"无法再新增 2 个 macOS 分区: {esp_disk} 已有 {len(parts)} 个分区（内核上限为 32 个）",
                )
            # Guard 2: Refuse if MAC27EFI or macOS already exists on this disk.
            existing_esp = [s for s, _, _, pt, nm in parts if pt == ESP_TYPE and nm.upper() == "MAC27EFI"]
            existing_mac = [s for s, _, _, pt, nm in parts if pt == APFS_TYPE and nm == "macOS"]
            if existing_esp or existing_mac:
                fail(
                    f"existing macOS partition(s) already present on {esp_disk} "
                    f"(MAC27EFI slots={existing_esp}, macOS slots={existing_mac}); "
                    "use --esp-dev/--macos-dev (or --esp-only) to update, or remove them first.",
                    f"{esp_disk} 上已存在 macOS 分区（MAC27EFI 槽位={existing_esp}，macOS 槽位={existing_mac}）；"
                    "若需重刷或更新内核请改用 --esp-dev/--macos-dev（或 --esp-only），或先手动删除旧分区。",
                )

            used_slots = {s for s, *_ in parts}
            free_slots = [s for s in range(1, part_count + 1) if s not in used_slots]
            if len(free_slots) < 2:
                fail(
                    f"fewer than 2 free GPT entry slots on {esp_disk}",
                    f"{esp_disk} 剩余可用 GPT 分区槽位不足 2 个",
                )
            new_esp_slot, new_macos_slot = free_slots[0], free_slots[1]

            # Enumerate all unallocated gaps anywhere on disk (start, middle, tail).
            raw_gaps = []
            cursor = first_usable
            prev_p = None
            for cur_p in parts_sorted:
                if cursor < cur_p[1]:
                    raw_gaps.append((cursor, cur_p[1] - 1, prev_p, cur_p))
                cursor = cur_p[2] + 1
                prev_p = cur_p
            if cursor <= last_usable:
                raw_gaps.append((cursor, last_usable, prev_p, None))

            req_sectors = ESP_SECTORS + macos_sectors
            req_bytes = ESP_BYTES + need_bytes
            all_gaps = []
            qualifying = []
            for raw_lo, raw_hi, left_p, right_p in raw_gaps:
                aligned_lo = ((raw_lo + ALIGN_SECTORS - 1) // ALIGN_SECTORS) * ALIGN_SECTORS
                avail_secs = (raw_hi - aligned_lo + 1) if aligned_lo <= raw_hi else 0
                avail_bytes = avail_secs * 512
                if left_p is None and right_p is None:
                    pos_en, pos_zh = "empty disk", "空盘"
                elif left_p is None:
                    pos_en = f"start (before p{right_p[0]} '{right_p[4] or 'unnamed'}')"
                    pos_zh = f"盘首（位于 p{right_p[0]} '{right_p[4] or '未命名'}' 之前）"
                elif right_p is None:
                    pos_en = f"tail (after p{left_p[0]} '{left_p[4] or 'unnamed'}')"
                    pos_zh = f"盘尾（位于 p{left_p[0]} '{left_p[4] or '未命名'}' 之后）"
                else:
                    pos_en = f"middle (between p{left_p[0]} and p{right_p[0]})"
                    pos_zh = f"盘中（位于 p{left_p[0]} 与 p{right_p[0]} 之间）"
                ginfo = {
                    "raw_lo": raw_lo,
                    "raw_hi": raw_hi,
                    "aligned_lo": aligned_lo,
                    "avail_secs": avail_secs,
                    "avail_bytes": avail_bytes,
                    "pos_en": pos_en,
                    "pos_zh": pos_zh,
                }
                all_gaps.append(ginfo)
                if avail_secs >= req_sectors:
                    qualifying.append(ginfo)

            if not qualifying:
                max_avail = max((g["avail_bytes"] for g in all_gaps), default=0)
                fail(
                    f"no unallocated GPT gap on {esp_disk} can fit 1 GiB MAC27EFI + {fmt_gib(need_bytes)} macOS "
                    f"(need {fmt_gib(req_bytes)} 1-MiB-aligned; largest free gap is {fmt_gib(max_avail)}). "
                    "Shrink an existing partition first to leave unallocated space.",
                    f"{esp_disk} 上没有足够大的未分配空间容纳 1 GiB MAC27EFI + {fmt_gib(need_bytes)} macOS"
                    f"（需 {fmt_gib(req_bytes)} 1 MiB 对齐空间；当前最大可用未分配空间为 {fmt_gib(max_avail)}）。"
                    "请先在 Windows 磁盘管理或 Linux GParted/resize2fs 中收缩现有分区，腾出未分配空间。",
                )

            if len(qualifying) > 1 and gap_choice is None:
                lines = [
                    T(
                        f"multiple qualifying unallocated free gaps found on {esp_disk} (need {fmt_gib(req_bytes)}). "
                        "Re-run with --gap <N> to select one:",
                        f"{esp_disk} 上发现多段满足容量要求（需要 {fmt_gib(req_bytes)}）的未分配空间，"
                        "请显式传入 --gap <编号> 选择要使用的区间:",
                    )
                ]
                for i, g in enumerate(qualifying, 1):
                    start_gib = (g["aligned_lo"] * 512) / (1 << 30)
                    end_gib = ((g["raw_hi"] + 1) * 512) / (1 << 30)
                    pos = g["pos_zh"] if ZH else g["pos_en"]
                    lines.append(
                        T(
                            f"  --gap {i} : {pos} | {start_gib:.2f}..{end_gib:.2f} GiB "
                            f"(size {fmt_gib(g['avail_bytes'])})",
                            f"  --gap {i} : {pos} | 位置 {start_gib:.2f}..{end_gib:.2f} GiB "
                            f"（可用 {fmt_gib(g['avail_bytes'])}）",
                        )
                    )
                fail("\n".join(lines))

            if gap_choice is not None:
                if not (1 <= gap_choice <= len(qualifying)):
                    fail(
                        f"--gap {gap_choice} is out of range (found {len(qualifying)} qualifying gap(s): 1..{len(qualifying)})",
                        f"--gap {gap_choice} 超出范围（共找到 {len(qualifying)} 段可用未分配空间，合法编号 1..{len(qualifying)}）",
                    )
                chosen = qualifying[gap_choice - 1]
                chosen_idx = gap_choice
            else:
                chosen = qualifying[0]
                chosen_idx = 1

            new_esp_lo = chosen["aligned_lo"]
            new_esp_hi = new_esp_lo + ESP_SECTORS - 1
            new_macos_lo = new_esp_hi + 1
            # Fill this gap only. Keep MiB alignment where possible and never
            # round a user-specified cap up to fit a larger base image.
            cap_bytes = (max_gib_cap << 30) if max_gib_cap is not None else MAX_APFS_BYTES
            if cap_bytes < need_bytes:
                fail("macOS capacity limit is smaller than the base image",
                     "macOS 容量上限小于基础镜像，无法刷入")
            avail_mac_secs = chosen["raw_hi"] - new_macos_lo + 1
            aligned_mac_secs = (avail_mac_secs // ALIGN_SECTORS) * ALIGN_SECTORS
            if aligned_mac_secs < macos_sectors:
                aligned_mac_secs = (avail_mac_secs // 8) * 8
            final_mac_secs = min(aligned_mac_secs, cap_bytes // 512)
            if final_mac_secs < macos_sectors:
                fail("selected gap is too small", "选中的空闲区不足")
            new_macos_hi = new_macos_lo + final_mac_secs - 1
            assert first_usable <= new_esp_lo <= new_esp_hi < new_macos_lo <= new_macos_hi <= last_usable
            assert chosen["raw_lo"] <= new_esp_lo and new_macos_hi <= chosen["raw_hi"]
            for s, lo, hi, _, _ in parts_sorted:
                if not (new_macos_hi < lo or new_esp_lo > hi):
                    fail(f"internal error: planned range overlaps existing p{s}")

            existing_summary = [
                {
                    "slot": s,
                    "lo": lo,
                    "hi": hi,
                    "bytes": (hi - lo + 1) * 512,
                    "name": nm or "(unnamed)",
                }
                for s, lo, hi, _, nm in parts_sorted
            ]
            # Bind confirmation to this disk and its exact partition
            # table. Retain a separate digest omitting just the two new slots.
            preserved = bytearray(entries)
            for slot in (new_esp_slot, new_macos_slot):
                preserved[(slot - 1) * 128 : slot * 128] = bytes(128)
            auto_plan = {
                "disk_bytes": disk_bytes,
                "disk_guid": primary[3].hex(),
                "gpt_sha256": hashlib.sha256(mbr + read_at(1) + read_at(disk_blocks - 1) + entries).hexdigest(),
                "preserved_sha256": hashlib.sha256(preserved).hexdigest(),
                "existing_parts": existing_summary,
                "gap_index": chosen_idx,
                "gap_total_qualifying": len(qualifying),
                "gap_pos": chosen["pos_zh"] if ZH else chosen["pos_en"],
                "gap_raw_lo": chosen["raw_lo"],
                "gap_raw_hi": chosen["raw_hi"],
                "gap_avail_bytes": chosen["avail_bytes"],
                "esp_slot": new_esp_slot,
                "esp_lo": new_esp_lo,
                "esp_hi": new_esp_hi,
                "macos_slot": new_macos_slot,
                "macos_lo": new_macos_lo,
                "macos_hi": new_macos_hi,
                "macos_target_bytes": final_mac_secs * 512,
                "expand_apfs": final_mac_secs > macos_sectors,
                "leftover_bytes": (chosen["raw_hi"] - new_macos_hi) * 512,
            }
        else:
            assert esp_num is not None
            if esp_num not in by_slot:
                fail(f"ESP partition slot {esp_num} not found in GPT on {esp_disk}", f"{esp_disk} 的 GPT 中未找到 EFI 分区槽位 p{esp_num}")
            e_lo, e_hi, e_type, e_name = by_slot[esp_num]
            if (e_hi - e_lo + 1) * 512 != ESP_BYTES:
                fail(
                    f"GPT partition p{esp_num} size {(e_hi - e_lo + 1) * 512} B != {ESP_BYTES} B (1 GiB)",
                    f"GPT 分区 p{esp_num} 大小为 {(e_hi - e_lo + 1) * 512} 字节，必须为 {ESP_BYTES} 字节（1 GiB）",
                )
            if e_type != ESP_TYPE or e_name.upper() != "MAC27EFI":
                gpt_needs_relabel = True

            if macos_num is not None:
                if macos_num not in by_slot:
                    fail(f"macOS partition slot {macos_num} not found in GPT on {esp_disk}", f"{esp_disk} 的 GPT 中未找到 macOS 分区槽位 p{macos_num}")
                m_lo, m_hi, m_type, m_name = by_slot[macos_num]
                m_part_bytes = (m_hi - m_lo + 1) * 512
                if not (need_bytes <= m_part_bytes <= MAX_APFS_BYTES) or m_part_bytes % 4096:
                    fail(f"GPT partition p{macos_num} must be 4 KiB aligned and fit the base image ({need_bytes} bytes)",
                         f"GPT 分区 p{macos_num} 容量须为 4 KiB 整数倍且能容纳基础镜像（{need_bytes} 字节）")
                if not esp_only and m_part_bytes > need_bytes and (m_type != APFS_TYPE or m_name != "macOS"):
                    fail("larger target must already be an Apple_APFS partition named macOS",
                         "超出镜像大小的目标必须已是名为 macOS 的 Apple_APFS 分区")
                existing_macos_bytes = m_part_bytes
                if m_type != APFS_TYPE or m_name != "macOS":
                    gpt_needs_relabel = True

            # Enforce unique portable-GPT candidates (mirrors GaokunNvmeGpt.h layout-mismatch checks)
            eff_esp = []
            eff_apfs = []
            for slot, lo, hi, pt, nm in parts:
                eff_pt, eff_nm = pt, nm
                if relabel_gpt:
                    if slot == esp_num:
                        eff_pt, eff_nm = ESP_TYPE, "MAC27EFI"
                    elif macos_num is not None and slot == macos_num:
                        eff_pt, eff_nm = APFS_TYPE, "macOS"
                if eff_pt == ESP_TYPE and eff_nm.upper() == "MAC27EFI":
                    eff_esp.append(slot)
                if eff_pt == APFS_TYPE and eff_nm == "macOS":
                    eff_apfs.append(slot)

            if len(eff_esp) > 1:
                fail(
                    f"ambiguous GPT: multiple MAC27EFI EFI partitions found (slots {eff_esp}) on {esp_disk}",
                    f"GPT 存在歧义: {esp_disk} 上找到多个 MAC27EFI 分区（槽位 {eff_esp}）",
                )
            if len(eff_apfs) > 1:
                fail(
                    f"ambiguous GPT: multiple Apple_APFS 'macOS' partitions found (slots {eff_apfs}) on {esp_disk}",
                    f"GPT 存在歧义: {esp_disk} 上找到多个名为 'macOS' 的 Apple_APFS 分区（槽位 {eff_apfs}）",
                )

            if esp_only and macos_num is None:
                if len(eff_apfs) != 1:
                    fail(
                        f"--esp-only expected 1 Apple_APFS 'macOS' partition on {esp_disk}, found {len(eff_apfs)}; "
                        "pass --macos-dev <DEV> explicitly to verify the target APFS container",
                        f"--esp-only 预期在 {esp_disk} 上找到 1 个 Apple_APFS 'macOS' 分区，实际找到 {len(eff_apfs)} 个；"
                        "请显式传入 --macos-dev <DEV> 以校验目标 APFS 容器",
                    )
                discovered_macos_slot = eff_apfs[0]
                m_lo, m_hi, _, _ = by_slot[discovered_macos_slot]
                existing_macos_bytes = (m_hi - m_lo + 1) * 512
                if existing_macos_bytes < need_bytes or existing_macos_bytes > MAX_APFS_BYTES or (existing_macos_bytes % 4096) != 0:
                    fail(
                        f"existing macOS partition p{discovered_macos_slot} size {existing_macos_bytes} B "
                        f"incompatible with layout.json >= {need_bytes} B; refusing to overwrite EFI",
                        f"现有 macOS 分区 p{discovered_macos_slot} 大小为 {existing_macos_bytes} 字节，"
                        f"不满足 layout.json 要求的 >= {need_bytes} 字节（4 KiB 对齐）；拒绝覆盖 EFI",
                    )
                f.seek(m_lo * 512)
                check_nxsb(f.read(4096), existing_macos_bytes, norm_layout["container"], f"existing APFS p{discovered_macos_slot}")
                check_apfs_volumes(esp_disk, m_lo * 512, norm_layout, f"existing APFS p{discovered_macos_slot}", container_bytes=existing_macos_bytes)
except PermissionError:
    fail(
        f"cannot read GPT from {esp_disk} (run preflight with sudo to verify GPT & APFS headers)",
        f"无权读取 {esp_disk} 的 GPT（请使用 sudo 运行预检以校验 GPT 与 APFS 头）",
    )

if gpt_needs_relabel and not relabel_gpt:
    fail(
        "target GPT partition type/name does not match EF00/'MAC27EFI' and AF0A/'macOS'. "
        "Re-run with --relabel-gpt to explicitly authorize sgdisk relabeling.",
        "目标 GPT 分区类型或名称与 EF00/'MAC27EFI'、AF0A/'macOS' 不符。"
        "请加传 --relabel-gpt 显式授权 sgdisk 修改分区标签。",
    )

# 5. Full-install / auto-partition vs --esp-only APFS & layout binding verification
shared_mode = "none"
shared_parts: list[str] = []
if esp_only:
    assert esp_dev is not None
    if macos_dev is not None:
        got_size = int(subprocess.check_output(["blockdev", "--getsize64", str(macos_dev)], text=True).strip())
        if got_size != existing_macos_bytes:
            fail(
                f"existing {macos_dev} size {got_size} B incompatible with layout.json >= {need_bytes} B; refusing to overwrite EFI",
                f"现有 {macos_dev} 大小为 {got_size} 字节，不满足 layout.json >= {need_bytes} 字节（4 KiB 对齐）；拒绝覆盖 EFI",
            )
        with macos_dev.open("rb") as f:
            check_nxsb(f.read(4096), got_size, norm_layout["container"], f"existing {macos_dev}")
        check_apfs_volumes(macos_dev, 0, norm_layout, f"existing {macos_dev}", container_bytes=got_size)
        existing_macos_bytes = got_size
    elif discovered_macos_slot is None:
        fail(
            "--esp-only could not verify existing APFS container; pass --macos-dev <DEV>",
            "--esp-only 无法校验现有 APFS 容器；请显式传入 --macos-dev <DEV>",
        )
    old_binding = mtools_active_kernel_binding(esp_dev)
    if old_binding is not None and old_binding != expected_binding:
        fail(
            f"--esp-only layout binding mismatch: existing ESP kernel has {old_binding}, "
            f"new layout.json expects {expected_binding} (Data UUID, OS build, or volume set differs)",
            f"--esp-only 布局绑定不匹配: 现有 ESP 内核为 {old_binding}，但新 layout.json 要求 {expected_binding}（Data UUID、系统版本或卷集合不同）",
        )
else:
    if not auto_partition:
        assert macos_dev is not None
        got_size = int(subprocess.check_output(["blockdev", "--getsize64", str(macos_dev)], text=True).strip())
        if got_size != existing_macos_bytes:
            fail(f"{macos_dev} size disagrees with GPT", f"{macos_dev} 设备容量与 GPT 不符")
    shared_sums_path = img_dir / "Shared.raw.zst.sha256"
    if not shared_sums_path.is_file():
        fail(
            f"missing {shared_sums_path} (required to verify Shared.raw.zst integrity)",
            f"缺少 {shared_sums_path}（校验 Shared.raw.zst 完整性必需）",
        )
    # New OneDrive packs are complete only after the EFI job has rechecked
    # the original split inventory. Older packs and ESP-only updates still work.
    build_info = img_dir / "BUILD-INFO.txt"
    if "BUILD-INFO.txt" in sums and not build_info.is_file():
        fail("missing BUILD-INFO.txt for full install", "全量安装缺少 BUILD-INFO.txt")
    ready = img_dir / "READY"
    if ready.exists() or ("BUILD-INFO.txt" in sums and
                          "full_install_marker=READY" in build_info.read_text().splitlines()):
        if not ready.is_file() or parse_sha256_file(ready) != {
            "SHA256SUMS": sha256_file(img_dir / "SHA256SUMS"),
            "Shared.raw.zst.sha256": sha256_file(shared_sums_path),
        }:
            fail("missing or mismatched READY; download one complete run",
                 "缺少 READY 或两份清单不匹配，请下载同一次完整构建的文件")
    shared_sums = parse_sha256_file(shared_sums_path)
    if "Shared.raw.zst" not in shared_sums:
        fail(
            "Shared.raw.zst.sha256 is missing the whole-stream 'Shared.raw.zst' checksum",
            "Shared.raw.zst.sha256 缺少完整流 'Shared.raw.zst' 的校验值",
        )
    single = img_dir / "Shared.raw.zst"
    listed_parts = sorted(k for k in shared_sums if k.startswith("Shared.raw.zst.part-"))
    found_parts = sorted(p.name for p in img_dir.glob("Shared.raw.zst.part-*") if p.is_file())
    if single.is_file():
        shared_mode = "single"
        actual = sha256_file(single)
        if actual != shared_sums["Shared.raw.zst"]:
            fail(
                f"Shared.raw.zst SHA-256 mismatch: expected {shared_sums['Shared.raw.zst']}, got {actual}",
                f"Shared.raw.zst 的 SHA-256 校验不匹配: 预期 {shared_sums['Shared.raw.zst']}，实际 {actual}",
            )
        stream_paths = [single]
    elif found_parts or listed_parts:
        shared_mode = "split"
        if not listed_parts:
            fail(
                "Shared.raw.zst.sha256 lists no Shared.raw.zst.part-* entries for split archive",
                "Shared.raw.zst.sha256 中未列出分卷条目 Shared.raw.zst.part-*",
            )
        if found_parts != listed_parts:
            missing = sorted(set(listed_parts) - set(found_parts))
            extra = sorted(set(found_parts) - set(listed_parts))
            fail(
                f"split part mismatch (missing={missing}, extra={extra})",
                f"分卷文件不匹配（缺失={missing}，多余={extra}）",
            )
        def next_suffix(s: str) -> str:
            chars = list(s)
            i = len(chars) - 1
            while i >= 0:
                if chars[i] != "z":
                    chars[i] = chr(ord(chars[i]) + 1)
                    return "".join(chars)
                chars[i] = "a"
                i -= 1
            return "a" * (len(s) + 1)
        expected_sfx = "aa"
        whole_hash = hashlib.sha256()
        stream_paths = []
        for pname in listed_parts:
            sfx = pname.removeprefix("Shared.raw.zst.part-")
            if sfx != expected_sfx:
                fail(
                    f"non-contiguous split part sequence: expected part-{expected_sfx}, got {pname}",
                    f"分卷序号不连续: 预期 part-{expected_sfx}，实际遇到 {pname}",
                )
            expected_sfx = next_suffix(expected_sfx)
            ppath = img_dir / pname
            ph = hashlib.sha256()
            with ppath.open("rb") as pf:
                while chunk := pf.read(1 << 20):
                    ph.update(chunk)
                    whole_hash.update(chunk)
            if ph.hexdigest() != shared_sums[pname]:
                fail(
                    f"SHA-256 mismatch for {pname}: expected {shared_sums[pname]}, got {ph.hexdigest()}",
                    f"{pname} 的 SHA-256 校验不匹配: 预期 {shared_sums[pname]}，实际 {ph.hexdigest()}",
                )
            stream_paths.append(ppath)
        if whole_hash.hexdigest() != shared_sums["Shared.raw.zst"]:
            fail(
                "concatenated split parts do not match Shared.raw.zst checksum",
                "合并后的分卷流与 Shared.raw.zst 总 SHA-256 校验不匹配",
            )
        shared_parts = [str(p) for p in stream_paths]
    else:
        fail(
            f"missing Shared.raw.zst or Shared.raw.zst.part-* in {img_dir}",
            f"{img_dir} 中缺少 Shared.raw.zst 或 Shared.raw.zst.part-*",
        )

    # Stream-decompress Shared.raw.zst* to verify full zstd integrity, exact length, and APFS NXSB
    zproc = subprocess.Popen(["zstd", "-dc"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert zproc.stdin is not None and zproc.stdout is not None and zproc.stderr is not None
    import threading
    feed_err: list[Exception] = []
    def feeder() -> None:
        try:
            for sp in stream_paths:
                with sp.open("rb") as sf:
                    while chunk := sf.read(1 << 20):
                        zproc.stdin.write(chunk)
            zproc.stdin.close()
        except Exception as exc:
            feed_err.append(exc)
    t = threading.Thread(target=feeder, daemon=True)
    t.start()
    apfs_total = 0
    nxsb = bytearray()
    while chunk := zproc.stdout.read(1 << 20):
        if len(nxsb) < 4096:
            nxsb.extend(chunk[: 4096 - len(nxsb)])
        apfs_total += len(chunk)
    t.join()
    zerr = zproc.stderr.read().decode("utf-8", "replace").strip()
    if feed_err or zproc.wait() != 0:
        fail(
            f"Shared.raw.zst decompression failed: {zerr or feed_err[0]}",
            f"Shared.raw.zst 流式解压失败: {zerr or feed_err[0]}",
        )
    if apfs_total != need_bytes:
        fail(
            f"decompressed Shared.raw size is {apfs_total} bytes; layout.json requires {need_bytes} bytes",
            f"解压后的 Shared.raw 大小为 {apfs_total} 字节；layout.json 要求 {need_bytes} 字节",
        )
    check_nxsb(bytes(nxsb), need_bytes, norm_layout["container"], "decompressed Shared.raw")

print(json.dumps({
    "need_bytes": need_bytes,
    "existing_macos_bytes": existing_macos_bytes,
    "container": norm_layout["container"],
    "expected_binding": expected_binding,
    "esp_raw_sha": esp_raw_sha,
    "shared_mode": shared_mode,
    "shared_parts": shared_parts,
    "gpt_needs_relabel": gpt_needs_relabel,
    "auto_plan": auto_plan,
}))
PY
)"

NEED_BYTES="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["need_bytes"])' "$PREFLIGHT_INFO")"
CONTAINER_UUID="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["container"])' "$PREFLIGHT_INFO")"
EXPECTED_BINDING="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["expected_binding"])' "$PREFLIGHT_INFO")"
ESP_RAW_SHA="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["esp_raw_sha"])' "$PREFLIGHT_INFO")"
SHARED_MODE="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["shared_mode"])' "$PREFLIGHT_INFO")"
if [ "$SHARED_MODE" = split ]; then
  # Never re-glob the directory after validation. Keep the exact NUL-delimited
  # list in the same order used for hashing and decompression.
  python3 -c 'import json,os,sys
for part in json.loads(sys.argv[1])["shared_parts"]:
    sys.stdout.buffer.write(os.fsencode(part) + b"\0")' "$PREFLIGHT_INFO" > "$WORK_TMP/parts"
  SHARED_PARTS=()
  while IFS= read -r -d '' part; do SHARED_PARTS+=("$part"); done < "$WORK_TMP/parts"
  [ "${#SHARED_PARTS[@]}" -gt 0 ] || exit 1
fi

ESP_LO=""
ESP_HI=""
MACOS_LO=""
MACOS_HI=""
MACOS_TARGET_BYTES="$(python3 -c 'import json,sys; p=json.loads(sys.argv[1]);print(p["auto_plan"]["macos_target_bytes"] if p["auto_plan"] else p["existing_macos_bytes"] or p["need_bytes"])' "$PREFLIGHT_INFO")"
EXPAND_APFS_AFTER_FLASH=0
if [ "$ESP_ONLY" -eq 0 ] && [ "$MACOS_TARGET_BYTES" -gt "$NEED_BYTES" ]; then
  [ -n "$GROW_TOOL" ] || {
    err "missing grow_apfs.py for expansion" "缺少用于扩容的 grow_apfs.py"
    exit 1
  }
  EXPAND_APFS_AFTER_FLASH=1
fi
if [ "$AUTO_PARTITION" -eq 1 ]; then
  ESP_NUM="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["auto_plan"]["esp_slot"])' "$PREFLIGHT_INFO")"
  ESP_LO="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["auto_plan"]["esp_lo"])' "$PREFLIGHT_INFO")"
  ESP_HI="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["auto_plan"]["esp_hi"])' "$PREFLIGHT_INFO")"
  MACOS_NUM="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["auto_plan"]["macos_slot"])' "$PREFLIGHT_INFO")"
  MACOS_LO="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["auto_plan"]["macos_lo"])' "$PREFLIGHT_INFO")"
  MACOS_HI="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["auto_plan"]["macos_hi"])' "$PREFLIGHT_INFO")"
  ESP_DEV="$(part_dev_path "$ESP_DISK" "$ESP_NUM")"
  MACOS_DEV="$(part_dev_path "$ESP_DISK" "$MACOS_NUM")"
fi

RESOLVED_IDENTITY="$WORK_TMP/IDENTITY.BIN"
IDENTITY_SUMMARY=""
IDENTITY_SOURCE="none"
if [ "$NO_IDENTITY" -eq 1 ]; then
  if [ "$FLASH_LANG" = "zh" ]; then
    IDENTITY_SUMMARY="已禁用（--no-identity，保留通用占位 ADT）"
  else
    IDENTITY_SUMMARY="disabled (--no-identity, generic placeholder ADT)"
  fi
else
  [ -n "$IDENTITY_TOOL" ] || {
    err "missing identity.py alongside $IMG_DIR or $SCRIPT_DIR (pass --no-identity to skip per-device identity)." \
        "在 $IMG_DIR 或 $SCRIPT_DIR 中未找到 identity.py（如仅作诊断跳过，可传 --no-identity）。"
    exit 1
  }
  if [ -n "$IDENTITY_FILE" ]; then
    [ -f "$IDENTITY_FILE" ] || { err "missing --identity file: $IDENTITY_FILE" "缺少 --identity 指定的文件: $IDENTITY_FILE"; exit 1; }
    desc="$(python3 -B "$IDENTITY_TOOL" inspect --fingerprint-only "$IDENTITY_FILE")"
    cp "$IDENTITY_FILE" "$RESOLVED_IDENTITY"
    chmod 600 "$RESOLVED_IDENTITY"
    IDENTITY_SOURCE="explicit"
    if [ "$FLASH_LANG" = "zh" ]; then
      IDENTITY_SUMMARY="使用指定文件 $IDENTITY_FILE ($desc)"
    else
      IDENTITY_SUMMARY="provided $IDENTITY_FILE ($desc)"
    fi
  elif [ "$AUTO_PARTITION" -eq 1 ]; then
    IDENTITY_SOURCE="fresh"
    if [ "$FLASH_LANG" = "zh" ]; then
      IDENTITY_SUMMARY="写入时将生成新的设备专属 IDENTITY.BIN"
    else
      IDENTITY_SUMMARY="will generate fresh per-device IDENTITY.BIN on write"
    fi
  else
    probe_rc=0
    probe_existing_identity "$ESP_DEV" "$RESOLVED_IDENTITY" || probe_rc=$?
    if [ "$probe_rc" -eq 0 ]; then
      chmod 600 "$RESOLVED_IDENTITY"
      desc="$(python3 -B "$IDENTITY_TOOL" inspect --fingerprint-only "$RESOLVED_IDENTITY")"
      IDENTITY_SOURCE="inherited"
      if [ "$FLASH_LANG" = "zh" ]; then
        IDENTITY_SUMMARY="继承平板现有设备身份 ($desc)"
      else
        IDENTITY_SUMMARY="inherit existing tablet identity ($desc)"
      fi
    elif [ "$probe_rc" -eq 10 ]; then
      rm -f "$RESOLVED_IDENTITY"
      IDENTITY_SOURCE="fresh"
      if [ "$FLASH_LANG" = "zh" ]; then
        IDENTITY_SUMMARY="写入时将生成新的设备专属 IDENTITY.BIN"
      else
        IDENTITY_SUMMARY="will generate fresh per-device IDENTITY.BIN on write"
      fi
    else
      exit 1
    fi
  fi
fi

# Helper: resolve active kernel ADT path inside an ESP root or image, and update internal SHA256SUMS.
resolve_esp_adt_rel() {
  local toml_file="$1"
  python3 - "$toml_file" <<'PY'
import pathlib, re, sys
cands = []
p = pathlib.Path(sys.argv[1])
if p.is_file():
    txt = p.read_text("utf-8", "ignore")
    m_def = re.search(r'^\s*default\s*=\s*"([^"]+)"', txt, re.M)
    def_id = m_def.group(1) if m_def else None
    blocks = txt.split("[[entry]]")[1:]
    chosen = next((b for b in blocks if def_id and re.search(rf'^\s*id\s*=\s*"{re.escape(def_id)}"', b, re.M)), blocks[0] if blocks else None)
    if chosen:
        mp = re.search(r'^\s*path\s*=\s*"([^"]+)"', chosen, re.M)
        if mp:
            rel = mp.group(1).lstrip("/")
            if rel == "Payloads/AdspTrial.efi":
                cands.append("EFI/UniXNU/Payloads/kernel-rw2.macho.adt")
            elif rel.endswith(".macho"):
                cands.append(f"EFI/UniXNU/{rel}.adt")
for fb in ("EFI/UniXNU/Payloads/kernel-rw2.macho.adt", "EFI/UniXNU/Payloads/kernel-d31.macho.adt"):
    if fb not in cands:
        cands.append(fb)
for c in cands:
    print(c)
PY
}

update_internal_sha256sums() {
  local sums_file="$1"
  local adt_rel="$2"
  local adt_file="$3"
  local id_file="$4"
  python3 - "$sums_file" "$adt_rel" "$adt_file" "$id_file" <<'PY'
import hashlib, pathlib, re, sys
sums_p, adt_rel, adt_p, id_p = pathlib.Path(sys.argv[1]), sys.argv[2], pathlib.Path(sys.argv[3]), pathlib.Path(sys.argv[4])
if not sums_p.is_file():
    sys.exit(0)
adt_sha = hashlib.sha256(adt_p.read_bytes()).hexdigest()
id_sha = hashlib.sha256(id_p.read_bytes()).hexdigest()
updates = {adt_rel: adt_sha, "EFI/UniXNU/IDENTITY.BIN": id_sha}
entries: dict[str, str] = {}
for line in sums_p.read_text(encoding="utf-8").splitlines():
    s = line.strip()
    if not s:
        continue
    m = re.fullmatch(r"([0-9a-fA-F]{64})\s+\*?(.+)", s)
    if m:
        entries[m.group(2).strip()] = m.group(1).lower()
entries.update(updates)
sums_p.write_text("".join(f"{entries[k]}  {k}\n" for k in sorted(entries)), encoding="utf-8")
PY
}

# Pre-validate the new ESP image's kernel layout binding & pre-embedded identity when mtools is available.
PATCHED_ESP=""
if command -v mcopy >/dev/null 2>&1; then
  PATCHED_ESP="$WORK_TMP/MAC27EFI.staged.img"
  zstd -dc "$ESP_IMG" > "$PATCHED_ESP"
  # Verify new ESP's kernel layout binding if a kernel with GK3LAY01 is present
  python3 - "$PATCHED_ESP" "$EXPECTED_BINDING" <<'PY'
import os, pathlib, re, subprocess, sys, tempfile
ZH = os.environ.get("FLASH_LANG") == "zh"
img, want = pathlib.Path(sys.argv[1]), sys.argv[2]
with tempfile.TemporaryDirectory(prefix="gk3-new-bind-") as td:
    td_p = pathlib.Path(td)
    toml_p = td_p / "unixnu.toml"
    subprocess.run(["mcopy", "-n", "-i", str(img), "::/EFI/UniXNU/unixnu.toml", str(toml_p)],
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    cands = []
    if toml_p.is_file():
        txt = toml_p.read_text("utf-8", "ignore")
        m_def = re.search(r'^\s*default\s*=\s*"([^"]+)"', txt, re.M)
        def_id = m_def.group(1) if m_def else None
        blocks = txt.split("[[entry]]")[1:]
        chosen = next((b for b in blocks if def_id and re.search(rf'^\s*id\s*=\s*"{re.escape(def_id)}"', b, re.M)), blocks[0] if blocks else None)
        if chosen:
            mp = re.search(r'^\s*path\s*=\s*"([^"]+)"', chosen, re.M)
            if mp:
                p = mp.group(1).lstrip("/")
                if p == "Payloads/AdspTrial.efi":
                    cands.append("EFI/UniXNU/Payloads/kernel-rw2.macho")
                elif p.endswith(".macho"):
                    cands.append(f"EFI/UniXNU/{p}")
    for fb in ("EFI/UniXNU/Payloads/kernel-rw2.macho", "EFI/UniXNU/Payloads/kernel-d31.macho"):
        if fb not in cands:
            cands.append(fb)
    for cand in cands:
        kp = td_p / "kernel.macho"
        kp.unlink(missing_ok=True)
        r = subprocess.run(["mcopy", "-n", "-i", str(img), f"::/{cand}", str(kp)],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if r.returncode == 0 and kp.is_file():
            m = re.search(rb"GK3LAY01-[0-9a-f]{64}", kp.read_bytes())
            if m and m.group(0).decode("ascii") != want:
                got = m.group(0).decode("ascii")
                if ZH:
                    print(f"错误: 新 ESP 中 {cand} 的布局绑定 {got} != layout.json {want}", file=sys.stderr)
                else:
                    print(f"Error: new ESP {cand} layout binding {got} != layout.json {want}", file=sys.stderr)
                sys.exit(1)
            break
PY
  # Inspect if the input ESP image already carries a valid pre-personalized IDENTITY.BIN + matching ADT
  if [ "$NO_IDENTITY" -eq 0 ] && [ "$IDENTITY_SOURCE" = "fresh" ]; then
    img_id_rc=0
    probe_existing_identity "$PATCHED_ESP" "$WORK_TMP/img.id" 1 || img_id_rc=$?
    if [ "$img_id_rc" -eq 0 ]; then
      cp "$WORK_TMP/img.id" "$RESOLVED_IDENTITY"
      chmod 600 "$RESOLVED_IDENTITY"
      desc="$(python3 -B "$IDENTITY_TOOL" inspect --fingerprint-only "$RESOLVED_IDENTITY")"
      IDENTITY_SOURCE="pre-personalized"
      if [ "$FLASH_LANG" = "zh" ]; then
        IDENTITY_SUMMARY="保留输入 ESP 镜像内已预置的设备身份 ($desc)"
      else
        IDENTITY_SUMMARY="preserve pre-personalized input ESP identity ($desc)"
      fi
    elif [ "$img_id_rc" -ne 10 ]; then
      exit 1
    fi
  fi
fi

# Print bilingual preflight summary
python3 - "$PREFLIGHT_INFO" "$ESP_DISK" "$ESP_DEV" "${MACOS_DEV:-}" "$ESP_IMG" "$IMG_DIR" "$ESP_ONLY" "$RELABEL_GPT" "$AUTO_PARTITION" "$IDENTITY_SUMMARY" <<'PY'
import json, os, sys
ZH = os.environ.get("FLASH_LANG") == "zh"
info = json.loads(sys.argv[1])
esp_disk, esp_dev, macos_dev, esp_img, img_dir = sys.argv[2:7]
esp_only = sys.argv[7] == "1"
relabel_gpt = sys.argv[8] == "1"
auto_partition = sys.argv[9] == "1"
id_summary = sys.argv[10]

need_bytes = info["need_bytes"]
existing_macos_bytes = info.get("existing_macos_bytes") or need_bytes
container = info["container"]
shared_mode = info["shared_mode"]
ap = info.get("auto_plan")

def gib(b: int) -> str:
    return f"{b / (1 << 30):.2f} GiB"

print("安装计划（只读预检通过）" if ZH else "Preflight summary (ALL CHECKS PASSED):")
if auto_partition and ap is not None:
    if ZH:
        print(f"  目标整盘  : {esp_disk}（总容量 {gib(ap['disk_bytes'])}）")
        if ap["existing_parts"]:
            print("  保留分区  : 以下分区不在写入范围内")
            for ep in ap["existing_parts"]:
                print(f"              - p{ep['slot']} '{ep['name']}' | LBA {ep['lo']}..{ep['hi']} ({gib(ep['bytes'])})")
        else:
            print("  现有分区  : 无（空 GPT 磁盘）")
        print(
            f"  选用空闲区: 第 {ap['gap_index']}/{ap['gap_total_qualifying']} 段 — {ap['gap_pos']} "
            f"| 可用 {gib(ap['gap_avail_bytes'])}，划分后剩余未分配 {gib(ap['leftover_bytes'])}"
        )
        target_b = ap.get("macos_target_bytes", need_bytes)
        grow_note = f" -> 自动原地扩容至 {gib(target_b)}" if ap.get("expand_apfs") else ""
        print(f"  新建 EFI  : {esp_dev} (槽位 p{ap['esp_slot']}, EF00/'MAC27EFI', LBA {ap['esp_lo']}..{ap['esp_hi']}, 1.00 GiB) <- {esp_img}")
        print(f"  新建 macOS: {macos_dev} (槽位 p{ap['macos_slot']}, AF0A/'macOS', LBA {ap['macos_lo']}..{ap['macos_hi']}, {gib(target_b)}, 容器 {container}) <- {img_dir}/Shared.raw.zst* ({shared_mode}){grow_note}")
        print(f"  设备身份  : {id_summary}")
        print("  GPT 修改  : 将在未分配空间中自动创建上述 2 个分区（确认写入后执行）")
    else:
        print(f"  Disk      : {esp_disk} ({gib(ap['disk_bytes'])})")
        if ap["existing_parts"]:
            print("  Untouched : existing partitions preserved as-is:")
            for ep in ap["existing_parts"]:
                print(f"              - p{ep['slot']} '{ep['name']}' | LBA {ep['lo']}..{ep['hi']} ({gib(ep['bytes'])})")
        else:
            print("  Untouched : none (empty GPT disk)")
        print(
            f"  Free gap  : #{ap['gap_index']}/{ap['gap_total_qualifying']} — {ap['gap_pos']} "
            f"(available {gib(ap['gap_avail_bytes'])}, leftover after install {gib(ap['leftover_bytes'])})"
        )
        target_b = ap.get("macos_target_bytes", need_bytes)
        grow_note = f" -> auto-grow APFS in place to {gib(target_b)}" if ap.get("expand_apfs") else ""
        print(f"  MAC27EFI  : {esp_dev} (NEW slot p{ap['esp_slot']}, EF00/'MAC27EFI', LBA {ap['esp_lo']}..{ap['esp_hi']}, 1073741824 bytes) <- {esp_img}")
        print(f"  macOS     : {macos_dev} (NEW slot p{ap['macos_slot']}, AF0A/'macOS', LBA {ap['macos_lo']}..{ap['macos_hi']}, {target_b} bytes, container {container}) <- {img_dir}/Shared.raw.zst* ({shared_mode}){grow_note}")
        print(f"  Identity  : {id_summary}")
        print("  GPT edit  : auto-create 2 partitions in unallocated space (on --yes)")
else:
    if ZH:
        print(f"  MAC27EFI  : {esp_dev} (1073741824 字节) <- {esp_img}")
        if not esp_only:
            print(f"  macOS     : {macos_dev} (全量覆盖，清除原 macOS 数据，最终容量 {gib(existing_macos_bytes)}，容器 {container}) <- {img_dir}/Shared.raw.zst* ({shared_mode})")
        else:
            print(f"  macOS     : 保持不变（已校验容器 {container}, {existing_macos_bytes} 字节 / {gib(existing_macos_bytes)}）")
        print(f"  设备身份  : {id_summary}")
        if relabel_gpt:
            print("  GPT 修改  : 已授权（--relabel-gpt）")
        else:
            print("  GPT 修改  : 无（现有分区类型与名称均已匹配）")
    else:
        print(f"  MAC27EFI  : {esp_dev} (1073741824 bytes) <- {esp_img}")
        if not esp_only:
            print(f"  macOS     : {macos_dev} (ERASE existing macOS data, final size {gib(existing_macos_bytes)}, container {container}) <- {img_dir}/Shared.raw.zst* ({shared_mode})")
        else:
            print(f"  macOS     : preserved (verified container {container}, {existing_macos_bytes} bytes / {gib(existing_macos_bytes)})")
        print(f"  Identity  : {id_summary}")
        if relabel_gpt:
            print("  GPT edit  : authorized (--relabel-gpt)")
        else:
            print("  GPT edit  : none (existing partition types/names already match)")
PY

if [ "$DO_WRITE" -eq 0 ]; then
  if ! interactive_confirm_write "partitioning and flashing" "分区与写入磁盘"; then
    msg "[preflight] Read-only check passed. No disk or GPT changes were made. Re-run with --yes to flash." \
        "[预检] 只读预检已通过，未对磁盘或 GPT 做任何修改。确认无误后请加传 --yes 执行刷写。"
    exit 0
  fi
fi

# Prepare final personalized ESP image BEFORE modifying GPT or writing any block device.
if [ "$NO_IDENTITY" -eq 0 ] && [ ! -f "$RESOLVED_IDENTITY" ]; then
  python3 -B "$IDENTITY_TOOL" generate --fingerprint-only --out "$RESOLVED_IDENTITY"
fi

if [ "$NO_IDENTITY" -eq 0 ] && [ -n "$PATCHED_ESP" ]; then
  if [ "$IDENTITY_SOURCE" != "pre-personalized" ]; then
    msg "[identity] Personalizing MAC27EFI.img offline with per-device IDENTITY.BIN..." \
        "[设备身份] 正在离线向 MAC27EFI.img 写入专属 IDENTITY.BIN 与 ADT..."
    mcopy -n -i "$PATCHED_ESP" "::/EFI/UniXNU/unixnu.toml" "$WORK_TMP/new_unixnu.toml" >/dev/null 2>&1 || true
    ADT_REL=""
    while IFS= read -r cand; do
      [ -n "$cand" ] || continue
      if mcopy -n -i "$PATCHED_ESP" "::/$cand" "$WORK_TMP/base.adt" >/dev/null 2>&1; then
        ADT_REL="$cand"
        break
      fi
    done <<< "$(resolve_esp_adt_rel "$WORK_TMP/new_unixnu.toml")"
    if [ -z "$ADT_REL" ] && command -v mdir >/dev/null 2>&1; then
      found_adt="$(mdir -b -i "$PATCHED_ESP" "::/EFI/UniXNU/Payloads" 2>/dev/null | tr -d '\r' | grep -i '\.adt$' | head -n 1 || true)"
      if [ -n "$found_adt" ]; then
        found_adt="${found_adt#::/}"
        if mcopy -n -i "$PATCHED_ESP" "::/$found_adt" "$WORK_TMP/base.adt" >/dev/null 2>&1; then
          ADT_REL="$found_adt"
        fi
      fi
    fi
    if [ -z "$ADT_REL" ]; then
      err "no kernel ADT found inside $ESP_IMG; refusing to write an unbootable or unpersonalized ESP." \
          "在 $ESP_IMG 中未找到内核 ADT；拒绝写入无法启动或未个性化的 ESP。"
      exit 1
    fi
    python3 -B "$IDENTITY_TOOL" patch-adt --fingerprint-only \
      --identity "$RESOLVED_IDENTITY" \
      --adt-in "$WORK_TMP/base.adt" \
      --adt-out "$WORK_TMP/patched.adt"
    mcopy -o -i "$PATCHED_ESP" "$WORK_TMP/patched.adt" "::/$ADT_REL"
    mcopy -o -i "$PATCHED_ESP" "$RESOLVED_IDENTITY" "::/EFI/UniXNU/IDENTITY.BIN"
    if mcopy -n -i "$PATCHED_ESP" "::/SHA256SUMS" "$WORK_TMP/esp.sha256" >/dev/null 2>&1; then
      update_internal_sha256sums "$WORK_TMP/esp.sha256" "$ADT_REL" "$WORK_TMP/patched.adt" "$RESOLVED_IDENTITY"
      mcopy -o -i "$PATCHED_ESP" "$WORK_TMP/esp.sha256" "::/SHA256SUMS"
    fi
    # Verify offline personalization round-trip before touching the target disk
    mcopy -o -i "$PATCHED_ESP" "::/$ADT_REL" "$WORK_TMP/readback.adt" >/dev/null 2>&1
    python3 -B "$IDENTITY_TOOL" extract-adt --fingerprint-only --adt "$WORK_TMP/readback.adt" --out "$WORK_TMP/verify.id" >/dev/null
    cmp -s "$RESOLVED_IDENTITY" "$WORK_TMP/verify.id" || {
      err "offline ADT identity readback failed" "离线 ADT 设备身份回读校验失败"
      exit 1
    }
    ESP_RAW_SHA="$(sha256sum "$PATCHED_ESP" | awk '{print $1}')"
  fi
fi

# Auto-partition: create both partitions atomically in the verified unallocated gap.
reload_partition_table() {
  local disk="$1"
  if command -v partprobe >/dev/null 2>&1; then
    partprobe "$disk" >/dev/null 2>&1 || true
  fi
  if [ "${GK3_FLASH_TEST_MOCK_DEV:-0}" != "1" ]; then
    if [ ! -b "$ESP_DEV" ] || [ ! -b "$MACOS_DEV" ]; then
      if command -v partx >/dev/null 2>&1; then
        partx -u "$disk" >/dev/null 2>&1 || true
      fi
    fi
    if [ ! -b "$ESP_DEV" ] || [ ! -b "$MACOS_DEV" ]; then
      blockdev --rereadpt "$disk" >/dev/null 2>&1 || true
    fi
    if command -v udevadm >/dev/null 2>&1; then
      udevadm settle --timeout=10 >/dev/null 2>&1 || true
    fi
  fi
}

wait_for_new_partition() {
  local dev="$1"
  local expected_bytes="$2"
  local tries=0
  while [ "$tries" -lt 40 ]; do
    if [ "${GK3_FLASH_TEST_MOCK_DEV:-0}" = "1" ]; then
      [ -e "$dev" ] && break
    else
      [ -b "$dev" ] && break
    fi
    sleep 0.25
    tries=$((tries + 1))
  done
  check_block_and_unmounted "$dev"
  local got_bytes
  got_bytes="$(blockdev --getsize64 "$dev")"
  if [ "$got_bytes" -ne "$expected_bytes" ]; then
    err "newly created partition $dev size is $got_bytes bytes; expected $expected_bytes bytes." \
        "新创建的分区 $dev 大小为 $got_bytes 字节；预期为 $expected_bytes 字节。"
    exit 1
  fi
}

# Re-read both GPT copies immediately before sgdisk and again before dd.
verify_auto_partition_table() {
  python3 - "$ESP_DISK" "$ESP_NUM" "$ESP_LO" "$ESP_HI" "$MACOS_NUM" "$MACOS_LO" "$MACOS_HI" "$1" "$PREFLIGHT_INFO" "$ESP_DEV" "$MACOS_DEV" <<'PY'
import hashlib, json, os, stat, struct, subprocess, sys, uuid, zlib
from pathlib import Path
ZH = os.environ.get("FLASH_LANG") == "zh"
def fail(en: str, zh: str) -> None:
    print(f"错误: {zh}" if ZH else f"Error: {en}", file=sys.stderr)
    sys.exit(1)

disk = Path(sys.argv[1])
e_slot, e_lo, e_hi = int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
m_slot, m_lo, m_hi = int(sys.argv[5]), int(sys.argv[6]), int(sys.argv[7])
phase = sys.argv[8]
plan = json.loads(sys.argv[9])["auto_plan"]
ESP_TYPE = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
APFS_TYPE = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC").bytes_le

if stat.S_ISBLK(disk.stat().st_mode):
    dbytes = int(subprocess.check_output(["blockdev", "--getsize64", str(disk)], text=True).strip())
else:
    dbytes = disk.stat().st_size
if dbytes != plan["disk_bytes"]:
    fail("target size changed after preflight", "预检后目标磁盘容量发生变化，已停止")
dblocks = dbytes // 512

with disk.open("rb") as f:
    def read_copy(cur_lba: int, alt_lba: int):
        f.seek(cur_lba * 512)
        h = bytearray(f.read(512))
        if h[:8] != b"EFI PART" or len(h) != 512 or h[56:72].hex() != plan["disk_guid"]:
            fail("target disk or GPT signature changed", "磁盘标识或 GPT 签名变化")
        hsz, hcrc = struct.unpack_from("<II", h, 12)
        h[16:20] = b"\0\0\0\0"
        if (zlib.crc32(h[:hsz]) & 0xFFFFFFFF) != hcrc:
            fail("GPT header CRC corrupt", "GPT 头 CRC 校验失败")
        cl, al, _, _, _, tbl, cnt, stride, acrc = struct.unpack_from("<QQQQ16sQIII", h, 24)
        if (cl, al) != (cur_lba, alt_lba) or not (0 < cnt <= 1024 and stride == 128 and 2 <= tbl < dblocks):
            fail("GPT LBA pointers mismatch", "GPT LBA 指针不匹配")
        f.seek(tbl * 512)
        ents = f.read(cnt * stride)
        if len(ents) != cnt * stride or (zlib.crc32(ents) & 0xFFFFFFFF) != acrc:
            fail("GPT array CRC corrupt", "GPT 分区数组 CRC 校验失败")
        return ents
    p_ents = read_copy(1, dblocks - 1)
    b_ents = read_copy(dblocks - 1, 1)
    if p_ents != b_ents:
        fail("primary and backup GPT copies disagree", "分区后主/备 GPT 不一致")

    if phase == "before":
        f.seek(0)
        headers = f.read(1024)
        f.seek((dblocks - 1) * 512)
        if hashlib.sha256(headers + f.read(512) + p_ents).hexdigest() != plan["gpt_sha256"]:
            fail("GPT changed after preflight", "预检后分区表发生变化，取消分区")
        sys.exit(0)

    preserved = bytearray(p_ents)
    for slot in (e_slot, m_slot):
        preserved[(slot - 1) * 128 : slot * 128] = bytes(128)
    if hashlib.sha256(preserved).hexdigest() != plan["preserved_sha256"]:
        fail("unexpected change to other GPT entries", "其他 GPT 表项发生变化，拒绝写入镜像")

    # A stale kernel partition mapping can have the right length at the
    # wrong offset. Verify the actual Linux device nodes, not just the GPT.
    if stat.S_ISBLK(disk.stat().st_mode):
        def sysdev(path):
            dev = path.stat().st_rdev
            return (Path("/sys/dev/block") / f"{os.major(dev)}:{os.minor(dev)}").resolve(strict=True)

        for dev, slot, lo in ((sys.argv[10], e_slot, e_lo), (sys.argv[11], m_slot, m_lo)):
            node = sysdev(Path(dev))
            if (node.parent != sysdev(disk) or int((node / "partition").read_text()) != slot
                    or int((node / "start").read_text()) != lo):
                fail(f"stale partition mapping for {dev}", f"{dev} 设备映射不符，拒绝写入镜像")

    def check_slot(slot: int, want_lo: int, want_hi: int, want_type: bytes, want_name: str, case_insensitive: bool = False):
        ent = p_ents[(slot - 1) * 128 : slot * 128]
        pt = ent[:16]
        lo, hi = struct.unpack_from("<QQ", ent, 32)
        nm = ent[56:128].decode("utf-16le", "ignore").rstrip("\0")
        ok_name = (nm.upper() == want_name.upper()) if case_insensitive else (nm == want_name)
        if pt != want_type or lo != want_lo or hi != want_hi or not ok_name:
            fail(
                f"slot p{slot} mismatch (got {lo}..{hi} '{nm}')",
                f"分区后槽位 p{slot} 校验不匹配（实际为 {lo}..{hi} '{nm}'）",
            )
    check_slot(e_slot, e_lo, e_hi, ESP_TYPE, "MAC27EFI", case_insensitive=True)
    check_slot(m_slot, m_lo, m_hi, APFS_TYPE, "macOS", case_insensitive=False)
PY
}

if [ "$AUTO_PARTITION" -eq 1 ]; then
  msg "[gpt] Creating MAC27EFI (p${ESP_NUM}, LBA ${ESP_LO}..${ESP_HI}) and macOS (p${MACOS_NUM}, LBA ${MACOS_LO}..${MACOS_HI}) on $ESP_DISK..." \
      "[GPT] 正在 $ESP_DISK 的未分配空间中创建 MAC27EFI（p${ESP_NUM}, LBA ${ESP_LO}..${ESP_HI}）与 macOS（p${MACOS_NUM}, LBA ${MACOS_LO}..${MACOS_HI}）..."
  check_whole_disk "$ESP_DISK"
  verify_auto_partition_table before
  sgdisk \
    -n "${ESP_NUM}:${ESP_LO}:${ESP_HI}" -t "${ESP_NUM}:ef00" -c "${ESP_NUM}:MAC27EFI" \
    -n "${MACOS_NUM}:${MACOS_LO}:${MACOS_HI}" -t "${MACOS_NUM}:af0a" -c "${MACOS_NUM}:macOS" \
    "$ESP_DISK" >/dev/null
  reload_partition_table "$ESP_DISK"
  wait_for_new_partition "$ESP_DEV" 1073741824
  wait_for_new_partition "$MACOS_DEV" "$MACOS_TARGET_BYTES"
  verify_auto_partition_table after
fi

# Backup existing MAC27EFI before overwriting in --esp-only mode
if [ "$ESP_ONLY" -eq 1 ] && [ "$NO_BACKUP" -eq 0 ]; then
  BACKUP_DIR="${BACKUP_DIR:-./esp-backup-$(date +%Y%m%d-%H%M%S)}"
  mkdir -p "$BACKUP_DIR"
  msg "[backup] Saving current $ESP_DEV -> $BACKUP_DIR/MAC27EFI.backup.img.zst..." \
      "[备份] 正在备份当前 $ESP_DEV -> $BACKUP_DIR/MAC27EFI.backup.img.zst..."
  dd if="$ESP_DEV" bs=4M count=256 status=none | zstd -T0 -3 -o "$BACKUP_DIR/MAC27EFI.backup.img.zst"
fi

# Optional explicit GPT relabeling (only when user passed --relabel-gpt)
if [ "$RELABEL_GPT" -eq 1 ]; then
  check_block_and_unmounted "$ESP_DEV"
  if [ "$ESP_ONLY" -eq 0 ]; then check_block_and_unmounted "$MACOS_DEV"; fi
  msg "[gpt] Labeling $ESP_DEV as MAC27EFI (type EF00)..." \
      "[GPT] 正在将 $ESP_DEV 标记为 MAC27EFI（类型 EF00）..."
  sgdisk -t "${ESP_NUM}:ef00" -c "${ESP_NUM}:MAC27EFI" "$ESP_DISK" >/dev/null
  if [ "$ESP_ONLY" -eq 0 ]; then
    msg "[gpt] Labeling $MACOS_DEV as macOS (type AF0A / Apple_APFS)..." \
        "[GPT] 正在将 $MACOS_DEV 标记为 macOS（类型 AF0A / Apple_APFS）..."
    sgdisk -t "${MACOS_NUM}:af0a" -c "${MACOS_NUM}:macOS" "$ESP_DISK" >/dev/null
  fi
  partprobe "$ESP_DISK" 2>/dev/null || true
fi

# The user prompt, preflight and ESP backup can take minutes.
check_block_and_unmounted "$ESP_DEV"
if [ "$ESP_ONLY" -eq 0 ]; then check_block_and_unmounted "$MACOS_DEV"; fi
if [ "$NO_IDENTITY" -eq 0 ] && [ -n "$PATCHED_ESP" ]; then
  msg "[flash] Writing personalized MAC27EFI -> $ESP_DEV..." \
      "[刷写] 正在写入已个性化的 MAC27EFI -> $ESP_DEV..."
  dd if="$PATCHED_ESP" of="$ESP_DEV" bs=4M conv=fsync status=progress
else
  msg "[flash] Writing $ESP_IMG -> $ESP_DEV..." \
      "[刷写] 正在写入 $ESP_IMG -> $ESP_DEV..."
  zstd -dc "$ESP_IMG" | dd of="$ESP_DEV" bs=4M iflag=fullblock conv=fsync status=progress
fi

msg "[verify] Read-back verifying $ESP_DEV..." \
    "[校验] 正在回读校验 $ESP_DEV..."
READBACK_ESP_SHA="$(dd if="$ESP_DEV" bs=4M count=256 status=none | sha256sum | awk '{print $1}')"
if [ "$READBACK_ESP_SHA" != "$ESP_RAW_SHA" ]; then
  err "post-write readback SHA-256 mismatch on $ESP_DEV (expected $ESP_RAW_SHA, got $READBACK_ESP_SHA)!" \
      "$ESP_DEV 写入后回读 SHA-256 不匹配（预期 $ESP_RAW_SHA，实际 $READBACK_ESP_SHA）！"
  exit 1
fi

if [ "$NO_IDENTITY" -eq 0 ] && ! command -v mcopy >/dev/null 2>&1; then
  msg "[identity] Personalizing mounted $ESP_DEV with per-device IDENTITY.BIN..." \
      "[设备身份] 正在挂载 $ESP_DEV 并写入专属 IDENTITY.BIN..."
  mkdir -p "$WORK_TMP/mnt"
  mount -t vfat "$ESP_DEV" "$WORK_TMP/mnt"
  ADT_REL=""
  while IFS= read -r cand; do
    [ -n "$cand" ] || continue
    if [ -f "$WORK_TMP/mnt/$cand" ]; then
      ADT_REL="$cand"
      break
    fi
  done <<< "$(resolve_esp_adt_rel "$WORK_TMP/mnt/EFI/UniXNU/unixnu.toml")"
  if [ -z "$ADT_REL" ]; then
    safe_umount "$WORK_TMP/mnt" || true
    err "no kernel ADT found on mounted $ESP_DEV" "挂载的 $ESP_DEV 中未找到内核 ADT"
    exit 1
  fi
  ADT_PATH="$WORK_TMP/mnt/$ADT_REL"
  python3 -B "$IDENTITY_TOOL" patch-adt --fingerprint-only \
    --identity "$RESOLVED_IDENTITY" \
    --adt-in "$ADT_PATH" \
    --adt-out "$ADT_PATH"
  cp "$RESOLVED_IDENTITY" "$WORK_TMP/mnt/EFI/UniXNU/IDENTITY.BIN"
  if [ -f "$WORK_TMP/mnt/SHA256SUMS" ]; then
    update_internal_sha256sums "$WORK_TMP/mnt/SHA256SUMS" "$ADT_REL" "$ADT_PATH" "$RESOLVED_IDENTITY"
  fi
  python3 -B "$IDENTITY_TOOL" extract-adt --fingerprint-only --adt "$ADT_PATH" --out "$WORK_TMP/verify.id" >/dev/null
  cmp -s "$RESOLVED_IDENTITY" "$WORK_TMP/verify.id" || {
    safe_umount "$WORK_TMP/mnt" || true
    err "post-mount ADT identity readback failed" "挂载写入后 ADT 设备身份回读校验失败"
    exit 1
  }
  safe_umount "$WORK_TMP/mnt" || exit 1
fi

if [ "$ESP_ONLY" -eq 0 ]; then
  check_block_and_unmounted "$MACOS_DEV"
  # A pipe read can be much shorter than 4 MiB. Ask dd to collect the
  # whole input record, including on Ubuntu with uutils coreutils.
  timed_stage() {
    local TIMEFORMAT="[stream] $1  wall=%3Rs  user=%3Us  sys=%3Ss"
    time "$@"
  }
  msg "[flash] Writing Shared.raw -> $MACOS_DEV..." \
      "[刷写] 正在流式解压并写入 Shared.raw -> $MACOS_DEV..."
  if [ "$SHARED_MODE" = "single" ]; then
    timed_stage zstd -dc "$IMG_DIR/Shared.raw.zst"
  else
    timed_stage cat -- "${SHARED_PARTS[@]}" | timed_stage zstd -dc
  fi | timed_stage dd of="$MACOS_DEV" bs=4M iflag=fullblock conv=fsync status=progress
  if [ "$EXPAND_APFS_AFTER_FLASH" -eq 1 ]; then
    check_block_and_unmounted "$MACOS_DEV"
    msg "[apfs] Expanding APFS container on $MACOS_DEV in place to fill partition..." \
        "[APFS] 正在原地无损扩容 $MACOS_DEV 上的 APFS 容器以填满分区..."
    python3 -B "$GROW_TOOL" grow "$MACOS_DEV" --target-bytes "$MACOS_TARGET_BYTES" --expect-container "$CONTAINER_UUID"
    sync
    blockdev --flushbufs "$ESP_DISK" >/dev/null 2>&1 || true
  fi
  msg "[verify] Read-back verifying APFS NXSB superblock on $MACOS_DEV..." \
      "[校验] 正在回读校验 $MACOS_DEV 的 APFS NXSB 超级块..."
  python3 - "$MACOS_DEV" "$MACOS_TARGET_BYTES" "$CONTAINER_UUID" <<'PY'
import os, struct, sys, uuid
ZH = os.environ.get("FLASH_LANG") == "zh"
dev, need_bytes, want = sys.argv[1], int(sys.argv[2]), sys.argv[3].upper()
with open(dev, "rb") as f:
    b = f.read(4096)
c1, c2 = struct.unpack_from("<II", b, 0)
a = c = 0
for w in struct.unpack_from("<1022I", b, 8):
    a += w; c += a
m = 0xFFFFFFFF; lo = m - (a + c) % m; hi = m - (a + lo) % m
magic, bs, cnt = struct.unpack_from("<4sIQ", b, 32)
got = str(uuid.UUID(bytes=b[72:88])).upper()
if (c1, c2) != (lo, hi) or magic != b"NXSB" or bs != 4096 or cnt != need_bytes // 4096 or got != want:
    if ZH:
        print(f"错误: {dev} 写入后 APFS NXSB 校验失败（实际 uuid={got}, blocks={cnt}）", file=sys.stderr)
    else:
        print(f"Error: post-write APFS NXSB verification failed on {dev} (got uuid={got}, blocks={cnt})", file=sys.stderr)
    sys.exit(1)
PY
fi

sync
msg "[done] Flashing and read-back verification succeeded!" \
    "[完成] 分区、刷写与回读校验全部成功！"
msg "       Reboot, press F12 to choose the MAC27EFI boot entry, and pick UniXNU macOS 27.3.1 (speakers, mic, and Iris video decode are pre-installed)." \
    "       重启平板后按 F12 选择 MAC27EFI 启动项，进入 UniXNU macOS 27.3.1（扬声器、麦克风与 Iris 硬解均已内置）。"
