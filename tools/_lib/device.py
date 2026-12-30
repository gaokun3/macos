"""Build the physical D31 tree. No guest disks, test devices, installation or reboot."""

from paths import kernel_src_pins
import argparse
import json
import os
import shutil
import tempfile
import tomllib
from pathlib import Path

import desktop_addon
import desktop_gpu
import native_volumes
import osk
from wifi import port, services
import rebuild
from d30 import R, digest, require
from device_abi import bindings, make_transport
from native_releases import ORDERED_SMP, USB_SURVEYS, VARIANTS
from stack import M, X, ensure_source, read, run

BOARD = R / "board/gaokun3"
OUT = X / "native"
STAGE = X / "gaokun3-device"
SOURCE = BOARD / "native"
LLVM = Path("/opt/homebrew/opt/llvm/bin")


def compile_readiness(tree, out, cc, includes):
    """Type-check the independent candidates without adding them to the link."""
    board = json.loads((R / "board/a690-live.json").read_text())
    opps = board["soc@0/gpu@3d00000"]["opp"]
    faults = board["soc@0/iommu@3da0000"]["interrupts"][7::3]
    _, start, _, length = board["soc@0/clock-controller@3d90000"]["reg"]
    checks = [
        '#include "GaokunGmuAcd.h"',
        '#include "GaokunPresentPin.h"',
        '#include "Himax/GaokunHimaxFilter.h"',
        '#include "GaokunWifiMhi.h"',
        '#include "GaokunWifiSmmu.h"',
        '#include "GaokunWifiProbe.h"',
        'using namespace gaokun::acd;',
        'namespace m = gaokun::wifi::mhi;',
        'namespace w = GaokunWifi::Smmu;',
        'static_assert(w::kWifiIova == m::kWifiIovaBase);',
        'static_assert(w::kWifiIova + 4096ULL*w::kMaxBuffers == m::kWifiIovaLimit);',
        'static_assert(GaokunWifi::kMhiBhiOff == m::kRegBhiOffset);',
        'static_assert(GaokunWifi::kBhiStatus == m::kBhiStatus);',
        'static_assert(gaokun::himax::kPanelSizeX == 2560 && gaokun::himax::kPanelSizeY == 1600);',
        'static_assert(gaokun::pin::kMaxWriters == 8);',
        f'static_assert(kSc8280xpOppCount == {len(opps)});',
        f'static_assert(sizeof(kGpuSmmuContextFaultSpis)/sizeof(uint32_t) == {len(faults)});',
    ]
    for i, (hz, corner, peak, acd) in enumerate(opps):
        entry = f'kSc8280xpOpps[{i}]'
        checks.append(f'static_assert({entry}.level == {i+1} && {entry}.freqKHz*1000U == {hz}U'
                      f' && {entry}.corner == {corner}U && {entry}.peakBwKBps == {peak}U'
                      f' && {entry}.acdLevel == {acd}U);')
    for i, irq in enumerate(faults):
        checks.append(f'static_assert(kGpuSmmuContextFaultSpis[{i}] == {irq}U);')
    # Never infer permission to read beyond the recorded GPUCC resource.
    checks.append(f'static_assert(kGpuCcAcdRegPhys >= {start+length}ULL, "re-audit ACD resource");')
    source = out / "GaokunReadiness.cpp"
    source.write_text("\n".join(checks) + "\n")
    cc(tree, source, out / "GaokunReadiness.o", [*includes, f"-I{R}/gpu/native"])


