"""Build the physical D31 tree. No guest disks, test devices, installation or reboot."""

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
        f"-DGK3_USB={int(usb)}",
        f"-DGK3_USB_REPORT={int(kind in ('stable', 'usb-report'))}",
        f"-DGK3_MAIN={int(kind == 'stable')}",
        f"-DGK3_USB_HOST={int(kind == 'stable')}",
        f'-DGK3_RELEASE="{VARIANTS[kind]}"',
        f"-DGK3_NATIVE_TOUCH={int(digitizer)}",
        f"-DGK3_SPI={int(kind in ('spi','stable'))}",
        f"-DGK3_DISPLAY_IRQ={int(kind == 'display-irq')}",
        f"-I{SOURCE}/Himax",
        f"-I{SOURCE}",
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
    cover_links = {}
    board_hid = None
    if kind == "stable":
        import board_drivers
        import cover_abi

        board_drivers.prepare(out)
        compile_readiness(tree, out, cc, includes)
        # W2 must type-check against this kernel, without publishing a
        # streaming DMA endpoint or supplying a second owner of the CMDQ.
        cc(tree, R / "tests/wifi_w2_compile.cpp", out / "wifi_w2_compile.o", includes)
        w2_symbols = read(LLVM / "llvm-nm", "-C", "--defined-only", out / "wifi_w2_compile.o")
        for operation in ("attachWifi", "detachWifi"):
            require("GaokunWifi::Smmu::" + operation + "<" in w2_symbols,
                    "W2 kernel contract did not instantiate " + operation)
        spec = cover_abi.header(out)
        extra.extend(
            [
                compile_obj(out / "GaokunBacklight.cpp", True),
                compile_obj(out / "GaokunEcBattery.cpp", True),
                compile_obj(out / "GaokunButtons.cpp"),
                compile_obj(SOURCE / "GaokunCoverPhy.cpp"),
                compile_obj(SOURCE / "GaokunMpCheck.cpp"),
                compile_obj(SOURCE / "GaokunParallel.cpp"),
                compile_obj(SOURCE / "GaokunWifiProbe.cpp"),
            ]
        )
        board_hid = compile_obj(SOURCE / "GaokunBoardHid.cpp", True)
        probe = (out / "GaokunWifiProbe.o").read_bytes()
        require(b"atu-restore" not in probe and b"atu-verify" not in probe,
                "W1 included host-only ATU programming")
        host = compile_obj(SOURCE / "GaokunCover.cpp", True)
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
    bindings(out, driver, metal, hid=touch, board_hid=board_hid, cover=cover_links)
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


def configure():
    require(
        not any(k.startswith("GK3_") and v == "1" for k, v in os.environ.items()),
        "mixed build profile",
    )
    pins = json.loads((R / "sources.json").read_text())
    for name in [
        "UniXNU/UniXNU",
        "UniXNU/AdrenoMetal",
        "DevEslam1/UniXNU-pipa-macos27",
    ]:
        ensure_source(name, pins[name])
    shutil.copytree(
        BOARD, STAGE, dirs_exist_ok=True, ignore=shutil.ignore_patterns(".cache")
    )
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
        for name in (
            "user-va47.patch",
            "desktop-metal.patch",
            public,
            "native-isa.patch",
            "native-journal.patch",
            "platform-transition.patch",
            "boot-media.patch",
            "scanout.patch",
        ):
            f.write(name + "\n")
        if os.environ.get("GK3_BUILD_KIND") in ORDERED_SMP:
            f.write("ordered-online.patch\n")
        if os.environ.get("GK3_BUILD_KIND") == "stable":
            f.write("pmap-slice.patch\n")
            f.write("login-osk.patch\n")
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
        XNU_OWNER_DATA_VOLUME_UUID=native_volumes.DATA_UUID,
    )


def build(kind="stable"):
    os.environ["GK3_BUILD_KIND"] = kind
    os.umask(0o077)
    configure()
    rebuild.configure()
    native_volumes.build()
    desktop_addon.stage(OUT)
    if kind == "stable":
        osk.build_cache(OUT)
    baseline = OUT / "previous"
    active = rebuild.KERNEL.parent
    require(not baseline.exists(), "previous build in progress")
    ref = digest(rebuild.KERNEL) if rebuild.KERNEL.exists() else None
    if active.exists():
        active.rename(baseline)
    try:
        rebuild.kernel(prepared=True)
        report = rebuild.inspect_kernel()
        syms = read(LLVM / "llvm-nm", "-C", "--defined-only", rebuild.KERNEL)
        for name in ("_gaokun_wifi_w1_probe", "_gaokun_wifi_w1_rows"):
            require((name in syms) == (kind == "stable"), "unexpected W1 linkage " + name)
        for op in ("attachWifi", "detachWifi", "invalidateWifiStream", "populateWifi"):
            require("GaokunWifi::Smmu::" + op not in syms, "W2 must stay outside the live kernel")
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
        if kind == "stable":
            for n in (osk.EXE, osk.PLIST, osk.TRUST):
                if (dest / n).exists():
                    require(digest(dest / n) == digest(OUT / n), "OSK artifact drift")
                else:
                    shutil.copyfile(OUT / n, dest / n)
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
    (dest / "device.json").write_text(json.dumps(report, indent=2) + "\n")
    # Verify the exact new fileset before promotion. A failed ABI or
    # packaging check must leave the last good candidate selectable.
    from device_package import package

    root, _ = package(reference=dest.name)
    release = tomllib.loads((root / "EFI/UniXNU/unixnu.toml").read_text())["entry"][0][
        "title"
    ]
    require(" - " + VARIANTS[kind] + " " in release, "build variant mismatch")
    marker = OUT / ("candidate" if kind == "stable" else "candidate-" + kind)
    tmp = marker.with_suffix(".new")
    tmp.write_text(dest.name + "\n")
    tmp.replace(marker)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--variant", choices=VARIANTS, default="stable")
    build(parser.parse_args().variant)
