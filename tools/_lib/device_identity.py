# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Private Gaokun3 ADT overlay. Only device_install may deploy it.

Reuse OnePlus's installer tokens and DarwinBundle's V3/ADT writers. Its Wi-Fi
field supplies ROM only. Never patch the Wi-Fi interface or the existing ECID.
"""
import ctypes as c
import functools
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib

from d30 import R, require
from rebuild import props

from paths import runtime_dir, upstream_repo

PAD = upstream_repo("onepluspad-2pro-macos")
REV = "190aa67ffd3069f0e4b33e0123f2e9b8c246e615"
DIR = runtime_dir("identity")
ROOT = "/device-tree"
CHOSEN = ROOT + "/chosen"
GUID = "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14"


def source(name):
    return subprocess.check_output(["git", "-C", PAD, "show", REV + ":" + name])


@functools.lru_cache(maxsize=1)
def upstream():
    with tempfile.TemporaryDirectory(prefix="gk3-identity-") as tmp:
        root = Path(tmp)
        for name in ("tools/installer/identity.py", "boot/darwin/DarwinBundle.c",
                     "boot/darwin/DarwinBundle.h",
                     "boot/adt/unixnu/devicetree.py", "boot/adt/unixnu/util.py",
                     "boot/adt/unixnu/__init__.py"):
            path = root / name
            path.parent.mkdir(exist_ok=True, parents=True)
            path.write_bytes(source(name))
        api = runpy.run_path(str(root / "tools/installer/identity.py"))
        # Keep the firmware's 8 KiB bank and the 1:3 split from OnePlus. No change
        # to the 4 KiB-aligned boot payload placement after the ADT.
        setup = """
import json
from unixnu import devicetree as dt
dt.NVRAM_V3_BANK_SIZE = 8192
dt.NVRAM_V3_SYSTEM_SIZE = 2048
dt.NVRAM_V3_COMMON_SIZE = 6144
print(json.dumps({k:v.hex() for k,v in dt.empty_nvram_proxy()}))
"""
        bank = json.loads(subprocess.check_output([sys.executable, "-E", "-B", "-c", setup],
                                                  cwd=root / "boot/adt"))
        work = root / "boot/darwin"
        cc = ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
              "-DDARWIN_IDENTITY_HOST_TEST", "-I.", "DarwinBundle.c"]
        subprocess.run(cc + ["-shared", "-fPIC", "-o", "writer.so"], cwd=work, check=True)
        lib = c.CDLL(str(work / "writer.so"))
        args = [c.c_void_p, c.POINTER(c.c_size_t), c.c_size_t, c.c_char_p, c.c_char_p, c.c_size_t]
        for f in (lib.darwin_adt_set_root_property, lib.darwin_adt_set_chosen_property):
            f.argtypes, f.restype = args, c.c_bool
        lib.darwin_nvram_set_var.argtypes = args[:1] + args[2:]
        lib.darwin_nvram_set_var.restype = c.c_bool
        return api, lib, {k: bytes.fromhex(v) for k, v in bank.items()}


def store(path, data):
    DIR.mkdir(mode=0o700, parents=True, exist_ok=True)
    require(not DIR.is_symlink() and not DIR.stat().st_mode & 0o077, "private directory permissions")
    if not path.exists():
        with tempfile.NamedTemporaryFile(dir=DIR) as stage:
            stage.write(data)
            stage.flush()
            os.fsync(stage.fileno())
            os.link(stage.name, path)
    require(not path.is_symlink() and not path.stat().st_mode & 0o077
            and path.read_bytes() == data, "private file changed")
    return path


def prepare(adt):
    """Create once. Re-running never changes this device's identity."""
    api, _, _ = upstream()
    ecid = props(adt)[CHOSEN]["unique-chip-id"]
    path = DIR / "profile.bin"
    if not path.exists():
        _, rom, serial, mlb = api["unpack"](api["generate"]())
        store(path, api["pack"](ecid, rom, serial, mlb))
    require(not path.is_symlink() and not path.stat().st_mode & 0o077, "profile permissions")
    profile = path.read_bytes()
    require(api["unpack"](profile)[0] == ecid, "profile belongs to another device")
    return hashlib.sha256(profile).hexdigest()