def modules(tree, out, cc):
    """Build all physical components using the current XNU compilation database."""
    kind = os.environ.get("GK3_BUILD_KIND", "stable")
    digitizer = kind in ("stable", "digitizer", "spi")
    usb = kind in USB_SURVEYS
    includes = [
        f"-DGK3_SHARED_APFS={int(rebuild.release.ACTIVE)}",
        f"-DGK3_USB={int(usb)}",
        f"-DGK3_USB_REPORT={int(kind in ('stable', 'usb-report'))}",
        f"-DGK3_MAIN={int(kind == 'stable')}",
        f"-DGK3_USB_HOST={int(kind == 'stable')}",
        f'-DGK3_OS_BUILD="{rebuild.BUILD}"',
        f'-DGK3_RELEASE="{VARIANTS[kind]}"',
        f"-DGK3_NATIVE_TOUCH={int(digitizer)}",
        f"-DGK3_SPI={int(kind in ('spi','stable'))}",
        f"-DGK3_DISPLAY_IRQ={int(kind in ('display-irq', 'stable'))}",
        f"-I{SOURCE}/Himax",
        f"-I{SOURCE}",
        f"-I{R}/gpu/native",
        f"-I{out}",
        f"-I{OUT}",
        f"-I{tree}/build/storage-abi/include",
        f"-I{X}/kits/ArmSmmu4K",
        f"-I{M}",
        "-mgeneral-regs-only",
        "-Wframe-larger-than=4096",
    ]

    def compile_obj(src, late=False):
        obj = out / (src.stem + ".o")
        cc(tree, src, obj, includes)
        if not late:
            return obj
        result = out / (src.stem + ".late.o")
        run(
            LLVM / "llvm-objcopy",
            "--remove-section=__DATA,__mod_init_func",
            "--globalize-symbol=__GLOBAL__sub_I_" + src.name,
            obj,
            result,
        )
        return result

    root = out / "NvmeRootBinding.cpp"
    path = X / "src/UniXNU-sheng/package/SourceRootBinding.cpp"
    root.write_text(
        path.read_text().replace(
            "native_ufs_block_authenticates", "gk_block_authenticates"
        )
    )
    shutil.copyfile(X / "src/UniXNU-sheng/package/BootPower.h", out / "BootPower.h")
    extra = []
    if os.environ.get("GK3_BT_TTY") == "1":
        require(kind == "stable", "WCN6855 requires the D39 desktop build")
        qbt = SOURCE / "qbt"
        includes.extend(["-DGK3_BT_TTY=1", f"-I{qbt}/include"])
        for unit in ("qbt_core", "gk_runtime", "qbt_tty"):
            source = qbt / "src" / (unit + ".c")
            obj = out / (unit + ".o")
            cc(tree, source, obj, [*includes, "-DBSD_KERNEL_PRIVATE", "-Wno-sign-compare"])
            extra.append(obj)

    cover_links = {}
    board_hid = None
    hid_sensors = None
    slpi_als = None
    if kind == "stable":
        extra.extend(port.objects(tree, out, cc, includes))
        # FrameTrace bridge: only the unified stable kernel has GK3_MAIN and
        # receives the GPU/GOP observation hooks.  Default-off boot-arg.
        extra.append(compile_obj(SOURCE / "GaokunFrameTraceBridge.cpp"))
        import board_drivers
        import cover_abi

        board_drivers.prepare(out)
        import iris
        from platform_a690 import QCOM
        includes.append(f"-I{QCOM}")
        extra.append(compile_obj(iris.clocks(out)))
        iris.sheng_memory(out)
        # VT headers include IrisQueues.h even on the very first build.
        transport = iris.common(out)
        enable_vt = os.environ.get("GK3_IRIS_VT") == "1"
        if enable_vt:
            includes.append("-DGK3_IRIS_VT=1")
        extra.append(compile_obj(iris.gen1(out)))
        import iris_decode
        extra.extend(compile_obj(src) for src in iris_decode.stage(out))
        iris_decode.probes(out)
        extra.append(compile_obj(SOURCE / "GaokunVideoPackets.c"))
        if enable_vt:
            import iris_vt
            avc = os.environ.get("GK3_IRIS_AVC") == "1"
            vt = iris_vt.stage(out, avc=avc)
            includes.extend([f"-I{vt}", f"-I{SOURCE}/iris", "-DQCOM_IRIS_HEAP_TABLES=1"])
            if avc or os.environ.get("GK3_IRIS_ARP_TRIAL")=="1":
                import iris_arp
                import iris_encode
                iris_arp.stage(vt)
                if avc:
                    includes.extend(["-DGK3_IRIS_AVC=1", "-DQCOM_IRIS_ENABLE_ENCODER=1"])
                extra.extend(compile_obj(src) for src in iris_encode.picture(vt/"iris-avc",live=avc))
                extra.append(compile_obj(iris_arp.stage_bank(vt)))
                if not avc:
                    includes.append("-DGK3_IRIS_ARP_TRIAL=1")
                extra.append(compile_obj(SOURCE/"iris/GaokunVideoArp.cpp"))
            for unit in (vt/"IrisSessionBase.c", SOURCE/"iris/GaokunIrisSession.cpp",
                         SOURCE/"iris/GaokunIrisRuntime.cpp", vt/"IrisMedia.cpp", vt/"VtHost.cpp"):
                extra.append(compile_obj(unit))
            extra.append(compile_obj(vt/"VtParavirt.cpp",True))
        # Share ArmSmmu4KLive. Use original stream handling for apps_smmu
        # and keep the A690-specific SID policy confined to the GPU.
        extra.append(compile_obj(SOURCE / "IrisStreams.c"))
        extra.extend(compile_obj(path) for path in transport)
        compile_readiness(tree, out, cc, includes)
        # W2 must type-check against this kernel, without publishing a
        # streaming DMA endpoint or supplying a second owner of the CMDQ.
        wifi_test = R / "tests/wifi_w2_compile.cpp"
        if wifi_test.is_file():
            cc(tree, wifi_test, out / "wifi_w2_compile.o", includes)
            w2_symbols = read(LLVM / "llvm-nm", "-C", "--defined-only", out / "wifi_w2_compile.o")
            for operation in ("attachWifi", "detachWifi"):
                require("GaokunWifi::Smmu::" + operation + "<" in w2_symbols,
                        "W2 kernel contract did not instantiate " + operation)
        spec = cover_abi.header(out)
        extra.extend(
            [
                compile_obj(out / "GaokunBacklight.cpp", True),
                compile_obj(SOURCE / "GaokunBacklightSysctl.c"),
                compile_obj(out / "GaokunEcBattery.cpp", True),
                compile_obj(SOURCE / "GaokunAppleSmc.cpp", True),
                compile_obj(SOURCE / "GaokunTelemetrySysctl.c"),
                compile_obj(SOURCE / "GaokunPmPolicy.cpp"),
                compile_obj(SOURCE / "GaokunDpuPcc.cpp"),
                compile_obj(SOURCE / "GaokunThermal.cpp", True),
                compile_obj(SOURCE / "GaokunDisplayReport.cpp", True),
                compile_obj(out / "GaokunButtons.cpp"),
                compile_obj(out / "GaokunRtc.cpp"),
                compile_obj(SOURCE / "GaokunCoverPhy.cpp"),
                compile_obj(SOURCE / "GaokunMpCheck.cpp"),
                compile_obj(SOURCE / "GaokunParallel.cpp"),
                compile_obj(SOURCE / "GaokunWifiProbe.cpp"),
                compile_obj(SOURCE / "GaokunVideo.cpp"),
                compile_obj(SOURCE / "GaokunVideoDma.cpp"),
                compile_obj(SOURCE / "GaokunVideoBoot.cpp"),
            ]
        )
        import adsp as adsp_build
        adsp_srcs, adsp_incs = adsp_build.sources(out)
        for adsp_src in adsp_srcs:
            adsp_obj = out / (adsp_src.stem + ".o")
            cc(tree, adsp_src, adsp_obj, [*includes, *adsp_incs])
            extra.append(adsp_obj)
        extra.append(compile_obj(SOURCE / "GaokunIpcc.cpp"))
        audio_service = adsp_build.output_service(out)
        adsp_driver_obj = out / "GaokunAdsp.o"
        cc(tree, SOURCE / "GaokunAdsp.cpp", adsp_driver_obj, [*includes, *adsp_incs])
        extra.append(adsp_driver_obj)
        slpi_driver_obj = out / "GaokunSlpi.o"
        cc(tree, SOURCE / "GaokunSlpi.cpp", slpi_driver_obj, [*includes, *adsp_incs])
        extra.append(slpi_driver_obj)
        import cdsp as cdsp_build
        extra.extend(cdsp_build.objects(tree, out, cc, includes, adsp_incs, SOURCE))
        extra.append(compile_obj(audio_service,True))
        board_hid = compile_obj(SOURCE / "GaokunBoardHid.cpp", True)
        hid_sensors = compile_obj(SOURCE / "GaokunHidSensors.cpp", True)
        slpi_als = compile_obj(SOURCE / "GaokunSlpiAls.cpp", True)
        extra.extend([hid_sensors, slpi_als])
        probe = (out / "GaokunWifiProbe.o").read_bytes()
        # W2 (gaokun-wifi=2) permits strictly reversible temporary ATU0 programming;
        # require the restore path whenever ATU0 verification is compiled in.
        require((b"atu-verify" not in probe) or (b"atu-restore" in probe),
                "W2 ATU0 probe missing mandatory restore path")
        sdk_hdrs = (
            read("xcrun", "--sdk", "macosx", "--show-sdk-path")
            + "/System/Library/Frameworks/Kernel.framework/Versions/A/Headers"
        )
        cover_obj = out / "GaokunCover.o"
        cc(tree, SOURCE / "GaokunCover.cpp", cover_obj, [*includes, "-isystem", sdk_hdrs])
        host = out / "GaokunCover.late.o"
        run(
            LLVM / "llvm-objcopy",
            "--remove-section=__DATA,__mod_init_func",
            "--globalize-symbol=__GLOBAL__sub_I_GaokunCover.cpp",
            cover_obj,
            host,
        )
        extra.extend([board_hid, host])
        cover_links = cover_abi.verify(spec, out / "GaokunCover.o")
    if usb:
        extra.append(compile_obj(SOURCE / "GaokunUsb.cpp"))
    if digitizer:
        import native_touch

        native_touch.digitizer(out)
        if kind in ("spi", "stable"):
            sources = native_touch.himax(out) + [
                SOURCE / "Himax/HimaxFrame.c",
                SOURCE / "Himax/GaokunSpi.cpp",
            ]
            extra.extend(compile_obj(src) for src in sources)
    driver = compile_obj(SOURCE / "GaokunNvme.cpp", True)
    metal = desktop_gpu.accelerator(tree)
    make_transport(out)
    touch = compile_obj(SOURCE / "GaokunTouch.cpp", True)
    gpu_client = out / "libGaokunA690Platform.a" if kind == "stable" else None
    bindings(
        out,
        driver,
        metal,
        hid=touch,
        board_hid=board_hid,
        cover=cover_links,
        gpu_client=gpu_client,
        hid_sensors=hid_sensors,
        slpi_als=slpi_als,
    )
    return [
        driver,
        metal,
        *extra,
        touch,
        compile_obj(SOURCE / "GaokunPerf.cpp"),
        out / "StorageABI.o",
        out / "StorageAddresses.o",
        compile_obj(SOURCE / "GaokunPolicy.cpp"),
        compile_obj(root),
        *[
            compile_obj(SOURCE / (name + ".cpp"))
            for name in (
                "GaokunData",
                "GaokunPower",
                "GaokunBootMedia",
                "GaokunSession",
                "GaokunIsaEmu",
            )
        ],
    ]


