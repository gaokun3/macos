"""Pinned release inputs and shared-container bindings for the 26C62 build."""

import hashlib
import json
import os
import shutil
import struct
import sys
import tomllib
import uuid
from functools import lru_cache
from pathlib import Path

from d30 import digest, require
from stack import R, U, X, read

BUILD = "26C62"
BETA = "26C5035r"
ACTIVE = os.getenv("GK3_OS", BUILD) == BUILD
ROOT = X / BUILD
IPSW = X / "gaokun3/ipsw" / BUILD
KC = "7e467fe71f477b9ccdb9aa6381f0531cf604d407d7df9cbdf69d4e95937b109e"
from paths import upstream_repo
CAI = upstream_repo("UniXNU-caihong")
REV = "d573282f5314186a851854a41bdc681a821837d5"
BASE_UUID = b"84581E99-85BE-4957-AC53-2947E887B3E4"  # beta template image UUID replaced in an old D30 dump
# Original author-layout values, kept only for legacy/beta imports where no layout.json exists.
LEGACY_SYSTEM = b"A1F403C5-3F35-493E-9265-223E2549ECF9"
LEGACY_DATA = "E7B1C4A2-8280-4A01-9D3E-6A0C00160001"
LEGACY_START = 734652416
LEGACY_BYTES = (1000214528 - LEGACY_START) * 512
LEGACY_LAYOUT = {
    "os": LEGACY_SYSTEM.decode(), "data": LEGACY_DATA,
    "app": "2527723C-D740-44FD-8B73-36A950D8E9F0",
    "systemos": "05C5971A-8372-4273-AB02-D342DD525568",
    "container": "82E75A12-5A19-45DB-B198-4A3C5799D77B",
    "bytes": LEGACY_BYTES,
}
LAYOUT_PATH = Path(os.environ.get("GK3_APFS_LAYOUT", str(ROOT / "layout.json")))


def load_layout(path=None):
    """Load and validate a generated Shared.raw layout. UUIDs are canonicalized to uppercase.

    Required: os, data, app, systemos, container (APFS UUID strings), bytes (p6 store bytes).
    A third-party layout must also set store_guid (the GPT p6 PARTUUID); the original author
    layout may omit it and keeps the historical GPT GUID for compatibility.
    """
    path = Path(path) if path is not None else LAYOUT_PATH
    require(path.is_file(), f"missing APFS layout {path}; create layout.json before building")
    try:
        layout = json.loads(path.read_text())
    except (OSError, ValueError) as exc:
        raise ValueError(f"invalid APFS layout JSON {path}: {exc}") from exc
    require(isinstance(layout, dict), "APFS layout must be a JSON object")
    for key in ("os", "data", "app", "systemos", "container"):
        require(key in layout and isinstance(layout[key], str), "APFS layout missing " + key)
        try:
            layout[key] = str(uuid.UUID(layout[key])).upper()
        except ValueError as exc:
            raise ValueError(f"APFS layout {key} is not a UUID") from exc
    require(type(layout.get("bytes")) is int and layout["bytes"] > 0
            and layout["bytes"] % 4096 == 0, "APFS layout bytes must be a positive 4 KiB multiple")
    if layout.get("store_guid") is not None:
        require(isinstance(layout["store_guid"], str), "APFS layout store_guid must be a UUID string")
        try:
            layout["store_guid"] = str(uuid.UUID(layout["store_guid"])).upper()
        except ValueError as exc:
            raise ValueError("APFS layout store_guid is not a UUID") from exc
    return layout


if ACTIVE:
    LAYOUT = load_layout()
else:
    LAYOUT = load_layout() if LAYOUT_PATH.is_file() else dict(LEGACY_LAYOUT)
SYSTEM = LAYOUT["os"].encode("ascii")
DATA = LAYOUT["data"]
START = int(LAYOUT.get("start", LEGACY_START))
SECTORS = int(LAYOUT["bytes"]) // 512
TRUST = {
    "141-78788-086.dmg.aea": "bc0bd959479decc440e687e6cc00420e8fb9044f4fea0b8cff789295cd4c61b7",
    "141-78703-088.dmg.aea": "7420762e3b96a4b8704efcfa26abaee0c2ccd9b7db386514efedb5caabf29e80",
    "141-78526-089.dmg": "f05a6023367b26c6eb2258c41028faab48c4176909cf4b1da918b9a57d6d6284",
}


