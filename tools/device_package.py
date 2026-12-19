"""Build the native single-entry test package, verifying the historical D30 reference."""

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
from rebuild import OS, C, U, Z, props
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
    "gaokun-cover",
)
# This option is read from kern.bootargs by the signed WindowServer plugin.
# It is not a kernel feature and must not be looked up in the XNU image.
PARALLEL_SWITCHES = ("gaokun-parallel-present", "gaokun-parallel-cache")
PMAP_SLICE = "gaokun-pmap-slice"
SWITCHES = (*KERNEL_SWITCHES, "ca-triple-buffer", *PARALLEL_SWITCHES, PMAP_SLICE)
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
GPU_FENCE = "gaokun-gpu-fence"
GPU_STATS = "gaokun-gpu-stats"
GPU_DCVS = "gaokun-gpu-dcvs"
GPU_CACHE = "gaokun-gpu-cache"
WIFI_PROBE = "gaokun-wifi"
GPU_PREFLIGHT = "gaokun-gpu-preflight"
TOUCH_SPI = "gaokun-touch-spi"
SE6_PROBE = "gaokun-se6-probe"
EXPERIMENTS = (GPU_PREFLIGHT, TOUCH_SPI, SE6_PROBE)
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
                        GPU_FENCE,
                        GPU_STATS,
                        GPU_DCVS,
                        GPU_CACHE,
                        WIFI_PROBE,
                        *EXPERIMENTS,
                    )
                    and v in ("0", "1")
                )
                or token == "gaokun-cover=2"
                or token == "gaokun-osk=2"
                or token == GPU_CACHE + "=2"
                or token == WIFI_PROBE + "=2"
                or token == D30_MASKED_BSD
            ),
            "invalid or duplicate board option " + token,
        )
        values[key] = v
    mode = values.get("gaokun-cover")
    if values.get(TOUCH_SPI) == "1":
        require(values.get("gaokun-digitizer") == "1" and values.get(SE6_PROBE) != "1",
                "GPIO SPI requires the digitizer and a separate SE6 survey run")
    if values.get(GPU_DCVS) == "1":
        require(values.get(GPU_STATS) == "1" and mode in (None, "0"),
                "GPU DCVS requires A1 telemetry and an idle MP host")
    if OSK_LOCK in values:
        require(
            values[OSK_LOCK] == "1" and values.get(OSK) == "1",
            "OSK lock presentation requires the keyboard agent",
        )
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
            GPU_FENCE,
            GPU_STATS,
            GPU_DCVS,
            GPU_CACHE,
            WIFI_PROBE,
            *EXPERIMENTS,
        )
        if key in values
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
            selected = options(flags)
            require(release == STABLE or not set(EXPERIMENTS).intersection(selected),
                    "GPU preflight and SPI options require mainline D39")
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
            board.update(selected)
            args.extend(f"{k}={v}" for k, v in board.items())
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


def adt(path, desktop=False):
    sys.path.insert(0, str(U / "scripts"))
    from unixnu.devicetree import generate
    from unixnu.profiles import merge

    old = props(path.read_bytes())
    chosen = "/device-tree/chosen"
    identity = int.from_bytes(old[chosen]["unique-chip-id"], "little")
    dt = generate(
        C / "gaokun3.dtb",
        merge(OS, tomllib.loads((Z / "board.toml").read_text())),
        unique_chip_id=hex(identity),
        trust=True,
        addon=desktop,
        root_policies=True,
    )
    new = props(dt)
    node = old[chosen + "/memory-map"]
    require(node.get("GpuAddon") == bytes(16), "invalid D30 GPU payload slot")
    if not desktop:
        del node["GpuAddon"]
    node["RootPolicies"] = bytes(16)
    require(len(new[chosen]["random-seed"]) == 256, "seed size")
    old[chosen]["random-seed"] = new[chosen]["random-seed"]
    require(new == old, "board drift")
    return dt


def abi(folder):
    report = json.loads((folder / "device.json").read_text())
    binary = folder / "kernel.macho"
    require(
        report["sha256"] == folder.name == digest(binary)
        and report["missing"] == report["prelink_stubs"] == 0
        and report["build"] == "26C5035r"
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
            or "IOHIDDevice" in name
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
        from cover_abi import BUFFER_OVERRIDE, DMA_OVERRIDE, MMIO32

        # A typed override replaces one opaque Apple import. Keep both
        # previous layouts verifiable for installed and rollback images.
        count = (
            307
            - int(BUFFER_OVERRIDE in nm)
            - int(DMA_OVERRIDE in nm)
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
        for m in re.findall(rb"Gaokun3 D[0-9.]+ macOS 27[.]3 26C5035r", contents)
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


def package(*, installed=False, reference=None):
    os.umask(0o077)
    name = (
        reference
        or (OUT / ("installed" if installed else "candidate")).read_text().strip()
    )
    require(re.fullmatch("[a-f0-9]{64}", name), "invalid build ID")
    folder = OUT / name
    release = abi(folder)
    original = max((R / ".local/backups").glob("D30-Screen-*"))
    for path, h in HASH.items():
        require(digest(original / path) == h, "invalid backup " + path)
    desktop = release.startswith(("D34", "D35", "D36", "D37", "D38", "D39"))
    targets = TARGETS + ([D31 + ".gpuaddon"] if desktop else [])
    base = original / (KERNEL + ".trustcache")
    trust = folder / "Desktop.trustcache" if desktop else base
    if desktop:
        addon = folder / "Desktop.gpuaddon"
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
                adt(original / (KERNEL + ".adt"), desktop)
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
    expected = props(adt(original / (KERNEL + ".adt"), desktop))
    got = props((dest / (D31 + ".adt")).read_bytes())
    for d in (expected, got):
        require(len(d["/device-tree/chosen"].pop("random-seed")) == 256, "random seed")
    require(expected == got, "changed ADT")
    print("Validated", release, "package", dest)
    return dest, manifest


if __name__ == "__main__":
    package()