def xnu_base_patches(*, assertions=False):
    patches = ["user-va47.patch", "fast-timebase-traps.patch"]
    if not assertions:
        patches.append("dev-no-assertions.patch")
    patches.extend(
        (
            "edge-scheduler.patch",
            "batched-refmod-tlbi.patch",
            "precise-user-kernel-time.patch",
            "rt-cluster-spill.patch",
            "daemon-ecore-pinning.patch",
            "fg-pcore-guard.patch",
            "thermal-stp-backoff.patch",
            "cpu-recount-usage.patch",
            "vm-bind-group-unbind.patch",
            "desktop-metal.patch",
            "05-macos-lockdown-mode-state-public.patch",
            "native-isa.patch",
            "sleh-irq-null-guard.patch",
            "necp-signing-identifier.patch",
            "native-journal.patch",
            "platform-transition.patch",
            "platform-serial-string.patch",
            "pm-active-event-sources.patch",
            "gaokun3-16g-fullmem.patch",
            "boot-media.patch",
            "scanout.patch",
        )
    )
    return tuple(patches)


def configure(*, assertions=False):
    # The resident transport is a module option, not a board profile.
    # Keep the mixed-profile check strict and restore the caller's setting.
    bt_tty = os.environ.pop("GK3_BT_TTY", None)
    try:
        _configure_board(assertions=assertions)
    finally:
        if bt_tty is not None:
            os.environ["GK3_BT_TTY"] = bt_tty


