# SPDX-License-Identifier: BSD-2-Clause-Patent
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import tomllib
import unittest
import uuid
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "tools/_lib")]
import stage_fp_firmware as fw
import fp_entry2 as entry

with tempfile.TemporaryDirectory() as temp:
    layout = Path(temp) / "layout.json"
    volumes = {k: str(uuid.uuid4()) for k in ("os", "data", "app", "systemos", "container")}
    layout.write_text(json.dumps(dict(volumes, bytes=4096)))
    with mock.patch.dict(os.environ, GK3_OS="26C62", GK3_APFS_LAYOUT=str(layout)):
        # The transitive Wi-Fi build imports fcntl. These option tests never run it.
        imports = {"fcntl": mock.Mock(spec=[])} if os.name == "nt" else {}
        with mock.patch.dict(sys.modules, imports):
            import device_package as pkg


class Fingerprint(unittest.TestCase):
    def test_opt_in(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-fp", pkg.effective(daily))
        for v in ("0", "1"):
            flags = daily + " gk-fp=" + v
            self.assertEqual(pkg.effective(flags)["gk-fp"], v)
            self.assertIn("gk-fp=" + v, pkg.compact(flags).split())
        for flags in ("gk-fp=01", "gk-fp=2", "gk-fp=1 gk-fp=0"):
            with self.assertRaises(ValueError):
                pkg.options(flags)

    def test_markers(self):
        kernel = mock.Mock()
        pkg.validate_fp_options({"gk-fp": "0"}, kernel)
        with self.assertRaisesRegex(ValueError, "reserved"):
            pkg.validate_fp_options({"gk-fp": "1"}, kernel)
        kernel.read_bytes.assert_not_called()
        kernel.read_bytes.return_value = b"gk-fp\0gaokun_fp\0"
        with self.assertRaises(ValueError):
            pkg.validate_fp_options({"gk-fp": "1"}, kernel, entry2=True)
        kernel.read_bytes.return_value = b"gk-fp\0gaokun_fp\0GaokunFingerprintUserClient\0 abi=2 "
        with self.assertRaises(ValueError):
            pkg.validate_fp_options({"gk-fp": "1"}, kernel, entry2=True)
        kernel.read_bytes.return_value = b"gk-fp\0gaokun_fp\0GaokunFingerprintUserClient\0" + pkg.FP_ABI_MARKER
        pkg.validate_fp_options({"gk-fp": "1"}, kernel, entry2=True)

    def test_release_menu(self):
        flags = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        with tempfile.TemporaryDirectory() as temp, mock.patch.object(pkg, "B", Path(temp)):
            # Reconstruct the pinned LF bytes also on autocrlf checkouts.
            name = "D30-Screen.toml"
            (Path(temp) / name).write_bytes((ROOT / "board" / name).read_bytes().replace(b"\r\n", b"\n"))
            old = pkg.menu(flags=flags, single=True)
            trial = pkg.menu(flags=flags + " gk-fp=1", single=True)
            new = entry.combine(old, trial, "Payloads/fp-0123456789ab.macho")
            self.assertTrue(new.startswith(old))
            cfg = tomllib.loads(new.decode())
            self.assertEqual(cfg["entry"][0]["id"], cfg["boot"]["default"])
            self.assertIn("gk-fp=1", cfg["entry"][1]["args"].split())

    def test_daily_isolation(self):
        daily = (b'[boot]\ndefault = "daily"\n[[driver]]\npath = "Drivers/DarwinBoot.efi"\n'
                 b'[[entry]]\nid = "daily"\ntype = "xnu"\n'
                 b'path = "Payloads/kernel-d31.macho"\nargs = "gk3=1"\n')
        trial = daily.replace(b"gk3=1", b"gk3=1 gk-fp=1")
        path = "Payloads/fp-0123456789ab.macho"
        after = entry.combine(daily, trial, path)
        for before in (trial, daily.replace(b"gk3=1", b"gk-fp=0 gk-fp=0"),
                       daily.replace(entry.SOURCE.encode(), path.upper().encode()),
                       daily.replace(entry.SOURCE.encode(), ("Payloads/../" + path).encode()),
                       after.replace(b"gk-fp=1", b"gk-fp=1 gk-fp=0")):
            with self.subTest(before=before), self.assertRaises(ValueError):
                entry.combine(before, trial, path)
        for bad in (entry.SOURCE, "Payloads/../fp-0123456789ab.macho"):
            self.assertRaises(ValueError, entry.combine, daily, trial, bad)

    def test_second_entry(self):
        with tempfile.TemporaryDirectory() as temp:
            esp, export = (Path(temp) / name for name in ("esp", "export"))
            first = (b'[boot]\ndefault = "daily"\ntimeout = 5\n'
                     b'[[driver]]\npath = "Drivers/DarwinBoot.efi"\n'
                     b'[[entry]]\nid = "daily"\ntype = "xnu"\n'
                     b'path = "Payloads/kernel-d31.macho"\nargs = "gk3=1"\n')
            trial = first.replace(b"gk3=1", b"gk3=1 gk-fp=1")
            files = {entry.MENU: trial, "EFI/BOOT/BOOTAA64.EFI": b"loader",
                     "EFI/UniXNU/Drivers/DarwinBoot.efi": b"darwin",
                     "EFI/UniXNU/Drivers/Gaokun3SlBounce.efi": b"bounce"}
            for suffix in entry.EXTENSIONS:
                files["EFI/UniXNU/" + entry.SOURCE + suffix] = entry.ABI_MARKER + b"GaokunFingerprintUserClient"
            for name, data in files.items():
                for root in (esp, export):
                    path = root / name
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_bytes(data if root == export or "Payloads/" not in name else b"daily")
            menu = esp / entry.MENU
            menu.write_bytes(first)
            manifest = "".join(f"{entry.digest(data)}  {name}\n" for name, data in files.items())
            (export / "SHA256SUMS").write_text(manifest + manifest)
            with self.assertRaisesRegex(ValueError, "duplicate manifest"):
                entry.install(export, esp, True)
            self.assertEqual(menu.read_bytes(), first)
            (export / "SHA256SUMS").write_text(manifest)
            entry.install(export, esp)
            self.assertEqual(menu.read_bytes(), first)
            self.assertFalse(list(menu.parent.glob("*.bak")))
            entry.install(export, esp, True)
            after = menu.read_bytes()
            self.assertTrue(after.startswith(first))
            cfg = tomllib.loads(after.decode())
            self.assertEqual(cfg["boot"]["default"], "daily")
            self.assertEqual(cfg["entry"][1]["args"], "gk3=1 gk-fp=1")
            self.assertEqual(next(menu.parent.glob("*.bak")).read_bytes(), first)
            for suffix in entry.EXTENSIONS:
                self.assertEqual((menu.parent / (entry.SOURCE + suffix)).read_bytes(), b"daily")
            entry.install(export, esp, True)
            self.assertEqual(menu.read_bytes(), after)
            self.assertEqual(entry.combine(after, trial, cfg["entry"][1]["path"]), after)
            self.assertRaises(ValueError, entry.combine, after.replace(b"gk-fp=1", b"gk-fp=0"),
                              trial, cfg["entry"][1]["path"])
            (export / entry.MENU).write_bytes(first)
            self.assertRaises(ValueError, entry.install, export, esp, True)
            self.assertEqual(menu.read_bytes(), after)
            # Stale ABI (abi=2) kernel must be rejected.
            stale_kernel = b" abi=2 GaokunFingerprintUserClient"
            (export / entry.MENU).write_bytes(trial)
            (export / ("EFI/UniXNU/" + entry.SOURCE)).write_bytes(stale_kernel)
            stale_files = dict(files)
            stale_files["EFI/UniXNU/" + entry.SOURCE] = stale_kernel
            stale_manifest = "".join(f"{entry.digest(d)}  {n}\n" for n, d in stale_files.items())
            (export / "SHA256SUMS").write_text(stale_manifest)
            with self.assertRaisesRegex(ValueError, f"abi={entry.ABI_VERSION}"):
                entry.install(export, esp, False)

    def test_abi_marker_consistency(self):
        abi_hdr = (ROOT / "board/gaokun3/native/GaokunFpAbi.h").read_text()
        m = re.search(r"#define\s+GKFP_ABI_VERSION\s+(\d+)", abi_hdr)
        self.assertIsNotNone(m)
        hdr_ver = int(m.group(1))
        self.assertEqual(pkg.FP_ABI_VERSION, hdr_ver)
        self.assertEqual(entry.ABI_VERSION, hdr_ver)
        self.assertEqual(pkg.FP_ABI_MARKER, entry.ABI_MARKER)
        src = (ROOT / "board/gaokun3/native/GaokunFingerprint.cpp").read_text()
        self.assertIn("GKFP_ABI_TOKEN", src)
        self.assertNotIn(" abi=2 ", src)
        # If a real compiled kernel object exists in .build, verify its literal marker.
        for obj in (ROOT / ".build").glob("**/GaokunFingerprint.late.o"):
            raw = obj.read_bytes()
            self.assertIn(entry.ABI_MARKER, raw)
            self.assertIn(b"GaokunFingerprintUserClient", raw)

    def test_hash_pins(self):
        src = (ROOT / "board/gaokun3/native/GaokunFingerprint.cpp").read_text()
        for name, (length, digest) in fw.FILES.items():
            symbol = "taHash" if name.endswith(".mbn") else "cfgHash"
            body = src.split(symbol + "[32] = {")[1].split("}")[0]
            self.assertEqual("".join(re.findall(r"0x(..)", body)), digest)
            self.assertIn("/private/var/ngpu/fingerprint/" + name, src)
            self.assertGreater(length, 0)

    def test_staging(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            src = root / "dummy"
            src.write_bytes(b"abc")
            files = {"dummy": (3, hashlib.sha256(b"abc").hexdigest())}
            with mock.patch.object(fw, "FILES", files):
                fw.stage(root, fw.verify(root))
                self.assertEqual((root / "private/var/ngpu/fingerprint/dummy").read_bytes(), b"abc")
                for data in (b"ab", b"abd"):
                    src.write_bytes(data)
                    with self.assertRaises(ValueError):
                        fw.verify(root)


if __name__ == "__main__":
    unittest.main()
