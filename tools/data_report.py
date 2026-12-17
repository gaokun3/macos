"""Compare two read-only storage VMs with an identical, volatile APFS Data seed."""

import json
import os
import struct

import vm_data
from d30 import digest, require
from stack import R, X, read
from storage import LLVM, D
from storage_report import capture


def measure(variant):
    work = D.parent / "qemu" / ("storage-cache-7-init-" + variant)
    raw = (work / "xnu.log").read_text()
    result = json.loads((work / "result.json").read_text())
    kernel = D / variant / "kernel.macho"
    s = capture("cache", 7, digest(kernel), work.name)
    for key in ("data", "ramdisk", "seed"):
        s[key] = result[key]
    require(vm_data.seed_info() == s["seed"], "changed Data seed")
    names = read(LLVM / "llvm-nm", "--defined-only", kernel)
    public = "_sysctl__security_mac_lockdown_mode_state_public" in names
    require(public == (variant == "public"), "sysctl control mismatch")
    s["public_state_sysctl"] = public
    s["kernel_sha256"] = digest(kernel)
    pay = work / "stage/EFI/UniXNU/Payloads"
    addon = pay / "kernel.macho.gpuaddon"
    require(
        struct.unpack_from("<I", addon.read_bytes(), 8)[0] == 1, "unexpected runtime components"
    )
    s["helper_sha256"] = digest(addon)
    s["runtime_trust_sha256"] = digest(pay / "kernel.macho.trustcache")
    s["lines"] = [
        line[:260]
        for line in raw.splitlines()
        if any(
            item in line
            for item in [
                "owner Data: 18 firmlinks",
                "Data disk started",
                "owner Data: apfs_boot_util",
                "owner Data: App cryptex",
                "[Event: mount-phase-",
                "Early boot complete.",
                "pid 1 exited",
                "MACH Reboot",
                "mount-complete volume Data",
            ]
        )
    ][-18:]
    return s


def main():
    control = measure("data")
    candidate = measure("public")
    for key in ("disk_sha256", "seed", "helper_sha256", "runtime_trust_sha256"):
        require(control[key] == candidate[key], "uncontrolled change in " + key)
    problem = next(t["fault"] for t in control["pid1"]["threads"] if "fault" in t)
    slide = int(problem["slide"], 16)
    calls = [
        hex(int(v, 16) - slide - 4) for v in problem["user_returns"] if int(v, 16) >= 0x180000000
    ]
    require("0x181ef2f24" in calls and "0x181ef1344" in calls, "unexpected failure in control")
    policy = "DevEslam1/UniXNU-pipa-macos27"
    pin = json.loads((R / "sources.json").read_text())[policy]
    patch = "patches/xnu-12377/05-macos-lockdown-mode-state-public.patch"
    obj = {
        "scope": "Local QEMU HVF only. Private volatile Data, two authenticated read-only Apple volumes. No tablet changes or physical GPU submissions.",
        "device_ready": False,
        "source": policy,
        "revision": pin,
        "patch": patch,
        "patch_sha256": digest(X / "src/UniXNU-pipa-macos27" / patch),
        "control_call_sites": {
            "image": "/usr/lib/system/libsystem_darwin.dylib",
            "query": "security.mac.lockdown_mode_state_public",
            "query_string": "0x181ef3d55",
            "unslid_calls": calls,
            "frames": [
                "__os_lockdown_mode_enabled_block_invoke",
                "__os_lockdown_mode_enabled_block_invoke.cold.1",
                "abort_report_np",
                "abort",
            ],
        },
        "control": control,
        "candidate": candidate,
    }
    path = R / "evidence/data.json"
    temp = path.with_suffix(".tmp")
    temp.write_text(json.dumps(obj, indent=2) + "\n")
    temp.replace(path)
    for sample in (control, candidate):
        d = sample["data"]
        require(
            sample["root"]["owner_accepted"]
            and sample["cache"]["authorized"]
            and sample["cache"]["readonly"]
            and not sample["policy"]["rejected_blocks"],
            "root chain",
        )
        require(
            d["data_stage"] >= 5
            and d["data_readonly"] == 0
            and not d["data_status"]
            and not d["boot_manifest_status"]
            and not d["boot_shim_status"]
            and sample["ramdisk"]["writes"]
            and not sample["ramdisk"]["failures"],
            "writable Data missing",
        )
    require(
        not candidate["panic"]
        and not candidate["panic_bytes"]
        and candidate["root"]["init_spawned"]
        and candidate["pid1"]["name"] == "launchd",
        "failure after Data mount",
    )
    print("PASS VM-only Data mount, verified SystemOS, launchd running")


if __name__ == "__main__":
    os.umask(0o077)
    main()
