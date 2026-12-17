"""Display diagnostics for the two larger HVF fixtures, without assuming a desktop."""

import json
import os
import re

import storage_disk as disk
from d30 import HASH, digest, require
from stack import R
from storage import D


def capture(suffix):
    work = D.parent / "qemu" / ("storage-cache-7-init-public-2g" + suffix)
    sample = json.loads((work / "result.json").read_text())
    require(
        sample["sha256"] == digest(D / "public/kernel.macho") and sample["window_bytes"] == 2**31,
        "wrong VM",
    )
    require(digest(work / "screen.ppm") == sample["screenshot_sha256"], "display capture changed")
    info = {
        k: sample[k]
        for k in [
            "sample_seconds",
            "window_bytes",
            "disk_sha256",
            "screenshot_sha256",
            "panic",
            "panic_bytes",
            "display",
            "data",
            "ramdisk",
            "storage",
            "root",
            "cache",
            "policy",
        ]
    }
    info["sampled_services"] = sample.get("pid1", {}).get("sampled_services", {})
    txt = (work / "xnu.log").read_text()
    info["msgbuf_sha256"] = digest(work / "xnu.log")
    info["pressure_kills_logged"] = txt.count("memorystatus: killing")
    info["runtime_files"] = {
        ext: digest(work / "stage/EFI/UniXNU/Payloads" / ("kernel.macho." + ext))
        for ext in ("gpuaddon", "trustcache")
    }
    if suffix:
        require(
            all(
                HASH["EFI/UniXNU/Payloads/kernel-test.macho." + ext] == value
                for ext, value in info["runtime_files"].items()
            ),
            "wrong D30 renderer",
        )
    if "GK3Storage: SMMUv3" in txt:
        info["dma"] = disk.audit_trace(work, txt)
    else:
        info["dma_cross_check"] = (
            "Unavailable. The guest message buffer no longer contains the initial SMMU mapping."
        )
        info["trace_sha256"] = digest(work / "dma.log")
    if sample["panic"]:
        log = (work / "panic.log").read_bytes().decode("utf8", "replace")
        line = re.search(r"panic\(cpu [^\n]+", log)
        info["reason"] = line[0][:240] if line else "reboot"
        info["panic_stack"] = sample.get("panic_stack", [])[-14:]
    return info


if __name__ == "__main__":
    os.umask(0o077)
    a, b = capture(""), capture("-cpumetal")
    require(a["disk_sha256"] == b["disk_sha256"], "different virtual disks")
    result = {
        "scope": "QEMU HVF local display diagnostics. D30 addon and paired trust cache on the same reconstructed VM kernel. Does not exercise an Adreno GPU.",
        "kernel_sha256": digest(D / "public/kernel.macho"),
        "without_renderer": a,
        "d30_software_bundle": b,
    }
    p = R / "evidence/display.json"
    tmp = p.with_suffix(".tmp")
    tmp.write_text(json.dumps(result, indent=2) + "\n")
    tmp.replace(p)
    print("Saved GOP samples", a["display"]["gop_transfers"], b["display"]["gop_transfers"])
