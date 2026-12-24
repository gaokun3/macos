"""Prepare pinned upstream HID, Himax transport and Linux tracker inputs for device builds only."""

from paths import kernel_src_pins
import hashlib
import json
import urllib.request

from d30 import R, require
from stack import X, read, run

PIANO = "https://raw.githubusercontent.com/lenzhang/UniXNU-xiaomipad8pro/db63836ae7da5cd70731462f93905010d8fcd364/package/PianoTouch/"
LINUX = "https://raw.githubusercontent.com/gaokun3-dev/linux/63f4921e1189c5f6b5686feb732efdaf31d4b557/drivers/input/touchscreen/"


def pinned(directory, base, name, digest):
    path = directory / name
    if not path.exists():
        directory.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(base + name, timeout=25) as stream:
            data = stream.read(200000)
        require(hashlib.sha256(data).hexdigest() == digest, "unexpected input " + name)
        path.write_bytes(data)
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == digest, "touch source changed " + name)
    return data.decode()


def digitizer(out):
    d = X / "touchref/package/PianoTouch"
    screen = pinned(
        d,
        PIANO,
        "TouchScreenHid.h",
        "cd7cdb0a0ac40bbba339d4d80b4fba48fef82a657f9fc4feaf95a0299d754a41",
    )
    (out / "TouchScreenHid.h").write_text(
        screen.replace(
            "kScreenPhysW = 2368, kScreenPhysH = 1581",
            "kScreenPhysW = 2660, kScreenPhysH = 1663",
        )
    )
    s = pinned(
        d,
        PIANO,
        "TouchNative.h",
        "c282ef8f7837bf8a73b3371872e785b60fe91c6a84e15e05bc4905395baa3070",
    )
    # Keep the original HID slot lifetime, cancellation, and delivery state.
    # Himax contacts are already tracked and rotated by the board.
    s = s.replace('#include "TouchTrack.h"', "").replace(
        '#include "../PianoAuto/TouchRotation.h"', ""
    )
    s = (
        s[: s.index("inline void nativeTrackFrame")]
        + """inline uint16_t le16(const uint8_t *p) {return uint16_t(p[0]|(unsigned(p[1])<<8));}
"""
        + s[s.index("// If a submission fails") :]
    )
    (out / "TouchNative.h").write_text(s)


def himax(out, *, linux_reference=False):
    d = X / "linux/himax"
    source = pinned(
        d,
        LINUX,
        "hx-algo.c",
        "06482ae81f06716b3a6795e4528d8626e4b1e6678f0f294dee72039975bfa39d",
    )
    header = pinned(
        d,
        LINUX,
        "hx-algo.h",
        "2b9050e46cca91e65595f8ba9cd9a32e10e99efd6abaa895bc65eb792fcc5330",
    )
    (out / "hx-algo.h").write_text(
        header.replace(
            "#include <linux/input/mt.h>", '#include "HimaxCompat.h"'
        ).replace("#include <linux/types.h>", "")
    )
    source = (
        source[: source.index("#include <linux/kernel.h>")]
        + source[source.index('#include "hx-algo.h"') :]
    )
    # The kernel does not export raw sensor data.
    source = (
        source[: source.index("static void __maybe_unused dump_frame")]
        + source[source.index("static inline s16 hx_frame_at") :]
    )
    (out / "hx-algo.c").write_text(source)
    if not linux_reference:
        run("git", "apply", "--no-index", R / "board/gaokun3/patches/himax-sample-rate.patch", cwd=out)
    pin = kernel_src_pins()["MisaZhu/ewokos.hardwares"]
    path = "qcom/8gen3/3rd/matebook/drivers/himaxd/"
    for f in ("himax_protocol.c", "himax_protocol.h"):
        data = read(
            "git", "-C", X / "src/ewokos.hardwares", "show", pin + ":" + path + f
        )
        (out / f).write_text(data + "\n")
    return [out / "hx-algo.c", out / "himax_protocol.c"]
