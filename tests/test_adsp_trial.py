# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
from test_efi_pair import sample
import device_install as inst

DAILY = """[[entry]]
id = "d31"
type = "xnu"
path = "Payloads/kernel-d31.macho"
"""
TEST = """[[entry]]
id = "audio"
type = "efi"
title = "Audio"
path = "Payloads/AdspTrial.efi"
args = "gkh=8"
"""
MENU = '[boot]\ndefault = "audio"\n' + TEST + DAILY


class AudioTrial(unittest.TestCase):
    def test_export_menu(self):
        sys.path.insert(0,str(ROOT/"tools"))
        from esp_export import speaker_menu, slpi_menu
        from nvme_esp_tool import _menu_paths
        source=('[boot]\ndefault = "d31"\n'+DAILY+'args = "gkh=8 gpu-addon=1 gk-vfw=1 gk-vt=1"\n').encode()
        menu=speaker_menu(source)
        self.assertNotIn(b"gk-mic=",menu)
        self.assertEqual(speaker_menu(source,microphone=True),menu.replace(b"gk-spk=1",b"gk-spk=1 gk-mic=1"))
        self.assertEqual(speaker_menu(source,slpi=True),menu)
        with self.assertRaises((ValueError,SystemExit)):
            speaker_menu(source.replace(b"gkh=8",b"gk-mic=1"),microphone=True)
        with self.assertRaises((ValueError,SystemExit)):
            speaker_menu(source.replace(b"gkh=8",b"gk-slpi-pre=0"))
        with self.assertRaises((ValueError,SystemExit)):
            speaker_menu(source.replace(b"gkh=8",b"x=" + b"a"*903),microphone=True)
        # Exact 935 B cap including EFI handoff: ADSP-only (+14 B) vs ADSP+SLPI (+28 B)
        base_ok = ('[boot]\ndefault = "d31"\n'+DAILY+f'args = "{"a"*912}"\n').encode()
        speaker_menu(base_ok)  # 912 + 9 (" gk-spk=1") + 14 (" gk-adsp-pre=0") = 935
        with self.assertRaises((ValueError,SystemExit)):
            speaker_menu(base_ok, slpi=True)  # 912 + 9 + 28 = 949 > 935
        both_ok = ('[boot]\ndefault = "d31"\n'+DAILY+f'args = "{"a"*898}"\n').encode()
        speaker_menu(both_ok, slpi=True)  # 898 + 9 + 28 = 935
        with self.assertRaises((ValueError,SystemExit)):
            speaker_menu(('[boot]\ndefault = "d31"\n'+DAILY+f'args = "{"a"*899}"\n').encode(), slpi=True)
        paths=_menu_paths(menu)
        self.assertIn("EFI/UniXNU/Payloads/AdspTrial.efi",paths)
        self.assertEqual(len(paths),6)
        self.assertTrue(all("rw2" in name for name in paths if ".macho" in name))
        for altered in (menu.replace(b"gk-spk=1",b"gk-spk=0"),
                        menu.replace(b"gk-vfw=1",b"gk-adsp-pre=0"),
                        menu.replace(b"gk-vfw=1",b"gk-slpi-pre=0"),
                        menu.replace(b"AdspTrial",b"OtherApp")):
            with self.assertRaises(ValueError):
                _menu_paths(altered)
        with self.assertRaises((ValueError,SystemExit)):
            speaker_menu(source.replace(b"gkh=8",b"gaokun-usb-store=2"))

        # SLPI-only menu: 0 B added to unixnu.toml args, strict <= 935 B with +14 B handoff
        smenu = slpi_menu(source)
        self.assertNotIn(b"gk-spk=", smenu)
        self.assertNotIn(b"gk-adsp-pre=", smenu)
        self.assertNotIn(b"gk-slpi-pre=", smenu)
        spaths = _menu_paths(smenu)
        self.assertIn("EFI/UniXNU/Payloads/SlpiTrial.efi", spaths)
        self.assertEqual(len(spaths), 6)
        self.assertTrue(all("rw2" in name for name in spaths if ".macho" in name))
        slpi_menu(('[boot]\ndefault = "d31"\n'+DAILY+f'args = "{"a"*921}"\n').encode())  # 921 + 14 = 935
        with self.assertRaises((ValueError,SystemExit)):
            slpi_menu(('[boot]\ndefault = "d31"\n'+DAILY+f'args = "{"a"*922}"\n').encode())
        for bad_tok in (b"gk-slpi-pre=0", b"gk-adsp-pre=0", b"gk-spk=1", b"gk-mic=1", b"gaokun-usb-store=2"):
            with self.assertRaises((ValueError,SystemExit)):
                slpi_menu(source.replace(b"gkh=8", bad_tok))
        for altered in (smenu.replace(b"gk-vfw=1", b"gk-slpi-pre=0"),
                        smenu.replace(b"gk-vfw=1", b"gk-adsp-pre=0"),
                        smenu.replace(b"gk-vfw=1", b"gk-spk=1")):
            with self.assertRaises(ValueError):
                _menu_paths(altered)

    def test_slpi_lock_pin_and_verify(self):
        import tomllib
        sys.path.insert(0, str(ROOT / "tools"))
        from build_adsp_efi import SLPI_FW_BYTES, read_verified
        lock = tomllib.loads((ROOT / "pins/sources.lock.toml").read_text())
        slpi = lock["slpi"]["firmware"]
        self.assertEqual(slpi["sha256"], "9c1ce6f51fc51b624906966b2ca3865f51b8922df07c22262f831aa923c51cad")
        self.assertIn("qcslpi8280.mbn", slpi["source"])
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "qcslpi8280.mbn"
            with self.assertRaises(SystemExit):
                read_verified(bad, "slpi", SLPI_FW_BYTES, "SLPI", "--slpi-firmware qcslpi8280.mbn")
            bad.write_bytes(b"\x00" * 1024)
            with self.assertRaises(ValueError):
                read_verified(bad, "slpi", SLPI_FW_BYTES, "SLPI", "--slpi-firmware qcslpi8280.mbn")

    def test_complete_slot_and_rollback(self):
        with tempfile.TemporaryDirectory() as tmp:
            image=Path(tmp)/"AdspTrial.efi"
            image.write_bytes(sample(10))
            cfg=Path(tmp)/"unixnu.toml"
            cfg.write_text(MENU.replace("d31","rw5"))
            names=("",".adt",".trustcache",".gpuaddon",".vroot")
            old={f"EFI/UniXNU/Payloads/kernel-rw5.macho{suffix}":"d"*64 for suffix in names}
            new={**old,**{k.replace("rw5","rw2"):"e"*64 for k in old},inst.ADSP_TRIAL:inst.digest(image)}
            delta=list(new.keys()-old.keys())
            inst.check_adsp_trial(image,old,new,{inst.MENU:cfg},[],delta)
            bad=dict(new)
            bad.pop("EFI/UniXNU/Payloads/kernel-rw2.macho.adt")
            with self.assertRaises(ValueError):
                inst.check_adsp_trial(image,old,bad,{inst.MENU:cfg},[],list(bad.keys()-old.keys()))
            cfg.write_text('[boot]\ndefault = "rw5"\n'+DAILY.replace("d31","rw5"))
            inst.check_adsp_trial(image,new,old,{inst.MENU:cfg},delta,[])

    def test_pair(self):
        with tempfile.TemporaryDirectory() as tmp:
            app = Path(tmp)/"AdspTrial.efi"
            menu = Path(tmp)/"unixnu.toml"
            app.write_bytes(sample(10))
            keep = {f"EFI/UniXNU/Payloads/kernel-{name}.macho{suffix}": "a"*64
                    for name in ("d31", "rw2")
                    for suffix in ("", ".adt", ".vroot", ".gpuaddon", ".trustcache")}
            both = {**keep, inst.ADSP_TRIAL: inst.digest(app)}

            def plan(text, adding=True, table=both):
                menu.write_text(text)
                args = (keep, table, [], [inst.ADSP_TRIAL]) if adding else (table, keep, [inst.ADSP_TRIAL], [])
                inst.check_adsp_trial(app, args[0], args[1], {inst.MENU:menu}, *args[2:])

            plan(MENU)
            plan('[boot]\ndefault = "d31"\n'+DAILY, False)
            for bad in (MENU.replace(DAILY, ""), MENU+DAILY, MENU.replace('type = "efi"', 'type = "xnu"'),
                        MENU.replace("gkh=8", "gk-adsp-pre=0"), MENU.replace("AdspTrial.efi", "DarwinBoot.efi"),
                        MENU.replace("gkh=8", "gaokun-bt-probe=1")):
                with self.subTest(bad=bad), self.assertRaises(ValueError):
                    plan(bad)
            with self.assertRaises(ValueError):
                plan(MENU, False)
            with self.assertRaises(ValueError):
                plan(MENU, table={**both,next(iter(keep)): "b"*64})
            with self.assertRaises(ValueError):
                plan(MENU, table={**both,"EFI/other": "b"*64})
            app.write_bytes(sample(11))
            with self.assertRaises(ValueError):
                plan(MENU, table={**both,inst.ADSP_TRIAL: inst.digest(app)})


if __name__ == "__main__":
    unittest.main()
