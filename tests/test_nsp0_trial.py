#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Offline verification for SC8280XP NSP0/CDSP0 (PAS 18) UEFI preload."""
from __future__ import annotations

from hashlib import sha256
import os
from pathlib import Path
import struct
import subprocess as sp
import sys
import tempfile
import tomllib
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tests"))
sys.path.insert(0, str(ROOT / "tools/_lib"))
sys.path.insert(0, str(ROOT / "tools"))

from build_adsp_efi import (
    MAX_METADATA_BYTES,
    NSP0_FW_BYTES,
    NSP0_MEM_SIZE,
    build as build_dsp_efi,
    check_pil_elf,
    read_verified,
)
import device_install as inst
import efi_pair
from esp_export import nsp0_menu, slpi_menu, speaker_menu
from nvme_esp_tool import _menu_paths
from paths import BUILD, firmware_file

NSP0_SHA256 = "5934adcf21028401756f373fb2fc4b74bc56973f3f700c8a68952ef95897cac8"
CDSPR_JSN_SHA256 = "6d01cd7dce745204d5de20efe57e2511149ca2a5b48ee562fbedefda573ca465"
CDSPR_JSN_BYTES = 513
NSP0_CARVEOUT_BASE = 0x8A100000
GPU_ZAP_BASE = 0x8BF00000


def make_synthetic_pil_elf(
    *,
    meta_sizes: tuple[int, ...] = (0x254, 0x1C40),
    load_segments: tuple[tuple[int, int, int], ...] = (
        (0x89F00000, 0x1000, 0x00100000),
        (0x8A000000, 0x2000, 0x01D00000),
    ),
) -> bytes:
    """Build a minimal valid little-endian ELF32 image matching qebspil fw.c."""
    phnum = len(meta_sizes) + len(load_segments)
    phoff = 52
    data_off = ((phoff + phnum * 32) + 0xFFF) & ~0xFFF
    phdrs = bytearray()
    payload = bytearray(data_off)

    for msz in meta_sizes:
        off = len(payload)
        payload.extend(b"\xA5" * msz)
        phdrs.extend(struct.pack("<IIIIIIII", 0, off, 0, 0, msz, msz, 0, 0x1000))

    for paddr, filesz, memsz in load_segments:
        off = len(payload)
        payload.extend(b"\x5A" * filesz)
        phdrs.extend(struct.pack("<IIIIIIII", 1, off, paddr, paddr, filesz, memsz, 5, 0x1000))

    ehdr = struct.pack(
        "<16sHHIIIIIHHHHHH",
        b"\x7fELF\x01\x01\x01" + b"\x00" * 9,
        2,          # ET_EXEC
        0xA4,       # EM_HEXAGON
        1,          # EV_CURRENT
        load_segments[0][0] if load_segments else 0,
        phoff,
        0,
        0,
        52,
        32,
        phnum,
        0,
        0,
        0,
    )
    payload[0:52] = ehdr
    payload[phoff : phoff + len(phdrs)] = phdrs
    return bytes(payload)