def _configure_board(*, assertions=False):
    require(
        not any(k.startswith("GK3_") and v == "1" for k, v in os.environ.items()),
        "mixed build profile",
    )
    pins = kernel_src_pins()
    for name in [
        "UniXNU/UniXNU",
        "UniXNU/AdrenoMetal",
        "DevEslam1/UniXNU-pipa-macos27",
    ]:
        ensure_source(name, pins[name])
    shutil.copytree(
        BOARD, STAGE, dirs_exist_ok=True, ignore=shutil.ignore_patterns(".cache")
    )
    if rebuild.release.ACTIVE:
        rebuild.release.profile()
        board = STAGE / "board.toml"
        board.write_text(board.read_text().replace(rebuild.release.BETA, rebuild.BUILD))
    cfg = STAGE / "configs/gaokun3_macos_defconfig"
    cfg.write_text(
        cfg.read_text().replace(
            "CONFIG_XNU_NATIVE_RAM_BLOCK=n", "CONFIG_XNU_NATIVE_RAM_BLOCK=y"
        )
    )
    patches = STAGE / "patches/xnu"
    public = "05-macos-lockdown-mode-state-public.patch"
    shutil.copyfile(
        X / "src/UniXNU-pipa-macos27/patches/xnu-12377" / public, patches / public
    )
    with (patches / "series").open("a") as f:
        if rebuild.release.ACTIVE:
            name = "opd2404-launch-constraint-26c62.patch"
            (patches / name).write_text(rebuild.release.source("patches/xnu/" + name) + "\n")
            f.write(name + "\n")
        for name in xnu_base_patches(assertions=assertions):
            f.write(name + "\n")
        if os.environ.get("GK3_BUILD_KIND") in ORDERED_SMP:
            f.write("ordered-online.patch\n")
        if os.environ.get("GK3_BUILD_KIND") == "stable":
            # Ship the same CPU admission policy that the host tests compile.
            # Add the includes to the isolated XNU tree, never the source pin.
            extra = patches / "cpu8.patch"
            with extra.open("a") as output:
                for leaf in ("GaokunCpu8.h", "GaokunCpu8.inc"):
                    lines = (SOURCE / leaf).read_text().splitlines()
                    path = "osfmk/arm64/" + leaf
                    output.write(f"diff --git a/{path} b/{path}\nnew file mode 100644\n"
                                 f"--- /dev/null\n+++ b/{path}\n@@ -0,0 +1,{len(lines)} @@\n")
                    output.writelines("+" + line + "\n" for line in lines)
            f.write("cpu8.patch\n")
            f.write("pmap-slice.patch\n")
            f.write("login-osk.patch\nwifi-service.patch\nwifi-association-event.patch\n")
        if rebuild.release.ACTIVE:
            f.write("shared-apfs-firmlinks.patch\nshared-apfs-bootshim.patch\n")
            # The Darwin 26 libsystem_kernel stub stores x0/x1 back into
            # fildes even after a successful copyout (UniXNU f7ea553).
            f.write("upstream-darwin26-pipe2-retval.patch\n")
    rebuild.Z = STAGE
    rebuild.OS = tomllib.loads(
        (rebuild.U / "profiles/os" / rebuild.BASE / "profile.toml").read_text()
    )
    root = rebuild.OS["root"]
    os.environ.update(
        GK3_DEVICE="1",
        GK3_CPU_METAL="0",
        XNU_SOURCE_STORAGE="1",
        XNU_OWNER_ROOT_AUDIT="1",
        XNU_OWNER_ROOT_TRUST="1",
        XNU_OWNER_BOOT_MANIFEST="1",
        XNU_OWNER_CACHE_MOUNT="1",
        XNU_OWNER_CACHE_STARTUP="1",
        XNU_OWNER_DATA_MOUNT="1",
        XNU_OWNER_UNION_SYSTEMOS="1",
        XNU_OWNER_ROOT_VOLUME_UUID=root["os_volume_uuid"],
        XNU_OWNER_CACHE_VOLUME_UUID=root["systemos_volume_uuid"],
        XNU_OWNER_APP_VOLUME_UUID=root["app_volume_uuid"],
        XNU_OWNER_DATA_VOLUME_UUID=native_volumes.data_uuid(),
    )


