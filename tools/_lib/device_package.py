"""Build the native single-entry test package, verifying the historical D30 reference."""

import release_apfs as release_os
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import tomllib
from pathlib import Path

import desktop_addon
import osk
from d30 import HASH, KERNEL, MENU, B, R, digest, require
from device import LLVM, OUT
from native_releases import (
    ORDERED_SMP,
    RELEASES,
    STABLE,
    STARTS,
    UNIFIED,
    USB_SURVEYS,
    VARIANTS,
)
from rebuild import OS, C, U, Z, adt_board, expect_board_soc, props
from stack import read

D31 = KERNEL.replace("kernel-test", "kernel-d31")
EXTRA = ("", ".adt", ".trustcache", ".vroot")
BACKUP = "EFI/UniXNU/unixnu.pre-D31.bak"
TARGETS = [D31 + s for s in EXTRA] + [MENU]
ENTRY = "macos-27-d31"
SURVEY_RELEASES = {VARIANTS[k] for k in USB_SURVEYS} | UNIFIED
ORDERED_RELEASES = {VARIANTS[k] for k in ORDERED_SMP} | UNIFIED


KERNEL_SWITCHES = (
    "gaokun-wc-budget",
    "legacy-hw-color",
    "gaokun-digitizer",
    "gaokun-bl",
    "gaokun-ec",
    "gaokun-buttons",
    "gaokun-rtc",
    "gaokun-cover",
)
# This option is read from kern.bootargs by the signed WindowServer plugin.
# It is not a kernel feature and must not be looked up in the XNU image.
PARALLEL_SWITCHES = ("gaokun-parallel-present", "gaokun-parallel-cache")
PMAP_SLICE = "gaokun-pmap-slice"
CA_8BIT = "ca-fb-8bit"
HANDOFF_RETRY = "gkh"
EPSS_RETRY = "gke"
LIVE_WAKE = "gkl"
# gkp=1: keep the post-submit handoff open (no 90 s lease) after the desktop qualifies.
PRESENT_KEEP = "gkp"
# gk-apps=1: ordinary processes may open the A690 for Metal (client slots 1..3).
APP_METAL = "gk-apps"
SWITCHES = (*KERNEL_SWITCHES, "ca-triple-buffer", "ca-free-wakeup", *PARALLEL_SWITCHES, PMAP_SLICE)
# WindowServer pacing read by the signed M5 plugin from kern.bootargs.
CA_PACE = ("ca-triple-buffer", "ca-free-wakeup")
# gk3=1 daily profile. Same table as the kernel's GaokunBootArgs.h; an
# explicit token always wins, so the expanded menu boots identically.
PROFILE_KEY = "gk3"
PROFILE = dict(re.findall(r'GK3_DEFAULT\("([^"]+)", (\d+)\)',
                          (R / "board/gaokun3/native/GaokunProfile.def").read_text()))
# Base menu tokens (not board options) that the profile also supplies.
PROFILE_BASE = ("gaokun-native", "gaokun-log", "exec-log", "gaokun-a690-cold",
                "gaokun-nvme-rw", "gaokun-nvme-smmu", "gkfq")
assert set(PROFILE_BASE) <= set(PROFILE)


def effective(raw):
    """Board options with gk3=1 defaults applied, for validation and gating only."""
    values = options(raw)
    if values.get(PROFILE_KEY) == "1":
        for key, value in PROFILE.items():
            if key not in PROFILE_BASE:
                values.setdefault(key, value)
    return values


def compact(raw):
    """Drop tokens the gk3=1 profile already supplies with the same value."""
    tokens = [t for t in raw.split() if t.partition("=")[0] != PROFILE_KEY]
    kept = [t for t in tokens if PROFILE.get(t.partition("=")[0]) != t.partition("=")[2]]
    return " ".join(kept + [PROFILE_KEY + "=1"])


def expand(raw):
    """Inverse of compact(): write every profile default back as a literal token."""
    values = effective(raw)
    tokens = [t for t in raw.split() if t.partition("=")[0] != PROFILE_KEY]
    keys = {t.partition("=")[0] for t in tokens}
    tokens += [k + "=" + v for k, v in PROFILE.items()
               if k not in PROFILE_BASE and k not in keys and k in values]
    return " ".join(tokens)
MP_SWITCHES = ("gaokun-usb-wc", "gaokun-usb-32bit", "gaokun-usb-gfsr")
MP_CHECK = "gaokun-usb-check"
MP_CB = "gaokun-usb-cb"
MP_S2 = "gaokun-usb-s2"
MP_AUDIT = "gaokun-usb-audit"
MP_POOL = "gaokun-usb-pool"
MP_PROOF = "gaokun-usb-proof"
OSK = "gaokun-osk"
OSK_FIX = "gaokun-osk-fix"
OSK_LOCK = "gaokun-osk-lock"
OSK_LOGIN = "gaokun-osk-login"
# 12 bytes including the leading space, so the 1010-byte desktop keeps FrameTrace.
DISPLAY_IRQ = "gk-fb-irq"
GPU_FENCE = "gaokun-gpu-fence"
GPU_STATS = "gaokun-gpu-stats"
GPU_DCVS = "gaokun-gpu-dcvs"
GPU_CACHE = "gaokun-gpu-cache"
WIFI_PROBE = "gaokun-wifi"
GPU_PREFLIGHT = "gaokun-gpu-preflight"
NM_PROBE = "gaokun-nm"
TOUCH_SPI = "gaokun-touch-spi"
ESP_RW = "gaokun-esp-rw"
TOUCH_GENI = "gaokun-touch-geni"
TOUCH_SYNC = "gaokun-touch-sync"
EC_INFO = "gaokun-ec-info"
TOUCH_FILTER = "gaokun-touch-filter"
TOUCH_12M = "gk-touch-12m"
PEN = "gk-pen"
SE6_PROBE = "gaokun-se6-probe"
DPU_PROBE = "gaokun-dpu-probe"
# Compact alternatives to the 18-byte DPU_PROBE=1 on the 1020-byte #36924 menu.
MDSS_ROUTE = "gk-mdss"
DPU_PAIR = "gk-pair"
LIVE_DCVS = "gk-dcvs"
LIVE_BO = "gk-bo"
FLEX_MODES = ("2", "3", "4", "5")
SCOPED_MODES = ("1", *FLEX_MODES)
SWAP_DISPATCH = "gkq"
LIVE_COH = "gk-coh"
NM_SANDBOX = "gk-nms"
DPU_HZ = "gaokun-dpu-hz"
FLAT_RUNS = "gaokun-flat-runs"
WIFI_PAGING = "gaokun-wifi-paging"
WIFI_TAIL = "gaokun-wifi-tail"
WIFI_IPCR = "gaokun-wifi-ipcr"
WIFI_QMI = "gaokun-wifi-qmi"
WIFI_W5 = "gaokun-wifi-w5"
WIFI_JOIN = "gaokun-join"
WIFI_DP = "w6"
WIFI_UI = "wifi-ui"
WIFI_BURST = "w6-burst"
USBC_PORTS = "gaokun-usbc-ports"
USBC_RESET = "gaokun-usbc-reset"
BT_SURVEY = "gaokun-bt-survey"
USBC_SURVEY = "gaokun-usbc-survey"
FRAME_TRACE = "gaokun-frame-trace"
AUDIO_SURVEY = "gaokun-audio-survey"
CPU8 = "gk8"
CPUFREQ = "gkfq"
WIFI_EARLY = "gw"
# gk-pt=1: diagnostic, make the first framed submission switch the CP to the kernel table (M0).
GK_PT = "gk-pt"
UBWC_SCAN = "gk-ubwc-scan"
DPU_ROTATE = "gk-dpu-rot"
DPU_PCC = "gk-pcc"
HW_CURSOR = "gk-hw-cursor"
VIDEO_FW = "gk-vfw"
VIDEO_VT = "gk-vt"
VIDEO_VP9 = "gk-vp9"
USB_STORE = "gaokun-usb-store"
NVME_SMART = "gaokun-nvme-smart"
NVME_APST = "gk-nvme-apst"
USB_SS_MASK = "gk-ssmask"
GPU_TTBR = "gpu-ttbr"
GPU_IFPC = "gk-ifpc"
GMU_BW = "gk-gmu-bw"
DCVS_VIDEO = "gk-dcvs-video"
LIVE_COVER = "gk-live-cover"
SMART_CHG = "gk-smart-chg"
HID_SENSORS = "gaokun-hid-sensors"
TOUCH_IDLE = "gk-touch-idle"
SLPI_OPT = "gk-slpi"
CDSP_OPT = "gk-cdsp"
CDSP_NOCOH = "gk-npu-nocoh"
IMPORT_UNLOCK = "gk-import-unlock"
PM_OFF = "gk-pm-off"
TOUCH_FHOP = "gk-touch-fhop"
TOUCH_IRQ = "gk-touch-irq"
PAR_PERPROC = "gk-par-perproc"
DISP_REP = "gk-disp-rep"
WIFI_PS = "gk-wifi-ps"
WIFI_CSCAN = "gk-wifi-cscan"
UNCORE_POWER = "gkpw"
FINGERPRINT = "gk-fp"
LLCC = "gk-llcc"
WARM_RATE = "gk-warm-rate"
AUTO_DRR = "gk-drr"
FP_ABI_VERSION = 3
FP_ABI_MARKER = f" abi={FP_ABI_VERSION} ".encode()
EXPERIMENTS = (VIDEO_VP9, VIDEO_VT, VIDEO_FW, USB_STORE, NVME_SMART, NVME_APST, USB_SS_MASK, LIVE_COVER, SMART_CHG, HID_SENSORS, TOUCH_IDLE, SLPI_OPT, PM_OFF, UNCORE_POWER, UBWC_SCAN, DPU_ROTATE, DPU_PCC, HW_CURSOR, GPU_TTBR, GPU_IFPC, WIFI_PS, WIFI_CSCAN, GMU_BW, DCVS_VIDEO, GK_PT, APP_METAL, PRESENT_KEEP, CPU8, WIFI_EARLY, SWAP_DISPATCH, DISPLAY_IRQ, ESP_RW, FLAT_RUNS, GPU_PREFLIGHT, TOUCH_SPI, TOUCH_GENI, TOUCH_SYNC, EC_INFO, TOUCH_FILTER, TOUCH_12M, PEN, SE6_PROBE, DPU_PROBE, DPU_PAIR, MDSS_ROUTE, LIVE_DCVS, LIVE_BO, LIVE_COH, NM_SANDBOX, DPU_HZ, WIFI_PAGING, WIFI_TAIL, WIFI_IPCR, WIFI_QMI, WIFI_W5, WIFI_JOIN, BT_SURVEY, USBC_SURVEY, USBC_PORTS, USBC_RESET, FRAME_TRACE, AUDIO_SURVEY, WIFI_DP, WIFI_UI, WIFI_BURST, NM_PROBE, CA_8BIT, HANDOFF_RETRY, EPSS_RETRY, LIVE_WAKE, TOUCH_FHOP, TOUCH_IRQ, PAR_PERPROC, DISP_REP, IMPORT_UNLOCK, CDSP_OPT, CDSP_NOCOH, FINGERPRINT, LLCC, WARM_RATE, AUTO_DRR)
# D39 #6393. Only the finite D30 value for the late BSD phase is allowed.
# XNU takes picoseconds here. At 24 MHz this gives 0xd0000 ticks.
MASKED_BSD = "ml-timeout-interrupt-masked-b"
D30_MASKED_BSD = f"{MASKED_BSD}=35498667000"


