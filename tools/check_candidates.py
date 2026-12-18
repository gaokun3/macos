"""Read back native build artifacts and check their isolation. No device access."""

import json
import tomllib

import desktop_addon
from d30 import MENU, R, digest, require
from device import OUT
from device_package import (
    D30_MASKED_BSD,
    D31,
    MASKED_BSD,
    PMAP_SLICE,
    SWITCHES,
    menu,
    package,
)
from native_releases import ORDERED_SMP, USB_SURVEYS, VARIANTS
from stack import read


def check_cover_timeout():
    cover = "gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1 gaokun-cover=1"
    baseline = tomllib.loads(menu("D39", single=True, flags=cover).decode())
    trial = tomllib.loads(
        menu("D39", single=True, flags=f"{cover} {D30_MASKED_BSD}").decode()
    )
    before = baseline["entry"][0]["args"]
    require(
        "ml-timeout-" not in before and "interrupt-masked-debug-mode" not in before,
        "unexpected timeout policy",
    )
    baseline["entry"][0]["args"] = before + " " + D30_MASKED_BSD
    require(trial == baseline, "D39 timing comparison changed other settings")
    sliced = tomllib.loads(
        menu(
            "D39", single=True, flags=f"{cover} {D30_MASKED_BSD} {PMAP_SLICE}=1"
        ).decode()
    )
    bounded = sliced["entry"][0]["args"].split()
    require(
        [arg for arg in bounded if arg != PMAP_SLICE + "=1"]
        == trial["entry"][0]["args"].split()
        and bounded.count(PMAP_SLICE + "=1") == 1
        and len(" ".join(bounded)) < 1000,
        "pmap slice changed the D39 baseline",
    )
    for release, flags in (
        ("D38", f"{PMAP_SLICE}=1"),
        ("D39", f"{PMAP_SLICE}=2"),
        ("D39", "ml-timeout-sched-preemption-b=0"),
        ("D38", D30_MASKED_BSD),
        ("D39", f"{MASKED_BSD}=0"),
        ("D39", f"{MASKED_BSD}=1"),
        ("D39", f"{D30_MASKED_BSD} {D30_MASKED_BSD}"),
        ("D39", "interrupt-masked-debug-mode=0"),
    ):
        try:
            menu(release, single=True, flags=flags)
        except ValueError:
            continue
        raise ValueError("unexpected timeout override accepted " + flags)


def check():
    check_cover_timeout()
    stats = {}
    baseline = None
    args = None
    for name, release in VARIANTS.items():
        marker = OUT / ("candidate" if name == "stable" else "candidate-" + name)
        ref = marker.read_text().strip()
        root, hashes = package(reference=ref)
        entries = tomllib.loads((root / MENU).read_text())["entry"]
        require(
            len(entries) == 1 and " - " + release + " " in entries[0]["title"],
            "wrong test menu",
        )
        boot = entries[0]["args"].split()
        metadata = json.loads((OUT / ref / "device.json").read_text())
        if name == "stable":
            landscape = (R / "board/gaokun3/display/GaokunLandscape.h").read_text()
            require("gaokunParallel(" not in landscape, "parallel live GOP writer")
            # package() checked that these signed bytes match the embedded
            # addon. Only advertise the option for a bridge that consumes it.
            plugin = (
                desktop_addon.PLUGIN
                / desktop_addon.NAME
                / "Contents/MacOS/NativeAdrenoMetal"
            ).read_bytes()
            for tag in (
                b"ca-triple-buffer=1",
                b"CA_FORCE_TRIPLE_BUFFERED_LATENCY",
                b"CASetDebugOption",
                b"CAGetDebugOptionEnvVariableName",
            ):
                require(tag + b"\0" in plugin, "missing plugin token " + tag.decode())
            args = tomllib.loads(menu("D34.3", single=True).decode())["entry"][0][
                "args"
            ].split()
            for mask in range(1 << len(SWITCHES)):
                flags = " ".join(
                    f"{k}={(mask >> i) & 1}" for i, k in enumerate(SWITCHES)
                )
                selected = tomllib.loads(
                    menu(release, single=True, flags=flags).decode()
                )["entry"]
                require(
                    len(selected) == 1
                    and set(flags.split()) <= set(selected[0]["args"].split()),
                    "switch isolation",
                )
            baseline = hashes
        extra = {
            "display-irq": ["gaokun-display-irq=1"],
            "triple": ["ca-triple-buffer=1"],
            **{profile: ["gaokun-usb-survey=1"] for profile in USB_SURVEYS},
        }.get(name, [])
        if name == "stable":
            extra += ["legacy-hw-color=1", "gaokun-wc-budget=1"]
        require(boot == args + extra, "unexpected argument change " + name)
        for ext in [".vroot", ".gpuaddon", ".trustcache"]:
            require(hashes[D31 + ext] == baseline[D31 + ext], "payload drift " + name)
        contents = (root / D31).read_bytes()
        if name == "stable":
            require(
                b"GK3BT n=" in contents
                and b"GK3CoverIRQ irq=" in contents
                and b"startPort=%x" in contents,
                "missing D39 panic and cover diagnostics",
            )
        for marker, present in [
            (b"GK3Touch: bus=", name in ("spi", "digitizer", "stable")),
            (b"GK3Touch: SPI probe=", name == "spi"),
            (b"PAR mask=", name == "stable"),
            (b"panelArms=", name == "display-irq"),
            (b"gaokun-cover", name == "stable"),
            (b"PAD seen=", name == "stable"),
            (b"PMAP batches=", name == "stable"),
            (PMAP_SLICE.encode() + b"\0", name == "stable"),
            (b"spurious=%u fallback=%u unhandled=%u", name == "stable"),
            (b"SCAN blank=", name == "stable"),
            (b"badFmt=%u fourcc=", name == "stable"),
            (b"afterGate=%u duringCopy=%u reuse=%u", name == "stable"),
            (b"WALL live=", name == "stable"),
            (b"GK3USB ", name in USB_SURVEYS),
            (b"GK3SMP: cpu=%u online", name in ORDERED_SMP),
            (b"WC budget sharedMiB=", name in ("usb-budget", "stable")),
            (b"survey end released=%u", name in ("usb-report", "stable")),
        ]:
            require(
                (marker in contents) == present, "unexpected kernel feature " + name
            )
        stats[name] = {
            "release": release,
            "kernel_sha256": ref,
            "extra_boot_args": extra,
            "missing": metadata["missing"],
            "stubs": metadata["prelink_stubs"],
            "page_bytes": metadata["page_bytes"],
        }
    require(
        len({v["kernel_sha256"] for v in stats.values()}) == len(stats),
        "candidate collision",
    )
    rotate = OUT / "rotate"
    obj = rotate / "GaokunRotate.o"
    require(read("xcrun", "lipo", "-archs", obj) == "arm64e", "wrong encoder target")
    info = {
        "profiles": stats,
        "board_sha256": digest(R / "board/gaokun3.json"),
        "rotation_object": digest(obj),
        "rotation_air": digest(rotate / "GaokunRotate.air"),
    }
    (OUT / "local-profiles.json").write_text(json.dumps(info, indent=2) + "\n")
    print(
        "Verified",
        len(stats),
        "single-entry native packages; isolated rotation object; no device changes.",
    )


if __name__ == "__main__":
    check()
