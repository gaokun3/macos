#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Assemble a bootable internal or USB ESP directory from built artifacts.

Unlike the historical device_install.py update controls (which assume a
particular GPT partition layout and the original author's EFI binary hashes),
this exporter only writes a directory tree. Copy that tree to any FAT32 ESP
(p5 / MAC27EFI on gaokun3) with the tool of your choice.
"""

from __future__ import annotations

import argparse
import hashlib
import shutil
import sys
import struct
import tomllib
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "_lib"))

from paths import ROOT, SOURCES_LOCK, firmware_file  # noqa: E402
from nvme_esp_tool import MAC27EFI_PART_GUID, wifi_paths  # noqa: E402
import efi_pair  # noqa: E402

BLS_ENTRY = "loader/entries/gaokun3-unixnu.conf"
BLS_DATA = b"title macOS 27.3.1 - UniXNU\nversion 26C91\nefi /EFI/BOOT/BOOTAA64.EFI\n"
USB_BLS_ENTRY = "loader/entries/gaokun3-usb.conf"
USB_BLS_DATA = b"title Gaokun3 USB - macOS 27.3.1\nversion 26C91\nefi /EFI/BOOT/BOOTAA64.EFI\n"
LOG_BYTES = 4 * 1024 * 1024
DAILY_FLAGS_FILE = ROOT / "board/gaokun3/daily.flags"
DEFAULT_SPEAKER_EFI = ROOT / ".build/efi/adsp/AdspTrial.efi"


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def require(value, why: str) -> None:
    if not value:
        raise SystemExit("[esp_export] " + why)


def copy_file(src: Path, dst: Path) -> None:
    require(src.is_file() and src.stat().st_size > 0, f"missing or empty input: {src}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dst)


def wifi_firmware(flags: list[str], source: Path | None) -> dict[str, bytes]:
    """Load only the pinned files named by the final menu, never a join profile."""
    paths = wifi_paths(flags)
    if not paths:
        return {}
    folder = source or firmware_file("wcn6855")
    pins = tomllib.loads(SOURCES_LOCK.read_text())["wifi_firmware"]
    images = {}
    for rel in paths:
        name = Path(rel).name
        src = folder / name
        require(src.is_file(), f"missing Wi-Fi firmware: {src}")
        data = src.read_bytes()
        require(hashlib.sha256(data).hexdigest() == pins[name], f"unexpected WCN6855 firmware: {src}")
        images[rel] = data
    return images


def trial_menu(body: bytes, mode: str) -> bytes:
    """Keep the same payload and flags, but show which device was selected."""
    text = body.decode()
    cfg = tomllib.loads(text)
    name = "USB ONLY" if mode == "2" else "NVMe + USB FALLBACK"
    for old, new in ((cfg["ui"]["title"], "Gaokun3 - " + name),
                     (cfg["entry"][0]["title"], "macOS 27.3 - " + name)):
        token = f'title = "{old}"'
        require(text.count(token) == 1, "unexpected UniXNU title")
        text = text.replace(token, f'title = "{new}"')
    # F12 and arrow keys carried over from the firmware menu can cancel
    # the countdown. Only the single-entry external menu boots immediately.
    old_timeout = cfg["boot"]["timeout"]
    text = text.replace(f"\ntimeout = {old_timeout}\n", "\ntimeout = 0\n")
    result = tomllib.loads(text)
    require(result["boot"]["timeout"] == 0, "unexpected USB menu timeout")
    require(result["entry"][0]["args"] == cfg["entry"][0]["args"], "trial arguments changed")
    return text.encode()


def account_menu(body: bytes) -> bytes:
    """Activate the paired service once, before the final DSP length check."""
    text = body.decode()
    entry, = tomllib.loads(text)["entry"]
    args = entry["args"]
    field = f'args = "{args}"'
    require(text.count(field) == 1 and not any(
        word.partition("=")[0] in ("piano-aks", "offline-key-events", "offline-keystore")
        for word in args.split()), "conflicting account service arguments")
    return text.replace(field, f'args = "{args} offline-key-events=1 piano-aks=1"').encode()


def speaker_menu(body: bytes, *, microphone: bool = True, slpi: bool = False, nsp0: bool = False) -> bytes:
    """AdspTrial chains to the RW2 kernel on the same volume."""
    text = body.decode()
    (entry,) = tomllib.loads(text)["entry"]
    flags = entry["args"]
    require(entry["type"] == "xnu" and entry["path"] == "Payloads/kernel-d31.macho" and
            not any(x.startswith(("gk-spk=", "gk-mic=", "gk-adsp-pre=", "gk-slpi-pre=", "gk-nsp0-pre=", "gaokun-usb-store=")) for x in flags.split()),
            "expected an internal XNU entry without ADSP/SLPI/NSP0 handoff parameters")
    extension = " gk-mic=1" if microphone else ""
    final_args = f"{flags} gk-spk=1{extension}"
    handoff_bytes = 14 * (1 + int(slpi) + int(nsp0))
    require(len(final_args.encode()) + handoff_bytes <= 935, "no room for the DSP preload handoff")
    for old, new in (('type = "xnu"', 'type = "efi"'),
                     ('path = "Payloads/kernel-d31.macho"', 'path = "Payloads/AdspTrial.efi"'),
                     (f'args = "{flags}"', f'args = "{final_args}"')):
        require(text.count(old) == 1, "unexpected speaker boot menu")
        text = text.replace(old, new)
    (result,) = tomllib.loads(text)["entry"]
    require(result == dict(entry, type="efi", path="Payloads/AdspTrial.efi",
                           args=final_args), "speaker entry drift")
    return text.encode()


def slpi_menu(body: bytes) -> bytes:
    """SlpiTrial chains to the RW2 kernel on the same volume without enabling ADSP."""
    text = body.decode()
    (entry,) = tomllib.loads(text)["entry"]
    flags = entry["args"]
    require(entry["type"] == "xnu" and entry["path"] == "Payloads/kernel-d31.macho" and
            not any(x.startswith(("gk-spk=", "gk-mic=", "gk-adsp-pre=", "gk-slpi-pre=", "gk-nsp0-pre=", "gaokun-usb-store=")) for x in flags.split()),
            "expected an internal XNU entry without ADSP/SLPI/NSP0 handoff parameters")
    require(len(flags.encode()) + 14 <= 935, "no room for the SLPI handoff")
    for old, new in (('type = "xnu"', 'type = "efi"'),
                     ('path = "Payloads/kernel-d31.macho"', 'path = "Payloads/SlpiTrial.efi"')):
        require(text.count(old) == 1, "unexpected SLPI boot menu")
        text = text.replace(old, new)
    (result,) = tomllib.loads(text)["entry"]
    require(result == dict(entry, type="efi", path="Payloads/SlpiTrial.efi"), "SLPI entry drift")
    return text.encode()


def nsp0_menu(body: bytes) -> bytes:
    """Nsp0Trial chains to the RW2 kernel on the same volume without enabling ADSP or SLPI."""
    text = body.decode()
    (entry,) = tomllib.loads(text)["entry"]
    flags = entry["args"]
    require(entry["type"] == "xnu" and entry["path"] == "Payloads/kernel-d31.macho" and
            not any(x.startswith(("gk-spk=", "gk-mic=", "gk-adsp-pre=", "gk-slpi-pre=", "gk-nsp0-pre=", "gaokun-usb-store=")) for x in flags.split()),
            "expected an internal XNU entry without ADSP/SLPI/NSP0 handoff parameters")
    require(len(flags.encode()) + 14 <= 935, "no room for the NSP0 handoff")
    for old, new in (('type = "xnu"', 'type = "efi"'),
                     ('path = "Payloads/kernel-d31.macho"', 'path = "Payloads/Nsp0Trial.efi"')):
        require(text.count(old) == 1, "unexpected NSP0 boot menu")
        text = text.replace(old, new)
    (result,) = tomllib.loads(text)["entry"]
    require(result == dict(entry, type="efi", path="Payloads/Nsp0Trial.efi"), "NSP0 entry drift")
    return text.encode()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--output", required=True, type=Path, help="new/empty directory to receive the ESP tree")
    ap.add_argument("--package", default=None, help="built kernel SHA-256 or candidate name (default: .build/native/candidate)")
    ap.add_argument("--efi-dir", type=Path, help="verified output of make efi-pair")
    ap.add_argument("--loader", type=Path, help="explicit UniXNU.efi for an existing loader set")
    ap.add_argument("--darwinboot", type=Path, help="matching DarwinBoot.efi")
    ap.add_argument("--slbounce", type=Path, help="matching Gaokun3SlBounce.efi")
    ap.add_argument("--wifi-fw", type=Path, help="WCN6855 binary directory (default: firmware/wcn6855)")
    ap.add_argument("--tcblaunch", required=True, type=Path, help="legacy signed tcblaunch.exe (user supplied)")
    ap.add_argument("--boot-args", default=None, help="override board flags (default: board/gaokun3/daily.flags)")
    ap.add_argument("--esp-partuuid", default=None, help="PARTUUID of the target ESP (for GK3LOG.BIN header)")
    ap.add_argument("--serial", default=None, help="optional private system serial number (8-20 ASCII alphanumeric chars) written to /device-tree/serial-number")
    ap.add_argument("--mlb-serial", default=None, help="optional private MLB serial number (12-24 ASCII alphanumeric chars, requires --serial)")
    ap.add_argument("--speaker-efi", type=Path, default=None,
                    help="override AdspTrial.efi path (auto-detected from .build/efi/adsp/AdspTrial.efi for internal boot)")
    ap.add_argument("--slpi-efi", type=Path, default=None,
                    help="SlpiTrial.efi from build_adsp_efi.py --slpi-only for an internal RW2 SLPI-only boot")
    ap.add_argument("--nsp0-efi", type=Path, default=None,
                    help="Nsp0Trial.efi from build_adsp_efi.py --nsp0-only for an internal RW2 NSP0-only boot")
    ap.add_argument("--flat-panel", action=argparse.BooleanOptionalAction,
                    help="use the full menu bar on Gaokun3 (default for 26C91). "
                         "--no-flat-panel keeps the original package artwork.")
    ap.add_argument("--no-audio", action="store_true",
                    help="disable built-in speaker/microphone AdspTrial.efi entry (diagnostics/USB only)")
    ap.add_argument("--identity", type=Path, default=None,
                    help="optional 64-byte IDENTITY.BIN v2 to personalize the exported ADT")
    args = ap.parse_args()
    boot_args = args.boot_args
    if boot_args is None:
        require(DAILY_FLAGS_FILE.is_file(), "missing daily boot profile")
        boot_args = " ".join(DAILY_FLAGS_FILE.read_text(encoding="utf-8").split())
        require(boot_args, "empty daily boot profile")
    if sum(bool(x) for x in (args.speaker_efi, args.slpi_efi, args.nsp0_efi)) > 1:
        ap.error("--speaker-efi, --slpi-efi, and --nsp0-efi are mutually exclusive (combine in AdspTrial.efi)")
    if args.no_audio and args.speaker_efi:
        ap.error("--no-audio cannot be combined with --speaker-efi")
    if args.mlb_serial and not args.serial:
        ap.error("--mlb-serial requires --serial")
    if args.identity and (args.serial or args.mlb_serial):
        ap.error("--identity cannot be combined with --serial / --mlb-serial")
    if any(x.startswith("gk-mic=") for x in boot_args.split()):
        ap.error("microphone is enabled automatically with AdspTrial.efi; omit gk-mic from --boot-args")

    out: Path = args.output.expanduser().resolve()
    require(not out.exists() or (out.is_dir() and not any(out.iterdir())),
            f"output must not exist or be empty: {out}")
    if args.efi_dir:
        if args.loader or args.darwinboot or args.slbounce:
            ap.error("--efi-dir cannot be mixed with individual EFI paths")
        files = tuple(args.efi_dir / name for name in efi_pair.NAMES)
    else:
        if not args.loader or not args.darwinboot:
            ap.error("use --efi-dir or provide both --loader and --darwinboot")
        files = (args.loader, args.darwinboot, args.slbounce or ROOT / ".build/efi/slbounce/Gaokun3SlBounce.efi")
    try:
        loader, darwinboot, slbounce = efi_pair.read_set(files, paired=bool(args.efi_dir))
    except (OSError, ValueError) as error:
        ap.error(str(error))
    require(args.tcblaunch.is_file(), f"missing legacy tcblaunch.exe: {args.tcblaunch}")

    import device_package  # noqa: E402

    name = args.package or (device_package.OUT / "candidate").read_text().strip()
    root, _ = device_package.package(reference=name)
    toml_path = root / device_package.MENU
    cfg = tomllib.loads(toml_path.read_text())
    release = cfg["entry"][0]["title"].split(" - ")[1].split()[0]
    # The menu also contains XNU-only arguments such as -v. Only the board
    # flags passed to menu() belong in its validator. Apply profile defaults.
    opts = device_package.effective(boot_args)
    trial = opts.get(device_package.USB_STORE, "0") != "0"
    require(efi_pair.usb_loader(loader) == trial,
            "use tools/build_efi.py --usb for external media and the regular loader for internal media")
    menu_path = Path(device_package.MENU)
    if trial:
        require(b"darwinboot-memory-excluded\0" in darwinboot and
                b"darwinboot-memory-outside\0" in darwinboot, "USB loader lacks memory span support")
        menu_path = menu_path.with_name(efi_pair.USB_MENU)
        require(not args.esp_partuuid, "USB trial EFI is read-only. Omit --esp-partuuid")
    if boot_args:
        device_package.validate_usb_options(opts, root / device_package.D31)
        device_package.validate_gpu_options(opts, root / device_package.D31)
        device_package.validate_video_options(opts, root / device_package.D31)
        if opts.get(device_package.HANDOFF_RETRY) == "8":
            require(opts.get(device_package.LIVE_WAKE) == "1", "gkh=8 requires gkl=1 (M9 GMEM plugin)")
        body = device_package.menu(release, single=True, flags=boot_args)
        if trial:
            body = trial_menu(body, opts[device_package.USB_STORE])
        cfg = tomllib.loads(body.decode())
    require(len(cfg["entry"]) == 1, "unixnu.toml must contain exactly one boot entry")
    entry = cfg["entry"][0]
    require(entry["path"] == "Payloads/kernel-d31.macho", "unexpected kernel payload path")
    require([d["path"] for d in cfg["driver"]] ==
            ["Drivers/Gaokun3SlBounce.efi", "Drivers/DarwinBoot.efi"], "unexpected driver order")

    trust = device_package.service_trust(device_package.OUT / name, opts) if boot_args else None
    flags = entry["args"].split()
    firmware = wifi_firmware(flags, args.wifi_fw)
    part = None
    if args.esp_partuuid:
        try:
            part = uuid.UUID(args.esp_partuuid)
        except ValueError:
            raise SystemExit("[esp_export] --esp-partuuid is not a UUID")

    preload_app = None
    preload_name = None
    kernel_bytes = (root / device_package.D31).read_bytes()
    device_package.validate_cpu_options(opts, kernel_bytes)
    if boot_args and not trial:
        from boot_profile import compact_entry
        body = compact_entry(body, kernel_bytes)
        # package() verified the linked provider against its build report.
        # Select the menu from the validated payload, even for an archived slot.
        if b"_native_aks_installation_secret\0" in kernel_bytes:
            body = account_menu(body)
    speaker_path = args.speaker_efi
    if speaker_path is None and not args.slpi_efi and not args.nsp0_efi and not args.no_audio and not trial and boot_args:
        require(
            DEFAULT_SPEAKER_EFI.is_file(),
            f"missing default {DEFAULT_SPEAKER_EFI}; run 'make adsp-efi', pass --speaker-efi, "
            "or pass --no-audio for a non-audio diagnostic export",
        )
        speaker_path = DEFAULT_SPEAKER_EFI
    if speaker_path:
        require(not trial and boot_args, "speaker boot needs internal --boot-args")
        preload_app = speaker_path.read_bytes()
        require(efi_pair.subsystem(preload_app) == 10 and
                "kernel-rw2.macho".encode("utf-16-le") in preload_app and
                "gk-adsp-pre=".encode("utf-16-le") in preload_app, "unexpected ADSP EFI app")
        require(b"gk-spk\0" in kernel_bytes, "kernel lacks speaker startup")
        require(b"gk-mic\0" in kernel_bytes, "kernel lacks microphone support")
        has_slpi = "gk-slpi-pre=".encode("utf-16-le") in preload_app
        has_nsp0 = "gk-nsp0-pre=".encode("utf-16-le") in preload_app
        body = speaker_menu(body, microphone=True, slpi=has_slpi, nsp0=has_nsp0)
        preload_name = "EFI/UniXNU/Payloads/AdspTrial.efi"
    elif args.slpi_efi:
        require(not trial and boot_args, "SLPI boot needs internal --boot-args")
        preload_app = args.slpi_efi.read_bytes()
        require(efi_pair.subsystem(preload_app) == 10 and
                "kernel-rw2.macho".encode("utf-16-le") in preload_app and
                "gk-slpi-pre=".encode("utf-16-le") in preload_app and
                "gk-adsp-pre=".encode("utf-16-le") not in preload_app and
                "gk-nsp0-pre=".encode("utf-16-le") not in preload_app, "unexpected SLPI EFI app")
        body = slpi_menu(body)
        preload_name = "EFI/UniXNU/Payloads/SlpiTrial.efi"
    elif args.nsp0_efi:
        require(not trial and boot_args, "NSP0 boot needs internal --boot-args")
        preload_app = args.nsp0_efi.read_bytes()
        require(efi_pair.subsystem(preload_app) == 10 and
                "kernel-rw2.macho".encode("utf-16-le") in preload_app and
                "gk-nsp0-pre=".encode("utf-16-le") in preload_app and
                "gk-adsp-pre=".encode("utf-16-le") not in preload_app and
                "gk-slpi-pre=".encode("utf-16-le") not in preload_app, "unexpected NSP0 EFI app")
        body = nsp0_menu(body)
        preload_name = "EFI/UniXNU/Payloads/Nsp0Trial.efi"
    # Validate before creating output. Keep the original package available for rollback.
    panel_adt = None
    adt_path = Path(device_package.D31 + ".adt")
    flat_panel = args.flat_panel
    if flat_panel is None:
        flat_panel = device_package.flat_panel_default(device_package.OUT / name)
    if flat_panel:
        try:
            panel_adt = device_package.flat_panel_adt((root / adt_path).read_bytes())
        except (OSError, ValueError) as error:
            ap.error(f"--flat-panel: {error}")
    out.mkdir(parents=True, exist_ok=True)
    # 1. Validated kernel payloads and menu from make kernel / make package.
    for path in sorted(p for p in root.rglob("*") if p.is_file() and p.name != "sha256.json"):
        rel = path.relative_to(root)
        if trial and rel == Path(device_package.MENU):
            continue
        if rel.parts[0].casefold() == "wifi_fw":
            continue  # Never propagate a saved join profile or a stale firmware directory.
        dst = out / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        if rel == adt_path and panel_adt is not None:
            dst.write_bytes(panel_adt)
        else:
            shutil.copyfile(path, dst)
    if boot_args:
        (out / menu_path).write_bytes(body)
    if trust is not None:
        copy_file(trust, out / (device_package.D31 + ".trustcache"))
    adt_out = out / (device_package.D31 + ".adt")
    if "gk8=2" in flags:
        adt_out.write_bytes(device_package.expand_cpu8_adt(adt_out.read_bytes()))
    kernel_bytes = (root / device_package.D31).read_bytes()
    fullmem_ready = (
        adt_out.is_file()
        and b"darwinboot-memory-excluded\0" in darwinboot
        and b"darwinboot-memory-outside\0" in darwinboot
        and b"darwinboot-memory-excluded\0" in kernel_bytes
        and b"darwinboot-memory-outside-kept\0" in kernel_bytes
    )
    if trial or fullmem_ready:
        sys.path.insert(0, str(device_package.U / "scripts"))
        from unixnu.devicetree import node
        adt_out.write_bytes(device_package.usb_memory_adt(adt_out.read_bytes(), node))
    if args.identity is not None:
        require(args.identity.is_file(), f"missing --identity file: {args.identity}")
        sys.path.insert(0, str(ROOT / "tools"))
        import identity as id_mod
        prof = args.identity.read_bytes()
        adt_out.write_bytes(id_mod.personalize_adt(adt_out.read_bytes(), prof))
        id_mod.write_private_file(out / "EFI/UniXNU/IDENTITY.BIN", prof)
    if args.serial:
        require(adt_out.is_file(), "missing ADT for --serial injection")
        adt_out.write_bytes(device_package.adt_set_serial(adt_out.read_bytes(), args.serial, mlb=args.mlb_serial))
    installed = device_package.D31
    if preload_app and preload_name:
        installed = installed.replace("kernel-d31.macho", "kernel-rw2.macho")
        for ext in ("", ".adt", ".vroot", ".trustcache", ".gpuaddon"):
            src = out / (device_package.D31 + ext)
            if ext != ".gpuaddon" or src.exists():
                src.rename(out / (installed + ext))
        (out / preload_name).write_bytes(preload_app)
    for rel, data in firmware.items():
        dst = out / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
    # 2. Write only the bytes validated above, even if a new build has started.
    drivers = out / "EFI/UniXNU/Drivers"
    drivers.mkdir(parents=True, exist_ok=True)
    (drivers / "Gaokun3SlBounce.efi").write_bytes(slbounce)
    (drivers / "DarwinBoot.efi").write_bytes(darwinboot)
    (out / "EFI/BOOT").mkdir(parents=True, exist_ok=True)
    (out / "EFI/BOOT/BOOTAA64.EFI").write_bytes(loader)
    # 3. EL2 trampoline and the Visor menu entry that points at the same volume loader.
    copy_file(args.tcblaunch, out / "tcblaunch.exe")
    bls = out / (USB_BLS_ENTRY if trial else BLS_ENTRY)
    bls.parent.mkdir(parents=True, exist_ok=True)
    bls.write_bytes(USB_BLS_DATA if trial else BLS_DATA)
    # 4. Optional persistent plugin log, bound to the target ESP PARTUUID.
    if part is not None:
        header = b"GK3LOG01" + struct.pack("<II", 4096, 1024) + part.bytes_le
        with (out / "GK3LOG.BIN").open("wb") as log:
            log.write(header)
            log.truncate(LOG_BYTES)
    # 5. Manifest + self-check.
    lines = []
    for path in sorted(p for p in out.rglob("*") if p.is_file()):
        rel = path.relative_to(out).as_posix()
        h = digest(path)
        lines.append(f"{h}  {rel}")
    (out / "SHA256SUMS").write_text("\n".join(lines) + "\n")
    require(all((out / rel).is_file() for rel in (installed, menu_path)), "package copy incomplete")
    total = sum(p.stat().st_size for p in out.rglob("*") if p.is_file())
    print(f"[esp_export] wrote {out} ({len(lines)} files, {total} bytes)")
    if trial:
        print("[esp_export] USB trial menu. Copy to MAC27EFI on the external disk only.")
        return
    print("[esp_export] copy the directory contents to the MAC27EFI root, then select the Visor entry \"macOS 27.3.1 - UniXNU\"")
    if not args.esp_partuuid:
        print("[esp_export] note: GK3LOG.BIN not generated (pass --esp-partuuid <MAC27EFI PARTUUID> to create the 4 MiB log header)")


if __name__ == "__main__":
    main()
