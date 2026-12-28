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
    flags = host_flags()
    sp.run(["clang", "-std=c11", *flags, "-I", ROOT / "efi/usb",
            ROOT / "tests/gaokun_usb_efi_host.c", "-o", work / "usb_efi"], check=True)
    sp.run([work / "usb_efi"], check=True)
    bluetooth(work)
    for name in ("gaokun_isa_emu_host", "gaokun_trackpad_host", "gaokun_usb_store_host", "gaokun_usb_media_host",
                 "dcvs_host", "gaokun_dcvs_host", "gaokun_scan_fence_host", "gaokun_wifi_msi_host",
                 "gaokun_wc_frame_host", "gaokun_nvme_probe_host", "slbounce_host"):
        c = name == "slbounce_host"
        source = ROOT / "tests" / (name + (".c" if c else ".cpp"))
        compiler = ["clang", "-std=c11"] if c else ["clang++", "-std=c++17"]
        fixture = ["-I", work] if name in ("gaokun_nvme_probe_host", "gaokun_usb_media_host") else []
        sp.run([*compiler, *flags, *fixture, source, "-o", work/name], check=True)
        sp.run([work/name], check=True)
        print("PASS", name, flush=True)


if __name__ == "__main__":
    if sys.argv[1:] == ["--bluetooth"]:
        sp.run([sys.executable, "-B", ROOT / "tests/test_gaokun_bt_adt.py"], check=True)
        sp.run([sys.executable, "-B", ROOT / "tests/test_gaokun_bt_job.py"], check=True)
        with tempfile.TemporaryDirectory() as tmp:
            bluetooth(Path(tmp))
        sys.exit(0)
    sp.run([sys.executable, "-B", "-m", "unittest", "discover", "-s", ROOT / "tests"], check=True)
    with tempfile.TemporaryDirectory() as tmp:
        hosts(Path(tmp))