def build(kind="stable", *, iris_vt=False, iris_arp_check=False, iris_avc=False, system_keychain=False, assertions=False):
    bt_tty = os.environ.get("GK3_BT_TTY") == "1"
    require(not bt_tty or kind == "stable", "WCN6855 requires the D39 desktop build")
    require(not system_keychain or (kind == "stable" and rebuild.BUILD == "26C62"),
            "system Keychain development requires stable 26C62")
    os.environ.pop("GK3_SYSTEM_KEYCHAIN", None)
    require(not iris_vt or kind=="stable", "the optional decoder host requires the full board")
    os.environ["GK3_BUILD_KIND"] = kind
    # Construct the clean board before forwarding explicit feature switches.
    os.environ.pop("GK3_IRIS_VT", None)
    os.environ.pop("GK3_IRIS_ARP_TRIAL", None)
    os.environ.pop("GK3_IRIS_AVC", None)
    require(not iris_avc or (iris_vt and not iris_arp_check),"AVC requires VT without diagnostics")
    require(not iris_arp_check or iris_vt,"ARP trial requires VT")
    os.umask(0o077)
    configure(assertions=assertions)
    if system_keychain:
        os.environ["GK3_SYSTEM_KEYCHAIN"] = "1"
    if iris_vt:
        os.environ["GK3_IRIS_VT"] = "1"
        if iris_avc: os.environ["GK3_IRIS_AVC"]="1"
        if iris_arp_check: os.environ["GK3_IRIS_ARP_TRIAL"]="1"
    rebuild.configure()
    native_volumes.build()
    desktop_addon.stage(OUT)
    if kind == "stable":
        osk.build_cache(OUT)
        services.stage(OUT)
    baseline = OUT / "previous"
    active = rebuild.KERNEL.parent
    require(not baseline.exists(), "previous build in progress")
    ref = digest(rebuild.KERNEL) if rebuild.KERNEL.exists() else None
    if active.exists():
        active.rename(baseline)
    try:
        rebuild.kernel(prepared=True, assertions=assertions)
        report = rebuild.inspect_kernel(assertions=assertions)
        syms = read(LLVM / "llvm-nm", "-C", "--defined-only", rebuild.KERNEL)
        if system_keychain:
            for hook in ("_native_aks_call_detail", "_native_aks_per_user_not_found",
                         "_native_aks_soft_screen_lock"):
                require(any(line.endswith(" " + hook) for line in syms.splitlines()),
                        "missing AKS board hook " + hook)
        if kind == "stable":
            import cdsp as cdsp_build
            cdsp_build.verify_symbols(syms)
            for prefix in ("_Iris", "_ArmSmmu4K"):
                for op in ("CheckFaultedStreams", "AttachStreams", "ObserveStreams", "FaultStreams"):
                    require(prefix+op in syms, f"missing separate SMMU implementation {prefix}{op}")
        for name in (
            "_gaokun_ath_report", "_nw_wifi_start", "_sheng_wifi_net_start",
            "_gaokun_wifi_w1_probe",
            "_gaokun_wifi_w1_rows",
            "_gaokun_wifi_smmu_selftest",
            "_gaokun_wifi_smmu_attach_raw",
            "_gaokun_wifi_smmu_status",
        ):
            require((name in syms) == (kind == "stable"), "unexpected Wi-Fi linkage " + name)
        require(("_qcom_iris_encoder_" in syms)==iris_avc, "unexpected Iris encoder linkage")
        for op in ("_qcom_iris_encoder_start_input", "_qcom_iris_encoder_drain",
                   "_gaokun_avc_info_read", "_gk_avc_acquire", "_gk_avc_release"):
            require((op in syms)==iris_avc, "mismatched AVC linkage " + op)
        require(("_gaokun_avc_fixture" in syms)==iris_arp_check, "unexpected synthetic frame interface")
        for name in ("_gaokun_vt_info_read", "_gaokun_vt_boot_start", "_vt_paravirt_attach", "_gk_iris_reply"):
            require((name in syms)==iris_vt, "mismatched opt-in Iris host " + name)
        for op in ("attachWifi", "detachWifi"):
            require(("GaokunWifi::Smmu::" + op in syms) == (kind == "stable"),
                    "unexpected W2 SMMU linkage " + op)
        for name in (
            "gaokun_isa_emu_sleh",
            "gaokun_log_putc",
            "gaokun_log_panic",
            "gaokun_log_transition",
            "gaokun_power_install",
            "gaokun_session_start",
            "gaokun_nvme_probe",
            "gaokun::startProvider(",
            "gaokun::startHardware(",
            "gaokun::startColdProvider(",
            "gaokun_preempt_sample",
            "gaokun_gpu_launch",
            "gaokun_touch_start",
            "gaokun_perf_start",
            "gaokun_frame_timing",
            "armcpu_gaokun_gpu_reserve",
            "gaokun_gpu_log",
            "gaokun_wait_boot_media",
            "gaokun_mount_summary",
            "gaokun_data_provider",
            "gk_image_hashes",
            "native_adreno_accelerator_allocate",
            "native_adreno_publish",
            "AGXAccelerator",
            "NativeAdrenoVm::installCp",
            "NativeAdrenoUserClient::open",
            "gaokun_gpu_sample",
            "gaokun_clock_interface_probe",
        ):
            require(name in syms, "missing " + name)
        for name in (
            "gaokun_cpu_metal_probe",
            "gaokun_irq_sample",
            "gaokun_relay_state",
            "exerciseProvider(",
            "gaokun_test_nvme",
        ):
            require(name not in syms, "guest-only component " + name)
        dest = OUT / report["sha256"]
        if not dest.exists():
            active.rename(dest)
        require(digest(dest / "kernel.macho") == report["sha256"], "bad candidate")
        for n in (
            "System.vroot",
            "roots.json",
            "Desktop.gpuaddon",
            "Desktop.trustcache",
        ):
            shutil.copyfile(OUT / n, dest / n)
        if rebuild.release.ACTIVE:
            shutil.copyfile(OUT / "Release.trustcache", dest / "Release.trustcache")
            shutil.copyfile(rebuild.release.ROOT / "layout.json", dest / "layout.json")
        if kind == "stable":
            for n in (osk.EXE, osk.PLIST, osk.TRUST, *services.FILES):
                if (dest / n).exists():
                    require(digest(dest / n) == digest(OUT / n), "OSK artifact drift")
                else:
                    shutil.copyfile(OUT / n, dest / n)
            services.validate(dest, dest / "kernel.macho")
        shutil.copyfile(
            rebuild.S / "tree/build/gaokun3/StorageAddresses.S",
            dest / "StorageAddresses.S",
        )
        print("Native kernel", dest)
    finally:
        if active.exists():
            with tempfile.TemporaryDirectory(dir=OUT) as temp:
                active.rename(Path(temp) / "unused")
        if baseline.exists():
            baseline.rename(active)
    require(ref is None or digest(rebuild.KERNEL) == ref, "old kernel changed")
    report["previous_sha256"] = ref
    # Exact p9 geometry accepted by the linked GaokunNvmeGpt.h driver.
    report["data_sectors"] = [rebuild.release.SECTORS] if rebuild.release.ACTIVE else [67108864, 223094784]
    (dest / "device.json").write_text(json.dumps(report, indent=2) + "\n")
    # Verify the exact new fileset before promotion. A failed ABI or
    # packaging check must leave the last good candidate selectable.
    from device_package import package

    root, _ = package(reference=dest.name)
    release = tomllib.loads((root / "EFI/UniXNU/unixnu.toml").read_text())["entry"][0][
        "title"
    ]
    require(" - " + VARIANTS[kind] + " " in release, "build variant mismatch")
    _promote_candidate(kind, dest.name, bt_tty=bt_tty,
                       system_keychain=system_keychain, assertions=assertions)
    if bt_tty or system_keychain or assertions:
        print("Development package", root)


def _promote_candidate(kind, build_id, *, bt_tty=False, system_keychain=False, assertions=False):
    """Publish a verified fileset without changing other profiles' exports."""
    name = "candidate" if kind == "stable" else "candidate-" + kind
    if bt_tty:
        name += "-bt"
    if system_keychain:
        name += "-system-keychain"
    if assertions:
        name += "-assertions"
    marker = OUT / name
    tmp = marker.with_suffix(".new")
    tmp.write_text(build_id + "\n")
    tmp.replace(marker)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--variant", choices=VARIANTS, default="stable")
    parser.add_argument("--iris-vt", action="store_true")
    parser.add_argument("--iris-avc", action="store_true")
    parser.add_argument("--iris-arp-check", action="store_true")
    parser.add_argument("--system-keychain", action="store_true")
    parser.add_argument("--assertions", action="store_true")
    args = parser.parse_args()
    build(
        args.variant,
        iris_vt=args.iris_vt, iris_arp_check=args.iris_arp_check, iris_avc=args.iris_avc,
        system_keychain=args.system_keychain,
        assertions=args.assertions,
    )
