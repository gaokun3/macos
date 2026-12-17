"""Verify the NVMe VM evidence against the actual kernel, logs and QEMU transactions."""

import json
import os
import re
import sys

import storage_disk as disk
from d30 import HASH, digest, require
from rebuild import KERNEL
from stack import R, read, run
from storage import LLVM, SRC, D


def host():
    app = disk.fetch()
    run(
        "clang++",
        "-std=c++17",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-fsanitize=address,undefined",
        "-I",
        SRC,
        R / "tests/storage.cpp",
        "-o",
        D / "storage-check",
    )
    run(D / "storage-check", app)


def symbols():
    old = "EFI/UniXNU/Payloads/kernel-test.macho"
    original = max((R / ".local/backups").glob("D30-Screen-*")) / old
    require(digest(original) == HASH[old], "D30 changed")

    def names(image):
        return {
            (n, k): v
            for v, k, n in re.findall(
                r"^([a-f0-9]+) ([AST]) (\S*IOBlockStorageDevice\S*)$",
                read(LLVM / "llvm-nm", "--defined-only", image),
                re.MULTILINE,
            )
        }

    d30 = names(original)
    built = names(D / "kernel.macho")
    count = 0
    for (n, k), v in built.items():
        if k != "A":
            continue
        name = n.removesuffix(".original")
        require(
            d30.get((n, "A")) == v and built.get((name, "T" if name != n else "S")) == v,
            "storage symbol mismatch " + n,
        )
        count += 1
    require(count > 30, "storage binding count")
    return count


def capture(case, n, kernel, folder=None):
    work = D.parent / "qemu" / (folder or f"storage-{case}-{n}")
    r = json.loads((work / "result.json").read_text())
    require(r["sha256"] == kernel and r["case"] == case and r["cpus"] == n, "stale capture")
    require(
        r["hand_off"]
        and r["boot_el"] == 1
        and r["accelerator"] == "hvf"
        and r["page_size"] == 16384,
        "wrong guest",
    )
    require(
        r["processor_count"] == r["processor_avail_count"] == n
        and r["affinities"] == list(range(n))
        and r["armcpu_smp_running"] == n - 1,
        "CPU count",
    )
    mask = (1 << n) - 1
    require(
        r["timer_test"] == {"armed": mask, "fired": mask, "wrong": 0}
        and not any(r["armcpu_smp_fail"][:n]),
        "CPU counters",
    )
    raw = (work / "xnu.log").read_text()
    dma = disk.audit_trace(work, raw)
    require(dma == r["dma"], "DMA evidence changed")
    s = r["storage"]
    require(not (s["event"] or s["fault"]), "SMMU fault")
    if case not in ("system", "verified", "cache"):
        require(r["root_wait"] and not r["panic"] and not r["panic_bytes"], "unexpected boot state")
    if case in ("app", "system", "verified", "cache"):
        uid = disk.PROFILE["root"]["app_volume_uuid" if case == "app" else "os_volume_uuid"]
        require(
            r["raw_volume_sha256"] == (disk.APP_HASH if case == "app" else disk.OS_HASH),
            "source digest",
        )
        require(
            s["verified"] and s["published"] and s["bytes"] and s["requests"] and s["media"] >= 3,
            "missing storage counters",
        )
        require(
            any(
                "media AppleAPFSVolume " in line and f"uuid={uid} write=0" in line
                for line in raw.splitlines()
            ),
            "absent volume",
        )
        require("stable checkpoint indices:" in raw and dma["xnu_nvme_reads"] > 35, "APFS not read")
    elif case in ("bad-policy", "bad-block"):
        policy = r["policy"]
        require(
            not r["root"]["owner_accepted"]
            and not r["root"]["root_vnode"]
            and not policy["volume_matches"],
            "bad input selected as root",
        )
        if case == "bad-policy":
            require(
                not s["published"]
                and not policy["verified_policy"]
                and "stopped policy-invalid" in raw,
                "bad policy accepted",
            )
        else:
            require(
                policy["verified_policy"]
                and policy["rejected_blocks"]
                and "rejected block=256" in raw
                and "stopped policy-block" in raw,
                "bad APFS block passed",
            )
    else:
        reason = {"bad-gpt": "array-crc", "bad-type": "unexpected-gpt", "bad-nx": "bad-nxsb"}[case]
        require(
            not any(s.values()) and "GK3Storage: stopped " + reason + " " in raw,
            "invalid media published",
        )
    lines = [
        line
        for line in raw.splitlines()
        if any(
            t in line
            for t in (
                "GK3Policy:",
                "mount-complete volume Macintosh HD",
                "attempting to load /sbin/launchd",
                "[1(launchd)]",
                "GK3Storage: stopped",
                "GK3Storage: media AppleAPFSVolume ",
                "GK3Storage: GPT",
                "GK3Storage: SMMU",
                "stable checkpoint indices:",
                "BSD root:",
                "rooting via",
                "rootvp not authenticated",
                "cannot mount root",
                "root device is",
            )
        )
    ]
    # Never include the full private log, device identity or register dumps.
    summary = {
        k: r[k]
        for k in (
            "case",
            "cpus",
            "sample_seconds",
            "processor_avail_count",
            "timer_test",
            "panic",
            "panic_bytes",
            "disk_sha256",
            "raw_volume_sha256",
            "storage",
            "root_wait",
            "dma",
        )
    }
    summary.update(lines=lines[:16], log_sha256=digest(work / "xnu.log"))
    if "pid1" in r:
        summary["pid1"] = r["pid1"]
    if "cache" in r:
        summary["cache"] = r["cache"]
    if "policy" in r:
        summary["policy"] = r["policy"]
    if case in ("system", "verified", "bad-policy", "bad-block", "cache"):
        summary["root"] = r["root"]
        panic = (work / "panic.log").read_bytes().decode("utf8", "replace")
        match = re.search(r"panic\(cpu [^\n]+", panic)
        summary["first_panic"] = match[0][:220] if match else None
        summary["panic_log_sha256"] = digest(work / "panic.log")
    return summary