def check_bank(data, values):
    """Independently verify the two XNU V3 records, namespace, CRCs and empty tail."""
    require(struct.unpack_from("<IIIBBBBII", data) ==
            (0x4e565633, 8192, 1, 0, 0, 1, 0, 2048, 6144) and len(data) == 8192, "V3 header")
    pos = 24
    for name, value in values:
        key = name.encode() + b"\0"
        require(struct.unpack_from("<HBBIII16sI", data, pos) ==
                (0x55aa, 0x7f, 0, 0, len(key), len(value), uuid.UUID(GUID).bytes,
                 zlib.crc32(value)), "V3 record")
        pos += 36
        require(data[pos:pos + len(key) + len(value)] == key + value, "V3 value")
        pos += len(key) + len(value)
    require(data[pos:] == b"\xff" * (len(data) - pos), "unexpected NVRAM data")


def personalize(adt, profile):
    api, lib, bank = upstream()
    ecid, rom, serial, mlb = api["unpack"](profile)
    expected = props(adt)
    chosen = expected[CHOSEN]
    require(chosen["unique-chip-id"] == ecid and (rom[0] & 3) == 2, "identity mismatch")
    require(all(k not in expected[ROOT] for k in ("serial-number", "mlb-serial-number")),
            "existing board identity")
    # Source package validation also compares the complete stock ADT to D30.
    old = chosen["nvram-proxy-data"]
    require(len(old) == 8192 and old[4:10] == b"nvram\0" and old[36:43] == b"common\0"
            and not any(old[48:2096]) and old[2100:2105] == b"free\0" and not any(old[2112:])
            and int.from_bytes(old[16:20], "little") == zlib.adler32(old[20:])
            and "nvram-raw" not in chosen, "refuse nonempty or unknown proxy")
    for key in ("nvram-bank-size", "nvram-bank-count", "nvram-current-bank"):
        require(chosen[key] == bank[key], "bank geometry")
    data = c.create_string_buffer(bank["nvram-proxy-data"], len(old))
    values = (("MLB", mlb.encode()), ("ROM", rom))
    for name, value in values:
        require(lib.darwin_nvram_set_var(data, len(data), (GUID + ":" + name).encode(),
                                         value, len(value)), "V3 insertion")
    check_bank(data.raw, values)
    tree = c.create_string_buffer(adt, len(adt) + 256)
    length = c.c_size_t(len(adt))
    for node, key, value in ((ROOT, "serial-number", serial.encode() + b"\0"),
                             (ROOT, "mlb-serial-number", mlb.encode() + b"\0"),
                             (CHOSEN, "nvram-proxy-data", data.raw),
                             (CHOSEN, "nvram-raw", bank["nvram-raw"])):
        write = lib.darwin_adt_set_root_property if node == ROOT else lib.darwin_adt_set_chosen_property
        require(write(tree, c.byref(length), len(tree), key.encode(), value, len(value)), "ADT insertion")
        expected[node][key] = value
    result = tree.raw[:length.value]
    require((len(adt) + 4095) // 4096 == (len(result) + 4095) // 4096, "boot payload moved")
    require(props(result) == expected, "unrelated ADT change")
    return result


def overlay(path, fingerprint):
    key = DIR / "profile.bin"
    require(not key.is_symlink() and not key.stat().st_mode & 0o077, "profile permissions")
    profile = key.read_bytes()
    require(hashlib.sha256(profile).hexdigest() == fingerprint, "private identity changed")
    new = personalize(path.read_bytes(), profile)
    return store(DIR / (hashlib.sha256(new).hexdigest() + ".adt"), new)
