#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the A690 menu without firmware, a kernel build or an APFS image."""

import json
import os
from pathlib import Path
import sys
import tempfile
import tomllib
import unittest
import uuid
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))

# Load the board tools with a disposable layout so this also runs on a fresh checkout.
with tempfile.TemporaryDirectory() as work:
    layout = Path(work) / "layout.json"
    volumes = {key: str(uuid.uuid4()) for key in ("os", "data", "app", "systemos", "container")}
    layout.write_text(json.dumps(dict(volumes, bytes=4096)))
    with mock.patch.dict(os.environ, GK3_OS="26C91", GK3_APFS_LAYOUT=str(layout)):
        import device_package as package

M8 = ("gk3=1 gaokun-bl=1 gaokun-ec=1 gaokun-buttons=1 ca-triple-buffer=1 "
           "ca-free-wakeup=1 gaokun-pmap-slice=1 gaokun-osk=1 gaokun-osk-lock=1 "
           "gaokun-osk-login=1 gaokun-wifi=5 gkp=1 gk8=2 gw=1 gaokun-ec-info=1 "
           "gk-pair=9 gkh=7 gkl=1")
M9 = M8.replace("gkh=7", "gkh=8")
UBWC = M9 + " gk-ubwc-scan=1 gpu-ttbr=2"