def options(raw):
    values = {}
    for token in raw.split():
        key, _, v = token.partition("=")
        require(
            key not in values
            and (
                (
                    key
                    in (
                        *SWITCHES,
                        *MP_SWITCHES,
                        MP_CHECK,
                        MP_CB,
                        MP_S2,
                        MP_AUDIT,
                        MP_POOL,
                        MP_PROOF,
                        OSK,
                        OSK_FIX,
                        OSK_LOCK,
                        OSK_LOGIN,
                        GPU_FENCE,
                        GPU_STATS,
                        GPU_DCVS,
                        GPU_CACHE,
                        WIFI_PROBE,
                        *EXPERIMENTS,
                    )
                    and key not in (WIFI_JOIN, UNCORE_POWER) and v in ("0", "1")
                )
                or (key == WIFI_JOIN and re.fullmatch(r"j5745[0-9a-f]{24}", v) and int(v[5:],16))
                or token == "gaokun-cover=2"
                or token == "gaokun-osk=2"
                or token == CPU8 + "=2"
                or (key == CPUFREQ and v in ("1", "2"))
                or (key == HANDOFF_RETRY and v in ("2", "3", "4", "5", "6", "7", "8"))
                or token == USB_STORE + "=2"
                or token == DPU_PCC + "=2"
                or token == AUTO_DRR + "=2"
                or token in (LLCC + "=2", LLCC + "=3")
                or token == HW_CURSOR + "=2"
                or (key == USB_SS_MASK and v in ("2", "3"))
                or token == GPU_TTBR + "=2"
                or token == GPU_CACHE + "=2"
                or (key == LIVE_BO and v in FLEX_MODES)
                or token == WIFI_PROBE + "=2"
                or token == WIFI_PROBE + "=3"
                or token in (WIFI_PROBE + "=4", WIFI_PROBE + "=5")
                or token == WIFI_PAGING + "=2"
                or token in (WIFI_TAIL + "=2", WIFI_TAIL + "=3")
                or token in (WIFI_DP + "=2", WIFI_DP + "=3", WIFI_DP + "=4")
                or token == USBC_RESET + "=2"
                or token == SE6_PROBE + "=2"
                or token in (NM_PROBE + "=2", NM_PROBE + "=3", NM_PROBE + "=4", NM_PROBE + "=5", NM_PROBE + "=6")
                or token in (DPU_PAIR + "=2", DPU_PAIR + "=3", DPU_PAIR + "=4", DPU_PAIR + "=5", DPU_PAIR + "=6", DPU_PAIR + "=7", DPU_PAIR + "=8", DPU_PAIR + "=9")
                or token == DPU_HZ + "=120"
                or (key == SMART_CHG and v.isascii() and v.isdigit() and not v.startswith("0") and 50 <= int(v) <= 100)
                # XNU parses leading zeroes as octal. Pass only unambiguous masks.
                or (key == PM_OFF and re.fullmatch(r"(?:0x[0-9a-fA-F]{1,8}|0|[1-9][0-9]?)", v)
                    and int(v, 0) <= 0x3F)
                or (key == UNCORE_POWER and (v == "0" or (re.fullmatch(r"0x[0-9a-fA-F]{1,2}", v) and (int(v, 16) & ~0xf0) == 0)))
                or token == D30_MASKED_BSD
                or token == PROFILE_KEY + "=1"
                or token == PRESENT_KEEP + "=1"
                or token == APP_METAL + "=1"
                or token == GK_PT + "=1"
            ),
            "invalid or duplicate board option " + token,
        )
        values[key] = v
    implied = set()
    if values.get(PROFILE_KEY) == "1":
        for k, pv in PROFILE.items():
            if k not in PROFILE_BASE and k not in values:
                values[k] = pv
                implied.add(k)
    if values.get(WIFI_EARLY) == "0":
        del values[WIFI_EARLY]
    if WIFI_EARLY in values:
        require(release_os.ACTIVE and values.get(WIFI_PROBE) == "5",
                "early Wi-Fi requires the 26C62 ath11k desktop")
    if values.get(CPU8) == "0":
        del values[CPU8]  # regenerate the exact baseline, even at 1023 B
    if CPU8 in values:
        require(release_os.ACTIVE, "CPU8 requires 26C62")
    if values.get(VIDEO_VP9) == "1":
        require(values.get(VIDEO_VT) == "1", "gk-vp9=1 requires gk-vt=1")
    if values.get(VIDEO_VT) == "1":
        require(values.get(VIDEO_FW) == "1", "gk-vt=1 requires gk-vfw=1")
    if values.get(USB_STORE, "0") != "0":
        if USB_SS_MASK in implied:
            implied.remove(USB_SS_MASK)
            values[USB_SS_MASK] = "0"
        require(values.get(USB_SS_MASK, "0") == "0",
                "USB boot must keep the firmware USB path (gk-ssmask=0)")
        if ESP_RW in implied:
            implied.remove(ESP_RW)
            values[ESP_RW] = "0"
        require(release_os.ACTIVE and values.get(ESP_RW) != "1",
                "USB trial boot requires shared 26C62 and a read-only ESP")
    if ESP_RW in values:
        require(release_os.ACTIVE, "p5 writes require shared 26C62 layout")
    if values.get(LIVE_BO) == "5":
        require(values.get(SWAP_DISPATCH) == "1", "parallel imports require the M5 work-loop baseline")
    if SWAP_DISPATCH in values:
        require(values[SWAP_DISPATCH]=="1" and values.get(LIVE_BO) in FLEX_MODES and
                values.get(WIFI_PROBE)=="5", "work-loop dispatch requires flex and the desktop Wi-Fi menu")
    if values.get(LIVE_BO) in FLEX_MODES:
        require(values.get(DPU_PAIR) in ("4", "5", "6", "7", "8", "9"), "flex manifest requires the E2 panel baseline")
    if values.get(DPU_PAIR) in ("4", "5", "6", "7", "8", "9"):
        require(all(values.get(k)=="1" for k in ("gaokun-bl","gaokun-digitizer",TOUCH_SPI,TOUCH_GENI)),
                "panel adoption requires bonded DSI backlight and SPI digitizer")
    if EPSS_RETRY in values or HANDOFF_RETRY in values:
        require(values.get(EPSS_RETRY, "1") == "1" and values.get(DPU_PAIR) == "9" and CA_8BIT not in values
                and (values.get(HANDOFF_RETRY,"1") == "1" or
                     (values.get(HANDOFF_RETRY) in ("2","3","4","5","6","7","8") and values.get(LIVE_WAKE) == "1")),
                "bounded retries require the original half-float M6/M7 desktop")
    if values.get(GPU_TTBR, "0") != "0":
        require(release_os.ACTIVE and values.get(NM_PROBE) == "6" and values.get(GK_PT) != "1",
                "per-process GPU tables require the 26C62 NativeMetal desktop without the table probe")
    if values.get(UBWC_SCAN) == "1":
        require(values.get(DPU_PAIR) == "9" and values.get(HANDOFF_RETRY) in ("7", "8")
                and values.get(LIVE_WAKE) == "1" and values.get(CA_8BIT, "0") == "0",
                "UBWC scanout requires a half-float desktop with live timing and gkh=7 or 8")
    if values.get(DPU_ROTATE) == "1":
        require(values.get(UBWC_SCAN) == "1" and values.get(HANDOFF_RETRY) == "8",
                "DPU rotation requires M9 UBWC scanout")
    if APP_METAL in values:
        require(values.get(NM_PROBE) == "6" and values.get(DPU_PAIR) == "9",
                "app Metal requires the NativeMetal M7/M8 desktop")
    if PRESENT_KEEP in values:
        require(values.get(DPU_PAIR) == "9" and values.get(LIVE_WAKE) == "1" and HANDOFF_RETRY in values,
                "persistent handoff requires the post-submit M7/M8 desktop")
    if LIVE_WAKE in values:
        require(values[LIVE_WAKE] == "1" and values.get(HANDOFF_RETRY) in ("1","2","3","4","5","6","7","8") and values.get(EPSS_RETRY) == "1",
                "live panel wake requires the M6 ordered retry baseline")
    if CA_8BIT in values:
        require(values[CA_8BIT]=="1" and values.get(DPU_PAIR)=="9",
                "8-bit swap requires the bounded Method 22 baseline")
    if values.get(DPU_PAIR) == "9":
        require(values.get(PMAP_SLICE) == "1" and MASKED_BSD not in values,
                "post-submit trial requires bounded removal with standard timeouts")
    if values.get(DPU_PAIR) in ("6", "7", "8", "9"):
        require(values.get(CPU8)=="2", "packed display trial requires the #89106 CPU8 baseline")
    if values.get(DPU_PAIR) in ("5","6","7","8","9"):
        require(values.get(LIVE_BO) == "5" and values.get(SWAP_DISPATCH) == "1",
                "packed display requires the verified BO5 work-loop baseline")
    if values.get(DPU_PAIR) in ("1", "2", "3", "4", "5", "6", "7", "8", "9"):
        require(release_os.ACTIVE and values.get(NM_PROBE)=="6" and
                values.get(DISPLAY_IRQ)==values.get(LIVE_DCVS)=="1" and values.get(LIVE_BO) in SCOPED_MODES and
                not any(values.get(k, "0")!="0" for k in (DPU_HZ, MDSS_ROUTE, LIVE_COH, NM_SANDBOX)),
                "dual GPU outputs require the 26C62 60 Hz mode 6 IRQ baseline")
    if values.get(LIVE_COH) == "1":
        require(release_os.ACTIVE and values.get(NM_PROBE)=="6" and
                values.get(DISPLAY_IRQ)==values.get(LIVE_BO)==values.get(LIVE_DCVS)=="1" and
                values.get(DPU_HZ) != "120",
                "coherence requires the 26C62 60 Hz mode 6 IRQ baseline")
    if values.get(NM_SANDBOX) == "1":
        require(release_os.ACTIVE and values.get(LIVE_COH, "0") == "0",
                "NM sandbox requires 26C62 without gk-coh")
    if values.get(DISPLAY_IRQ) == "1":
        if values.get(DPU_HZ) == "120":
            require(release_os.ACTIVE and values.get(NM_PROBE) == "6" and
                    values.get(LIVE_DCVS) == values.get(LIVE_BO) == "1" and
                    values.get("gaokun-wc-budget", "1") == "1",
                    "120 Hz display wake requires the scoped mode 6 baseline")
        if values.get(NM_PROBE, "0") != "0":
            require(release_os.ACTIVE and values[NM_PROBE] == "6" and
                    values.get(LIVE_DCVS) == "1" and values.get(LIVE_BO) in SCOPED_MODES and
                    values.get("gaokun-wc-budget", "1") == "1",
                    "live display wake requires the scoped mode 6 baseline")
    if values.get(NM_PROBE) in ("4", "5", "6"):
        require(not any(values.get(k)=="1" for k in PARALLEL_SWITCHES),
                "live rotation owns its cache policy")
    if values.get(NM_PROBE) in ("1", "2", "3", "4", "5", "6"):
        disallowed = (GPU_FENCE, GPU_CACHE, GPU_DCVS, GPU_PREFLIGHT, FLAT_RUNS)
        if values[NM_PROBE] != "6" or not (
            release_os.ACTIVE and values.get(DISPLAY_IRQ) == values.get(LIVE_BO) == values.get(LIVE_DCVS) == "1"
        ):
            disallowed = disallowed + (DPU_HZ,)
        require(not any(values.get(k, "0") != "0" for k in disallowed),
                "isolate NM14 from GPU timing and scanout experiments")
    if values.get(LIVE_BO) in SCOPED_MODES:
        require(values.get(LIVE_DCVS) == "1" and GPU_CACHE not in values,
                "scoped imports require mode 6 timing without legacy cache")
    mode = values.get("gaokun-cover")
    # The same M9 bundle supports SYSMEM (7) and GMEM (8). Both use
    # two UBWC scanout buffers. This flag selects the render path only.
    m9 = (release_os.ACTIVE and values.get(PROFILE_KEY) == "1"
          and values.get(DPU_PAIR) == "9" and values.get(HANDOFF_RETRY) in ("7", "8")
          and values.get(LIVE_WAKE) == values.get(PRESENT_KEEP) == "1"
          and values.get(WIFI_PROBE) == "5" and not {GK_PT, APP_METAL}.intersection(values))
    combined = (m9 and mode == "1" and values.get(UBWC_SCAN) == "1"
                and values.get(GPU_TTBR) == "2" and not requires_mp_probe(values)
                and not {MP_PROOF, MP_POOL, MP_AUDIT, MP_CB, MP_CHECK, MP_S2,
                         USBC_PORTS, USBC_RESET, USBC_SURVEY, BT_SURVEY}.intersection(values))
    if LIVE_COVER in values:
        require(combined, "live cover requires the verified M9 UBWC + TTBR2 profile")
    if any(values.get(k) == "1" for k in (MDSS_ROUTE, LIVE_DCVS)):
        require(release_os.ACTIVE and values.get(NM_PROBE) == "6"
                and (mode in (None, "0") or combined)
                and not any(values.get(k, "0") != "0" for k in
                            (GPU_STATS, DPU_PROBE, FRAME_TRACE, MP_CHECK, MP_AUDIT, MP_PROOF)),
                "live display requires isolated mode 6 and a single display survey")
    if values.get(WIFI_PROBE) == "5":
        legacy = {WIFI_PAGING, WIFI_TAIL, WIFI_IPCR, WIFI_QMI, WIFI_W5, WIFI_JOIN,
                  WIFI_DP, WIFI_UI, WIFI_BURST, USBC_RESET, AUDIO_SURVEY}
        require((mode in (None, "0") or combined) and
                not legacy.intersection(values) and not requires_mp_probe(values),
                "ath11k needs its combined service cache and exclusive PCIe4 ownership")
    if WIFI_UI in values or WIFI_BURST in values:
        require(values.get(WIFI_DP)=="4" and values.get(WIFI_TAIL)=="3",
                "wireless menu and burst drain require retained W6 networking")
    if WIFI_PAGING in values or WIFI_TAIL in values:
        require(values.get(WIFI_PROBE) == "4" and mode in (None, "0"),
                "Wi-Fi paging requires W3 and an idle MP host")
    if values.get(WIFI_PAGING) in ("1", "2") and values.get(WIFI_TAIL) in ("1", "2", "3"):
        raise ValueError("select only one W3 paging experiment")
    if values.get(WIFI_TAIL) == "3":
        require(values.get(WIFI_DP) == "4" and values.get(WIFI_W5) == "1",
                "PHDR15 requires targeted W6 system networking")
    if values.get(WIFI_TAIL) == "2":
        require(values.get(WIFI_QMI) == "1", "PHDR14 plus tail requires W4 QMI")
    if values.get(WIFI_IPCR) == "1":
        require(values.get(WIFI_PROBE) == "4" and values.get(WIFI_TAIL) in ("1", "2", "3")
                and values.get(WIFI_PAGING,"0") == "0" and mode in (None,"0"),
                "retained IPCR requires W3 with the audited tail layout")
    if values.get(WIFI_DP) in ("1", "2", "3", "4"):
        require(WIFI_JOIN in values, "HTT requires a targeted STA")
    if WIFI_JOIN in values:
        require(values.get(WIFI_W5)=="1", "STA requires audited W5")
    if values.get(WIFI_W5) == "1":
        require(values.get(WIFI_QMI)=="1" and values.get(WIFI_TAIL) in ("2", "3"),
                "passive CE scan requires W4 PHDR14 and tail")
    if values.get(WIFI_QMI) == "1":
        require(values.get(WIFI_IPCR) == "1", "W4 requires retained IPCR")
    if values.get(USBC_PORTS) == "1":
        require(mode in (None,"0") and values.get(AUDIO_SURVEY)!="1",
                "external ports require idle MP and no audio probe")
    if values.get(USBC_RESET) in ("1","2"):
        require(values.get(USBC_PORTS)=="1" and values.get(WIFI_PROBE) in (None,"0","1"),
                "C0/C1 reset must be isolated from active Wi-Fi")
    if values.get(USBC_SURVEY) == "1" and mode not in (None, "0"):
        raise ValueError("external USB-C survey requires idle MP host")
    if values.get(FRAME_TRACE) == "1":
        require(mode in (None, "0"), "FrameTrace needs an idle MP host")
    if values.get(AUDIO_SURVEY) == "1":
        require(
            values.get(BT_SURVEY) != "1"
            and values.get(USBC_SURVEY) != "1"
            and values.get(WIFI_PROBE) not in ("2", "3", "4", "5")
            and mode in (None, "0")
            and not set(values).intersection((
                MP_CHECK, MP_CB, MP_S2, MP_AUDIT, MP_POOL, MP_PROOF,
                "gaokun-usb-survey", "gaokun-usb-gfsr", "gaokun-usb-wc", "gaokun-usb-32bit",
            )),
            "audio survey needs an isolated, memory-only run",
        )
    if values.get(TOUCH_SPI) == "1":
        require(values.get("gaokun-digitizer") == "1" and values.get(SE6_PROBE) not in ("1", "2"),
                "SPI requires the digitizer and a separate SE6 survey run")
    if values.get(EC_INFO) == "1":
        require(values.get("gaokun-ec") == "1", "EC estimates require the EC battery driver")
    if values.get(SMART_CHG, "0") != "0":
        require(values.get("gaokun-ec") == "1", "EC smart charge requires the EC battery driver")
    if values.get(TOUCH_GENI) == "1":
        require(values.get(TOUCH_SPI) == "1", "GENI FIFO requires SPI touch")
    if values.get(TOUCH_SYNC) == "1":
        require(values.get(TOUCH_GENI) == "1" and values.get(TOUCH_FILTER) != "1",
                "measured Linux filtering requires GENI without a second filter")
    if values.get(TOUCH_FILTER) == "1":
        require(values.get(TOUCH_SPI) == "1",
                "Touch filter requires SPI touch")
    if values.get(GPU_DCVS) == "1":
        require(values.get(GPU_STATS) == "1" and mode in (None, "0"),
                "GPU DCVS requires A1 telemetry and an idle MP host")
    if OSK_LOCK in values:
        require(
            values[OSK_LOCK] == "1" and values.get(OSK) == "1",
            "OSK lock presentation requires the keyboard agent",
        )
    if OSK_LOGIN in values:
        require(values[OSK_LOGIN] == "1" and values.get(OSK_LOCK) == "1",
                "LoginWindow keyboard settings need the lock keyboard")
    if OSK_FIX in values:
        require(
            values[OSK_FIX] == "1"
            and values.get(OSK) == "1"
            and mode in (None, "0")
            and MP_PROOF not in values,
            "OSK repair requires the login-only menu",
        )
    if MP_PROOF in values:
        require(
            mode == "2"
            and values.get(MP_S2) == "1"
            and MP_AUDIT not in values
            and MP_POOL not in values,
            "single-page MP check needs isolated mode, nested checks and no pool audit",
        )
    if MP_POOL in values:
        require(
            values.get(MP_AUDIT) == "1",
            "MP pool inspection requires the isolated domain audit",
        )
    if MP_AUDIT in values:
        require(
            mode == "2" and values.get(MP_S2) == "1",
            "MP domain audit requires isolated mode and nested checks",
        )
    if MP_S2 in values:
        require(values.get(MP_CB) == "1", "Nested MP inspection requires the CB guard")
    if MP_CB in values:
        require(
            values.get(MP_CHECK) == "1", "CBAR inspection requires the MP command guard"
        )
    if MP_CHECK in values:
        require(
            mode in ("1", "2")
            and values.get("gaokun-usb-gfsr") == "1"
            and values.get("gaokun-usb-32bit") != "1"
            and (mode == "2" or values.get("gaokun-usb-wc") == "1"),
            "MP route check needs RO fault access and native-width WC for host mode",
        )
    if set(values).intersection(MP_SWITCHES):
        require(mode in ("1", "2"), "MP options require the internal cover")
        require(
            mode == "1" or not set(values).intersection(MP_SWITCHES[:2]),
            "isolated mode disallows Apple host allocation options",
        )
    return {
        key: values[key]
        for key in (
            PROFILE_KEY,
            *SWITCHES,
            MASKED_BSD,
            *MP_SWITCHES,
            MP_CHECK,
            MP_CB,
            MP_S2,
            MP_AUDIT,
            MP_POOL,
            MP_PROOF,
            OSK,
            OSK_FIX,
            OSK_LOCK,
            OSK_LOGIN,
            GPU_FENCE,
            GPU_STATS,
            GPU_DCVS,
            GPU_CACHE,
            WIFI_PROBE,
            CPUFREQ,
            *EXPERIMENTS,
        )
        if key in values and key not in implied
    }


