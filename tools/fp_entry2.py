#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Install just the opt-in sensor kernel and its sidecars from esp_export.py."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import tempfile
import tomllib

MENU = "EFI/UniXNU/unixnu.toml"
SOURCE = "Payloads/kernel-d31.macho"
EXTENSIONS = ("", ".adt", ".vroot", ".trustcache", ".gpuaddon")
ABI_VERSION = 3
ABI_MARKER = f" abi={ABI_VERSION} ".encode()


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def combine(before, exported, path):
    def flags(item):
        return [arg for arg in item["args"].split() if arg.partition("=")[0] == "gk-fp"]

    old, new = (tomllib.loads(data.decode()) for data in (before, exported))
    entries = old["entry"]
    require(len(entries) in (1, 2) and old["boot"]["default"] == entries[0]["id"]
            and entries[0]["id"] != "gaokun-fp2", "expected daily Entry #1 as default")
    require(flags(entries[0]) in ([], ["gk-fp=0"]), "unexpected fingerprint flags on Entry #1")
    require(re.fullmatch(r"Payloads/fp-[0-9a-f]{12}\.macho", path),
            "expected a dedicated fingerprint payload")
    daily = entries[0]["path"].replace("\\", "/")
    require(re.fullmatch(r"Payloads/[a-z0-9_.-]+\.macho", daily, re.ASCII | re.IGNORECASE)
            and daily.casefold() != path.casefold(), "invalid or shared Entry #1 payload")
    if len(entries) == 2:
        require(flags(entries[1]) == ["gk-fp=1"] and entries[1]["type"] == "xnu",
                "refusing to replace unrelated Entry #2")
    trial, = new["entry"]
    require(old["driver"] == new["driver"] and trial["type"] == "xnu" and trial["path"] == SOURCE,
            "incompatible EFI drivers or nonstandard export")
    require(flags(trial) == ["gk-fp=1"],
            "export must explicitly enable gk-fp=1")
    trial.update(id="gaokun-fp2", title="macOS 27.3 - Goodix Phase 2", path=path)
    prefix = before if len(entries) == 1 else before.rsplit(b"[[entry]]", 1)[0]
    if not prefix.endswith(b"\n"):
        prefix += b"\n"
    stanza = "[[entry]]\n" + "".join(f"{k} = {json.dumps(trial[k])}\n"
                                      for k in ("id", "title", "type", "path", "args"))
    result = prefix + stanza.encode()
    require(tomllib.loads(result.decode()) == dict(old, entry=[entries[0], trial]),
            "unexpected menu change")
    return result


def write_new(path, data):
    with path.open("xb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    require(path.read_bytes() == data, f"readback failed for {path}")


def install(export, esp, apply=False):
    menu = esp / MENU
    before = menu.read_bytes()
    manifest = {}
    for line in (export / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
        sha, rel = line.split("  ", 1)
        require(rel not in manifest, f"duplicate manifest entry for {rel}")
        manifest[rel] = sha

    def verified(rel):
        data = (export / rel).read_bytes()
        require(data and digest(data) == manifest.get(rel), f"export mismatch for {rel}")
        return data

    exported = verified(MENU)
    for name in ("EFI/BOOT/BOOTAA64.EFI", "EFI/UniXNU/Drivers/DarwinBoot.efi",
                 "EFI/UniXNU/Drivers/Gaokun3SlBounce.efi"):
        require((esp / name).read_bytes() == verified(name), f"incompatible existing {name}")
    files = {suffix: verified("EFI/UniXNU/" + SOURCE + suffix) for suffix in EXTENSIONS}
    require(ABI_MARKER in files[""] and b"GaokunFingerprintUserClient" in files[""],
            f"missing Goodix fingerprint kernel (abi={ABI_VERSION})")
    label = digest("".join(map(digest, files.values())).encode())[:12]
    relative = f"Payloads/fp-{label}.macho"
    after = combine(before, exported, relative)
    backup = menu.with_name(f"pre-fp-{digest(before)[:12]}.bak")
    if before == after:
        require(all((menu.parent / (relative + s)).read_bytes() == b for s, b in files.items()),
                "installed payload differs")
        print("Entry #2 already installed and verified")
        return
    print("Entry #2", relative, "menu backup", backup)
    for dest, data in [(backup, before)] + [(menu.parent / (relative + s), b) for s, b in files.items()]:
        if dest.exists():
            require(dest.read_bytes() == data, f"existing file differs: {dest}")
        elif apply:
            write_new(dest, data)
    if not apply:
        print("Dry run. No files written.")
        return
    with tempfile.NamedTemporaryFile(dir=menu.parent, delete=False) as f:
        tmp = Path(f.name)
        f.write(after)
        f.flush()
        os.fsync(f.fileno())
    try:
        require(menu.read_bytes() == before and tmp.read_bytes() == after, "menu changed")
        os.replace(tmp, menu)
        require(menu.read_bytes() == after, f"check ESP and restore {backup}")
    finally:
        tmp.unlink(missing_ok=True)
    print("Verified menu and payloads. Default remains Entry #1.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("export", type=Path)
    parser.add_argument("esp", type=Path)
    parser.add_argument("--install", action="store_true", help="write verified files (default dry run)")
    args = parser.parse_args()
    install(args.export, args.esp, args.install)
