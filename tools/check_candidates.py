"""Read back native build artifacts and check their isolation. No device access."""

import json
import tomllib

import desktop_addon
import osk
from d30 import MENU, R, digest, require
from device import OUT
from device_package import (
    D30_MASKED_BSD,
    D31,
    MASKED_BSD,
    MP_AUDIT,
    MP_CB,
    MP_CHECK,
    MP_POOL,
    MP_PROOF,
    MP_S2,
    MP_SWITCHES,
    PMAP_SLICE,
    SWITCHES,
    menu,
    options,
    package,
    validate_mp_update,
)
from native_releases import ORDERED_SMP, USB_SURVEYS, VARIANTS
from stack import read


def check_cover_timeout():
    # Historical menus are required for readback/rollback, including the
    # already-installed #6646 image. Never inherit them in the USB tests.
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


def check_mp_menus():
    base = "gaokun-digitizer=1 gaokun-ec=1 gaokun-buttons=1"
    full = [
        "gaokun-usb-wc=1",
        "gaokun-usb-gfsr=1",
        f"{MP_CHECK}=1",
        f"{MP_CB}=1",
        f"{MP_S2}=1",
    ]
    host = f"{base} gaokun-cover=1 "
    validate_mp_update(options(base))
    validate_mp_update(options(host + " ".join(full)))
    validate_mp_update(options(f"{base} gaokun-cover=2"))
    for n in range(len(full)):
        try:
            validate_mp_update(options(host + " ".join(full[:n])))
        except ValueError:
            continue
        raise ValueError("unchecked host deployment accepted")
    baseline = tomllib.loads(menu("D39", single=True, flags=base).decode())["entry"][0]
    for mode in (1, 2):
        flags = f"{base} gaokun-cover={mode} gaokun-usb-gfsr=1"
        if mode == 1:
            flags += " gaokun-usb-wc=1"
        trial = tomllib.loads(menu("D39", single=True, flags=flags).decode())["entry"]
        args = trial[0]["args"].split()
        require(
            len(trial) == 1
            and trial[0]["path"] == baseline["path"]
            and set(args) == set(baseline["args"].split()) | set(flags.split())
            and not any(
                x.startswith(("ml-timeout-", PMAP_SLICE, "interrupt-masked-debug-mode"))
                for x in args
            )
            and len(trial[0]["args"]) < 1000,
            "unsafe MP comparison menu",
        )
    low32 = menu(
        "D39",
        single=True,
        flags=base + " gaokun-cover=1 gaokun-usb-wc=1 gaokun-usb-32bit=1",
    )
    require(b"gaokun-usb-32bit=1" in low32, "missing low-DMA option")
    for mode in (1, 2):
        flags = f"{base} gaokun-cover={mode} gaokun-usb-gfsr=1"
        if mode == 1:
            flags += " gaokun-usb-wc=1"
        before = tomllib.loads(menu("D39", single=True, flags=flags).decode())
        after = tomllib.loads(
            menu("D39", single=True, flags=flags + f" {MP_CHECK}=1").decode()
        )
        before["entry"][0]["args"] += f" {MP_CHECK}=1"
        require(
            before == after and len(after["entry"][0]["args"]) < 1000,
            "MP gate changed other arguments",
        )
        context = tomllib.loads(
            menu("D39", single=True, flags=flags + f" {MP_CHECK}=1 {MP_CB}=1").decode()
        )
        after["entry"][0]["args"] += f" {MP_CB}=1"
        require(
            context == after and len(context["entry"][0]["args"]) < 1000,
            "MP context option changed other arguments",
        )
        nested = tomllib.loads(
            menu(
                "D39", single=True, flags=flags + f" {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1"
            ).decode()
        )
        context["entry"][0]["args"] += f" {MP_S2}=1"
        require(
            nested == context and len(nested["entry"][0]["args"]) < 1000,
            "MP stage-2 option changed other arguments",
        )
        if mode == 2:
            probe = f"{flags} {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1 {MP_PROOF}=1"
            trial = tomllib.loads(menu("D39", single=True, flags=probe).decode())
            validate_mp_update(options(probe))
            require(
                trial["entry"][0]["args"]
                == nested["entry"][0]["args"] + f" {MP_PROOF}=1"
                and len(trial["entry"][0]["args"]) < 1000,
                "single-page trial changed other settings",
            )
            audit = tomllib.loads(
                menu(
                    "D39",
                    single=True,
                    flags=flags + f" {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1 {MP_AUDIT}=1",
                ).decode()
            )
            nested["entry"][0]["args"] += f" {MP_AUDIT}=1"
            require(
                nested == audit and len(audit["entry"][0]["args"]) < 1000,
                "MP domain audit changed other arguments",
            )
            pool = tomllib.loads(
                menu(
                    "D39",
                    single=True,
                    flags=flags
                    + f" {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1 {MP_AUDIT}=1 {MP_POOL}=1",
                ).decode()
            )
            audit["entry"][0]["args"] += f" {MP_POOL}=1"
            require(
                audit == pool and len(pool["entry"][0]["args"]) < 1000,
                "MP pool inspection changed other arguments",
            )
    for release, flags in (
        ("D39", f"gaokun-cover=2 {MP_PROOF}=1"),
        (
            "D39",
            f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1 {MP_PROOF}=1",
        ),
        ("D39", f"{host}{' '.join(full)} {MP_PROOF}=1"),
        ("D39", f"{probe} {MP_AUDIT}=1"),
        ("D39", f"{probe} {MP_POOL}=1"),
        ("D39", f"{probe} {MP_PROOF}=1"),
        ("D39", f"{probe} {PMAP_SLICE}=1"),
        ("D39", f"{probe} {D30_MASKED_BSD}"),
        (
            "D39",
            f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1 {MP_POOL}=1",
        ),
        (
            "D39",
            f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1 {MP_AUDIT}=0 {MP_POOL}=1",
        ),
        (
            "D39",
            f"gaokun-cover=1 gaokun-usb-wc=1 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1 {MP_AUDIT}=1 {MP_POOL}=1",
        ),
        (
            "D39",
            f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1 {MP_AUDIT}=1",
        ),
        (
            "D39",
            f"gaokun-cover=1 gaokun-usb-wc=1 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1 {MP_AUDIT}=1",
        ),
        (
            "D39",
            f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1 {MP_AUDIT}=1 {PMAP_SLICE}=1",
        ),
        ("D39", f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_S2}=1"),
        ("D39", f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=0 {MP_S2}=1"),
        (
            "D39",
            f"gaokun-cover=1 gaokun-usb-wc=1 gaokun-usb-gfsr=1 gaokun-usb-32bit=1 {MP_CHECK}=1 {MP_CB}=1 {MP_S2}=1",
        ),
        ("D39", f"gaokun-cover=1 gaokun-usb-wc=1 gaokun-usb-gfsr=1 {MP_CB}=1"),
        ("D39", f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=0 {MP_CB}=1"),
        ("D39", f"gaokun-cover=1 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1"),
        (
            "D39",
            f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {MP_CB}=1 {PMAP_SLICE}=1",
        ),
        ("D39", f"gaokun-cover=1 {MP_CHECK}=1"),
        ("D39", f"gaokun-cover=1 gaokun-usb-gfsr=1 {MP_CHECK}=1"),
        (
            "D39",
            f"gaokun-cover=1 gaokun-usb-gfsr=1 gaokun-usb-wc=1 gaokun-usb-32bit=1 {MP_CHECK}=1",
        ),
        ("D39", f"gaokun-cover=2 gaokun-usb-gfsr=1 {MP_CHECK}=1 {D30_MASKED_BSD}"),
        ("D38", "gaokun-cover=2"),
        ("D39", "gaokun-cover=3"),
        ("D39", "gaokun-usb-gfsr=1"),
        ("D39", "gaokun-cover=2 gaokun-usb-32bit=1"),
        ("D39", "gaokun-cover=2 gaokun-usb-wc=1"),
        ("D39", f"gaokun-cover=2 {D30_MASKED_BSD}"),
        ("D39", f"gaokun-cover=1 gaokun-usb-wc=1 {PMAP_SLICE}=1"),
    ):
        try:
            menu(release, single=True, flags=flags)
        except ValueError:
            continue
        raise ValueError("invalid MP combination accepted " + flags)


def check():
    osk.check_policy()
    check_cover_timeout()
    check_mp_menus()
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
            base_args = menu(release, single=True).decode()
            original = tomllib.loads(base_args)["entry"][0]["args"]
            for mode in (0, 1, 2):
                token = f"gaokun-osk={mode}"
                trial = tomllib.loads(menu(release, single=True, flags=token).decode())
                require(
                    trial["entry"][0]["args"] == original + " " + token,
                    "OSK changed other flags",
                )
            repair = "gaokun-osk=1 gaokun-osk-fix=1"
            repaired = tomllib.loads(menu(release, single=True, flags=repair).decode())
            require(
                repaired["entry"][0]["args"] == original + " " + repair,
                "OSK repair menu drift",
            )
            for v, flags in (
                ("D37", "gaokun-osk=1"),
                ("D38", "gaokun-osk=2"),
                (release, "gaokun-osk=3"),
                (release, "gaokun-osk=1 gaokun-osk=0"),
                (release, "gaokun-osk-fix=1"),
                (release, "gaokun-osk=2 gaokun-osk-fix=1"),
                (release, repair + " gaokun-cover=2"),
                (release, repair + " gaokun-cover=1"),
            ):
                try:
                    menu(v, single=True, flags=flags)
                except ValueError:
                    continue
                raise ValueError("invalid OSK selection")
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
                and osk.MARKER in contents
                and b"gaokun-osk-fix\0" in contents
                and bytes.fromhex(osk.LEGACY_EXE) in contents
                and b"GaokunKeyboardReady" in contents
                and b"OSK mode=%u rc=%d changed=%u agent=%u assist=%u" in contents
                and b"GK3CoverIRQ irq=" in contents
                and b"cover isolated=1 stage=4 host=0" in contents
                and all(k.encode() + b"\0" in contents for k in MP_SWITCHES)
                and all(
                    k in contents
                    for k in (
                        b"MPREG mode=",
                        b"MPFAULT ro=",
                        b"MPDMA wc=",
                        b"MPBOOT n=",
                        b"MPIO base=",
                        b"MPBUF orig=",
                        b"MPFW used=",
                        b"MPPATH sid=",
                        b"MPGATE host=",
                        b"MPTEST db=",
                        b"MPSTOP stopped=",
                        MP_PROOF.encode() + b"\0",
                        b"MPONE isolated=1 host=0 pages=1 limit=1",
                        b"MPFMT bits=",
                        b"MPPAGE rc=",
                        b"gfsr=%x intact=%u",
                        MP_CHECK.encode() + b"\0",
                        MP_CB.encode() + b"\0",
                        b"MPCBA cb=",
                        b"MPCBPOST cb=",
                        b"MPCBLIVE enabled=",
                        MP_S2.encode() + b"\0",
                        b"MPS2LINK index=",
                        b"MPS2ATTR valid=",
                        b"MPS2 valid=",
                        b"MPS2POST stable=",
                        b"MPS2LIVE enabled=",
                        MP_AUDIT.encode() + b"\0",
                        b"MPDOMAIN begin=",
                        b"MPSTREAM active=",
                        b"MPPEER matches=",
                        MP_POOL.encode() + b"\0",
                        b"MPPOOL s1=",
                        b"MPCLASS refs=",
                        b"nc=%u reject=%u",
                        b"UsbHostControllerUSB2LPMPolicy",
                        b"UsbHostControllerUSB3LPMPolicy",
                        b"MPBAND phase=",
                        b"MPRESULT checked=",
                        b"MPLOOK cb=",
                        b"MPSKIP cb=",
                        b"MPREF cb6links=",
                        b"MPBANK cb=",
                        b"MPPT rc=",
                        b"active=0 distinct=1",
                        b"MPPLAN refs=",
                        b"cover ring policy=",
                        b"attr=%u rx=%u",
                    )
                )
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