def validate_mp_update(selected):
    # Keep historical D39 menus reproducible for readback. Never deploy
    # the pre-#7094 host sequence again, even with a menu-only change.
    if selected.get("gaokun-cover") == "1":
        require(
            all(
                selected.get(k) == "1"
                for k in ("gaokun-usb-wc", "gaokun-usb-gfsr", MP_CHECK, MP_CB, MP_S2)
            ),
            "MP host deployment requires WC and the complete nested route check",
        )


def usb_memory_adt(original, node):
    """Add the same loader tables as the Gaokun3 16 GiB daily boot tree.

    DarwinBoot only reserves the image head when the excluded-range
    table is present. XNU must keep the UEFI display carveout reserved
    when it adopts RAM outside that window (GaokunDsiProbe.h).
    """
    chosen = "/device-tree/chosen"
    before = props(original)
    attrs = before[chosen]
    tables = {
        "darwinboot-memory-excluded": bytes(128 * 16),
        "darwinboot-memory-outside": bytes(64 * 16),
        "darwinboot-memory-outside-kept": struct.pack("<QQ", 0xc6200000, 0x02400000),
    }
    if tables.keys() & attrs.keys():
        require(all(attrs.get(k) == v for k, v in tables.items()),
                "inconsistent Gaokun3 loader memory tables")
        return original
    children = [b"" for path in before if path.rpartition("/")[0] == chosen]
    pairs = [(k, v) for k, v in attrs.items() if k != "name"]
    old = node("chosen", pairs, children)
    require(original.count(old) == 1 and len(attrs.get("darwinboot-memory-size", b"")) == 8,
            "unexpected Gaokun3 ADT memory header")
    new = node("chosen", pairs + list(tables.items()), children)
    result = original.replace(old, new, 1)
    expected = {**before, chosen: {**attrs, **tables}}
    require(props(result) == expected, "USB ADT changed unrelated properties")
    return result