class Nsp0TrialTest(unittest.TestCase):
    def test_lock_pin_and_verify(self):
        lock = tomllib.loads((ROOT / "pins/sources.lock.toml").read_text())
        fw = lock["nsp0"]["firmware"]
        self.assertEqual(fw["sha256"], NSP0_SHA256)
        self.assertEqual(fw["bytes"], NSP0_FW_BYTES)
        self.assertIn("qccdsp8280.mbn", fw["source"])
        pd_map = lock["nsp0"]["pd_map"]
        self.assertEqual(pd_map["sha256"], CDSPR_JSN_SHA256)
        self.assertEqual(pd_map["bytes"], CDSPR_JSN_BYTES)
        self.assertIn("cdspr.jsn", pd_map["source"])

        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "qccdsp8280.mbn"
            with self.assertRaises(SystemExit):
                read_verified(bad, "nsp0", NSP0_FW_BYTES, "NSP0", "--nsp0-firmware qccdsp8280.mbn")
            bad.write_bytes(b"\x00" * 1024)
            with self.assertRaises(ValueError):
                read_verified(bad, "nsp0", NSP0_FW_BYTES, "NSP0", "--nsp0-firmware qccdsp8280.mbn")

    def test_pil_elf_relocation_fit_and_rejection(self):
        # Exact SC8280XP qccdsp8280.mbn relocation geometry:
        # 0x89f00000..0x8bd00000 (30 MiB) -> relocated onto 0x8a100000..0x8bf00000.
        good = make_synthetic_pil_elf()
        info = check_pil_elf(good, NSP0_MEM_SIZE)
        self.assertEqual(info["meta_bytes"], 0x254 + 0x1C40)
        self.assertLessEqual(info["meta_bytes"], MAX_METADATA_BYTES)
        self.assertEqual(info["min_paddr"], 0x89F00000)
        self.assertEqual(info["max_paddr"], 0x8BD00000)
        self.assertEqual(info["load_span"], NSP0_MEM_SIZE)
        self.assertEqual(NSP0_CARVEOUT_BASE + info["load_span"], GPU_ZAP_BASE)

        # Reject 1 byte past 30 MiB carveout (would encroach pil_gpu_mem 0x8bf00000).
        too_wide = make_synthetic_pil_elf(
            load_segments=((0x89F00000, 0x1000, NSP0_MEM_SIZE + 0x1000),)
        )
        with self.assertRaises(ValueError):
            check_pil_elf(too_wide, NSP0_MEM_SIZE)

        # Reject PT_NULL metadata exceeding qebspil's 4-page (16 KiB) buffer.
        too_much_meta = make_synthetic_pil_elf(meta_sizes=(MAX_METADATA_BYTES + 4,))
        with self.assertRaises(ValueError):
            check_pil_elf(too_much_meta, NSP0_MEM_SIZE)

        # Reject zero metadata, filesz > memsz, 32-bit paddr wrap, truncated file, bad magic.
        for bad in (
            make_synthetic_pil_elf(meta_sizes=()),
            make_synthetic_pil_elf(load_segments=((0x89F00000, 0x2000, 0x1000),)),
            make_synthetic_pil_elf(load_segments=((0xFFFFF000, 0x1000, 0x2000),)),
            good[:-1],
            b"\x00" * 64,
        ):
            with self.assertRaises(ValueError):
                check_pil_elf(bad, NSP0_MEM_SIZE)

    def test_nsp0_menu_and_budget_rules(self):
        daily = (
            '[boot]\ndefault = "d31"\n[[entry]]\nid = "d31"\ntype = "xnu"\n'
            'path = "Payloads/kernel-d31.macho"\n'
            'args = "gkh=8 gpu-addon=1 gk-vfw=1 gk-vt=1"\n'
        ).encode()

        # Standalone Nsp0Trial.efi menu: 0 B added to unixnu.toml args, +14 B EFI handoff.
        nmenu = nsp0_menu(daily)
        self.assertNotIn(b"gk-spk=", nmenu)
        self.assertNotIn(b"gk-adsp-pre=", nmenu)
        self.assertNotIn(b"gk-slpi-pre=", nmenu)
        self.assertNotIn(b"gk-nsp0-pre=", nmenu)
        npaths = _menu_paths(nmenu)
        self.assertIn("EFI/UniXNU/Payloads/Nsp0Trial.efi", npaths)
        self.assertEqual(len(npaths), 6)
        self.assertTrue(all("rw2" in p for p in npaths if ".macho" in p))

        # Exact 935 B cap across single (+14 B), dual (+28 B), and triple (+42 B) handoffs.
        def mk_daily(nbytes: int) -> bytes:
            return (
                '[boot]\ndefault = "d31"\n[[entry]]\nid = "d31"\ntype = "xnu"\n'
                f'path = "Payloads/kernel-d31.macho"\nargs = "{"a" * nbytes}"\n'
            ).encode()

        nsp0_menu(mk_daily(921))  # 921 + 14 == 935
        with self.assertRaises((ValueError, SystemExit)):
            nsp0_menu(mk_daily(922))
        speaker_menu(mk_daily(898), nsp0=True)  # 898 + 9 (" gk-spk=1") + 28 == 935
        with self.assertRaises((ValueError, SystemExit)):
            speaker_menu(mk_daily(899), nsp0=True)
        speaker_menu(mk_daily(884), slpi=True, nsp0=True)  # 884 + 9 + 42 == 935
        with self.assertRaises((ValueError, SystemExit)):
            speaker_menu(mk_daily(885), slpi=True, nsp0=True)

        # Spoof rejection on all three menu builders & _menu_paths validator.
        for bad_tok in (b"gk-nsp0-pre=0", b"gk-slpi-pre=0", b"gk-adsp-pre=0", b"gk-spk=1", b"gk-mic=1"):
            with self.assertRaises((ValueError, SystemExit)):
                nsp0_menu(daily.replace(b"gkh=8", bad_tok))
        with self.assertRaises((ValueError, SystemExit)):
            speaker_menu(daily.replace(b"gkh=8", b"gk-nsp0-pre=0"))
        with self.assertRaises((ValueError, SystemExit)):
            slpi_menu(daily.replace(b"gkh=8", b"gk-nsp0-pre=0"))
        for altered in (
            nmenu.replace(b"gk-vfw=1", b"gk-nsp0-pre=0"),
            nmenu.replace(b"gk-vfw=1", b"gk-slpi-pre=0"),
            nmenu.replace(b"gk-vfw=1", b"gk-adsp-pre=0"),
            nmenu.replace(b"gk-vfw=1", b"gk-spk=1"),
        ):
            with self.assertRaises(ValueError):
                _menu_paths(altered)

        # device_install.check_adsp_trial rejects gk-nsp0-pre / gk-slpi-pre spoofing too.
        from test_efi_pair import sample

        with tempfile.TemporaryDirectory() as tmp:
            app = Path(tmp) / "AdspTrial.efi"
            menu_file = Path(tmp) / "unixnu.toml"
            app.write_bytes(sample(10))
            keep = {
                f"EFI/UniXNU/Payloads/kernel-{name}.macho{suffix}": "a" * 64
                for name in ("d31", "rw2")
                for suffix in ("", ".adt", ".vroot", ".gpuaddon", ".trustcache")
            }
            both = {**keep, inst.ADSP_TRIAL: inst.digest(app)}
            for bad_flag in ("gk-nsp0-pre=0", "gk-slpi-pre=0"):
                menu_file.write_text(
                    '[boot]\ndefault = "audio"\n'
                    f'[[entry]]\nid = "audio"\ntype = "efi"\ntitle = "Audio"\n'
                    f'path = "Payloads/AdspTrial.efi"\nargs = "gkh=8 {bad_flag}"\n'
                    '[[entry]]\nid = "d31"\ntype = "xnu"\npath = "Payloads/kernel-d31.macho"\n'
                )
                with self.assertRaises(ValueError):
                    inst.check_adsp_trial(app, keep, both, {inst.MENU: menu_file}, [], [inst.ADSP_TRIAL])

    def test_nsp0_host_c_harnesses_under_asan(self):
        flags = [
            "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
        ]
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            efi_bin = work / "adsp_efi_host"
            sp.run(
                ["xcrun", "clang", "-std=c11", *flags, ROOT / "tests/adsp_efi_host.c", "-o", efi_bin],
                check=True,
            )
            out = sp.check_output([efi_bin], text=True)
            self.assertIn("PASS ADSP+SLPI+NSP0", out)

            stubs = work / "efi_stubs"
            stubs.mkdir()
            for hdr in ("efi.h", "efilib.h", "UniXNULoader.h", "qebspil.h"):
                (stubs / hdr).write_text("/* host test mock provided by adsp_trial_host.c */\n")
            for tag, ha, hs, hn in (
                ("nsp0", 0, 0, 1),
                ("adsp_nsp0", 1, 0, 1),
                ("slpi_nsp0", 0, 1, 1),
                ("all3", 1, 1, 1),
            ):
                exe = work / f"trial_{tag}"
                sp.run(
                    [
                        "xcrun", "clang", "-std=c11", "-fshort-wchar", *flags,
                        f"-DGK_HAS_ADSP={ha}", f"-DGK_HAS_SLPI={hs}", f"-DGK_HAS_NSP0={hn}",
                        "-I", stubs, "-I", ROOT / "efi/adsp",
                        ROOT / "tests/adsp_trial_host.c", "-o", exe,
                    ],
                    check=True,
                )
                sp.run([exe], check=True)

    def test_real_nsp0_firmware_and_offline_efi_build_if_present(self):
        """When pinned qccdsp8280.mbn + qebspil exist locally, verify exact ELF32 fit
        and build a real offline ARM64 PE/COFF Nsp0Trial.efi (zero hardware/ESP touch)."""
        fw_path = firmware_file("qccdsp8280.mbn")
        if not fw_path.is_file():
            self.skipTest("qccdsp8280.mbn not staged locally (set GK3_FIRMWARE_DIR to verify)")

        blob = read_verified(fw_path, "nsp0", NSP0_FW_BYTES, "NSP0", "--nsp0-firmware qccdsp8280.mbn")
        info = check_pil_elf(blob, NSP0_MEM_SIZE)
        self.assertEqual(info["min_paddr"], 0x89F00000)
        self.assertEqual(info["max_paddr"], 0x8BD00000)
        self.assertEqual(info["load_span"], NSP0_MEM_SIZE)
        self.assertEqual(info["meta_bytes"], 7828)
        self.assertEqual(info["load_segments"], 15)

        cdspr_path = fw_path.with_name("cdspr.jsn")
        if cdspr_path.is_file():
            cdspr = cdspr_path.read_bytes()
            self.assertEqual(len(cdspr), CDSPR_JSN_BYTES)
            self.assertEqual(sha256(cdspr).hexdigest(), CDSPR_JSN_SHA256)

        # Locate cached qebspil + mu_basecore feeds (read-only) to build real ARM64 PE/COFF in /tmp.
        efi_build = Path(os.environ["GK3_EFI_BUILD_DIR"]).expanduser().resolve() if os.environ.get("GK3_EFI_BUILD_DIR") else BUILD
        qeb = efi_build / "efi/sources/qebspil"
        if not (qeb / ".git").exists():
            self.skipTest("qebspil source checkout not cached locally")
        if not list((efi_build / "gaokun3/feeds").glob("mu_basecore-*")):
            self.skipTest("mu_basecore feed not cached locally")

        lld = os.getenv("LLD_LINK", "lld-link")
        if sp.run(["which", lld], stdout=sp.DEVNULL, stderr=sp.DEVNULL).returncode != 0:
            self.skipTest("lld-link not installed")

        import build_adsp_efi
        import build_efi

        orig_build = build_adsp_efi.BUILD
        orig_efi_build = build_efi.BUILD
        orig_efi_dir = build_efi.EFI
        build_adsp_efi.BUILD = efi_build
        build_efi.BUILD = efi_build
        build_efi.EFI = efi_build / "efi"
        try:
            with tempfile.TemporaryDirectory(prefix="gk3_nsp0_efi_") as tmp:
                out_efi = Path(tmp) / "Nsp0Trial.efi"
                built = build_dsp_efi(None, None, qeb, out_efi, nsp0_firmware=fw_path)
                img = built.read_bytes()
                self.assertEqual(efi_pair.subsystem(img), 10)
                self.assertIn("gk-nsp0-pre=".encode("utf-16-le"), img)
                self.assertNotIn("gk-adsp-pre=".encode("utf-16-le"), img)
                self.assertNotIn("gk-slpi-pre=".encode("utf-16-le"), img)
                self.assertIn(b"qcom,sc8280xp-nsp0-pas\0", img)
                self.assertEqual(img.count(blob), 1)
                self.assertTrue((built.parent / "COPYING").is_file())
        finally:
            build_adsp_efi.BUILD = orig_build
            build_efi.BUILD = orig_efi_build
            build_efi.EFI = orig_efi_dir


if __name__ == "__main__":
    unittest.main()
