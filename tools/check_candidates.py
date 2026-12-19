"""Read back native build artifacts and check their isolation. No device access."""

import json
import tempfile
import tomllib

import desktop_addon
import journal
import osk
from d30 import MENU, R, digest, require
from device import OUT
from device_package import (
    D30_MASKED_BSD,
    D31,
    GPU_FENCE,
    GPU_STATS,
    GPU_DCVS,
    GPU_CACHE,
    WIFI_PROBE,
    GPU_PREFLIGHT,
    TOUCH_SPI,
    SE6_PROBE,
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
from stack import read, run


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


def check_gpu_counter_math():
    # Parser arithmetic only. Never write synthetic records to the journal.
    initial = {"A1.rc": 0, "A1.cpuUs": 1, "A1.xo": 1, "A1.busy": 1, "A1.cp": 1}
    later = {"A1.rc": 0, "A1.cpuUs": 2000001, "A1.xo": 38400001,
             "A1.busy": 9600001, "A1.cp": 540000001}
    result = journal.gpu_counter_interval(initial, later)
    require(result["effective_khz"] == 270000 and result["busy_pct"] == 25,
            "GPU reference conversion")
    for key, value in (("rc", 4), ("cp", 0), ("cp", 2_000_000_001),
                       ("xo", 1), ("busy", 40_000_001), ("cpuUs", 20_000_001)):
        sample = {**later, "A1." + key: value}
        require("error" in journal.gpu_counter_interval(initial, sample),
                "invalid GPU counter accepted")
    row = "WS 1 login 2 Finder 3 Dock 4\nGOP accepted=1 copies=1 rejected=0\n"
    require(journal.gpu_telemetry(journal.performance([(0, row)]), 0) is None,
            "legacy boot acquired telemetry")
    partial = row + "A1 rc=0 bootKHz=270000 mask=254 temp_dC=412 cpuUs=1\n"
    stats = journal.gpu_telemetry(journal.performance([(0, partial), (2000, partial)]), 0)
    require(stats["peak_gpuss_c"] is None and stats["all"] is None and
            stats["invalid_intervals"] == {"missing_counter": 1}, "incomplete A1 sample")
    require(journal.dcvs_evidence([], [(1, "GK3Power: notify-restart\n")]) is None,
            "legacy shutdown acquired DCVS counters")
    for state, ack, error, confirmed in (
        (0, 0, 0, False), (1, 4, 0, False), (2, 1, 0, True),
        (2, 4, 0, False), (3, 1, 104, False), (3, 6, 10, False),
    ):
        event = (f"GK3Power: notify-halt\nDCVS retire={state} ack={ack} "
                 f"err={error} votes=4\n")
        result = journal.dcvs_evidence([], [(1, event)])
        require(result["retirement"][0]["floor_confirmed"] is confirmed,
                "misclassified DCVS retirement")


def check_import_scope():
    # The installed pair must negotiate this extension. No replacement
    # Vulkan library, boot-time installer or extra trust entry is needed.
    macos = desktop_addon.PLUGIN / desktop_addon.NAME / "Contents/MacOS"
    for name, symbol in (
        ("NativeAdrenoMetal", "_nmb_device_set_darwin_submit_manifest"),
        ("libvulkan_freedreno.dylib", "_tu_darwin_supports_submit_manifest"),
    ):
        exports = read("xcrun", "nm", "-arch", "arm64e", "-gjU", macos / name)
        require(symbol in exports.splitlines(), "missing import manifest export " + symbol)

    # Check diagnostics, including the separation between estimated and
    # actual omissions. These lines exercise the parser only.
    def line(mode, step, skipped):
        return (f"GOP accepted={step} copies={step} rejected=0\nTP hid={step}\n"
                f"A2B req={mode} mode={mode} wire={step} ok={step} use={int(mode==2)*step} old=0\n"
                f"A2B pubKiB={4096*step} couldKiB={1024*step} skipKiB={skipped*step}\n"
                f"A2B acqKiB={2048*step} savedKiB=0\n")

    require(journal.cache_scope_evidence({"samples": []}, 0) is None,
            "old journal acquired cache scope evidence")
    for mode, skipped, state in (
        (1, 0, "observation_only"), (1, 1024, "observation_violation"),
        (2, 0, "no_omission_observed"), (2, 1024, "scoped_observed"),
    ):
        perf = journal.performance([(i*2000, line(mode, i, skipped)) for i in (0, 1)])
        info = journal.cache_scope_evidence(perf, 0)
        require(info["state"] == state and info["active_publish_potential_pct"] == 25
                and info["active_omitted_mib_per_copy"] == skipped/1024,
                "invalid cache scope classification")


def check_wifi_probe():
    decode = journal.wifi_probe_evidence
    sample = (
        "WIFI1 end=ready pwr=80000000 clk=0 pins=2102 rc=2 ep=2\n"
        "WIFI1 cfg=0 off=60000 entry=1000100 link=12 atu=6 id=110317cb\n"
        "WIFI1 bar=30400004 pa=30400000 bytes=20000 ver=1000000 stat=0\n"
        "WIFI1 bhi=200 ee=2 status=0 soc=40072100 tempAtu=0\n"
    )
    require(decode([(1, "D39 root=1")]) is None, "W1 invented evidence")
    require(decode([(1, "WIFI1 end=pending"), (2, sample)])["ready"],
            "W1 complete sample not recognized")
    rows = sample.splitlines(keepends=True)
    require(not decode([(1, "".join(rows[:2])), (2, "".join(rows[2:]))])["complete"],
            "W1 joined partial samples")
    for src, bad in (
        ("end=ready", "end=power"), ("pa=30400000", "pa=31fff000"),
        ("rc=2", "rc=6"), ("ep=2", "ep=6"), ("ver=1000000", "ver=0"),
        ("bhi=200", "bhi=20000"), ("tempAtu=0", "tempAtu=1"),
        ("id=110317cb", "id=ffffffff"), ("clk=0", "clk=1"),
        ("soc=40072100", "soc=broken"), ("tempAtu=0", ""),
    ):
        require(not decode([(1, sample), (2, sample.replace(src, bad))])["ready"],
                "W1 accepted invalid sample " + bad)
    for count, leaf, valid in ((16, 1, True), (0, 1, False), (16, 0, False)):
        ram = f"W1RAM pages={count} layout=1 leaves={leaf} vacant=1\n"
        snapshot = decode([(1, sample + ram)])
        require(snapshot["ready"] and snapshot["nvme_inventory"]["consistent"] == valid,
                "W1 PCIe result incorrectly mixed with NVMe RAM evidence")


def check_experiments():
    spi = ("SPI6 end=ready halt=0 hw=300a0000 fw=120 proto=1\n"
           "SPI6 if=0 state=0 dma=0 depth=128 bits=32\n")
    require(journal.se6_evidence([(1, spi)])["fifo_candidate"], "SE6 wide FIFO")
    for old, bad in (("ready","clocks"), ("halt=0","halt=4"), ("dma=0","dma=1"),
                     ("bits=32","bits=8"), ("fw=120","fw=320"), ("if=0","if=1"),
                     ("300a0000","30010000"), ("depth=128","")):
        require(not journal.se6_evidence([(1, spi.replace(old,bad))])["fifo_candidate"],
                "SE6 accepted invalid candidate " + bad)
    row = ("GOP accepted=10 copies=10\n"
           "PF take=12 adopted=10 back=2 miss=2 closed=2\n"
           "PF KiB=1200 us=200 wait=55 defer=8\n")
    pf = journal.preflight_evidence(journal.performance([(1,row)])["samples"])
    require(pf["balance"] == 0 and pf["pool_clear_observed"] and pf["defer"] == 8,
            "GPU PF totals")
    require(not journal.preflight_evidence([{"ms": 1, "PF.take": 9}])["complete"],
            "GPU PF partial sample")
    require(journal.preflight_evidence([]) is None and journal.se6_evidence([]) is None,
            "empty journal acquired experimental results")


def check():
    check_gpu_counter_math()
    check_import_scope()
    check_wifi_probe()
    check_experiments()
    with tempfile.TemporaryDirectory() as temp:
        for name in (
            "wifi_w1_host", "wifi_w2_smmu_host", "gpu_preflight", "geni_spi_host",
            "gpu_present_pin", "gpu_gmu_acd", "himax_filter_host", "himax_spi_retry_host",
            "landscape_viewport_host", "wifi_w3_mhi_host", "wifi_w3_rings_host",
        ):
            binary = temp + "/" + name
            run("xcrun", "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-fno-omit-frame-pointer", R / "tests" / (name + ".cpp"), "-o", binary)
            run(binary)
        for name in ("fence", "gpu_dcvs", "gpu_cache"):
            binary = temp + "/check-" + name
            run("xcrun", "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-I", R / "gpu/native", "-I", R / ".build/src/Adreno740",
                R / "tests" / (name + ".cpp"), "-o", binary)
            run(binary)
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
            for value in (0, 1, 2):
                token = f"{GPU_CACHE}={value}"
                trial = tomllib.loads(menu(release, single=True, flags=token).decode())
                require(trial["entry"][0]["args"] == original + " " + token,
                        "A2b changed unrelated flags")
            for value in (0, 1):
                token = f"{GPU_STATS}=1 {GPU_DCVS}={value}"
                trial = tomllib.loads(menu(release, single=True, flags=token).decode())
                require(trial["entry"][0]["args"] == original + " " + token,
                        "DCVS changed unrelated flags")
            for value in (0, 1, 2):
                token = f"{WIFI_PROBE}={value}"
                trial = tomllib.loads(menu(release, single=True, flags=token).decode())
                require(trial["entry"][0]["args"] == original + " " + token,
                        "Wi-Fi probe changed unrelated flags")
            for option in (GPU_FENCE, GPU_STATS, GPU_PREFLIGHT, SE6_PROBE):
                for value in (0, 1):
                    token = f"{option}={value}"
                    trial = tomllib.loads(menu(release, single=True, flags=token).decode())
                    require(trial["entry"][0]["args"] == original + " " + token,
                            "experiment changed unrelated flags")
            locked = repair + " gaokun-osk-lock=1"
            for value in (0, 1):
                token = f"gaokun-digitizer=1 {locked} {TOUCH_SPI}={value}"
                trial = tomllib.loads(menu(release, single=True, flags=token).decode())
                require(trial["entry"][0]["args"] == original + " " + token,
                        "GPIO SPI changed unrelated flags")
            lock_menu = tomllib.loads(menu(release, single=True, flags=locked).decode())
            require(
                lock_menu["entry"][0]["args"] == original + " " + locked,
                "OSK lock menu drift",
            )
            repaired = tomllib.loads(menu(release, single=True, flags=repair).decode())
            require(
                repaired["entry"][0]["args"] == original + " " + repair,
                "OSK repair menu drift",
            )
            for v, flags in (
                ("D38", f"{GPU_FENCE}=1"),
                ("D38", f"{GPU_STATS}=1"),
                ("D38", f"{GPU_DCVS}=0"),
                ("D38", f"{GPU_CACHE}=1"),
                ("D38", f"{WIFI_PROBE}=1"),
                ("D38", f"{WIFI_PROBE}=2"),
                ("D38", f"{GPU_PREFLIGHT}=1"),
                ("D38", f"{SE6_PROBE}=1"),
                ("D38", f"gaokun-digitizer=1 {TOUCH_SPI}=1"),
                (release, f"{TOUCH_SPI}=1"),
                (release, f"gaokun-digitizer=1 {locked} {TOUCH_SPI}=1 {SE6_PROBE}=1"),
                (release, f"{GPU_PREFLIGHT}=2"),
                (release, f"{WIFI_PROBE}=3"),
                (release, f"{WIFI_PROBE}=1 {WIFI_PROBE}=0"),
                (release, f"{GPU_CACHE}=3"),
                (release, f"{GPU_CACHE}=2 {GPU_CACHE}=1"),
                (release, f"{GPU_DCVS}=1"),
                (release, f"{GPU_STATS}=0 {GPU_DCVS}=1"),
                (release, f"{GPU_STATS}=1 {GPU_DCVS}=1 gaokun-cover=1"),
                (release, f"{GPU_STATS}=1 {GPU_DCVS}=2"),
                (release, f"{GPU_STATS}=2"),
                (release, f"{GPU_STATS}=1 {GPU_STATS}=0"),
                (release, f"{GPU_FENCE}=2"),
                (release, f"{GPU_FENCE}=1 {GPU_FENCE}=0"),
                ("D37", "gaokun-osk=1"),
                ("D38", "gaokun-osk=2"),
                (release, "gaokun-osk=3"),
                (release, "gaokun-osk=1 gaokun-osk=0"),
                (release, "gaokun-osk-fix=1"),
                (release, "gaokun-osk-lock=1"),
                (release, "gaokun-osk=2 gaokun-osk-lock=1"),
                (release, locked + " gaokun-cover=1"),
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
                and bytes.fromhex(osk.UUID_EXE) in contents
                and b"gaokun-osk-lock\0" in contents
                and b"gaokun-osk-lock=\0" in contents
                and b"com.apple.screenIsLocked\0" in contents
                and b"com.apple.screenIsUnlocked\0" in contents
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
            (b"GK3Touch: SPI probe=", name in ("spi","stable")),
            (GPU_PREFLIGHT.encode()+b"\0", name == "stable"),
            (b"PF take=", name == "stable"),
            (b"PF KiB=", name == "stable"),
            (TOUCH_SPI.encode()+b"\0", name == "stable"),
            (b"GK3Touch: SPI fallback to I2C", name == "stable"),
            (SE6_PROBE.encode()+b"\0", name == "stable"),
            (b"SPI6 end=", name == "stable"),
            (b"W1RAM pages=", name == "stable"),
            (b"PAR mask=", name == "stable"),
            (GPU_FENCE.encode() + b"\0", name == "stable"),
            (b"A2 hit=", name == "stable"),
            (GPU_STATS.encode() + b"\0", name == "stable"),
            (b"A1 rc=", name == "stable"),
            (b"A1 xo=", name == "stable"),
            (GPU_DCVS.encode() + b"\0", name == "stable"),
            (b"DCVS state=", name == "stable"),
            (b"DCVS retire=", name == "stable"),
            (GPU_CACHE.encode() + b"\0", name == "stable"),
            (b"A2B req=", name == "stable"),
            (b"A2B pubKiB=", name == "stable"),
            (b"A2B acqKiB=", name == "stable"),
            (WIFI_PROBE.encode() + b"\0", name == "stable"),
            (b"WIFI1 end=", name == "stable"),
            (b"WIFI1 bhi=", name == "stable"),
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