# Internal and USB Gaokun3 boots share the same 16 GiB loader memory tables.
full_memory_adt = usb_memory_adt


def flat_panel_default(folder):
    """Follow the validated candidate build even when exporting a saved package."""
    return json.loads((folder / "device.json").read_text())["build"] == release_os.BUILD


def flat_panel_adt(original):
    """Select the 1600-pixel artwork class on Gaokun3 without changing the Mac model."""
    nodes = props(original)
    root = nodes.get("/device-tree", {})
    product = nodes.get("/device-tree/product", {})
    key = "artwork-device-subtype"
    require(b"huawei,gaokun3" in root.get("compatible", b"").split(b"\0")
            and root.get("model") == b"Mac17,11\0", "unexpected flat-panel target")
    # The inherited K114c display class reserves space for a camera in the panel.
    old, new = struct.pack("<I", 1986), struct.pack("<I", 1600)
    require(product.get(key) in (old, new), "unexpected panel artwork class")
    if product[key] == new:
        return original

    header = struct.pack("<32sI", key.encode("ascii"), len(old))
    require(original.count(header + old) == 1, "ambiguous artwork-device-subtype")
    result = original.replace(header + old, header + new, 1)
    product[key] = new
    require(props(result) == nodes, "panel update changed unrelated ADT properties")
    return result


def adt_set_serial(original, serial, *, mlb=None):
    """Inject or update plain ASCII /device-tree/serial-number (and optional
    mlb-serial-number) in a flattened ADT without touching any child node."""
    require(isinstance(serial, str) and re.fullmatch(r"[A-Za-z0-9]{8,20}", serial),
            "serial must be 8-20 ASCII alphanumeric characters")
    if mlb is not None:
        require(isinstance(mlb, str) and re.fullmatch(r"[A-Za-z0-9]{12,24}", mlb),
                "mlb-serial must be 12-24 ASCII alphanumeric characters")
    before = props(original)
    root_path = "/device-tree"
    require(root_path in before, "missing /device-tree root node")
    count, children = struct.unpack_from("<II", original, 0)
    pos = 8
    entries = []
    for _ in range(count):
        raw_name, raw_len = struct.unpack_from("<32sI", original, pos)
        pos += 36
        length = raw_len & 0x7FFFFFFF
        flags = raw_len & 0x80000000
        key = raw_name.rstrip(b"\0").decode()
        value = original[pos : pos + length]
        pos += (length + 3) & ~3
        entries.append((key, flags, value))
    updates = {"serial-number": serial.encode("ascii") + b"\0"}
    if mlb is not None:
        updates["mlb-serial-number"] = mlb.encode("ascii") + b"\0"
    out_entries = []
    seen = set()
    for key, flags, value in entries:
        if key in updates:
            out_entries.append((key, 0, updates[key]))
            seen.add(key)
        else:
            out_entries.append((key, flags, value))
    for key, value in updates.items():
        if key not in seen:
            out_entries.append((key, 0, value))
    header = bytearray(struct.pack("<II", len(out_entries), children))
    for key, flags, value in out_entries:
        name_bytes = key.encode("ascii")
        require(len(name_bytes) < 32, "ADT property name too long")
        header += struct.pack("<32sI", name_bytes, len(value) | flags)
        header += value + bytes(-len(value) % 4)
    result = bytes(header) + original[pos:]
    expected = {**before, root_path: {**before[root_path], **updates}}
    require(props(result) == expected, "serial ADT changed unrelated properties")
    return result


