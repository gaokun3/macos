"""Build the Tab S8 macOS services with the same module revision as the driver."""
import ctypes
import hashlib
import plistlib
import re
import shutil
import struct
import subprocess as sp
import sys
import uuid
from pathlib import Path
from tempfile import TemporaryDirectory

from .upstream import ROOT, export
from .ath11k import MODULE, MODULE_REV, require

TRUST = "Wifi.trustcache"
SUPPLICANT = "unixnu-wpa_supplicant"
ABSENT = "unixnu-absentd"
CONFIG = "gaokun-wpa.conf"
LABEL = "org.gaokun3.wifi.supplicant"
PLIST = LABEL + ".plist"
FILES = (ABSENT, SUPPLICANT, CONFIG, PLIST, TRUST)
UNIXNU = ROOT / ".build/src/UniXNU"
USR = "/Library/Gaokun3/"


# #15211 installed these files with an exclusive, byte-identical update
# policy. The linker hashes temporary build paths into LC_UUID even when
# stripped text and data are identical. Keep the identity of this one build
# before signing, then require the complete signed image, including its UUID.
SUPPLICANT_UUID = "7db04733-3063-3558-a18c-8b448980f3f0"
SERVICE_SHA256 = {
    SUPPLICANT: "021f5d9c529c519aa66d555e27efd32093fda0a0e914474ede3f09729e0f642f",
    ABSENT: "e94b15899b397a1ffa5228d5b0ca46b322d0a062d788e7861afe60ab9efd6021",
}


def stable_uuid(exe):
    from osk import image_uuid
    code = exe.read_bytes()
    old = uuid.UUID(image_uuid(code)).bytes
    cmd = struct.pack("<II", 0x1B, 24)
    end = 32 + struct.unpack_from("<I", code, 20)[0]
    header = code[:end]
    require(header.count(cmd + old) == 1, "unexpected supplicant load commands")
    exe.write_bytes(header.replace(cmd + old, cmd + uuid.UUID(SUPPLICANT_UUID).bytes) + code[end:])


def check_installed_services(out):
    import os
    for name, expected in SERVICE_SHA256.items():
        signed(out / name)
        if os.environ.get("GK3_PIN_SERVICES") == "1":
            require(hashlib.sha256((out/name).read_bytes()).hexdigest() == expected,
                    f"{name} differs from #15211. A service migration requires separate review.")


def payloads():
    return {
        CONFIG: b"ap_scan=1\n",
        PLIST: plistlib.dumps(dict(Label=LABEL, ProgramArguments=[
            USR+SUPPLICANT, "-Dsheng", "-ien0", "-c"+USR+CONFIG, "-q", "-s"],
            RunAtLoad=True, KeepAlive=True, ThrottleInterval=15,
            StandardOutPath="/dev/null", StandardErrorPath="/dev/null")),
    }


def signed(path):
    sp.run(["codesign", "--verify", "--strict", path], check=True)
    info = sp.check_output(["codesign", "-dvvv", path], stderr=sp.STDOUT, text=True)
    cd = re.search(r"^CDHash=([0-9a-f]{40})$", info, re.M)
    require("thin (arm64e)" in info and cd and "Signature=adhoc" in info, "invalid Wi-Fi signature")
    return cd[1]


def compress(data):
    # /usr/include/compression.h and osfmk/vm/lz4.c use raw, unframed blocks.
    codec = ctypes.CDLL("/usr/lib/libcompression.dylib")
    packed = ctypes.create_string_buffer(len(data))
    original = ctypes.create_string_buffer(len(data) + 1)
    def run(fn, target, source):
        fn.argtypes = (ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t,
                       ctypes.c_void_p, ctypes.c_int)
        fn.restype = ctypes.c_size_t
        return fn(target, len(target), source, len(source), None, 0x101)
    size = run(codec.compression_encode_buffer, packed, data)
    block = packed.raw[:size]
    require(0 < size < len(data) < 2**21 and
            run(codec.compression_decode_buffer, original, block) == len(data) and
            original.raw[:-1] == data, "invalid LZ4 Wi-Fi package")
    return block


def validate(out, kernel=None):
    from desktop_addon import modules
    from osk import TRUST as base
    for name, expected in payloads().items():
        require((out/name).read_bytes()==expected, "unexpected Wi-Fi service configuration")
    hashes = sorted(signed(out/name) for name in FILES[:2])
    original = modules((out/base).read_bytes())
    cache = modules((out/TRUST).read_bytes())
    require(cache[:-1] == original and struct.unpack_from("<I16xI",cache[-1]) == (2,2)
            and cache[-1][24:]==b"".join(bytes.fromhex(cd)+bytes([2,0,0,0]) for cd in hashes),
            "wrong service trust modules")
    if kernel:
        image = Path(kernel).read_bytes()
        raw = (out / SUPPLICANT).read_bytes()
        require(compress(raw) in image and hashlib.sha256(raw).digest() in image and
                all((out/f).read_bytes() in image for f in (ABSENT, CONFIG, PLIST)),
                "Wi-Fi service payload drift")
    print("Verified ath11k supplicant, absentd, launch job and two scoped trust entries")


def stage(out):
    from osk import TRUST as base
    with TemporaryDirectory(dir=out) as tmp:
        t = Path(tmp)
        mod = t/"module"
        export(MODULE,MODULE_REV,mod)
        (mod/"deps").symlink_to(MODULE/"deps",target_is_directory=True)
        sp.run([sys.executable,"-B","tools/build-supplicant.py","--target","macos"],cwd=mod,check=True)
        shutil.copyfile(mod/"out/wpa-macos/bin/wpa_supplicant",t/SUPPLICANT)
        sp.run(["strip","-x",t/SUPPLICANT],check=True)
        stable_uuid(t/SUPPLICANT)
        sp.run(["codesign","--force","--sign","-","--pagesize","4096","--identifier",
                "org.unixnu.wifi.supplicant","--timestamp=none",t/SUPPLICANT],check=True)
        sp.run([sys.executable,"-B",UNIXNU/"scripts/absent-service/build.py",t,"macos27"],check=True)
        shutil.move(t/"bin"/ABSENT,t/ABSENT)
        check_installed_services(t)
        for name,data in payloads().items():
            (t/name).write_bytes(data)
        shutil.copyfile(out/base,t/base)
        sp.run([sys.executable,"-B",UNIXNU/"scripts/trust-append-module.py",t/base,t/TRUST,
                signed(t/SUPPLICANT),signed(t/ABSENT)],check=True)
        validate(t)
        header=t/"GaokunWifiServices.h"
        with header.open("w") as f:
            for i,name in enumerate(FILES[:-1]):
                data=(t/name).read_bytes()
                print("wifi payload",name,len(data),hashlib.sha256(data).hexdigest())
                section = "__DATA,__const"
                if name == SUPPLICANT:
                    digest = ",".join(map(str, hashlib.sha256(data).digest()))
                    f.write(f"static const uint8_t wifiDigest[32]={{{digest}}};\n")
                    f.write(f"static constexpr size_t wifiBytes={len(data)};\n")
                    data = compress(data)
                    section = "__DATA,__data"
                f.write(f'static const uint8_t wifiPayload{i}[] '
                        f'__attribute__((section("{section}")))={{\n')
                for k in range(0,len(data),32):
                    f.write(",".join(map(str,data[k:k+32]))+",\n")
                f.write("};\n")
        for name in (*FILES,header.name):
            (t/name).replace(out/name)