@lru_cache
def source(name):
    return read("git", "-C", CAI, "show", REV + ":" + name)


def fixture(name):
    raw = source("scripts/abi-26C62/" + name + "-26C62.json")
    require(json.loads(raw)["kernelcache_sha256"] == KC, "release ABI " + name)
    if name == "legacy-display":
        spec = json.loads(raw)
        pinned = json.loads(
            (X / "src/UniXNU-sheng/scripts/legacy-display-26C5035r.json").read_text()
        )
        require(
            [e[1] for e in spec["slots"]] == [e[1] for e in pinned["slots"]],
            "display PAC drift",
        )
        # Preserve slot 309 (IOMobileFramebufferLegacy::set_matrix, PAC 0x8901)
        # from the pinned 26C62 ABI so NativeLegacyDisplay can hook Night Shift.
        slot309_method = spec["methods"]["setDisplayMatrix"]
        slot309_proto = spec["prototypes"]["setDisplayMatrix"]
        slot309_name = spec["names"]["setDisplayMatrix"]
        require(
            slot309_method == 309
            and slot309_proto == "IOReturn setDisplayMatrix(uint32_t,const void *)"
            and spec["slots"][309][1] == "0x8901",
            "display setDisplayMatrix ABI drift",
        )
        for key in ("methods", "prototypes", "names"):
            spec[key] = dict(pinned[key])
        spec["methods"]["setDisplayMatrix"] = slot309_method
        spec["prototypes"]["setDisplayMatrix"] = slot309_proto
        spec["names"].pop("opaque309", None)
        spec["names"]["setDisplayMatrix"] = slot309_name
        old = json.loads(source("scripts/legacy-display-26C5035r.json"))
        alias = "_native_legacy_relbufinfo_notify_dispatch"
        upstream = "_native_legacy_relbuf_notify"
        require(
            pinned["bindings"][alias] == old["bindings"][upstream],
            "release buffer alias",
        )
        spec["bindings"] = {
            key: spec["bindings"][upstream if key == alias else key]
            for key in pinned["bindings"]
        }
        return json.dumps(spec)
    return raw


def profile():
    base = U / "profiles/os/macos-27.3-26C5035r"
    dest = base.with_name("macos-27.3-26C62")
    text = (base / "profile.toml").read_text()
    old = tomllib.loads(text)
    upstream = tomllib.loads(source("board.toml"))
    require(upstream["kernel"]["prelink"]["kernelcache_sha256"] == KC, "release pin")
    layout = LAYOUT
    require(
        layout["bytes"] == SECTORS * 512
        and layout["os"] == SYSTEM.decode()
        and layout["data"] == DATA,
        "unexpected APFS layout",
    )
    for key in ("kernelcache_sha256", "early_security_init"):
        text = text.replace(
            old["kernel"]["prelink"][key], upstream["kernel"]["prelink"][key]
        )
    for key in ("os", "systemos", "app"):
        text = text.replace(old["root"][key + "_volume_uuid"], layout[key])
        text = text.replace(
            old["root"][key + "_image_sha256"], upstream["root"][key + "_image_sha256"]
        )
    text = text.replace(old["ipsw"]["url"], upstream["ipsw"]["url"]).replace(
        BETA, BUILD
    )
    if not dest.exists():
        shutil.copytree(base, dest)
    require(
        not dest.is_symlink() and not (dest / "profile.toml").is_symlink(),
        "profile link",
    )
    if '"com.apple.driver.AppleUSBAudio"' not in text and '"com.apple.iokit.IOUSBMassStorageDriver"' in text:
        text = text.replace(
            '"com.apple.iokit.IOUSBMassStorageDriver"',
            '"com.apple.iokit.IOUSBMassStorageDriver", "com.apple.driver.AppleUSBAudio"',
            1,
        )
    (dest / "profile.toml").write_text(text)


def trustcache():
    sys.path.insert(0, str(U / "scripts"))
    from unixnu.ipsw import im4p_payload

    parts = []
    for name, pin in TRUST.items():
        part = im4p_payload((IPSW / (name + ".trustcache")).read_bytes())
        require(hashlib.sha256(part).hexdigest() == pin, "trustcache " + name)
        parts.append(part)
    return struct.pack(
        "<4I", 3, 16, 16 + len(parts[0]), 16 + len(parts[0]) + len(parts[1])
    ) + b"".join(parts)