def validate_usb_options(selected, kernel):
    if selected.get(USB_STORE, "0") != "0":
        image = kernel.read_bytes()
        require(b"gaokun-usb-store\0" in image and b"USB-only root" in image,
                "selected image lacks explicit USB root selection")
        require(b"darwinboot-memory-excluded\0" in image and b"darwinboot-memory-outside-kept\0" in image,
                "selected image cannot honor the USB loader memory map")


def validate_fp_options(selected, kernel, *, entry2=False):
    if selected.get(FINGERPRINT) == "1":
        require(entry2, "gk-fp=1 is reserved for the dedicated fp_entry2.py export")
        image = kernel.read_bytes()
        require(all(key in image for key in (b"gk-fp\0", b"gaokun_fp\0", b"GaokunFingerprintUserClient\0", FP_ABI_MARKER)),
                f"selected image lacks the Goodix fingerprint service (abi={FP_ABI_VERSION})")


def validate_video_options(selected, kernel):
    """The firmware domain is shared by the diagnostic and VT builds."""
    auto = selected.get(VIDEO_VT) == "1"
    vp9 = selected.get(VIDEO_VP9) == "1"
    require(not vp9 or auto, "gk-vp9=1 requires gk-vt=1")
    require(not auto or selected.get(VIDEO_FW) == "1", "gk-vt=1 requires gk-vfw=1")
    if selected.get(VIDEO_FW) == "1":
        image = kernel.read_bytes()
        if vp9:
            require(b"gk-vp9\0" in image, "selected image lacks VP9 support")
        if auto:
            require(all(key in image for key in (b"gk-vt\0", b"gaokun_vt_boot\0", b"gaokun_vt_info\0")),
                    "automatic video needs an --iris-vt image with startup support")
        require(all(key in image for key in (b"gk-vfw\0", b"gaokun_video_power\0",
                                             b"gaokun_video_probe\0")),
                "selected image lacks the Iris firmware domain")


def validate_gpu_options(selected, kernel):
    """Validate requested hardware features against the selected kernel."""
    scan = selected.get(UBWC_SCAN) == "1"
    ttbr = selected.get(GPU_TTBR, "0")
    ifpc = selected.get(GPU_IFPC) == "1"
    disp_rep = DISP_REP in selected
    nvme_apst = NVME_APST in selected
    uncore = UNCORE_POWER in selected
    gmu_bw = GMU_BW in selected
    dcvs_video = DCVS_VIDEO in selected
    wifi_ps = WIFI_PS in selected
    wifi_cscan = WIFI_CSCAN in selected
    llcc = LLCC in selected
    hw_cursor = HW_CURSOR in selected
    warm_rate = WARM_RATE in selected
    auto_drr = AUTO_DRR in selected
    if not scan and ttbr == "0" and not ifpc and not disp_rep and not nvme_apst and not uncore and not gmu_bw and not dcvs_video and not wifi_ps and not wifi_cscan and not llcc and not hw_cursor and not warm_rate and not auto_drr:
        return
    image = kernel.read_bytes()
    if scan:
        require(b"gk-ubwc-scan\0" in image and b"uflips=%u uerr=%u" in image,
                "selected image lacks UBWC scanout")
    if selected.get(DPU_ROTATE) == "1":
        require(b"gk-dpu-rot\0" in image and b"drot=%u" in image,
                "selected image lacks inline DPU rotation")
    if ttbr != "0":
        marker = b"GKPT checkCpSwitch=" if ttbr == "2" else b"GKPT mode=1"
        require(b"gpu-ttbr\0" in image and marker in image,
                "selected image lacks the requested GPU page-table mode")
    if ifpc:
        require(b"gk-ifpc\0" in image and b"GMU IFPC active" in image,
                "selected image lacks A690 GMU IFPC support")
    if disp_rep:
        require(b"gk-disp-rep\0" in image and b"GaokunDisplayReport\0" in image,
                "selected image lacks DCP/swap display IOReport support")
    if nvme_apst:
        require(b"gk-nvme-apst\0" in image and b"GaokunNvmeApst\0" in image,
                "selected image lacks NVMe APST support")
    if uncore:
        require(b"gkpw\0" in image and b"RscVoter init rc=%d mask=%x" in image,
                "selected image lacks GaokunRscVoter uncore power support")
    if gmu_bw:
        require(b"gk-gmu-bw\0" in image and b"gaokun_gmu_bw\0" in image,
                "selected image lacks A690 GMU BW-table support")
    if dcvs_video:
        require(b"gk-dcvs-video\0" in image and b"vcalm=%u" in image,
                "selected image lacks video-playback GPU DCVS UI-redraw immunity")
    if wifi_ps:
        require(b"gk-wifi-ps\0" in image and b"GaokunWifiPs\0" in image,
                "selected image lacks Wi-Fi WMI STA BMPS support")
    if wifi_cscan:
        require(b"gk-wifi-cscan\0" in image and b"gaokun_wifi_scan\0" in image,
                "selected image lacks Wi-Fi connected-scan suppression support")
    if llcc:
        require(b"gk-llcc\0" in image and b"gaokun_llcc\0" in image,
                "selected image lacks SC8280XP LLCC/GBIF activation support")
    if hw_cursor:
        require(b"gk-hw-cursor\0" in image and b"GaokunDpuCursor\0" in image,
                "selected image lacks DPU hardware cursor overlay support")
        if selected.get(HW_CURSOR) == "2":
            require(b"mode=diag" in image and b"VBIF ok=%u" in image,
                    "selected image lacks DPU hardware cursor read-only diagnostic mode")
    if warm_rate:
        require(b"gk-warm-rate\0" in image and b"warm=%u" in image,
                "selected image lacks warm 60->120 Hz upshift support")
    if auto_drr:
        require(b"gk-drr\0" in image and b"GaokunAutoDrr\0" in image,
                "selected image lacks conservative 120<->60 Hz Auto-DRR support")


def requires_mp_probe(selected):
    return selected.get("gaokun-cover") == "2" or bool(
        set(selected).intersection(MP_SWITCHES)
    )


