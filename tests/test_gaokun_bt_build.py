# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression tests for the 26C62 Bluetooth build, with no firmware or compiler."""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
import uuid
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
sys.path.insert(0, str(ROOT / "tools"))
# Import the board tools without requiring a private 26C62 layout.
with tempfile.TemporaryDirectory() as work:
    layout = Path(work) / "layout.json"
    volumes = {key: str(uuid.uuid4()) for key in ("os", "data", "app", "systemos", "container")}
    layout.write_text(json.dumps(dict(volumes, bytes=4096)))
    with patch.dict(os.environ, GK3_OS="26C62", GK3_APFS_LAYOUT=str(layout)):
        import device
        import device_package
        import esp_export
        import kernel_board


class StopBuild(Exception):
    pass


class BluetoothBuild(unittest.TestCase):
    def test_bluetooth_does_not_promote_default_export(self):
        with tempfile.TemporaryDirectory() as directory, patch.dict(os.environ, {}, clear=True):
            out = Path(directory)
            loader = out / "tcblaunch.exe"
            loader.touch()
            args = ["esp_export.py", "--output", str(out / "esp"), "--efi-dir", directory,
                    "--tcblaunch", str(loader)]
            stable, bt = "1" * 64, "2" * 64
            with patch.object(device, "OUT", out), patch.object(device_package, "OUT", out), \
                    patch.object(esp_export.efi_pair, "read_set", return_value=(None,) * 3), \
                    patch.object(device_package, "package", side_effect=StopBuild) as package:
                os.environ["GK3_BT_TTY"] = "1"
                device._promote_candidate("stable", bt)
                self.assertFalse((out / "candidate").exists())
                self.assertEqual((out / "candidate-bt").read_text(), bt + "\n")
                with patch.object(sys, "argv", args), self.assertRaises(FileNotFoundError):
                    esp_export.main()
                package.assert_not_called()
                os.environ["GK3_BT_TTY"] = "0"
                device._promote_candidate("stable", stable)
                device._promote_candidate("spi", "3" * 64)
                os.environ["GK3_BT_TTY"] = "1"
                device._promote_candidate("stable", bt)
                self.assertEqual((out / "candidate-spi").read_text().strip(), "3" * 64)
                self.assertEqual((out / "candidate").read_text(), stable + "\n")
                for extra, expected in (([], stable), (["--package", bt], bt)):
                    with patch.object(sys, "argv", args + extra), self.assertRaises(StopBuild):
                        esp_export.main()
                    package.assert_called_once_with(reference=expected)
                    package.reset_mock()

    def test_clean_profile(self):
        with patch.dict(os.environ, {"GK3_BT_TTY": "1"}, clear=True), patch.object(os, "umask"), \
                patch.object(device, "kernel_src_pins", side_effect=StopBuild) as pins:
            with self.assertRaises(StopBuild):
                device.build()
            self.assertEqual(os.environ["GK3_BT_TTY"], "1")
            os.environ["GK3_OTHER"] = "1"
            with self.assertRaisesRegex(ValueError, "mixed build profile"):
                device.build()
            self.assertEqual(os.environ["GK3_BT_TTY"], "1")
            pins.assert_called_once()

    def test_forward_to_kernel(self):
        for env in ({}, {"GK3_BT_TTY": "1"}, {"GK3_BT_TTY": "0"}):
            with self.subTest(env=env), patch.dict(os.environ, env, clear=True), \
                    patch.object(os, "umask"), patch.object(device, "_configure_board") as configure, \
                    patch.object(device.rebuild, "configure", side_effect=StopBuild):
                configure.side_effect = lambda: self.assertNotIn("GK3_BT_TTY", os.environ)
                with self.assertRaises(StopBuild):
                    device.build()
                self.assertEqual(os.environ.get("GK3_BT_TTY"), env.get("GK3_BT_TTY"))

    def test_compile_records(self):
        record = json.dumps(dict(arguments=["clang", "-target", "arm64e", "unit.c"],
                                 file="unit.c", directory="."))
        for unit, expected in (
            ("qbt_core.c", "bsd/DEVELOPMENT/bsd_init.o.json"),
            ("gk_runtime.c", "bsd/DEVELOPMENT/bsd_init.o.json"),
            ("qbt_tty.c", "bsd/DEVELOPMENT/bsd_init.o.json"),
            ("GaokunBacklightSysctl.c", "bsd/DEVELOPMENT/bsd_init.o.json"),
            ("other.c", "osfmk/DEVELOPMENT/startup.o.json"),
            ("other.cpp", "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"),
        ):
            with self.subTest(unit=unit), patch.object(Path, "read_text", autospec=True,
                    return_value=record) as read, patch.object(kernel_board, "run") as run:
                kernel_board.kernel_cpp(Path("tree"), Path(unit), Path("out.o"), [])
                self.assertEqual(read.call_args.args[0].relative_to(
                    "tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837").as_posix(), expected)
                self.assertIn("-Werror", run.call_args.args)


if __name__ == "__main__":
    unittest.main()