def report(system):
    kernel = digest(D / "kernel.macho")
    pre = json.loads((D / "kernel.json").read_text())
    require(
        pre["candidate_sha256"] == kernel
        and pre["mapping_complete"]
        and not pre["missing"]
        and not pre["stubbed"],
        "prelink mismatch",
    )
    base = digest(KERNEL)
    require(base != kernel, "storage kernel replaced baseline")
    cases = [("app", 2), ("app", 7), ("bad-gpt", 2), ("bad-type", 2), ("bad-nx", 2)]
    if system:
        cases.append(("system", 7))
    record = {
        "scope": "QEMU virt HVF with a separate read-only NVMe namespace and stage 1 SMMUv3. No tablet I/O, GPU activation or deployment.",
        "kernel_sha256": kernel,
        "baseline_sha256": base,
        "device_ready": False,
        "qemu": read("qemu-system-aarch64", "--version").splitlines()[0],
        "storage_abi_matches": symbols(),
        "virtual_sid": "0x20",
        "d30_expected_sid": "0x20100",
        "tests": [capture(case, n, kernel) for case, n in cases],
    }
    path = R / "evidence/storage.json"
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(record, indent=2) + "\n")
    tmp.replace(path)
    print(
        "PASS integrity checks for",
        len(cases),
        "VM samples and",
        record["storage_abi_matches"],
        "IOBlockStorageDevice bindings",
    )


def signed():
    from hashlib import sha256

    import volume_policy as vp

    header, key = vp.inputs()
    k = digest(vp.D / "kernel.macho")
    p = json.loads((vp.D / "kernel.json").read_text())
    require(
        p["candidate_sha256"] == k
        and not p["missing"]
        and not p["stubbed"]
        and p["mapping_complete"],
        "bad prelink",
    )
    with vp.BUNDLE.open("rb") as f:
        f.seek(48)
        require(
            f.read(544) == header and sha256(f.read()).digest() == header[88:120], "invalid policy"
        )
    signed = capture("verified", 7, k)
    corrupt = capture("bad-block", 2, k)
    bad = capture("bad-policy", 2, k)
    unsigned = capture("system", 7, digest(D / "kernel.macho"))
    require(
        unsigned["disk_sha256"]
        == signed["disk_sha256"]
        == bad["disk_sha256"]
        != corrupt["disk_sha256"],
        "disk mismatch",
    )
    require(
        unsigned["panic"] and "rootvp not authenticated" in (unsigned["first_panic"] or ""),
        "missing control failure",
    )
    policy = signed["policy"]
    require(
        signed["root"]["root_vnode"]
        and signed["root"]["owner_accepted"]
        and policy["readonly"] == 1
        and policy["decision"] == 1
        and policy["trust_enabled"] == 1
        and policy["verified_policy"]
        and policy["volume_matches"]
        and policy["verified_blocks"]
        and not policy["rejected_blocks"],
        "verification incomplete",
    )
    obj = {
        "scope": "Local HVF only. UniXNU owner policy, not Apple seal authentication or a tablet boot.",
        "device_ready": False,
        "kernel_sha256": k,
        "control_kernel_sha256": digest(D / "kernel.macho"),
        "signed_table_sha256": header[88:120].hex(),
        "public_key_sha256": sha256(key).hexdigest(),
        "policy_blocks": int.from_bytes(header[32:40], "little"),
        "control": unsigned,
        "verified": signed,
        "invalid_signature": bad,
        "invalid_block": corrupt,
    }
    path = R / "evidence/verified-root.json"
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(obj, indent=2) + "\n")
    tmp.replace(path)
    print("Confirmed signed owner root selection and rejection of modified signatures and blocks")
    require(
        not signed["panic"] and not signed["panic_bytes"], "subsequent failure after authentication"
    )