def menu(release=STABLE, *, single=False, flags=""):
    require(not flags or release in UNIFIED, "runtime options require unified kernel")
    require(release in RELEASES, "unknown release")
    text = (B / "D30-Screen.toml").read_bytes()
    require(hashlib.sha256(text).hexdigest() == HASH[MENU], "invalid D30 menu")
    old = tomllib.loads(text.decode())
    skip = {
        "gpu-addon",
        "gaokun-power",
        "gaokun-rtc",
        "offline-hid-input",
        "gaokun-buttons",
        MASKED_BSD,
        "gaokun-hud",
        "gaokun-touch",
        "touch-hid",
        "touch-rot",
        "touch-pointer",
        "gaokun-a690",
        "gaokun-panic-wait",
    }
    args = [
        a for a in old["entry"][0]["args"].split() if a.partition("=")[0] not in skip
    ]
    args.extend(["gaokun-native=1", "gaokun-cpu-metal=1", "gaokun-timer-check=1"])
    if release.startswith(("D32", "D33", "D34", "D35", "D36", "D37", "D38", "D39")):
        args.append("gaokun-a690-cold=1")
    if release.startswith(("D33", "D34", "D35", "D36", "D37", "D38", "D39")):
        args[args.index("gaokun3-cpufreq=0")] = "gaokun3-cpufreq=1"
        args.append("gaokun-touch=1")
        if release == "D33.1":
            args[args.index("offline-legacy-unit-scale=2")] = (
                "offline-legacy-unit-scale=1"
            )
    if release.startswith(("D34", "D35", "D36", "D37", "D38", "D39")):
        args = [
            a
            for a in args
            if a.partition("=")[0] not in ("gaokun-cpu-metal", "cpu-metal-jit")
        ]
        args.append("gpu-addon=1")
        if release.startswith(("D34.", "D35", "D36", "D37", "D38", "D39")):
            require("vsync-fixed=1" in args, "unrecognized display timing")
            args[args.index("vsync=120")] = "vsync=60"
            args.extend(["fb-half=2", "gaokun-present-fence=1"])
        if release in SURVEY_RELEASES:
            args.append("gaokun-usb-survey=1")
        if release in UNIFIED:
            board = {"legacy-hw-color": "1", "gaokun-wc-budget": "1"}
            selected = effective(flags)
            require(release == STABLE or not set(EXPERIMENTS).intersection(selected),
                    "experiment requires mainline D39")
            require(GPU_FENCE not in selected or release == STABLE, "A2a requires mainline D39")
            require(GPU_STATS not in selected or release == STABLE, "A1 requires mainline D39")
            require(GPU_DCVS not in selected or release == STABLE, "DCVS requires mainline D39")
            require(GPU_CACHE not in selected or release == STABLE, "A2b requires mainline D39")
            require(WIFI_PROBE not in selected or release == STABLE, "Wi-Fi W1 requires mainline D39")
            require(
                OSK not in selected or release == STABLE, "OSK requires mainline D39"
            )
            if requires_mp_probe(selected):
                require(release == "D39", "MP probe requires D39")
                require(
                    MASKED_BSD not in selected and selected.get(PMAP_SLICE) != "1",
                    "MP comparisons use baseline XNU checks",
                )
            if PMAP_SLICE in selected:
                require(
                    release == "D39", "pmap slicing requires a compatible D39 kernel"
                )
            if MASKED_BSD in selected:
                require(
                    release == "D39"
                    and D30_MASKED_BSD in old["entry"][0]["args"].split(),
                    "late interrupt timeout requires D39 and the pinned D30 value",
                )
            require(
                release != "D37" or not set(selected).intersection(PARALLEL_SWITCHES),
                "parallel work requires D38",
            )
            if selected.get(DPU_HZ) == "120":
                args[args.index("vsync=60")] = "vsync=120"
                if selected.get(WIFI_PROBE) == "5" and "gaokun-usb-survey=1" in args:
                    # gaokun-wifi=5 sets externalOnly=true in GaokunSession, never calling gaokun_usb_start().
                    args.remove("gaokun-usb-survey=1")
            if selected.get(WIFI_PROBE) == "5":
                board["exec-stand-in"] = "/Library/Gaokun3/unixnu-absentd"
            if selected.get(SWAP_DISPATCH) == "1" and "gaokun-usb-survey=1" in args:
                # Wi-Fi 5 already excludes the internal controller survey.
                args.remove("gaokun-usb-survey=1")
            if any(selected.get(k) == "1" for k in CA_PACE):
                # 1024-byte boot line. gaokun-wifi=5 never starts the USB
                # survey, and the timer check is a boot-time diagnostic.
                require(selected.get(WIFI_PROBE) == "5" and selected.get(DPU_PAIR) in ("4", "5", "6", "7", "8", "9"),
                        "CA pacing requires the E2 Wi-Fi baseline")
                for spare in ("gaokun-usb-survey=1", "gaokun-timer-check=1"):
                    if spare in args:
                        args.remove(spare)
            if CPU8 in selected or "gk8=0" not in flags.split():
                # 8-core (MPIDR 0x100 via GaokunCpu8 holding pen) is the default on unified kernels;
                # pass gk8=0 explicitly to fall back to 7-core compatibility mode.
                if "gaokun3-cpufreq=1" in args:
                    args[args.index("gaokun3-cpufreq=1")] = "gkfq=1"
                if selected.get(CPU8, "2") == "2":
                    if "cpus=7" in args:
                        args[args.index("cpus=7")] = "cpus=8"
                    if CPU8 not in selected:
                        board[CPU8] = "2"
            if CPUFREQ in selected:
                args = [a for a in args if a.partition("=")[0] not in ("gaokun3-cpufreq", CPUFREQ)]
            if selected.get(PMAP_SLICE) == "1" and selected.get(DPU_PAIR) in ("8", "9"):
                # #94238 has one byte left including NUL. Only this release's
                # retireSwap reader accepts the compact alias for the same flag.
                require(selected.get(CPU8) == "2" and MASKED_BSD not in selected,
                        "bounded removal requires the normal eight-core timeout")
                args[args.index("offline-legacy-cpu-present=1")] = "gkcp=1"
            if any(k in selected for k in (CA_8BIT, HANDOFF_RETRY, EPSS_RETRY, LIVE_WAKE)):
                args[args.index("gaokun-present-fence=1")] = "gkpf=1"
            board.update(options(flags))
            if selected.get(PROFILE_KEY) == "1":
                # The kernel supplies these through GaokunProfile.def.
                for key in PROFILE_BASE:
                    token = key + "=" + PROFILE[key]
                    if token in args:
                        args.remove(token)
                    if board.get(key) == PROFILE[key]:
                        del board[key]
            if selected.get(NM_PROBE) == "6" and selected.get(DISPLAY_IRQ) == "1":
                # GaokunDesktop defaults adaptive to 1. Omit only that default
                # on the IRQ trial so irq-off reproduces #39614 byte for byte.
                del board["gaokun-wc-budget"]
            args.extend(f"{k}={v}" for k, v in board.items())
            if selected.get(USB_STORE, "0") != "0":
                require("gaokun-nvme=9" in args and
                        ("gaokun-nvme-rw=1" in args or selected.get(PROFILE_KEY) == "1"),
                        "USB trial boot requires the shared storage provider")
        if release == "D34.5":
            args.append("ca-triple-buffer=1")
        if release == "D34.4":
            args.append("gaokun-display-irq=1")
    require(
        len(" ".join(args)) < 1024
        and len({a.partition("=")[0] for a in args}) == len(args),
        "args",
    )
    new = (
        text
        + f'''
[[entry]]
id = "{ENTRY}"
title = "macOS 27.3 - {release} Native / Log"
type = "xnu"
path = "Payloads/kernel-d31.macho"
args = "{" ".join(args)}"
'''.encode()
    )
    cfg = tomllib.loads(new.decode())
    require(
        cfg["boot"]["default"] == old["entry"][0]["id"]
        and len(cfg["entry"]) == 2
        and cfg["entry"].pop()["id"] == ENTRY
        and cfg == old,
        "D30 changed",
    )
    if single or release.startswith(
        ("D32", "D33", "D34", "D35", "D36", "D37", "D38", "D39")
    ):
        if release.startswith("D33"):
            new = new.replace(b"Native / Log", b"Touch / EPSS / A690")
        if release.startswith(("D34", "D35", "D36", "D37", "D38", "D39")):
            new = new.replace(b"Native / Log", b"A690 Metal / Touch")
        if release.startswith("D32"):
            new = new.replace(b"Native / Log", b"A690 Cold / Log")
        if release in SURVEY_RELEASES:
            new = new.replace(
                b"A690 Metal / Touch",
                b"Gaokun3" if release in UNIFIED else b"USB Survey",
            )
        before = new.split(b"[[entry]]", 1)[0].replace(
            b'default = "macos-27-nvme"', f'default = "{ENTRY}"'.encode()
        )
        new = before + b"[[entry]]" + new.rsplit(b"[[entry]]", 1)[1]
        one = tomllib.loads(new.decode())
        require(
            len(one["entry"]) == 1
            and one["entry"][0]["id"] == one["boot"]["default"] == ENTRY,
            "single entry",
        )
    return new


def adt(path, desktop=False, *, build=release_os.BETA, legacy=False):
    sys.path.insert(0, str(U / "scripts"))
    from unixnu.devicetree import generate
    from unixnu.profiles import merge

    profile = tomllib.loads((U / "profiles/os" / ("macos-27.3-" + build) / "profile.toml").read_text())
    board = adt_board(build, legacy=legacy)
    chosen = "/device-tree/chosen"
    if path is not None:
        old = props(path.read_bytes().replace(release_os.BASE_UUID, release_os.SYSTEM) if build == release_os.BUILD else path.read_bytes())
        expect_board_soc(old, board)
        identity = hex(int.from_bytes(old[chosen]["unique-chip-id"], "little"))
    else:
        old = None
        identity = "0x1"
    dt = generate(
        C / "gaokun3.dtb",
        merge(profile, board),
        unique_chip_id=identity,
        trust=True,
        addon=desktop,
        root_policies=True,
    )
    new = props(dt)
    require(len(new[chosen]["random-seed"]) == 256, "seed size")
    if old is not None:
        node = old[chosen + "/memory-map"]
        require(node.get("GpuAddon") == bytes(16), "invalid D30 GPU payload slot")
        if not desktop:
            del node["GpuAddon"]
        node["RootPolicies"] = bytes(16)
        old[chosen]["random-seed"] = new[chosen]["random-seed"]
        require(new == old, "board drift")
    else:
        # Fresh generation already merged board.toml's product-soc-name into the DT.
        # expect_board_soc() is for injecting it into an existing, older D30 dump.
        name = board["adt"]["product"]["string"].get("product-soc-name")
        if name is not None:
            require(new["/device-tree/product"].get("product-soc-name")
                    == name.encode("ascii") + b"\0", "generated board SoC name")
    return dt


