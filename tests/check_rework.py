# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline checks for the published rework source tree. No device required."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def host_flags():
    return ["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all", "-I", ROOT / "board/gaokun3/native"]


def bluetooth(work):
    flags = host_flags()
    board = ROOT / "board/gaokun3"
    qbt = board / "native/qbt"
    common = [*flags, "-I", qbt / "include", "-Wno-unused-parameter", "-Wno-sign-compare"]
    objects = []
    for unit in ("gk_runtime", "qbt_core"):
        obj = work / (unit + ".o")
        sp.run(["clang", "-std=gnu11", *common, "-c", qbt / "src" / (unit + ".c"),
                "-o", obj], check=True)
        objects.append(obj)
    for name in ("gaokun_bt_uart", "gaokun_bt_core"):
        sp.run(["clang++", "-std=c++17", *common, ROOT / "tests" / (name + ".cpp"),
                *objects, "-o", work / name], check=True)
        sp.run([work / name], check=True)
    sp.run(["clang", "-std=gnu11", *flags, board / "bluetooth/test.c",
            "-o", work / "bt_standby"], check=True)
    sp.run([work / "bt_standby"], check=True)


def hosts(work):
    # Exercise both storage providers before an APFS image has been built.
    (work / "GaokunImages.h").write_text(
        "#pragma once\nnamespace GkImages { constexpr uint64_t storeSectors = (36ULL << 30) / 512;\n"
        "constexpr uint8_t storeGuid[16]={1}, storeId[16]={2}; }\n"
    )
    (work / "hx-algo.h").write_text(
        "#pragma once\n#include <stdbool.h>\n#include <stdint.h>\n#include <string.h>\n"
        "#define HX_PIXELS 2400\n#define HIMAX_MAX_TOUCH 10\n"
        "typedef uint8_t u8; typedef uint16_t u16; typedef int16_t s16; typedef int32_t s32;\n"
        "struct input_mt_pos { s16 x, y; };\n"
        "struct hx_track { bool active, palm; u8 debounce, age; s32 x, y; };\n"
        "struct hx_algo { s32 filter_rate_hz; bool fw_finger, touch_active;\n"
        "  u8 zone_count, touch_start_frames, track_start_debounce; struct hx_track tracks[HIMAX_MAX_TOUCH]; };\n"
        "static inline s32 clamp_val(s32 v, s32 lo, s32 hi) { return v < lo ? lo : v > hi ? hi : v; }\n"
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
        "void hx_algo_init_defaults(struct hx_algo *);\n"
        "void hx_preprocess_frame(struct hx_algo *, const u16 *);\n"
        "void hx_detect_macro_zones(struct hx_algo *);\n"
        "void hx_reject_palms(struct hx_algo *);\n"
        "void hx_hand_update(struct hx_algo *);\n"
        "void hx_detect_peaks(struct hx_algo *);\n"
        "void hx_hand_filter(struct hx_algo *);\n"
        "void hx_expand_and_resolve(struct hx_algo *, struct input_mt_pos *, int *);\n"
        "void hx_track_contacts(struct hx_algo *, struct input_mt_pos *, int);\n"
        "int hx_count_stable_tracks(struct hx_algo *);\n"
        "void hx_track_report_pos(const struct hx_algo *, const struct hx_track *, s32 *, s32 *);\n"
        "#ifdef __cplusplus\n}\n#endif\n"
    )
    flags = host_flags()
    sp.run(["clang", "-std=c11", *flags, "-I", ROOT / "efi/usb",
            ROOT / "tests/gaokun_usb_efi_host.c", "-o", work / "usb_efi"], check=True)
    sp.run([work / "usb_efi"], check=True)
    sp.run(["clang", "-std=c11", *flags, "-I", ROOT / "tools/cdsp-npu/dsp",
            ROOT / "tests/npu_v68_vm_host.c", ROOT / "tools/cdsp-npu/dsp/npu_v68_skel.c",
            "-lm", "-o", work / "npu_v68_vm_host"], check=True)
    sp.run([work / "npu_v68_vm_host"], check=True)
    print("PASS npu_v68_vm_host", flush=True)
    sp.run(["clang", "-std=c11", *flags,
            "-I", ROOT / "tools/cdsp-npu/dsp", "-I", ROOT / "tools/cdsp-npu/host",
            ROOT / "tests/npu_l2_e2e_host.c",
            ROOT / "tools/cdsp-npu/host/gaokun_npu_builder.c",
            ROOT / "tools/cdsp-npu/dsp/npu_v68_skel.c",
            "-lm", "-o", work / "npu_l2_e2e_host"], check=True)
    sp.run([work / "npu_l2_e2e_host"], check=True)
    print("PASS npu_l2_e2e_host", flush=True)
    sp.run(["clang", "-std=c11", *flags,
            "-I", ROOT / "tools/cdsp-npu/dsp", "-I", ROOT / "tools/cdsp-npu/host",
            ROOT / "tests/npu_fastrpc_skel_host.c",
            ROOT / "tools/cdsp-npu/host/gaokun_fastrpc_runner.c",
            ROOT / "tools/cdsp-npu/host/gaokun_npu_builder.c",
            ROOT / "tools/cdsp-npu/dsp/npu_v68_skel.c",
            "-lm", "-o", work / "npu_fastrpc_skel_host"], check=True)
    sp.run([work / "npu_fastrpc_skel_host"], check=True)
    print("PASS npu_fastrpc_skel_host", flush=True)
    sp.run(["clang", "-std=c11", *flags,
            "-I", ROOT / "tools/cdsp-npu/dsp", "-I", ROOT / "tools/cdsp-npu/host",
            ROOT / "tests/npu_mil_frontend_host.c",
            ROOT / "tools/cdsp-npu/host/gaokun_mil_frontend.c",
            ROOT / "tools/cdsp-npu/host/gaokun_npu_builder.c",
            ROOT / "tools/cdsp-npu/dsp/npu_v68_skel.c",
            "-lm", "-o", work / "npu_mil_frontend_host"], check=True)
    sp.run([work / "npu_mil_frontend_host"], check=True)
    print("PASS npu_mil_frontend_host", flush=True)
    sp.run(["clang", "-std=c11", *flags,
            "-I", ROOT / "tools/cdsp-npu/dsp", "-I", ROOT / "tools/cdsp-npu/host",
            ROOT / "tests/npu_l2_runtime_host.c",
            ROOT / "tools/cdsp-npu/host/gaokun_npu_runtime.c",
            ROOT / "tools/cdsp-npu/host/gaokun_mil_frontend.c",
            ROOT / "tools/cdsp-npu/host/gaokun_fastrpc_runner.c",
            ROOT / "tools/cdsp-npu/host/gaokun_npu_builder.c",
            ROOT / "tools/cdsp-npu/dsp/npu_v68_skel.c",
            "-lm", "-o", work / "npu_l2_runtime_host"], check=True)
    sp.run([work / "npu_l2_runtime_host"], check=True)
    print("PASS npu_l2_runtime_host", flush=True)
    sp.run(["clang", "-std=c11", "-c", *flags, "-I", work,
            ROOT / "board/gaokun3/native/Himax/HimaxFrame.c", "-o", work / "HimaxFrame.o"], check=True)
    sp.run(["clang++", "-std=c++17", *flags, "-I", work,
            ROOT / "tests/gaokun_touch_latency_host.cpp", work / "HimaxFrame.o",
            "-o", work / "gaokun_touch_latency_host"], check=True)
    sp.run([work / "gaokun_touch_latency_host"], check=True)
    print("PASS gaokun_touch_latency_host", flush=True)
    bluetooth(work)
    sp.run(["clang++", "-std=c++17", *flags, "-I", work,
            ROOT / "tests/touch_spi_host.cpp", work / "HimaxFrame.o",
            "-o", work / "touch_spi_host"], check=True)
    sp.run([work / "touch_spi_host"], check=True)
    print("PASS touch_spi_host", flush=True)
    sp.run(["clang", "-std=c11", *flags, "-I", ROOT / "tools/cdsp-npu/ane",
            ROOT / "tools/cdsp-npu/ane/gaokun_aned_core.c",
            ROOT / "tests/gaokun_ane_abi_host.c",
            "-o", work / "gaokun_ane_abi_host"], check=True)
    sp.run([work / "gaokun_ane_abi_host"], check=True)
    print("PASS gaokun_ane_abi_host", flush=True)
    sp.run(["clang", "-std=c11", *flags, "-DGK_CDSPRPC_NO_IOKIT=1",
            "-I", ROOT / "tools/cdsp-npu/ane",
            "-I", ROOT / "tools/cdsp-npu/dsp",
            "-I", ROOT / "tools/cdsp-npu/host",
            "-I", ROOT / "tools/cdsp-npu/rpc",
            ROOT / "tests/npu_m2_e2e_bridge_host.c",
            ROOT / "tools/cdsp-npu/ane/gaokun_ane_npu_bridge.c",
            ROOT / "tools/cdsp-npu/ane/gaokun_aned_core.c",
            ROOT / "tools/cdsp-npu/host/gaokun_npu_runtime.c",
            ROOT / "tools/cdsp-npu/host/gaokun_mil_frontend.c",
            ROOT / "tools/cdsp-npu/host/gaokun_fastrpc_runner.c",
            ROOT / "tools/cdsp-npu/host/gaokun_npu_builder.c",
            ROOT / "tools/cdsp-npu/rpc/libgaokun_cdsprpc.c",
            ROOT / "tools/cdsp-npu/rpc/gaokun_apps_std_vfs.c",
            ROOT / "tools/cdsp-npu/dsp/npu_v68_skel.c",
            "-pthread", "-lm", "-o", work / "npu_m2_e2e_bridge_host"], check=True)
    sp.run([work / "npu_m2_e2e_bridge_host"], check=True)
    print("PASS npu_m2_e2e_bridge_host", flush=True)
    for name in ("gaokun_isa_emu_host", "gaokun_trackpad_host", "gaokun_usb_store_host", "gaokun_usb_media_host",
                 "dcvs_host", "gaokun_dcvs_host", "gaokun_gpu_perf_stats_host", "gaokun_gpu_appusage_host", "gaokun_gpu_ifpc_host", "gaokun_scan_fence_host", "gaokun_present_proof_host", "gaokun_perproc_pace_host",
                 "gaokun_wifi_msi_host", "gaokun_wc_frame_host", "gaokun_ro_cache_skip_host", "gaokun_vm_fastpath_host", "gaokun_presenter_publish_host", "gaokun_alias_isolation_host", "gaokun_lid_standby_host", "gaokun_ec_bus_host", "gaokun_ec_smart_charge_host", "gaokun_epss_host", "gaokun_nvme_probe_host", "gaokun_nvme_apst_host", "gaokun_nvme_smart_host", "slbounce_host", "gaokun_apple_smc_host", "gaokun_pm_policy_host", "gaokun_thermal_map_host", "gaokun_dpu_pcc_host", "gaokun_hid_sensors_host", "gaokun_ipcc_host", "gaokun_slpi_codec_host", "gaokun_touch_irq_host", "gaokun_slpi_als_host", "gaokun_parallel_host", "gaokun_display_report_host", "gaokun_cdsprpc_host", "gaokun_bo_import_unlock_host", "cdsp_iova_host", "gaokun_power_p0_host"):
        c = name in ("slbounce_host", "gaokun_cdsprpc_host")
        source = ROOT / "tests" / (name + (".c" if c else ".cpp"))
        compiler = ["clang", "-std=c11"] if c else ["clang++", "-std=c++17"]
        fixture = ["-I", work] if name in ("gaokun_nvme_probe_host", "gaokun_nvme_apst_host", "gaokun_nvme_smart_host", "gaokun_usb_media_host") else (
            ["-I", ROOT / "gpu/native"] if name == "gaokun_gpu_appusage_host" else []
        )
        sp.run([*compiler, *flags, *fixture, source, "-o", work/name], check=True)
        sp.run([work/name], check=True)
        print("PASS", name, flush=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--bluetooth"]:
        sp.run([sys.executable, "-B", ROOT / "tests/test_gaokun_bt_build.py"], check=True)
        sp.run([sys.executable, "-B", ROOT / "tests/test_gaokun_bt_adt.py"], check=True)
        sp.run([sys.executable, "-B", ROOT / "tests/test_gaokun_bt_job.py"], check=True)
        with tempfile.TemporaryDirectory() as tmp:
            bluetooth(Path(tmp))
        sys.exit(0)
    sp.run([sys.executable, "-B", "-m", "unittest", "discover", "-s", ROOT / "tests"], check=True)
    sp.run([sys.executable, "-B", ROOT / "tests/usb_c_recovery.py"], check=True)
    with tempfile.TemporaryDirectory() as tmp:
        hosts(Path(tmp))