@lru_cache
def symbols():
    """Use the original collection's unique imports, including its actual slide."""
    from collections import defaultdict

    sys.path.insert(0, str(U / "kits/XnuPrelink"))
    from kc_image import Image

    cache = IPSW / "kernelcache.decompressed"
    require(digest(cache) == KC, "unrecognized release kernel")
    raw = cache.read_bytes()
    slide = int(json.loads(fixture("usb-xhci"))["collection_slide"], 16)
    values = defaultdict(set)
    for _, off in Image(raw).entries.values():
        for addr, labels in Image(raw, off).symbols().items():
            for label in labels if isinstance(labels, list) else [labels]:
                if any(
                    t in label
                    for t in (
                        "IOBlockStorageDevice",
                        "IOAccelerator",
                        "IOGPUDeviceUserClient",
                        "IOHIDDevice",
                        "IOHIDEventService",
                        "IOHIDEvent",
                        "AppleUSBXHCI",
                        "IOUSBHost",
                        "IOUSBInterface",
                    )
                ):
                    values[label].add(addr + slide)
    return {n: next(iter(v)) for n, v in values.items() if len(v) == 1}


def verify_xhci(spec):
    # As in caihong gen_pad_26c62_abi.py, bind opaque virtuals by site, not
    # by guessing the name of an inherited implementation.
    imports = symbols()
    from kc_image import Image

    table = int(spec["vtable"], 16)
    slide = int(spec["collection_slide"], 16)
    first = imports["__ZTV12AppleUSBXHCI"] - slide + 16
    require(table in (first, first - 16), "xHCI vtable")
    fixups = Image((IPSW / "kernelcache.decompressed").read_bytes()).fixups()
    for i, (target, disc) in enumerate(spec["slots"]):
        va, auth, _, div, _ = fixups[first + 8 * i]
        require(
            auth and va == int(target, 16) and div == int(disc, 16),
            f"AppleUSBXHCI slot {i}",
        )
    return first + slide


def prelink():
    """Apply the existing typed per-site bindings to the pinned release KC."""
    sys.path.insert(0, str(U / "kits/XnuPrelink"))
    from kc_image import Image

    require(digest(IPSW / "kernelcache.decompressed") == KC, "KC mismatch")
    raw = (IPSW / "kernelcache.decompressed").read_bytes()
    img = Image(raw)
    fx = img.fixups()
    names = Image(raw, img.entries["com.apple.kernel"][1]).symbols()
    sites = []
    for owner, section, site, name, delta in (
        (
            "AppleMobileFileIntegrity",
            "__got",
            0xFFFFFE00081D8820,
            "_PAGE_SHIFT_CONST",
            0,
        ),
        ("FairPlayIOKit", "__const", 0xFFFFFE000846EB40, "_ipc_kernel_map", 4),
        ("FairPlayIOKit", "__const", 0xFFFFFE000846F200, "_kernel_map", 4),
    ):
        sub = Image(raw, img.entries["com.apple.driver." + owner][1])
        require(
            any(
                s["name"] == section and s["va"] <= site <= s["va"] + s["size"] - 8
                for s in sub.sections
            )
            and name in names.get(fx[site][0] - delta, ()),
            "KC site drift",
        )
        sites.append(
            dict(
                site=hex(site),
                native_symbol=name if delta else "_unixnu_kernel_stack_shift",
                addend=delta,
                evidence=f"26C62 {owner} {section} {name}+{delta}, same ABI as the pinned 26C5035r fixture",
            )
        )
    dest = ROOT / "XnuPrelink"
    shutil.copytree(
        U / "kits/XnuPrelink",
        dest,
        dirs_exist_ok=True,
        ignore=shutil.ignore_patterns(".git", "__pycache__"),
    )
    (dest / "fixtures/fileset-26C62-symbols.json").write_text(
        json.dumps(
            dict(
                inputs=dict(kernelcache_sha256=KC, entry="com.apple.kernel"),
                sites=sites,
            ),
            indent=2,
        )
    )
    return dest