class TestGpuMenu(unittest.TestCase):
    def arguments(self, flags):
        menu = package.menu(single=True, flags=flags)
        args = tomllib.loads(menu.decode())["entry"][0]["args"]
        self.assertLess(len(args.encode()), 1024)
        values = dict(token.partition("=")[::2] for token in args.split())
        self.assertEqual(len(values), len(args.split()))
        return values

    def test_legacy_menus_stay_opt_in(self):
        for flags in ("", M8, M9):
            with self.subTest(flags=flags):
                values = self.arguments(flags)
                self.assertNotIn("gk-ubwc-scan", values)
                self.assertNotIn("gpu-ttbr", values)

    def test_dp_profiles_are_opt_in_and_survive_menu_compaction(self):
        key = "gk-dp-probe"
        daily = " ".join((ROOT / "board/gaokun3/daily.flags").read_text().split())
        self.assertNotIn(key, self.arguments(daily))
        for value in ("0", "1", "2", "3", "4"):
            with self.subTest(value=value):
                flags = f"{daily} {key}={value}"
                self.assertEqual(self.arguments(flags)[key], value)
                self.assertEqual(package.effective(package.compact(flags))[key], value)
        for mask in (1, 2, 3):
            flags = f"{daily} {key}=3 gk-ssmask={mask}"
            args = self.arguments(flags)
            self.assertEqual(args.get("gk-ssmask", "1"), str(mask))
            self.assertEqual(args[key], "3")
            self.assertEqual(args["gaokun-ec"], "1")
            self.assertEqual(args["fb-half"], "2")
        for store in (1, 2):
            with self.assertRaises(ValueError):
                self.arguments(f"{daily} {key}=3 gk-ssmask=3 gaokun-usb-store={store}")
        for bad in ("gk-dp-probe=5", "gk-dp-probe=-1", "gk-dp-probe=yes",
                    "gk-dp-probe=3 gk-dp-probe=4", "gk-dp-switch=1"):
            with self.assertRaises(ValueError):
                package.options(bad)

    def test_dp_export_requires_the_selected_kernel_to_support_the_profile(self):
        kernel = mock.Mock()
        package.validate_gpu_options({"gk-dp-probe": "0"}, kernel)
        kernel.read_bytes.assert_not_called()
        kernel.read_bytes.return_value = b"gk-dp-probe\0"
        with self.assertRaises(ValueError):
            package.validate_gpu_options({"gk-dp-probe": "1"}, kernel)
        kernel.read_bytes.return_value += b"gaokun_dp_probe\0gaokun_dp_switch\0"
        for value in ("1", "2"):
            package.validate_gpu_options({"gk-dp-probe": value}, kernel)
        for value in ("3", "4"):
            with self.assertRaises(ValueError):
                package.validate_gpu_options({"gk-dp-probe": value}, kernel)
        kernel.read_bytes.return_value += b"GaokunExternalDisplay\0"
        for value in ("3", "4"):
            package.validate_gpu_options({"gk-dp-probe": value}, kernel)

    def test_fjcvtzs_default_and_rollback(self):
        key = "fjcvtzs-fast-trap"
        daily = (ROOT / "board/gaokun3/daily.flags").read_text()
        self.assertNotIn(key, self.arguments(daily))
        self.assertNotIn(key, package.KERNEL_SWITCHES)
        package.validate_cpu_options(package.effective(daily), b"older image")
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{daily} {key}={value}")[key], value)
            opts = package.effective(f"{daily} {key}={value}")
            with self.assertRaises(ValueError):
                package.validate_cpu_options(opts, b"older image")
            package.validate_cpu_options(opts, b"fjcvtzs-fast-trap\0")
        for bad in ("2", "-1", "yes", "0 " + key + "=1"):
            with self.assertRaises(ValueError):
                package.options(key + "=" + bad)

    def test_pen_switch_is_explicit(self):
        self.assertNotIn("gk-pen", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-pen={value}")["gk-pen"], value)
        for bad in ("gk-pen=2", "gk-pen=yes", "gk-pen=0 gk-pen=1"):
            with self.assertRaises(ValueError):
                package.options(bad)

    def test_touch_12m_rollback_switch(self):
        self.assertNotIn("gk-touch-12m", self.arguments(UBWC))
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-touch-12m", daily)
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-touch-12m={value}")["gk-touch-12m"], value)
        for bad in ("gk-touch-12m=2", "gk-touch-12m=12", "gk-touch-12m=0 gk-touch-12m=1"):
            with self.assertRaises(ValueError):
                package.options(bad)

    def test_iris_firmware_requires_explicit_flag_and_capable_kernel(self):
        key = package.VIDEO_FW
        for flags in ("", UBWC + " gk-dpu-rot=1"):
            self.assertNotIn(key, self.arguments(flags))
            self.assertEqual(self.arguments((flags + " gk-vfw=1").strip())[key], "1")
        for bad in ("gk-vfw=2", "gk-vfw=1 gk-vfw=0"):
            with self.assertRaises(ValueError):
                package.options(bad)
        with tempfile.TemporaryDirectory() as work:
            kernel = Path(work) / "kernel"
            package.validate_video_options({}, kernel)
            kernel.write_bytes(b"gk-vfw\0")
            with self.assertRaises(ValueError):
                package.validate_video_options({key:"1"}, kernel)
            kernel.write_bytes(b"gk-vfw\0gaokun_video_power\0gaokun_video_probe\0")
            package.validate_video_options({key:"1"}, kernel)

    def test_auto_vt_requires_firmware_and_enabled_kernel(self):
        trial = UBWC + " gk-dpu-rot=1 gk-vfw=1"
        self.assertNotIn("gk-vt", self.arguments(trial))
        args = self.arguments(trial + " gk-vt=1")
        self.assertEqual(args["gk-vt"], "1")
        for bad in ("gk-vp9=1", "gk-vfw=1 gk-vt=1 gk-vp9=2", "gk-vt=1", "gk-vfw=0 gk-vt=1", "gk-vfw=1 gk-vt=2",
                    "gk-vfw=1 gk-vt=1 gk-vt=0"):
            with self.assertRaises(ValueError):
                package.options(bad)
        with tempfile.TemporaryDirectory() as work:
            kernel = Path(work) / "kernel"
            old = b"gk-vfw\0gaokun_video_power\0gaokun_video_probe\0gaokun_vt_info\0"
            kernel.write_bytes(old)
            with self.assertRaises(ValueError):
                package.validate_video_options(args, kernel)
            kernel.write_bytes(old + b"gk-vt\0gaokun_vt_boot\0")
            package.validate_video_options(args, kernel)

            self.assertNotIn("gk-vp9", args)
            vp9 = self.arguments(trial + " gk-vt=1 gk-vp9=1")
            with self.assertRaises(ValueError):
                package.validate_video_options(vp9, kernel)
            kernel.write_bytes(kernel.read_bytes() + b"gk-vp9\0")
            package.validate_video_options(vp9, kernel)

    def test_daily_c0_superspeed_and_usb_boot_fallback(self):
        mask = package.USB_SS_MASK
        self.assertNotIn(mask, self.arguments(""))
        for flags in (M8, UBWC):
            self.assertEqual(package.effective(flags)[mask], "1")
            self.assertNotIn(mask, self.arguments(flags))
            for bits in range(4):
                selected = flags + f" {mask}={bits}"
                args = self.arguments(selected)
                self.assertEqual(args.get(mask, "1"), str(bits))
                self.assertEqual(package.effective(package.compact(selected))[mask], str(bits))
            for store in (1, 2):
                usb = flags + f" gaokun-usb-store={store}"
                self.assertEqual(self.arguments(usb)[mask], "0")
                self.assertEqual(package.effective(usb)[mask], "0")
                with self.assertRaises(ValueError):
                    self.arguments(usb + f" {mask}=1")
            for bad in ("4", "-1", "1 gk-ssmask=0"):
                with self.assertRaises(ValueError):
                    self.arguments(flags + f" {mask}={bad}")

    def test_usb_is_explicit_and_requires_a_capable_kernel(self):
        key = package.USB_STORE
        for flags in ("", UBWC + " gk-dpu-rot=1"):
            self.assertNotIn(key, self.arguments(flags))
            for mode in ("1", "2"):
                args = self.arguments((flags + f" {key}={mode}").strip())
                self.assertEqual(args[key], mode)
                self.assertEqual(args.get("gaokun-esp-rw", "0"), "0")
                self.assertEqual(args["gaokun-nvme"], "9")
        for bad in (f"{key}=3", f"{key}=1 {key}=2", f"{key}=2 gaokun-esp-rw=1"):
            with self.assertRaises(ValueError):
                package.options(bad)
        with tempfile.TemporaryDirectory() as work:
            kernel = Path(work) / "kernel"
            kernel.write_bytes(b"gaokun-usb-store\0")
            with self.assertRaises(ValueError):
                package.validate_usb_options({key: "2"}, kernel)
            kernel.write_bytes(kernel.read_bytes() + b"USB-only root")
            with self.assertRaises(ValueError):
                package.validate_usb_options({key: "2"}, kernel)
            kernel.write_bytes(kernel.read_bytes() + b"darwinboot-memory-excluded\0darwinboot-memory-outside-kept\0")
            package.validate_usb_options({key: "2"}, kernel)

    def test_usb_adt_only_adds_memory_tables(self):
        import struct

        def fixture(name, properties=(), children=()):
            items = [("name", name.encode() + b"\0"), *properties]
            raw = struct.pack("<II", len(items), len(children))
            for key, value in items:
                raw += struct.pack("<32sI", key.encode(), len(value)) + value + bytes(-len(value) % 4)
            return raw + b"".join(children)

        attrs = [("darwinboot-memory-size", struct.pack("<Q", 0x2e0000000)), ("unique-chip-id", bytes(8))]
        leaf = fixture("chosen", attrs, [fixture("memory-map", [("GpuAddon", bytes(16))])])
        old = fixture("device-tree", [], [leaf, fixture("cpus")])
        new = package.usb_memory_adt(old, fixture)
        self.assertEqual(package.usb_memory_adt(new, fixture), new)
        added = package.props(new)["/device-tree/chosen"]
        self.assertEqual(len(added["darwinboot-memory-excluded"]), 2048)
        self.assertEqual(len(added["darwinboot-memory-outside"]), 1024)
        self.assertEqual(struct.unpack("<QQ", added["darwinboot-memory-outside-kept"]),
                         (0xc6200000, 0x02400000))
        with self.assertRaises(ValueError):
            package.usb_memory_adt(new.replace(b"darwinboot-memory-outside-kept", b"darwinboot-memory-outside-bad!"), fixture)

    def test_m9_retains_scanout_and_table_mode(self):
        for mode in ("1", "2"):
            flags = UBWC.replace("gpu-ttbr=2", "gpu-ttbr=" + mode)
            values = self.arguments(flags)
            self.assertEqual(values["gpu-ttbr"], mode)
            self.assertEqual(values["gk-ubwc-scan"], "1")
            self.assertEqual(package.effective(package.compact(package.expand(flags))),
                             package.effective(flags))

    def test_scanout_without_cover_does_not_force_hardware_table_switches(self):
        for profile in (M8, M9):
            values = self.arguments(profile + " gk-ubwc-scan=1")
            self.assertEqual(values["gk-ubwc-scan"], "1")
            self.assertNotIn("gpu-ttbr", values)
            self.assertNotIn("gk-live-cover", values)

    def test_live_cover_rejects_missing_or_conflicting_inputs(self):
        base = UBWC + " gaokun-cover=1 gk-live-cover=1"
        for flag in ("gaokun-cover=1", "gk-ubwc-scan=1", "gkp=1", "gpu-ttbr=2"):
            with self.subTest(missing=flag), self.assertRaises(ValueError):
                package.options(base.replace(flag, ""))
        for extra in ("gaokun-usb-audit=1", "gaokun-bt-survey=1", "gk-pt=1"):
            with self.subTest(conflict=extra), self.assertRaises(ValueError):
                package.options(base + " " + extra)

    def test_daily_wifi_without_osk(self):
        flags = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        values = self.arguments(flags)
        for k, v in {"gaokun-wifi": "5", "gaokun-cover": "1", "gk-live-cover": "1",
                     "gkh": "7", "gkl": "1", "gk-ubwc-scan": "1", "gpu-ttbr": "2"}.items():
            self.assertEqual(values[k], v)
        self.assertFalse(any(k.startswith(("gaokun-osk", "gaokun-bt-", "gaokun-video"))
                             for k in values))

    def test_live_cover_paths(self):
        for level in ("7", "8"):
            flags = UBWC.replace("gkh=8", "gkh=" + level) + " gaokun-cover=1 gk-live-cover=1"
            values = self.arguments(flags)
            self.assertEqual(values["gkh"], level)
            self.assertEqual(values["gpu-ttbr"], "2")
            self.assertEqual(values["gk-live-cover"], "1")
            with self.assertRaises(ValueError):
                package.options(flags.replace("gpu-ttbr=2", "gpu-ttbr=1"))

    def test_dpu_rotation(self):
        self.assertNotIn("gk-dpu-rot", self.arguments(UBWC))
        flags = UBWC + " gk-dpu-rot=1"
        self.assertEqual(self.arguments(flags)["gk-dpu-rot"], "1")
        for invalid in (M9 + " gk-dpu-rot=1", flags.replace("gkh=8", "gkh=7"),
                        UBWC + " gk-dpu-rot=2"):
            with self.subTest(flags=invalid), self.assertRaises(ValueError):
                package.options(invalid)
        kernel = mock.Mock()
        kernel.read_bytes.return_value = b"gk-ubwc-scan\0uflips=%u uerr=%u gpu-ttbr\0GKPT checkCpSwitch="
        with self.assertRaises(ValueError):
            package.validate_gpu_options(package.effective(flags), kernel)
        kernel.read_bytes.return_value += b" gk-dpu-rot\0drot=%u"
        package.validate_gpu_options(package.effective(flags), kernel)

    def test_invalid_combinations(self):
        for flags in ("gk-ubwc-scan=1", "gpu-ttbr=2", M8.replace("gkh=7", "gkh=6") + " gk-ubwc-scan=1",
                      M9 + " gk-ubwc-scan=2", M9 + " gpu-ttbr=3", UBWC + " gk-pt=1",
                      UBWC + " ca-fb-8bit=1", UBWC + " gpu-ttbr=2", UBWC + " gk-ubwc-scan=1",
                      UBWC.replace("gkl=1", "gkl=0")):
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                package.options(flags)

    def test_ifpc_is_opt_in_and_requires_capable_kernel(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-ifpc", self.arguments(daily))
        self.assertNotIn("gk-ifpc", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-ifpc={value}")["gk-ifpc"], value)
        for bad in ("gk-ifpc=2", "gk-ifpc=yes", "gk-ifpc=0 gk-ifpc=1"):
            with self.assertRaises(ValueError):
                package.options(bad)
        kernel = mock.Mock()
        kernel.read_bytes.return_value = b"gk-ubwc-scan\0uflips=%u uerr=%u gpu-ttbr\0GKPT checkCpSwitch="
        with self.assertRaises(ValueError):
            package.validate_gpu_options(package.effective(UBWC + " gk-ifpc=1"), kernel)
        kernel.read_bytes.return_value += b" gk-ifpc\0GMU IFPC active"
        package.validate_gpu_options(package.effective(UBWC + " gk-ifpc=1"), kernel)

    def test_touch_irq_rollback_switch(self):
        self.assertEqual(package.TOUCH_IRQ, "gk-touch-irq")
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-touch-irq", daily)
        self.assertNotIn("gk-touch-irq", self.arguments(daily))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-touch-irq={value}")["gk-touch-irq"], value)
        for bad in ("gk-touch-irq=2", "gk-touch-irq=yes", "gk-touch-irq=0 gk-touch-irq=1"):
            with self.assertRaises(ValueError):
                package.options(bad)

    def test_llcc_staged_switch(self):
        self.assertEqual(package.LLCC, "gk-llcc")
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-llcc", daily)
        self.assertNotIn("gk-llcc", self.arguments(daily))
        for value in ("0", "1", "2", "3"):
            self.assertEqual(self.arguments(f"{UBWC} gk-llcc={value}")["gk-llcc"], value)
        for bad in ("gk-llcc=4", "gk-llcc=01", "gk-llcc=yes", "gk-llcc=1 gk-llcc=2"):
            with self.assertRaises(ValueError):
                package.options(bad)
        kernel = mock.Mock()
        kernel.read_bytes.return_value = b"gk-ubwc-scan\0uflips=%u uerr=%u gpu-ttbr\0GKPT checkCpSwitch="
        with self.assertRaises(ValueError):
            package.validate_gpu_options(package.effective(UBWC + " gk-llcc=2"), kernel)
        kernel.read_bytes.return_value += b" gk-llcc\0gaokun_llcc\0"
        package.validate_gpu_options(package.effective(UBWC + " gk-llcc=2"), kernel)

    def test_selected_kernel_must_support_both_options(self):
        kernel = mock.Mock()
        package.validate_gpu_options(package.effective(M9), kernel)
        kernel.read_bytes.assert_not_called()
        scan = b"gk-ubwc-scan\0uflips=%u uerr=%u"
        cpu = b"gpu-ttbr\0GKPT mode=1"
        cp = b"gpu-ttbr\0GKPT checkCpSwitch="
        selected = package.effective(UBWC)
        for image in (b"", scan, cp, scan + cpu):
            kernel.read_bytes.return_value = image
            with self.subTest(image=image), self.assertRaises(ValueError):
                package.validate_gpu_options(selected, kernel)
        kernel.read_bytes.return_value = scan + cp
        package.validate_gpu_options(selected, kernel)
        kernel.read_bytes.return_value = scan + cpu
        package.validate_gpu_options(package.effective(M9 + " gpu-ttbr=1"), kernel)

    def test_import_unlock_rollback_switch(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-import-unlock", self.arguments(daily))
        self.assertNotIn("gk-import-unlock", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{daily} gk-import-unlock={value}")["gk-import-unlock"], value)
            self.assertEqual(self.arguments(f"{UBWC} gk-import-unlock={value}")["gk-import-unlock"], value)
        for bad in ("gk-import-unlock=2", "gk-import-unlock=yes", "gk-import-unlock=0 gk-import-unlock=1"):
            with self.assertRaises(ValueError):
                package.options(bad)

    def test_par_perproc_rollback_switch(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-par-perproc", self.arguments(daily))
        self.assertNotIn("gk-par-perproc", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{daily} gk-par-perproc={value}")["gk-par-perproc"], value)
            self.assertEqual(self.arguments(f"{UBWC} gk-par-perproc={value}")["gk-par-perproc"], value)
        for bad in ("gk-par-perproc=2", "gk-par-perproc=yes", "gk-par-perproc=0 gk-par-perproc=1"):
            with self.assertRaises(ValueError):
                package.options(bad)

    def test_display_report_option_and_kernel_support(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertNotIn("gk-disp-rep", self.arguments(daily))
        self.assertNotIn("gk-disp-rep", profile)
        self.assertNotIn("gk-disp-rep", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-disp-rep={value}")["gk-disp-rep"], value)
            self.assertEqual(package.options(f"gk-disp-rep={value}")["gk-disp-rep"], value)
        for bad in ("gk-disp-rep=2", "gk-disp-rep=yes", "gk-disp-rep=", "gk-disp-rep=0 gk-disp-rep=1"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                package.options(bad)

        kernel = mock.Mock()
        # Omitting gk-disp-rep keeps old kernels valid without reading bytes.
        package.validate_gpu_options({}, kernel)
        kernel.read_bytes.assert_not_called()

        # Both gk-disp-rep=0 and gk-disp-rep=1 require a capable kernel carrying both markers.
        for value in ("0", "1"):
            for stale in (b"", b"gk-disp-rep\0", b"GaokunDisplayReport\0"):
                kernel.read_bytes.return_value = stale
                with self.subTest(value=value, stale=stale), self.assertRaises(ValueError):
                    package.validate_gpu_options(package.effective(f"gk-disp-rep={value}"), kernel)
            kernel.read_bytes.return_value = b"gk-disp-rep\0GaokunDisplayReport\0"
            package.validate_gpu_options(package.effective(f"gk-disp-rep={value}"), kernel)

    def test_nvme_apst_option_and_kernel_support(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertNotIn("gk-nvme-apst", self.arguments(daily))
        self.assertNotIn("gk-nvme-apst", profile)
        self.assertNotIn("gk-nvme-apst", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-nvme-apst={value}")["gk-nvme-apst"], value)
            self.assertEqual(package.options(f"gk-nvme-apst={value}")["gk-nvme-apst"], value)
        for bad in ("gk-nvme-apst=2", "gk-nvme-apst=yes", "gk-nvme-apst=", "gk-nvme-apst=0 gk-nvme-apst=1"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                package.options(bad)

        kernel = mock.Mock()
        # Omitting gk-nvme-apst keeps old kernels valid without reading bytes.
        package.validate_gpu_options({}, kernel)
        kernel.read_bytes.assert_not_called()

        # Both gk-nvme-apst=0 and gk-nvme-apst=1 require a capable kernel carrying both markers.
        for value in ("0", "1"):
            for stale in (b"", b"gk-nvme-apst\0", b"GaokunNvmeApst\0"):
                kernel.read_bytes.return_value = stale
                with self.subTest(value=value, stale=stale), self.assertRaises(ValueError):
                    package.validate_gpu_options(package.effective(f"gk-nvme-apst={value}"), kernel)
            kernel.read_bytes.return_value = b"gk-nvme-apst\0GaokunNvmeApst\0"
            package.validate_gpu_options(package.effective(f"gk-nvme-apst={value}"), kernel)

    def test_gmu_bw_option_and_kernel_support(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertEqual(package.GMU_BW, "gk-gmu-bw")
        self.assertIn(package.GMU_BW, package.EXPERIMENTS)
        self.assertNotIn("gk-gmu-bw", self.arguments(daily))
        self.assertNotIn("gk-gmu-bw", profile)
        self.assertNotIn("gk-gmu-bw", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-gmu-bw={value}")["gk-gmu-bw"], value)
            self.assertEqual(package.options(f"gk-gmu-bw={value}")["gk-gmu-bw"], value)
        for bad in ("gk-gmu-bw=2", "gk-gmu-bw=yes", "gk-gmu-bw=", "gk-gmu-bw=0 gk-gmu-bw=1"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                package.options(bad)

        kernel = mock.Mock()
        # Omitting gk-gmu-bw keeps old kernels valid without reading bytes.
        package.validate_gpu_options({}, kernel)
        kernel.read_bytes.assert_not_called()

        # Both gk-gmu-bw=0 and gk-gmu-bw=1 require a capable kernel carrying both markers.
        for value in ("0", "1"):
            for stale in (b"", b"gk-gmu-bw\0", b"gaokun_gmu_bw\0"):
                kernel.read_bytes.return_value = stale
                with self.subTest(value=value, stale=stale), self.assertRaises(ValueError):
                    package.validate_gpu_options(package.effective(f"gk-gmu-bw={value}"), kernel)
            kernel.read_bytes.return_value = b"gk-gmu-bw\0gaokun_gmu_bw\0"
            package.validate_gpu_options(package.effective(f"gk-gmu-bw={value}"), kernel)

    def test_wifi_ps_option_and_kernel_support(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertNotIn("gk-wifi-ps", self.arguments(daily))
        self.assertNotIn("gk-wifi-ps", profile)
        self.assertNotIn("gk-wifi-ps", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-wifi-ps={value}")["gk-wifi-ps"], value)
            self.assertEqual(package.options(f"gk-wifi-ps={value}")["gk-wifi-ps"], value)
        for bad in ("gk-wifi-ps=2", "gk-wifi-ps=yes", "gk-wifi-ps=", "gk-wifi-ps=0 gk-wifi-ps=1"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                package.options(bad)

        kernel = mock.Mock()
        # Omitting gk-wifi-ps keeps old kernels valid without reading bytes.
        package.validate_gpu_options({}, kernel)
        kernel.read_bytes.assert_not_called()

        # Both gk-wifi-ps=0 and gk-wifi-ps=1 require a capable kernel carrying both markers.
        for value in ("0", "1"):
            for stale in (b"", b"gk-wifi-ps\0", b"GaokunWifiPs\0"):
                kernel.read_bytes.return_value = stale
                with self.subTest(value=value, stale=stale), self.assertRaises(ValueError):
                    package.validate_gpu_options(package.effective(f"gk-wifi-ps={value}"), kernel)
            kernel.read_bytes.return_value = b"gk-wifi-ps\0GaokunWifiPs\0"
            package.validate_gpu_options(package.effective(f"gk-wifi-ps={value}"), kernel)

    def test_dcvs_video_option_and_kernel_support(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertEqual(package.DCVS_VIDEO, "gk-dcvs-video")
        self.assertIn(package.DCVS_VIDEO, package.EXPERIMENTS)
        self.assertNotIn("gk-dcvs-video", self.arguments(daily))
        self.assertNotIn("gk-dcvs-video", profile)
        self.assertNotIn("gk-dcvs-video", self.arguments(UBWC))
        for value in ("0", "1"):
            self.assertEqual(self.arguments(f"{UBWC} gk-dcvs-video={value}")["gk-dcvs-video"], value)
            self.assertEqual(package.options(f"gk-dcvs-video={value}")["gk-dcvs-video"], value)
        for bad in ("gk-dcvs-video=2", "gk-dcvs-video=yes", "gk-dcvs-video=", "gk-dcvs-video=0 gk-dcvs-video=1"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                package.options(bad)

        kernel = mock.Mock()
        # Omitting gk-dcvs-video keeps old kernels valid without reading bytes.
        package.validate_gpu_options({}, kernel)
        kernel.read_bytes.assert_not_called()

        # Both gk-dcvs-video=0 and gk-dcvs-video=1 require a capable kernel carrying both markers.
        for value in ("0", "1"):
            for stale in (b"", b"gk-dcvs-video\0", b"vcalm=%u"):
                kernel.read_bytes.return_value = stale
                with self.subTest(value=value, stale=stale), self.assertRaises(ValueError):
                    package.validate_gpu_options(package.effective(f"gk-dcvs-video={value}"), kernel)
            kernel.read_bytes.return_value = b"gk-dcvs-video\0vcalm=%u"
            package.validate_gpu_options(package.effective(f"gk-dcvs-video={value}"), kernel)

    def test_hw_cursor_option_and_kernel_support(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertEqual(package.HW_CURSOR, "gk-hw-cursor")
        self.assertIn(package.HW_CURSOR, package.EXPERIMENTS)
        self.assertNotIn("gk-hw-cursor", self.arguments(daily))
        self.assertNotIn("gk-hw-cursor", profile)
        self.assertNotIn("gk-hw-cursor", self.arguments(UBWC))
        for value in ("0", "1", "2"):
            self.assertEqual(self.arguments(f"{UBWC} gk-hw-cursor={value}")["gk-hw-cursor"], value)
            self.assertEqual(package.options(f"gk-hw-cursor={value}")["gk-hw-cursor"], value)
        for bad in ("gk-hw-cursor=3", "gk-hw-cursor=02", "gk-hw-cursor=yes", "gk-hw-cursor=", "gk-hw-cursor=0 gk-hw-cursor=1"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                package.options(bad)

        kernel = mock.Mock()
        # Omitting gk-hw-cursor keeps old kernels valid without reading bytes.
        package.validate_gpu_options({}, kernel)
        kernel.read_bytes.assert_not_called()

        # gk-hw-cursor=0 and gk-hw-cursor=1 require base markers; gk-hw-cursor=2
        # additionally requires read-only diagnostic mode markers so an older kernel
        # cannot accidentally treat =2 as active mode.
        for value in ("0", "1"):
            for stale in (b"", b"gk-hw-cursor\0", b"GaokunDpuCursor\0"):
                kernel.read_bytes.return_value = stale
                with self.subTest(value=value, stale=stale), self.assertRaises(ValueError):
                    package.validate_gpu_options(package.effective(f"gk-hw-cursor={value}"), kernel)
            kernel.read_bytes.return_value = b"gk-hw-cursor\0GaokunDpuCursor\0"
            package.validate_gpu_options(package.effective(f"gk-hw-cursor={value}"), kernel)

        for stale in (
            b"",
            b"gk-hw-cursor\0GaokunDpuCursor\0",
            b"gk-hw-cursor\0GaokunDpuCursor\0mode=diag",
            b"gk-hw-cursor\0GaokunDpuCursor\0VBIF ok=%u",
        ):
            kernel.read_bytes.return_value = stale
            with self.subTest(value="2", stale=stale), self.assertRaises(ValueError):
                package.validate_gpu_options(package.effective("gk-hw-cursor=2"), kernel)
        kernel.read_bytes.return_value = b"gk-hw-cursor\0GaokunDpuCursor\0mode=diag\0VBIF ok=%u"
        package.validate_gpu_options(package.effective("gk-hw-cursor=2"), kernel)

if __name__ == "__main__":
    unittest.main()
