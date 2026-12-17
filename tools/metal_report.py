"""Reconcile separate software discovery, synchronization, and display experiments."""

import json
import os
import re
import struct

from d30 import HASH, KERNEL, digest, require
from stack import R
from storage import D
from storage_disk import audit_trace


def capture(kernel, name):
    root = D.parent / "qemu" / name
    row = json.loads((root / "result.json").read_text())
    require(row["sha256"] == digest(D / kernel / "kernel.macho"), "stale kernel " + name)
    require(
        row["cpus"] == 7
        and row["accelerator"] == "hvf"
        and row["processor_avail_count"] == 7
        and row["timer_test"] == {"armed": 127, "fired": 127, "wrong": 0},
        "unexpected guest " + name,
    )
    for ext in ("gpuaddon", "trustcache"):
        require(row["runtime_files"][ext] == HASH[KERNEL + "." + ext], "unexpected runtime")
    require(row["screenshot_sha256"] == digest(root / "screen.ppm"), "capture changed")
    require(
        row["metal"]["stage"] == 5
        and row["metal"]["registry_id"]
        and row["metal"]["files"] == 12
        and row["metal"]["failed"] == 0
        and row["metal"]["status"] == 0,
        "bundle check",
    )
    require(
        row["root"]["owner_accepted"]
        and row["cache"]["authorized"]
        and row["data"]["data_stage"] == 5
        and row["data"]["data_status"] == 0
        and not row["policy"]["rejected_blocks"],
        "storage failed",
    )
    txt = (root / "xnu.log").read_text()
    tracing = not name.endswith("-notrace")
    if tracing:
        require(row["dma"] == audit_trace(root, txt), "DMA evidence mismatch")
    else:
        require(row["dma"] is None and "trace_scope" in row, "expected untraced control")
    data = {
        k: row[k]
        for k in (
            "sha256",
            "sample_seconds",
            "disk_sha256",
            "window_bytes",
            "screenshot_sha256",
            "clock_interface",
            "metal",
            "ws",
            "display",
            "refresh",
            "rejection",
            "panic",
            "panic_bytes",
        )
        if k in row
    }
    data["dma"] = row["dma"]
    data["process_list_complete"] = row["pid1"].get("process_list_complete", False)
    data["trace_scope"] = row.get("trace_scope", "QEMU DMA transactions checked")
    if row["pid1"].get("login_window"):
        data["login_thread"] = (
            row["pid1"]["login_window"]["threads"][0].get("user", {}).get("stack", [])
        )
    data["pixel_count"] = sum(
        any(pixel)
        for pixel in struct.iter_unpack(
            "BBB", (root / "screen.ppm").read_bytes().split(b"\n", 3)[3]
        )
    )
    data["ramdisk_failures"] = row["ramdisk"]["failures"]
    data["pressure_kills_logged"] = txt.count("memorystatus: killing")
    data["seed"] = row["seed"]["sha256"]
    data["log_sha256"] = digest(root / "xnu.log")
    data["services"] = row["pid1"].get("sampled_services", {})
    data["records"] = [
        line[:215]
        for line in txt.splitlines()
        if any(
            t in line
            for t in (
                "GK3Clock:",
                "GK3Metal:",
                "owner Data: GPU addon",
                "IOTimeSyncDaemonService::registerProcess",
                "gaokun-fb: frame",
            )
        )
    ][:9]
    data["deny_dynamic_code"] = bool(
        re.search(r"WindowServer\(\d+\) deny\(1\) dynamic-code-generation", txt)
    )
    threads = row["pid1"].get("window_server", {}).get("threads", [])
    if threads:
        data["main_thread"] = threads[0].get("user", {}).get("stack", [])
    if row["panic"]:
        text = (root / "panic.log").read_bytes().decode("utf8", "replace")
        cause = re.search(r"panic\(cpu [^\n]+", text)
        data["reason"] = cause[0][:240] if cause else "reboot"
        data["stack"] = row.get("panic_stack", [])[8:16]
    data["captures"] = {f.stem: digest(f) for f in root.glob("screen-*.ppm")}
    return data