def cache():
    import hashlib

    from volume_policy import inputs

    k = digest(D / "cache/kernel.macho")
    control = capture("verified", 7, digest(D / "verified/kernel.macho"), "storage-verified-7-init")
    sample = capture("cache", 7, k, "storage-cache-7-init")
    require(
        control["pid1"]["pid"] == 1 and control["pid1"]["name"] == "launchd",
        "no PID 1 control sample",
    )
    data = (D / "cache/System.vroot").read_bytes()
    cursor = 64
    for kind in (False, True):
        header, _ = inputs(kind)
        require(data[cursor : cursor + 544] == header, "wrong signed header")
        cursor += 544
        end = cursor + 32 * int.from_bytes(header[32:40], "little")
        require(hashlib.sha256(data[cursor:end]).digest() == header[88:120], "policy hash")
        cursor = end
    require(cursor == len(data), "policy length")
    results = {
        "scope": "Separate local HVF VM with read-only OS and SystemOS. No writable Data store or AppOS in this configuration.",
        "kernel_sha256": k,
        "control_kernel_sha256": digest(D / "verified/kernel.macho"),
        "systemos_sha256": disk.PROFILE["root"]["systemos_image_sha256"],
        "handoff_bytes": len(data),
        "device_ready": False,
        "system_only": control,
        "dual": sample,
    }
    out = R / "evidence/systemos.json"
    temp = out.with_suffix(".tmp")
    temp.write_text(json.dumps(results, indent=2) + "\n")
    temp.replace(out)
    c = sample["cache"]
    require(
        c["authorized"] == c["readonly"] == c["root_recheck"] == 1
        and c["mount_status"] == c["status"] == 0
        and sample["root"]["owner_accepted"],
        "SystemOS not authorized",
    )
    require(
        any(
            disk.PROFILE["root"]["systemos_volume_uuid"] + " write=0" in line
            for line in sample["lines"]
        ),
        "cache identity mismatch",
    )
    require(not sample["policy"]["rejected_blocks"], "verified read failure")
    print("Verified two authenticated read-only volumes")
    require(not sample["panic"] and not sample["panic_bytes"], "panic after volume stage")


def va47():
    from va_check import compare

    widths = compare()
    previous = capture("cache", 7, widths["control"]["sha256"], "storage-cache-7-init")
    fresh = capture("cache", 7, widths["candidate"]["sha256"], "storage-cache-7-init-va47")
    require(previous["disk_sha256"] == fresh["disk_sha256"], "not the same read-only disk")
    raw = previous["pid1"]["threads"][0]["fault"]
    pc = int(raw["pc"], 16) - int(raw["slide"], 16)
    observation = {"unslid_pc": hex(pc), "instruction": raw.get("instruction")}
    if pc == 0x1804093EC and raw.get("instruction") == "680240f9":
        observation.update(
            {
                "image": "/usr/lib/libobjc.A.dylib",
                "function": "realizeClassWithoutSwift + 56",
                "op": "ldr x8, [x19]",
                "parent_isa_mask": "0x7ffffffffff8",
                "source": "26C5035r SystemOS dyld_shared_cache_arm64e via ipsw dyld a2s / disass",
            }
        )
    record = {
        "scope": "Separate local HVF kernels, same verified OS and SystemOS image. No tablet I/O or writable Data volume.",
        "device_ready": False,
        "widths": widths,
        "control": previous,
        "analysis": observation,
        "candidate": fresh,
    }
    path = R / "evidence/user-va47.json"
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(record, indent=2) + "\n")
    tmp.replace(path)
    require(
        fresh["cache"]["authorized"] == 1
        and fresh["cache"]["status"] == 0
        and fresh["root"]["owner_accepted"]
        and not fresh["policy"]["rejected_blocks"],
        "mount or verification failed",
    )
    require(
        not fresh["panic"] and not fresh["panic_bytes"], "recorded failure after storage checks"
    )
    require(
        fresh["root"]["init_spawned"]
        and fresh["pid1"]["name"] == "launchd"
        and fresh["pid1"]["thread_count"] > 0,
        "PID 1 startup milestone missing",
    )
    print("PASS local dual-volume sample with separate 47-bit and 39-bit page tables")


if __name__ == "__main__":
    os.umask(0o077)
    if sys.argv[1:] == ["va47"]:
        va47()
    elif sys.argv[1:] == ["cache"]:
        cache()
    elif sys.argv[1:] == ["verified"]:
        signed()
    elif sys.argv[1:] == ["host"]:
        host()
    else:
        report(sys.argv[1:] == ["system"])