def abi(folder):
    report = json.loads((folder / "device.json").read_text())
    binary = folder / "kernel.macho"
    require(
        report["sha256"] == folder.name == digest(binary)
        and report["missing"] == report["prelink_stubs"] == 0
        and report["build"] in (release_os.BETA, release_os.BUILD)
        and report["page_bytes"] == 16384,
        "candidate mismatch",
    )
    nm = read(LLVM / "llvm-nm", "--defined-only", binary)
    exports = {}
    for addr, kind, name in re.findall(
        r"^([a-f0-9]+) ([AST]) (\S+)$", nm, re.MULTILINE
    ):
        if (
            "IOBlockStorageDevice" in name
            or "IOAccelerator" in name
            or "IOGPUDeviceUserClient" in name
            or "IOHIDDevice" in name
            or "IOHIDEventService" in name
            or "IOHIDEvent" in name
            or "AppleUSBXHCI" in name
            or "IOUSBHost" in name
        ):
            exports.setdefault((name, kind), set()).add(int(addr, 16))
    defs = re.findall(
        r"^\.set (\S+), 0x([0-9a-f]+)$",
        (folder / "StorageAddresses.S").read_text(),
        re.MULTILINE,
    )
    touch = "_gaokun_touch_start" in nm
    unified = "_gaokun_cover_supply" in nm
    count = 118 if touch else 46
    if unified:
        from cover_abi import BUFFER_OVERRIDE, DEVICE_OVERRIDE, DMA_OVERRIDE, MMIO32

        # A typed override replaces one opaque Apple import. Keep both
        # previous layouts verifiable for installed and rollback images.
        # Async cover USB pipe layout (PR #4+) adds 3 PIPE_IMPORTS (7 vs 4).
        async_pipe = int(
            "__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjP19IOUSBHostCompletionj.original"
            in dict(defs)
        )
        # Activity Monitor / SafeEjectGPU conformance adds 3 IOGPUDeviceUserClient base symbols.
        iogpu_uc = int("__ZN21IOGPUDeviceUserClient10gMetaClassE" in dict(defs))
        has_hub_device = DEVICE_OVERRIDE in nm
        hub_device_defs = sorted(n for n, _ in defs if "15IOUSBHostDevice" in n)
        if has_hub_device:
            require(
                len(hub_device_defs) == len(set(hub_device_defs)) == 187
                and hashlib.sha256("\n".join(hub_device_defs).encode()).hexdigest()
                == "9c1e2cc4719144ceabd2beb14cc56ac8d835658f911240b2b850852bf825e518"
                and "__ZTV15GaokunHubDevice" in nm,
                "hub device ABI list",
            )
        else:
            require(not hub_device_defs, "unexpected hub device ABI")
        has_hid_sensors = "_gaokun_hid_sensors_start" in nm
        has_slpi_als = "_gaokun_slpi_als_poll_start" in nm
        hid_sensor_defs = sorted(
            n for n, _ in defs if "17IOHIDEventService" in n or "10IOHIDEvent" in n
        )
        if has_hid_sensors and has_slpi_als:
            require(
                len(hid_sensor_defs) == len(set(hid_sensor_defs)) == 61
                and hashlib.sha256("\n".join(hid_sensor_defs).encode()).hexdigest()
                == "57bed192c0d0544cf1ca8d6b39c57fc12d139b43f4b7b4e851dd46eea2c5c921"
                and "__ZTV15GaokunHidSensor" in nm
                and "__ZTV18GaokunHidSensorBus" in nm
                and "__ZTV16GaokunSlpiAlsHid" in nm
                and "__ZTV16GaokunSlpiAlsNub" in nm,
                "HID event service + SLPI ALS ABI list",
            )
        elif has_hid_sensors:
            require(
                len(hid_sensor_defs) == len(set(hid_sensor_defs)) == 60
                and hashlib.sha256("\n".join(hid_sensor_defs).encode()).hexdigest()
                == "49054b556cdb8fef71580a49145e5ec6a2c67ba79b7860e9b297db5b029af9d1"
                and "__ZTV15GaokunHidSensor" in nm
                and "__ZTV18GaokunHidSensorBus" in nm,
                "HID event service ABI list",
            )
        else:
            require(not hid_sensor_defs, "unexpected HID event service ABI")
        count = (
            307
            + 3 * async_pipe
            + 3 * iogpu_uc
            - int(BUFFER_OVERRIDE in nm)
            - int(DMA_OVERRIDE in nm)
            - int(has_hub_device)
            + (len(hub_device_defs) if has_hub_device else 0)
            + (len(hid_sensor_defs) if has_hid_sensors else 0)
            - sum(
                "__ZN15GaokunCoverHost" + method[0] in nm for method in MMIO32.values()
            )
        )
    require(
        len(defs) == len(dict(defs)) == count,
        "native ABI list",
    )
    if unified:
        from cover_abi import PIPE_IMPORTS, verify_final

        table = {n.removesuffix(".original"): int(a, 16) for n, a in defs}
        require(PIPE_IMPORTS <= table.keys(), "missing USB pipe ABI")
        verify_final(
            binary.read_bytes(),
            nm,
            {n: a for n, a in table.items() if "12AppleUSBXHCI" in n},
        )
    if touch:
        for symbol in (
            "_gaokun_frame_timing",
            "_gaokun_perf_start",
            "__ZTV11GaokunTouch",
        ):
            require(symbol in nm, "missing " + symbol)
    for name, address in defs:
        orig = name.removesuffix(".original")
        if unified and "12AppleUSBXHCI" in orig:
            require(
                exports.get((name, "A")) == {int(address, 16)},
                "wrong USB alias " + name,
            )
            continue
        original = exports.get((orig, "T" if name != orig else "S"), set())
        require(
            original == {int(address, 16)} == exports.get((name, "A")),
            "wrong final ABI " + name,
        )
    for symbol in (
        "_gaokun_preempt_sample",
        "_gaokun_log_tick",
        "_gaokun_log_panic",
        "_gaokun_session_start",
        "_gaokun_nvme_probe",
        "_native_legacy_swap_accepted_count",
        "_gk_scaled_frames",
        "startColdProvider",
        "gpuPasCall",
    ):
        require(symbol in nm, "no " + symbol)
    contents = binary.read_bytes()
    matches = {
        STARTS[m]
        for m in re.findall(rb"Gaokun3 D[0-9.]+ macOS 27[.]3 " + report["build"].encode(), contents)
        if m in STARTS
    }
    require(len(matches) == 1, "ambiguous or unrecognized physical kernel")
    release = matches.pop()
    require(unified == (release in UNIFIED), "mainline identity mismatch")
    if unified:
        for symbol in (
            "_gaokun_cover_start",
            "_gaokun_backlight_probe",
            "_gaokun_ec_battery_probe",
            "_gaokun_buttons_probe",
            "_gaokun_rtc_stats",
            "_gaokun_usb_checkpoint",
            "__ZTV14GaokunBoardHid",
            "__ZTV15GaokunCoverHost",
        ):
            require(symbol in nm, "unlinked hardware module " + symbol)
        if release == STABLE:
            require(
                "_gaokun_cover_input_stats" in nm
                and b"PAD seen=" in contents
                and b"scope=mp" in contents
                and b"gaokun-mp-events" in contents
                and b"spurious=%u fallback=%u unhandled=%u" in contents
                and "_wn8030_pointer_report_at" in nm,
                "incomplete macOS cover input",
            )
            for symbol in (
                "_native_legacy_swapstat",
                "_native_legacy_formats",
                "_native_legacy_rej_reason",
                "_gk_display_submit",
                "_gkScanout",
                "_gaokun_wallpaper_denied",
                "_gaokun_wallpaper_exit",
            ):
                require(symbol in nm, "missing display diagnostic " + symbol)
            # Historical D39 installs stay verifiable for preflight/rollback.
            # The new bridge markers are mandatory only for the current local
            # candidate (and for an install of that same payload).
            candidate = OUT / "candidate"
            if candidate.exists() and folder.name == candidate.read_text().strip():
                for symbol in (
                    "_gaokun_display_sample",
                    "_gaokun_display_watch_ready",
                    "_gaokun_display_arm_gate",
                    "_gaokun_display_gate_released",
                    "_gaokun_frame_trace_enable",
                    "_gaokun_frame_trace_submit",
                    "_gaokun_frame_trace_fence",
                    "_gaokun_frame_trace_copy",
                    "_gaokun_frame_trace_sample",
                ):
                    require(symbol in nm, "missing display diagnostic " + symbol)
                require(
                    DISPLAY_IRQ.encode() + b"\0" in contents and b"panelArms=" in contents
                    and b"hardware display wake unavailable" not in contents,
                    "incomplete D39 display IRQ path",
                )
                require(
                    FRAME_TRACE.encode() + b"\0" in contents
                    and b"FT0 on=1 acc=%u complete=%u partial=%u evict=%u" in contents
                    and b"FT2 unavailable complete=0" in contents
                    and b"FT1 rej=%u,%u wrap=%u skip=%u eP=%u ord=%u" in contents
                    and b"FT2 p50=%u p95=%u p99=%u max=%u" in contents
                    and b"gaokun_frame_trace_submit" in contents,
                    "missing FrameTrace bridge",
                )
                # -O2 folds constant append() literals into immediate stores,
                # so require linked row buffers and policy tokens; the host
                # test asserts the exact rendered A0 text.
                require(
                    AUDIO_SURVEY.encode() + b"\0" in contents
                    and b"\x00unstarted\x00" in contents
                    and b"\x00usbc\x00" in contents
                    and b"\x00survey\x00conflict\x00" in contents
                    and "audioRows" in nm,
                    "missing audio survey admission row",
                )
                require(
                    b"gaokun-wifi-qmi\x00" in contents
                    and b"gaokun-wifi-scan\x00" in contents
                    and "gRefusalRow" in nm
                    and "gBridgeRefused" in nm,
                    "missing W4/W5 refusal gate",
                )
        if release in ("D38", "D39"):
            require(
                "_gaokun_parallel_run" in nm
                and b"PAR mask=" in contents
                and b"MEM calls=" in contents,
                "missing work pool",
            )
            for key in PARALLEL_SWITCHES:
                require(key.encode() + b"\0" in contents, "missing work switch " + key)
        for key in KERNEL_SWITCHES:
            require(key.encode() + b"\0" in contents, "missing board switch " + key)
        require(
            b"survey end released=%u" in contents and b"FENCE waits=" in contents,
            "mainline telemetry",
        )
    if release.startswith(("D32", "D33", "D34", "D35", "D36", "D37", "D38", "D39")):
        for symbol in (
            "_gaokun_mount_summary",
            "_gaokun_wait_boot_media",
            "_gaokun_gpu_launch",
            "armcpu_gaokun_gpu_reserve",
            "_gaokun_gpu_log",
            "startHardware",
            "voteRsc",
            "ArmSmmu4KAttachStreams",
            "A690GmuColdStart",
            "startCp",
        ):
            require(symbol in nm, "missing cold start dependency " + symbol)
        require(
            b"gaokun-a690-cold" in contents
            and b"submitted=%u completed=%u init=" in contents,
            "no physical reporting",
        )
        if release.startswith(("D33", "D34", "D35", "D36", "D37", "D38", "D39")):
            require(
                touch
                and b"gaokun3-cpufreq" in contents
                and b"gaokun-touch" in contents,
                "missing input or EPSS",
            )
    elif release == "D31.1":
        for symbol in ("_gaokun_mount_summary", "_gaokun_wait_boot_media"):
            require(symbol in nm, "missing boot volume dependency " + symbol)
    if release == "D34.4":
        require(
            "_gaokun_display_sample" in nm
            and b"gaokun-display-irq" in contents
            and b"panelArms=" in contents
            and b"hardware display wake unavailable" not in contents,
            "incomplete display IRQ path",
        )
    if release in SURVEY_RELEASES:
        require(
            "_gaokun_usb_start" in nm
            and b"GK3USB " in contents
            and b"portsc=%x" in contents,
            "USB survey not linked",
        )
        require(
            unified
            or ("_gaokun_cover_start" not in nm and "GaokunCoverHost" not in nm),
            "survey has an active host",
        )
    if release in ORDERED_RELEASES:
        require(
            "_gaokun_wait_for_cpu_online" in nm
            and b"GK3SMP: cpu=%u online" in contents,
            "ordered startup not linked",
        )
    if release == VARIANTS["usb-report"]:
        require(
            "_gaokun_usb_checkpoint" in nm
            and b"survey end released=%u" in contents
            and b"WC budget sharedMiB=" not in contents,
            "D36.3 must only add buffered USB reporting to D36.1",
        )
    if release in UNIFIED or release == VARIANTS["usb-budget"]:
        require(
            b"WC budget sharedMiB=" in contents and b"poolPeak=" in contents,
            "shared VA budget or pool telemetry missing",
        )
    if release.startswith("D35") or release in UNIFIED:
        require(
            b"DigitizerCollectionDispatch" in contents
            and b"GK3Touch: bus=" in contents
            and b"displayUUID" in contents,
            "missing digitizer bridge",
        )
        spi_stack = release == "D35.1" or (release == STABLE and TOUCH_SPI.encode()+b"\0" in contents)
        require(("_gk_hx_decode" in nm) == spi_stack, "wrong SPI transport")
        if spi_stack:
            require(
                "_himax_probe" in nm and "_hx_track_contacts" in nm,
                "SPI stack incomplete",
            )
    if release == "D34.3" or release in VARIANTS.values() or release in UNIFIED:
        for marker in (
            b"GK3SMP: controller attached",
            b"GK3SMP: scheduler ready",
            b"GK3Power: installed=",
            b"notify-complete",
        ):
            require(
                marker in contents, "missing platform checkpoint " + marker.decode()
            )
        for symbol in ("_gaokun_power_install", "_gaokun_log_transition"):
            require(symbol in nm, "missing platform hook " + symbol)
    if (
        release in ("D34.2", "D34.3")
        or release in VARIANTS.values()
        or release in UNIFIED
    ):
        require(
            b"ASID readback CB0=%u CB1=%u" in contents
            and b"ASID mismatch lease=" in contents,
            "missing board ASID checks",
        )
    if release.startswith(("D34.", "D35", "D36", "D37", "D38", "D39")):
        for symbol in (
            "_gaokun_await_flush",
            "_gaokun_flush_epoch",
            "_gk_present",
            "_gaokun_desktop_live",
        ):
            require(symbol in nm, "missing D34.1 dependency " + symbol)
        require(
            b"gaokun-present-fence" in contents and b"fb-half" in contents,
            "display flags absent",
        )
    if release.startswith(("D34", "D35", "D36", "D37", "D38", "D39")):
        for symbol in (
            "_native_adreno_accelerator_allocate",
            "_native_adreno_publish",
            "_gaokun_gpu_sample",
            "NativeAdrenoVm9installCp",
            "AGXDeviceUserClient",
        ):
            require(symbol in nm, "missing hardware desktop interface " + symbol)
        require(
            "_gaokun_cpu_metal_probe" not in nm
            and b"NativeAdrenoMetalDevice" in contents
            and b"cpu-metal-jit" not in contents
            # The base UniXNU XNU has the NativeSandboxGrantProcess property
            # reader. The physical driver neither sets it nor issues a grant.
            and b"NativeSandboxGrant\x00" not in contents,
            "wrong GPU provider or policy",
        )
    else:
        require("_gaokun_cpu_metal_probe" in nm, "missing original software provider")
    root = (folder / "System.vroot").read_bytes()
    require(
        struct.unpack_from("<8sQQQ", root) == (b"VROOTB01", 1, 3, len(root))
        and hashlib.sha256(root).digest() in contents,
        "unbound root policy",
    )
    print(
        "Verified",
        len(defs),
        "linked native imports, root policy and physical symbols",
    )
    return release