def main():
    trials = [
        ("service", "metal", "metal-7-13"),
        ("clock", "metal-clock", "metal-7-21-clock"),
        ("jit", "metal-render", "metal-7-21-clock-jit"),
    ]
    trials.extend([("scaled", "metal-scale", "metal-7-100-clock-jit-refresh-scale-6g")])
    controls = [
        ("refresh-90", "metal-render", "metal-7-90-clock-jit-refresh"),
        ("geometry", "metal-render", "metal-7-43-clock-jit-refresh"),
        ("native_size", "metal-render", "metal-7-65-clock-jit-refresh-1x"),
        ("scaled_2g", "metal-scale", "metal-7-90-clock-jit-refresh-scale"),
        ("jit_early_timeout", "metal-render", "metal-7-45-clock-jit"),
    ]
    controls.append(
        ("login_sample", "metal-scale", "metal-7-120-clock-jit-refresh-scale-6g-notrace")
    )
    controls.append(("no_trace", "metal-scale", "metal-7-100-clock-jit-refresh-scale-6g-notrace"))
    trials.extend(row for row in controls if (D.parent / "qemu" / row[2] / "result.json").is_file())
    report = {
        "scope": "Local software Metal in an isolated HVF VM. No hardware Adreno submissions. A swap count alone does not prove a visible desktop.",
        "bits": {
            "1": "XnuCpuMetal",
            "2": "libxnu_m2v.dylib",
            "4": "libvulkan.1.dylib",
            "8": "libvulkan_lvp.dylib",
        },
        "device_ready": False,
    }
    for key, k, name in trials:
        report[key] = capture(k, name)
    for k in ("seed", "disk_sha256"):
        require(len({report[name][k] for name, _, _ in trials}) == 1, "guest inputs changed")
    require(
        not report["service"]["ws"]["map_bits"]
        and report["clock"]["ws"]["map_bits"] == 15
        and report["clock"]["clock_interface"]["stage"] == 6,
        "TimeSync comparison",
    )
    require(
        report["clock"]["ws"]["jit_denied"] and report["clock"]["deny_dynamic_code"], "JIT control"
    )
    jit = report["jit"]["ws"]
    require(jit["jit_ok"] == jit["renderer_jit"] > 0 and not jit["jit_denied"], "JIT result")
    # Keep numeric call sites tied to the 26C5035r SystemOS shared cache.
    lookups = {
        "0x23b0f7ad4": "TimeSync TSXDaemonServiceClient getSyncEntityManagerProxy",
        "0x18e1dce50": "QuartzCore DisplayExternalSyncObserver startObservingSSAMDevices",
        "0x1828dfe58": "SkyLight WSSystemCanCompositeWithMetal",
    }
    for k in ("service", "clock"):
        report[k]["symbols"] = {
            a: lookups[a] for a in report[k].get("main_thread", []) if a in lookups
        }
    dest = R / "evidence/metal.json"
    temp = dest.with_suffix(".tmp")
    temp.write_text(json.dumps(report, indent=2) + "\n")
    temp.replace(dest)
    print("Verified renderer discovery and JIT comparison")
    # Stability of the traced run and the untraced run are independent
    # outcomes. Neither can establish full desktop or hardware readiness.
    m = report["scaled"]
    require(
        m["display"]["scaled_frames"] > 0
        and m["display"]["legacy_swap_rejected_count"] == 0
        and m["display"]["last_lit_pixels"] > 0,
        "no usable frame evidence",
    )

    for label in ("scaled", "no_trace", "login_sample"):
        if label not in report:
            continue
        v = report[label]
        print(
            f"{label} accepted={v['display']['legacy_swap_accepted_count']} rejected={v['display']['legacy_swap_rejected_count']} lit={v['pixel_count']} panic={v['panic']}"
        )
    if m["panic"]:
        raise SystemExit(
            "Recorded traced VM failure. The display produces frames, but this run panicked."
        )


if __name__ == "__main__":
    os.umask(0o077)
    main()