def service_trust(folder, selected):
    """Pick the signed superset for the agents enabled by this menu."""
    wifi = selected.get(WIFI_PROBE) == "5"
    if not wifi and selected.get(OSK) != "1":
        return folder / "Desktop.trustcache"
    # Wifi.trustcache always extends the keyboard cache, even when the
    # OSK agent is disabled. Verify both layers independently of autostart.
    kernel = folder / "kernel.macho"
    osk.validate_cache(folder, kernel.read_bytes())
    if wifi:
        from wifi import services
        services.validate(folder, kernel)
        return folder / services.TRUST
    return folder / osk.TRUST


def package(*, installed=False, reference=None):
    os.umask(0o077)
    name = (
        reference
        or (OUT / ("installed" if installed else "candidate")).read_text().strip()
    )
    require(re.fullmatch("[a-f0-9]{64}", name), "invalid build ID")
    folder = OUT / name
    from paths import optional_d30_backup
    release = abi(folder)
    original = optional_d30_backup()
    if original is not None:
        for path, h in HASH.items():
            require(digest(original / path) == h, "invalid backup " + path)
    desktop = release.startswith(("D34", "D35", "D36", "D37", "D38", "D39"))
    targets = TARGETS + ([D31 + ".gpuaddon"] if desktop else [])
    report = json.loads((folder / "device.json").read_text())
    build = report["build"]
    # Revalidate an old slot against its original contract, even during rollback.
    legacy = "product_soc_name" not in report["board_adt"]
    expected_soc = adt_board(build, legacy=legacy)["adt"]["product"]["string"].get("product-soc-name")
    require(report["board_adt"].get("product_soc_name") == expected_soc, "incorrect board SoC name")
    if build == release_os.BUILD:
        base = folder / "Release.trustcache"
    else:
        require(original is not None, "D30-Screen backup required for legacy beta builds")
        base = original / (KERNEL + ".trustcache")
    orig_adt = (original / (KERNEL + ".adt")) if original is not None else None
    trust = folder / "Desktop.trustcache" if desktop else base
    if desktop:
        addon = folder / "Desktop.gpuaddon"
        if b"ATH end=" in (folder / "kernel.macho").read_bytes():
            from wifi import services
            services.validate(folder, folder / "kernel.macho")
        desktop_addon.validate(addon, trust, base)
        if (folder / osk.TRUST).exists() or osk.MARKER in (
            folder / "kernel.macho"
        ).read_bytes():
            osk.validate_cache(
                folder, (folder / "kernel.macho").read_bytes(), installed=installed
            )
        require(
            bytes.fromhex(digest(addon)) in (folder / "kernel.macho").read_bytes(),
            "unbound GPU addon",
        )
    dest = OUT / "packages" / name
    dest.parent.mkdir(exist_ok=True)
    if not dest.exists():
        require(not installed, "installed package is missing")
        with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
            tree = Path(tmp) / "entry"
            (tree / D31).parent.mkdir(parents=True)
            shutil.copyfile(folder / "kernel.macho", tree / D31)
            shutil.copyfile(folder / "System.vroot", tree / (D31 + ".vroot"))
            shutil.copyfile(trust, tree / (D31 + ".trustcache"))
            if desktop:
                shutil.copyfile(addon, tree / (D31 + ".gpuaddon"))
            (tree / (D31 + ".adt")).write_bytes(
                adt(orig_adt, desktop, build=build, legacy=legacy)
            )
            (tree / MENU).write_bytes(menu(release))
            hashes = {path: digest(tree / path) for path in targets}
            (tree / "sha256.json").write_text(json.dumps(hashes, indent=2) + "\n")
            tree.rename(dest)
    manifest = json.loads((dest / "sha256.json").read_text())
    require(
        manifest == {p: digest(dest / p) for p in targets}
        and manifest[D31] == name
        and manifest[D31 + ".trustcache"] == digest(trust)
        and (not desktop or manifest[D31 + ".gpuaddon"] == digest(addon))
        and manifest[D31 + ".vroot"] == digest(folder / "System.vroot")
        and (dest / MENU).read_bytes() == menu(release),
        "package drift",
    )
    expected = props(adt(orig_adt, desktop, build=build, legacy=legacy))
    got = props((dest / (D31 + ".adt")).read_bytes())
    for d in (expected, got):
        require(len(d["/device-tree/chosen"].pop("random-seed")) == 256, "random seed")
    require(expected == got, "changed ADT")
    print("Validated", release, "package", dest)
    return dest, manifest


if __name__ == "__main__":
    package()
