"""Boot a local synthetic FAT image. Only --gpu-relay IP also contacts p12."""

import argparse
import bisect
import json
import os
import re
import shutil
import socket
import struct
import subprocess as sp
import sys
import tempfile
import time
import tomllib
from pathlib import Path

from d30 import HASH, digest, require
from stack import R, U, X

sys.path.insert(0, str(U / "scripts"))
from unixnu.devicetree import generate, node
from unixnu.payload import write_volume
from unixnu.profiles import merge

ROOT = X / "gaokun3"
BOARD = R / "board/gaokun3"
WORK = ROOT / "gaokun3/macos-27.3-26C5035r/gaokun3_macos"
PROFILE = U / "profiles/os/macos-27.3-26C5035r/profile.toml"
LOADER = "EFI/UniXNU/Drivers/DarwinBoot.efi"
PRAM = 0xA4000000
WINDOW = 1 << 30
PRAM_SIZE = 512 * 1024
SIGNED = ("verified", "bad-policy", "bad-block", "cache")


def tree(work, cpus, hvf, storage, data):
    src = (BOARD / "dts/virt.dts").read_text()
    if WINDOW == 6 << 30:
        src = src.replace("0 0x80000000>;", "2 0>;")
    if WINDOW == 2 << 30:
        src = src.replace("0 0x80000000>;", "0 0xc0000000>;")
    if hvf:
        frequency = sp.check_output(["sysctl", "-n", "hw.tbfrequency"], text=True).strip()
        require(frequency.isdecimal(), "invalid host timebase")
        src = src.replace("62500000", frequency).replace('method="smc"', 'method="hvc"')
    if cpus == 1:
        src = "\n".join(l for l in src.splitlines() if "cpu@1 " not in l)
    if cpus > 2:
        match = next(l for l in src.splitlines() if "cpu@1 " in l)
        src = src.replace(
            match,
            "\n".join(
                match.replace("cpu@1 ", f"cpu@{i} ").replace("<0 1>", f"<0 {i}>")
                for i in range(1, cpus)
            ),
        )
    dtb = work / "virt.dtb"
    sp.run(["dtc", "-I", "dts", "-O", "dtb", "-o", dtb, "-"], input=src.encode(), check=True)
    config = merge(
        tomllib.loads(PROFILE.read_text()), tomllib.loads((BOARD / "board.toml").read_text())
    )
    config["payload"]["adt"]["owned_memory_size"] = hex(WINDOW)
    # arm/pe_init.c requires a root pram node and /chosen size. QEMU RAM
    # spans 0x40000000..0xc0000000, with XNU's window below this buffer.
    config["adt"]["chosen"]["u32"]["embedded-panic-log-size"] = PRAM_SIZE
    if storage:
        config["adt"]["chosen"]["u32"]["gaokun-virtual-nvme"] = 1
    blob = generate(
        dtb,
        config,
        unique_chip_id="1",
        trust=True,
        data=data,
        addon=data,
        root_policies=storage in SIGNED,
    )
    children = struct.unpack_from("<I", blob, 4)[0]
    blob = blob[:4] + struct.pack("<I", children + 1) + blob[8:]
    blob += node("pram", [("reg", struct.pack("<QQ", PRAM, PRAM_SIZE))])
    return blob, config["payload"]["adt"]["root_match_volume_uuid"]


def stage(
    work,
    cpus,
    kernel,
    hvf,
    text,
    check_timers,
    storage,
    data,
    cpu_bundle,
    metal_service,
    clock,
    jit,
    refresh,
    scale1,
    check_dma=False,
    irq_vm=False,
):
    dest = work / "stage"
    root = dest / "EFI/UniXNU"
    pay = root / "Payloads"
    for folder in (pay, root / "Drivers", dest / "EFI/BOOT"):
        folder.mkdir(exist_ok=True, parents=True)
    old = max((R / ".local/backups").glob("D30-Screen-*"))
    require(digest(old / LOADER) == HASH[LOADER], "D30 DarwinBoot hash mismatch")
    shutil.copyfile(
        ROOT / "edkbuild/Build/Out/AARCH64-RELEASE/UniXNU.efi", dest / "EFI/BOOT/BOOTAA64.EFI"
    )
    loader = ROOT / "DarwinBoot-HVF.efi" if hvf else old / LOADER
    if storage == "cache":
        loader = ROOT / "DarwinBoot-HVF-SystemOS.efi"
    shutil.copyfile(loader, dest / LOADER)
    adt, volume = tree(work, cpus, hvf, storage, data)
    if storage in SIGNED:
        from volume_policy import BUNDLE

        policy = pay / "kernel.macho.vroot"
        shutil.copyfile(
            ROOT / "storage/cache/System.vroot" if storage == "cache" else BUNDLE, policy
        )
        if storage == "bad-policy":
            with policy.open("r+b") as f:
                f.seek(48 + 160)
                bit = f.read(1)[0] ^ 1
                f.seek(-1, 1)
                f.write(bytes([bit]))
    (pay / "kernel.macho.adt").write_bytes(adt)
    shutil.copyfile(kernel, pay / "kernel.macho")
    trust = ROOT / "ipsw/26C5035r"
    records = {
        json.loads(p.read_text())["component"]: p.with_suffix("")
        for p in trust.glob("*.trustcache.json")
    }
    modules = [
        records[k]
        for k in ("StaticTrustCache", "Cryptex1,SystemTrustCache", "Cryptex1,AppTrustCache")
    ]
    for p in modules:
        require(
            digest(p) == json.loads(Path(str(p) + ".json").read_text())["sha256"],
            "trustcache changed",
        )
    sp.run(
        [
            sys.executable,
            U / "scripts/bundle-ipsw-trust.py",
            pay / "kernel.macho.trustcache",
            *modules,
        ],
        check=True,
    )
    args = [
        "-v",
        "vc-text=1",
        "debug=0x14e",
        "keepsyms=1",
        f"cpus={cpus}",
        f"smp={int(cpus > 1)}",
        "gaokun-a690=1",
        "offline-legacy-register=1",
        "offline-legacy-gop=1",
        "offline-legacy-transfer=1",
        "offline-legacy-phase=4",
        "armcpu-self-ipi=1",
        "armcpu-edge=1",
    ]
    if data:
        import vm_data

        if cpu_bundle:
            vm_data.seed_info()
            shutil.copyfile(vm_data.SEED, pay / "Data.dbr")
            require(digest(pay / "Data.dbr") == digest(vm_data.SEED), "Data seed changed")
            for ext in ("gpuaddon", "trustcache"):
                ref = "EFI/UniXNU/Payloads/kernel-test.macho." + ext
                require(digest(old / ref) == HASH[ref], "D30 bundle mismatch")
                shutil.copyfile(old / ref, pay / ("kernel.macho." + ext))
        else:
            vm_data.stage(pay, modules)
        args += ["gpu-addon=1", "apfs-boot-shim=1"]
    if jit:
        args.append("cpu-metal-jit=1")
    if clock:
        args.append("ethernet=1")
    if metal_service:
        args += ["gaokun-cpu-metal=1", "gpu-prime-system=0"]
    if irq_vm:
        args.append("gaokun-irq-vm=1")
    if check_dma:
        args.append("gaokun-dma-check=1")
    if check_timers:
        args.append("gaokun-timer-check=1")
    if storage:
        args.append("gaokun-test-nvme=1")
    if not text:
        args.remove("-v")
        args.remove("vc-text=1")
    # Preserve the existing D30 budget for interrupt masking on the desktop
    # target. A TCG boot without the parameter inherits the phone limit.
    d30 = tomllib.loads((R / "board/D30-Screen.toml").read_text())["entry"][0]["args"].split()
    if refresh:
        hz = [v for v in d30 if v.startswith(("vsync=", "vsync-fixed="))]
        require(hz == ["vsync=120", "vsync-fixed=1"], "D30 refresh profile changed")
        args.extend(hz)
    args.extend(
        v
        for v in d30
        if v.split("=")[0]
        in {
            "timebase-hz",
            "acm_fastsim",
            "ml-timeout-interrupt-masked-b",
            "offline-mobile-graphics-load",
            "offline-legacy-validate",
            "offline-legacy-pm",
            "offline-legacy-unit-scale",
            "offline-legacy-cpu-present",
        }
    )
    if scale1:
        require(args.count("offline-legacy-unit-scale=2") == 1, "missing 2x control")
        args[args.index("offline-legacy-unit-scale=2")] = "offline-legacy-unit-scale=1"
    (root / "unixnu.toml").write_text(
        '''version = 1
[boot]
timeout = 0
default = "qemu"
connect_all = false
[[driver]]
path = "Drivers/DarwinBoot.efi"
connect = false
[[entry]]
id = "qemu"
type = "xnu"
title = "Local XNU test"
path = "Payloads/kernel.macho"
args = "'''
        + " ".join(args)
        + '"\n'
    )
    if data:
        cfg = root / "unixnu.toml"
        cfg.write_text(
            cfg.read_text().replace('args = "', 'initrd = "Payloads/Data.dbr"\nargs = "')
        )
    write_volume(dest, work / "esp.fat", "GK3MAC27", 352 if storage in SIGNED else 240)
    require(digest(kernel) == digest(pay / "kernel.macho"), "kernel changed")
    return volume


class Qmp:
    def __init__(self, sock):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(8)
        self.sock.connect(str(sock))
        self.f = self.sock.makefile("rwb", buffering=0)
        json.loads(self.f.readline())
        self.do("qmp_capabilities")

    def do(self, execute, **arguments):
        self.f.write(json.dumps({"execute": execute, "arguments": arguments}).encode() + b"\n")
        while True:
            resp = json.loads(self.f.readline())
            if "error" in resp:
                raise RuntimeError(resp["error"])
            if "return" in resp:
                return resp["return"]


def exercise_gpu_irq(qmp, channel, kernel, work, deadline):
    """Drive the VM GIC, no register writes to any host or tablet device."""
    nm = sp.check_output(
        ["/opt/homebrew/opt/llvm/bin/llvm-nm", "--defined-only", kernel], text=True
    )
    addr = int(re.search(r"^([a-f0-9]+) . _gaokun_irq_sample$", nm, re.MULTILINE)[1], 16)
    nodes = qmp.do("qom-list", path="/machine/unattached")
    gics = [n["name"] for n in nodes if n["type"] == "child<hvf-arm-gicv3>"]
    require(len(gics) == 1, "no unambiguous HVF interrupt controller")
    path = "/machine/unattached/" + gics[0]

    def read():
        tmp = work / "irq.tmp"
        try:
            qmp.do("memsave", val=addr, size=40, filename=str(tmp), **{"cpu-index": 0})
            return struct.unpack("<10I", tmp.read_bytes())
        finally:
            tmp.unlink(missing_ok=True)

    def until(index, mask):
        while time.monotonic() < deadline:
            sample = read()
            if sample[0] > 127:
                raise ValueError(f"IRQ attach rejected: {sample[0] - (1<<32)}")
            if sample[index] & mask == mask:
                return sample
            time.sleep(0.02)
        raise TimeoutError(f"no GIC acknowledgement: {read()}")

    state = until(0, 127)
    require(state[1:] == (0,)*9, "unexpected interrupt before injection")
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(3)
        s.connect(str(channel))
        with s.makefile("rwb", buffering=0) as ct:
            def level(line, high):
                cmd = f"set_irq_in {path} unnamed-gpio-in {160+line} {int(high)}\n"
                ct.write(cmd.encode())
                require(ct.readline().strip() == b"OK", "GIC injection rejected")

            # First pulse is the simulated GPU completion. Second pulse
            # marks a terminal HFI fault. Other fault lines must mask too.
            for i in range(7):
                level(i, True)
                try:
                    state = until(1, 1 << i)
                finally:
                    level(i, False)
                require(state[8] == i+1, "repeated or unexpected delivery")
    labels = ["registered", "delivered", "masked", "gpu_ack", "flush_irqs",
              "fault_mask", "first_source", "fault_lines_masked", "count", "keepalive"]
    result = dict(zip(labels, state, strict=True))
    print("HVF IRQ dispatch", result, flush=True)
    require(state == (127,127,127,1,1,2,336,126,7,0), "incorrect GIC dispatch")
    return result


def symbolicate(panic_log, nm):
    """Report the nearest symbol for the call preceding each unslid arm64 LR."""
    text = panic_log.decode("utf8", "replace")
    names = {
        int(addr, 16): name
        for addr, name in re.findall(r"^([a-f0-9]{16}) . (\S+)$", nm, re.MULTILINE)
    }
    keys = sorted(names)
    frames = []
    for lr in re.findall(r"\blr: (0x[0-9a-f]+)", text):
        addr = int(lr, 16) - 4
        if addr < (1 << 63):
            frames.append(f"{lr} user address")
            continue
        index = bisect.bisect_right(keys, addr)
        if index:
            base = keys[index - 1]
            frames.append(f"{lr} {names[base]}+{addr - base:#x}")
    return frames


def guest_log(read, msgbuf):
    magic, size, pos, _, start = struct.unpack("<4IQ", read(msgbuf, 24))
    require(magic == 0x63061 and 0 <= pos <= size <= 4 * 1024**2 and start, "msgbuf invalid")
    data = read(start, size)
    txt = (data[pos:] + data[:pos]).strip(b"\0").decode("utf8", "replace")
    return txt


def early_log(qmp, kernel, work):
    # Copy the guest ring before it wraps, without suspending or restarting a vCPU.
    nm = sp.check_output(
        ["/opt/homebrew/opt/llvm/bin/llvm-nm", "--defined-only", kernel], text=True
    )
    addr = int(re.search(r"^([a-f0-9]+) . _msgbufp$", nm, re.MULTILINE)[1], 16)

    def read(address, length):
        p = work / "early.tmp"
        try:
            qmp.do("memsave", val=address, size=length, filename=str(p), **{"cpu-index": 0})
            return p.read_bytes()
        finally:
            p.unlink(missing_ok=True)

    text = guest_log(read, int.from_bytes(read(addr, 8), "little"))
    (work / "xnu-early.log").write_text(text)
    return text


def sample(qmp, kernel, work, inspect_init=False):
    qmp.do("stop")
    qmp.do("screendump", filename=str(work / "screen.ppm"))
    regs = qmp.do("human-monitor-command", **{"command-line": "info registers"})
    (work / "regs.log").write_text(regs)
    nm = sp.check_output(
        ["/opt/homebrew/opt/llvm/bin/llvm-nm", "--defined-only", kernel], text=True
    )

    def read(addr, n, cpu=0):
        p = work / "mem.tmp"
        p.unlink(missing_ok=True)
        qmp.do("memsave", val=addr, size=n, filename=str(p), **{"cpu-index": cpu})
        data = p.read_bytes()
        p.unlink()
        require(len(data) == n, "short memory read")
        return data

    def word(name, n=4):
        addr = int(re.search(r"^([a-f0-9]+) . _" + name + "$", nm, re.MULTILINE)[1], 16)
        return int.from_bytes(read(addr, n), "little")

    result = {
        k: word(k)
        for k in [
            "page_size",
            "native_legacy_stage",
            "armcpu_gic_ready",
            "armcpu_smp_requested",
            "armcpu_smp_running",
            "processor_count",
            "processor_avail_count",
            "armcpu_boot_mpidr",
        ]
    }
    for key in (
        "armcpu_core_timer",
        "armcpu_core_sgi",
        "armcpu_smp_step",
        "armcpu_smp_fail",
        "armcpu_smp_seen_mpidr",
    ):
        addr = int(re.search(r"^([a-f0-9]+) . _" + key + "$", nm, re.MULTILINE)[1], 16)
        result[key] = list(struct.unpack("<8I", read(addr, 32)))
    if "_gaokun_timer_armed" in nm:
        result["timer_test"] = {k: word("gaokun_timer_" + k) for k in ("armed", "fired", "wrong")}
    if "_gk_clock_stage" in nm:
        result["clock_interface"] = {k: word("gk_clock_" + k) for k in ("stage", "kext")}
    if "_gk_metal_stage" in nm:
        result["metal"] = {
            "stage": word("gk_metal_stage"),
            "kext": word("gk_metal_kext"),
            "registry_id": word("gk_metal_registry_id", 8),
        }
        result["metal"].update(
            {k: word("native_gpu_addon_" + k) for k in ("files", "failed", "status")}
        )
        result["metal"]["bundle_check_stage"] = word("native_gpu_addon_stage")
        if "_gk_ws_map_bits" in nm:
            result["ws"] = {
                key: word("gk_ws_" + key)
                for key in (
                    "map_bits",
                    "map_pid",
                    "jit_seen",
                    "jit_denied",
                    "jit_ok",
                    "jit_error",
                    "file_error",
                    "file_bits",
                )
            }
        if "_gk_ws_renderer_jit" in nm:
            result["ws"]["renderer_jit"] = word("gk_ws_renderer_jit")
    if "_gk_storage_verified" in nm:
        result["root"] = {
            "device": word("rootdevice", 16)
            .to_bytes(16, "little")
            .split(b"\0", 1)[0]
            .decode("ascii", "replace"),
            "root_vnode": bool(word("rootvnode", 8)),
            "owner_accepted": bool(word("native_owner_root_accepted")),
            "init_spawned": bool(word("initproc_spawned", 1)),
        }
        if "_gk_verified_blocks" in nm:
            result["policy"] = {
                k: word("gk_" + k)
                for k in ("verified_policy", "verified_blocks", "rejected_blocks", "volume_matches")
            }
            result["policy"].update(
                {
                    k: word("native_owner_root_" + k)
                    for k in ("apple_autherr", "readonly", "decision", "trust_enabled")
                }
            )
        if "_native_owner_cache_stage" in nm:
            result["cache"] = {
                k: word("native_owner_cache_" + k)
                for k in (
                    "stage",
                    "status",
                    "mount_status",
                    "readonly",
                    "authorized",
                    "root_recheck",
                    "native_union",
                )
            }
        if "_native_owner_data_stage" in nm:
            result["data"] = {
                k: word("native_owner_" + k)
                for k in [
                    "data_stage",
                    "data_status",
                    "data_readonly",
                    "boot_manifest_status",
                    "boot_shim_stage",
                    "boot_shim_status",
                ]
            }
            result["ramdisk"] = {
                k: word("native_ram_block_" + k, 4 if k in ("ready", "sparse") else 8)
                for k in ("ready", "sparse", "writes", "reads", "failures", "bytes")
            }
        result["display"] = {
            k: word(
                "native_" + k,
                8 if k in ("gop_transfers", "gop_bytes", "gop_gpu_completions") else 4,
            )
            for k in (
                "gop_ready",
                "gop_failures",
                "gop_transfers",
                "gop_bytes",
                "gop_gpu_completions",
                "legacy_swap_accepted_count",
                "legacy_swap_rejected_count",
                "legacy_frame_count",
                "legacy_client_pid",
                "legacy_client_status",
                "legacy_client_calls",
                "legacy_rej_reason",
                "legacy_retired_frames",
            )
        }
        if "_gk_metal_stage" in nm:
            addr = int(re.search(r"^([a-f0-9]+) . __ZL11vsyncEvents$", nm, re.MULTILINE)[1], 16)
            result["refresh"] = {
                "hz": word("_ZL7vsyncHz"),
                **dict(
                    zip(
                        ("armed", "sent", "idle", "late", "started", "rate_reports"),
                        struct.unpack("<6Q", read(addr, 48)),
                        strict=True,
                    )
                ),
            }
            for name in (
                "gop_width",
                "gop_height",
                "swap_validation_calls",
                "transfer_calls",
                "swap_timeouts",
                "copy_n",
                "presented_generation",
                "retired_generation",
            ):
                result["display"][name] = word(
                    "native_legacy_" + name, 8 if name in ("swap_timeouts", "copy_n") else 4
                )
        if "_gk_metal_stage" in nm:
            reject = {}
            for field, count in (
                ("rects", 8),
                ("size", 2),
                ("state", 3),
                ("options", 3),
                ("surface", 7),
            ):
                addr = int(
                    re.search(
                        r"^([a-f0-9]+) . _native_legacy_rej_" + field + "$", nm, re.MULTILINE
                    )[1],
                    16,
                )
                unit = 8 if field == "surface" else 4
                reject[field] = list(
                    struct.unpack(
                        "<" + str(count) + ("Q" if unit == 8 else "I"), read(addr, unit * count)
                    )
                )
            result["rejection"] = reject
        if "_gk_scaled_frames" in nm:
            result["display"]["scaled_frames"] = word("gk_scaled_frames", 8)
            result["display"]["last_lit_pixels"] = word("gk_scaled_lit", 8)
        result["storage"] = {
            k: word("gk_storage_" + k, 8 if k == "bytes" else 4)
            for k in ["verified", "published", "media", "requests", "bytes", "event", "fault"]
        }
        result["pci"] = qmp.do("human-monitor-command", **{"command-line": "info pci"})
    print(result, flush=True)
    txt = guest_log(read, word("msgbufp", 8))
    (work / "xnu.log").write_text(txt)
    # Panic output on arm64 goes to the reserved debug region, even if the
    # regular msgbuf only contains "MACH Reboot" and vc-text is disabled.
    base = word("debug_buf_base", 8)
    end = word("debug_buf_ptr", 8)
    size = word("debug_buf_size")
    require(base and 0 <= end - base <= size <= PRAM_SIZE and size > 0, "bad panic buffer")
    result["debug_capacity"] = size
    panic_log = read(base, end - base) if end != base else b""
    (work / "panic.log").write_bytes(panic_log)
    result["panic_bytes"] = len(panic_log)
    if panic_log:
        result["panic_stack"] = symbolicate(panic_log, nm)
        print("XNU debug region:", panic_log[:350].decode("utf8", "replace"), flush=True)
    if inspect_init:
        import thread_sample

        def physical(addr, n):
            require(0x40000000 <= addr and addr + n <= PRAM and n in (8, 16), "outside VM RAM")
            p = work / "stack.tmp"
            try:
                qmp.do("pmemsave", val=addr, size=n, filename=str(p))
                data = p.read_bytes()
                require(len(data) == n, "short stack read")
                return data
            finally:
                p.unlink(missing_ok=True)

        result["pid1"] = thread_sample.sample(
            WORK / "tree", read, word, nm, panic_log, physical if "_gk_metal_stage" in nm else None
        )
    return result, txt


def main():
    os.umask(0o077)
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cpus", type=int, choices=[1, 2, 7], default=2)
    ap.add_argument("--seconds", type=int, default=40)
    ap.add_argument("--gpu-relay", metavar="IP", help="relay one fixed PM4 test to p12 under Linux MSM")
    ap.add_argument("--gpu-irq", action="store_true", help="drive virtual GIC lines in an IRQ-only kernel")
    ap.add_argument("--gpu-dma", action="store_true", help="check physical pages and WIMG in a private GPU build")
    ap.add_argument("--gpu-build", help="SHA-256 of a locally prelinked offline GPU build")
    ap.add_argument(
        "--control", action="store_true", help="run backed-up D30 on identical virtual hardware"
    )
    ap.add_argument(
        "--icount",
        action="store_true",
        help="TCG instruction clock, no host scheduling time in guest timers",
    )
    ap.add_argument(
        "--hvf", action="store_true", help="Apple Hypervisor instead of TCG on an ARM Mac"
    )
    ap.add_argument(
        "--no-text",
        action="store_true",
        help="Keep the kernel log, omit the slow framebuffer text console",
    )
    ap.add_argument(
        "--storage",
        choices=["app", "bad-gpt", "bad-type", "bad-nx", "system", *SIGNED],
        help="isolated read-only APFS on QEMU NVMe and SMMUv3",
    )
    ap.add_argument(
        "--inspect-init", action="store_true", help="Sample PID 1 on the verified VM only"
    )
    ap.add_argument(
        "--va47", action="store_true", help="47-bit TTBR0 on the separate SystemOS kernel"
    )
    ap.add_argument(
        "--data",
        action="store_true",
        help="Private VM-only volatile Data seed with the signed dual-volume kernel",
    )
    ap.add_argument(
        "--public-state",
        action="store_true",
        help="Test the 26C5035r read-only Lockdown Mode query on the Data guest",
    )
    global PRAM, WINDOW
    ap.add_argument(
        "--larger-vm",
        action="store_true",
        help="3 GiB guest RAM, 2 GiB XNU window, same public-state kernel",
    )
    ap.add_argument(
        "--cpu-bundle",
        action="store_true",
        help="Verified D30 software renderer and matching runtime inputs",
    )
    ap.add_argument(
        "--metal-service",
        action="store_true",
        help="Publish the D30 software IOAccelerator inside the isolated VM",
    )
    ap.add_argument(
        "--clock-interface", action="store_true", help="Enable VM-local TimeSync identity"
    )
    ap.add_argument(
        "--renderer-jit", action="store_true", help="VM-only D30 software renderer experiment"
    )
    ap.add_argument(
        "--d30-refresh",
        action="store_true",
        help="Use the D30 display refresh settings from the verified menu",
    )
    ap.add_argument(
        "--native-size", action="store_true", help="Use a 1x UI on the 800x600 virtual panel"
    )
    ap.add_argument(
        "--scale-panel",
        action="store_true",
        help="Bounded 2:1 CPU scanout for the 800x600 virtual panel",
    )
    ap.add_argument(
        "--memory-test",
        action="store_true",
        help="Give XNU a 6 GiB window inside an 8 GiB guest to measure memory pressure",
    )
    ap.add_argument(
        "--display-only",
        action="store_true",
        help="6 GiB display comparison without per-command QEMU DMA tracing",
    )
    a = ap.parse_args()
    if a.display_only and not a.memory_test:
        ap.error("display comparison needs --memory-test")
    if a.scale_panel and (not a.d30_refresh or a.native_size):
        ap.error("scaled test uses original 2x display profile")
    if a.native_size and not a.d30_refresh:
        ap.error("--native-size requires D30 refresh")
    if a.d30_refresh and not a.renderer_jit:
        ap.error("refresh comparison needs --renderer-jit")
    if a.renderer_jit and not a.clock_interface:
        ap.error("--renderer-jit needs --clock-interface")
    if a.clock_interface and not a.metal_service:
        ap.error("--clock-interface requires --metal-service")
    if a.metal_service and not a.cpu_bundle:
        ap.error("--metal-service requires --cpu-bundle")
    if a.cpu_bundle and not a.larger_vm:
        ap.error("--cpu-bundle requires --larger-vm")
    if a.larger_vm:
        if not a.public_state:
            ap.error("larger VM requires --public-state")
        WINDOW = 2 << 30
        PRAM = 0xE4000000
    if a.memory_test:
        if not a.scale_panel:
            ap.error("--memory-test requires --scale-panel")
        WINDOW = 6 << 30
        PRAM = 0x220000000
    if a.public_state and not a.data:
        ap.error("--public-state requires --data")
    if a.data and not a.va47:
        ap.error("--data requires --va47")
    if a.va47 and (a.storage != "cache" or not a.inspect_init):
        ap.error("--va47 requires --storage cache --inspect-init")
    if a.inspect_init and a.storage not in ("verified", "cache"):
        ap.error("--inspect-init requires --storage verified")
    if a.storage and (a.control or not a.hvf):
        ap.error("storage test requires the dedicated HVF build")
    if a.hvf and a.icount:
        ap.error("HVF uses the host counter")
    work = ROOT / "qemu" / f"{'control' if a.control else 'rebuild'}-{a.cpus}"
    if a.icount:
        work = work.with_name(work.name + "-icount")
    if a.hvf:
        work = work.with_name(work.name + "-hvf")
    if a.no_text:
        work = work.with_name(work.name + "-no-text")
    if a.storage:
        work = work.with_name(f"storage-{a.storage}-{a.cpus}")
        if a.inspect_init:
            work = work.with_name(work.name + "-init")
        if a.va47:
            work = work.with_name(
                work.name + ("-public" if a.public_state else "-data" if a.data else "-va47")
            )
    if a.larger_vm:
        work = work.with_name(work.name + "-2g")
    if a.cpu_bundle:
        work = work.with_name(work.name + "-cpumetal")
        if a.seconds < 30:
            work = work.with_name(work.name + "-early")
    if a.metal_service:
        work = work.with_name(
            f"metal-{a.cpus}-{a.seconds}" + ("-clock" if a.clock_interface else "")
        )
    if a.renderer_jit:
        work = work.with_name(work.name + "-jit")
    if a.d30_refresh:
        work = work.with_name(work.name + "-refresh")
    if a.native_size:
        work = work.with_name(work.name + "-1x")
    if a.scale_panel:
        work = work.with_name(work.name + "-scale")
    if a.memory_test:
        work = work.with_name(work.name + "-6g")
    if a.display_only:
        work = work.with_name(work.name + "-notrace")
    kernel = WORK / "kernel/kernel.macho"
    if a.gpu_relay and (not a.gpu_build or a.gpu_irq or a.gpu_dma or a.seconds < 40):
        ap.error("--gpu-relay requires a dedicated relay-kernel with at least 40 seconds")
    if a.gpu_irq and (not a.gpu_build or a.gpu_dma or a.seconds < 25):
        ap.error("--gpu-irq requires the standalone irq-kernel, no DMA control and >=25 seconds")
    if a.gpu_dma and not a.gpu_build:
        ap.error("--gpu-dma requires a private --gpu-build")
    if a.gpu_build is not None:
        if a.storage or a.control or not a.hvf or not re.fullmatch("[0-9a-f]{64}", a.gpu_build):
            ap.error("--gpu-build needs an isolated HVF boot and a full digest")
        folder = ROOT / "gpu-cp" / a.gpu_build
        report = json.loads((folder / "gpu-report.json").read_text())
        kernel = folder / "kernel.macho"
        require(report["sha256"] == digest(kernel) == a.gpu_build
                and not report["missing"] and not report["prelink_stubs"]
                and "startHardware" in report["gpu_functions"], "unverified GPU build")
        require(bool(report.get("irq_vm")) == a.gpu_irq, "select the matching kernel variant")
        require(bool(report.get("relay_vm")) == bool(a.gpu_relay), "select the matching relay kernel")
        if a.gpu_relay:
            import gpu_relay
            gpu_relay.scratch.build(relay=True)
        work = folder / (work.name + ("-relay" if a.gpu_relay else "-dma" if a.gpu_dma else "-irq" if a.gpu_irq else ""))
    work.mkdir(exist_ok=True, parents=True)
    for name in [
        "qemu.log",
        "serial.log",
        "screen.ppm",
        "regs.log",
        "xnu.log",
        "xnu-early.log",
        "xnu-final.log",
        "panic.log",
        "result.json",
    ]:
        (work / name).unlink(missing_ok=True)
    if a.control:
        key = "EFI/UniXNU/Payloads/kernel-test.macho"
        kernel = max((R / ".local/backups").glob("D30-Screen-*")) / key
        require(digest(kernel) == HASH[key], "control mismatch")
    if a.storage:
        import storage_disk

        kernel = ROOT / "storage/kernel.macho"
        if a.va47:
            kernel = ROOT / (
                "storage/metal-scale/kernel.macho"
                if a.scale_panel
                else "storage/metal-render/kernel.macho"
                if a.renderer_jit
                else "storage/metal-clock/kernel.macho"
                if a.clock_interface
                else "storage/metal/kernel.macho"
                if a.metal_service
                else "storage/public/kernel.macho"
                if a.public_state
                else "storage/data/kernel.macho"
                if a.data
                else "storage/cache-va/kernel.macho"
            )
            control = work.with_name("storage-cache-" + str(a.cpus) + "-init")
            prior = json.loads((control / "result.json").read_text())
            disk = control / "fixture.raw"
            if not disk.exists():
                disk = storage_disk.create(control, "system", cache=True)
            require(
                disk.is_file() and not disk.is_symlink() and prior["case"] == "cache",
                "missing SystemOS control",
            )
        elif a.storage == "cache":
            kernel = ROOT / "storage/cache/kernel.macho"
            disk = storage_disk.create(work, "system", cache=True)
        elif a.storage in SIGNED:
            kernel = ROOT / "storage/verified/kernel.macho"
            disk = storage_disk.policy_disk(work, a.storage)
        else:
            disk = storage_disk.create(work, a.storage)
        disk_hash = digest(disk)
        if a.va47:
            require(disk_hash == prior["disk_sha256"], "SystemOS control image changed")
    volume = stage(
        work,
        a.cpus,
        kernel,
        a.hvf,
        not a.no_text,
        not a.control,
        a.storage,
        a.data,
        a.cpu_bundle,
        a.metal_service,
        a.clock_interface,
        a.renderer_jit,
        a.d30_refresh,
        a.native_size,
        a.gpu_dma,
        a.gpu_irq,
    )
    serial = work / "serial.log"
    print("Testing", digest(kernel), flush=True)
    with tempfile.TemporaryDirectory() as temp, (work / "qemu.log").open("w") as log:
        sock = Path(temp) / "gk.sock"
        cmd = [
            "qemu-system-aarch64",
            "-machine",
            "virt,gic-version=3,virtualization=on",
            "-cpu",
            "cortex-a710",
            "-smp",
            str(a.cpus),
            "-accel",
            "tcg",
            "-m",
            "8192" if a.memory_test else "3072" if a.larger_vm else "2048",
            "-bios",
            "/opt/homebrew/share/qemu/edk2-aarch64-code.fd",
            "-drive",
            f"if=none,id=esp,format=raw,snapshot=on,file={work}/esp.fat",
            "-device",
            "qemu-xhci",
            "-device",
            "usb-storage,drive=esp",
            "-device",
            "ramfb",
            "-display",
            "none",
            "-nic",
            "none",
            "-serial",
            f"file:{serial}",
            "-monitor",
            "none",
            "-qmp",
            f"unix:{sock},server=on,wait=off",
            "-no-reboot",
        ]
        if a.gpu_irq or a.gpu_relay:
            qtest = Path(temp) / "irq.sock"
            cmd += ["-qtest", f"unix:{qtest},server=on,wait=off", "-qtest-log", "/dev/null"]
        if a.icount:
            cmd[cmd.index("tcg")] = "tcg,thread=single"
            cmd += ["-icount", "shift=0,sleep=off"]
        if a.hvf:
            cmd[cmd.index("virt,gic-version=3,virtualization=on")] = "virt,gic-version=3"
            cmd[cmd.index("cortex-a710")] = "host"
            cmd[cmd.index("tcg")] = "hvf"
        if a.storage:
            cmd[cmd.index("virt,gic-version=3")] += (
                ",highmem-ecam=off,highmem-mmio=off,iommu=smmuv3"
            )
            cmd += [
                "-drive",
                f"file={disk},format=raw,if=none,id=lab,readonly=on",
                "-device",
                "nvme,drive=lab,serial=GK3LOCAL,addr=4",
            ]
            if not a.display_only:
                cmd += storage_disk.trace(work)
        with sp.Popen(cmd, stdout=log, stderr=sp.STDOUT) as proc:
            qmp = None
            early = ""
            deadline = time.monotonic() + a.seconds
            try:
                if a.gpu_irq or a.gpu_relay:
                    if proc.poll() is not None:
                        raise RuntimeError("QEMU not running")
                    # Wait for XNU's VA space before sampling kernel symbols.
                    time.sleep(12)
                    qmp = Qmp(sock)
                    if a.gpu_relay:
                        relay = gpu_relay.exercise(qmp,qtest,kernel,work,a.gpu_relay,deadline-1)
                    else:
                        irq_test = exercise_gpu_irq(qmp, qtest, kernel, work, deadline-1)
                if a.larger_vm and a.seconds > 20:
                    try:
                        proc.wait(timeout=13)
                        raise RuntimeError("early QEMU exit")
                    except sp.TimeoutExpired:
                        qmp = Qmp(sock)
                        early = early_log(qmp, kernel, work)
                        if a.metal_service:
                            for position in (13, 25, 35, 50, 70):
                                if position >= a.seconds:
                                    break
                                remaining = deadline - a.seconds + position - time.monotonic()
                                if remaining > 0:
                                    try:
                                        proc.wait(timeout=remaining)
                                        raise RuntimeError("QEMU exited during display sampling")
                                    except sp.TimeoutExpired:
                                        pass
                                qmp.do("screendump", filename=str(work / f"screen-{position}.ppm"))
                proc.wait(timeout=max(0, deadline - time.monotonic()))
                raise RuntimeError("early QEMU exit")
            except sp.TimeoutExpired:
                result, txt = sample(qmp or Qmp(sock), kernel, work, a.inspect_init)
                if early:
                    (work / "xnu-final.log").write_text(txt)
                    if "GK3Storage: SMMUv3" not in txt:
                        txt = early + "\n--- final kernel ring ---\n" + txt
                        (work / "xnu.log").write_text(txt)
                    result["early_log_sha256"] = digest(work / "xnu-early.log")
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except sp.TimeoutExpired:
                        proc.kill()
    if a.gpu_relay:
        result["gpu_relay"] = relay
        require(f"GaokunA690: relay tag={int(relay['rgb'],16):x} words=453 errors=0/0/0" in txt,
                "missing guest relay log")
    if a.gpu_irq:
        result["gpu_irq"] = irq_test
    serial_text = serial.read_text(errors="ignore")
    if a.storage:
        require(digest(disk) == disk_hash, "test image changed")
        result["disk_sha256"] = disk_hash
        result["case"] = a.storage
        if a.data:
            import vm_data

            result["seed"] = vm_data.seed_info()
            result["runtime_files"] = {
                ext: digest(work / "stage/EFI/UniXNU/Payloads" / ("kernel.macho." + ext))
                for ext in ("gpuaddon", "trustcache")
            }
        result["raw_volume_sha256"] = (
            storage_disk.OS_HASH
            if a.storage in ("system", "bad-policy", "verified", "cache")
            else None
            if a.storage == "bad-block"
            else storage_disk.APP_HASH
            if a.storage != "bad-nx"
            else None
        )
        (work / "pci.log").write_text(result.pop("pci", ""))
        print("\n".join(s for s in txt.splitlines() if "GK3Storage:" in s or "GK3Policy:" in s))
    handoff = re.search(
        r"DARWINBOOT: ARM64 va=(0x[0-9a-fA-F]+) pa=(0x[0-9a-fA-F]+).* owned=(0x[0-9a-fA-F]+)",
        serial_text,
    )
    require(handoff, "missing DarwinBoot addresses")
    va, pa, owned = (int(v, 16) for v in handoff.groups())
    require((va - pa) % (32 * 1024**2) == 0, "16 KiB bootstrap block offset mismatch")
    require(owned == WINDOW and pa + owned <= PRAM, "invalid guest RAM placement")
    result.update(
        sample_seconds=a.seconds,
        window_bytes=owned,
        screenshot_sha256=digest(work / "screen.ppm"),
        virtual_base=hex(va),
        physical_base=hex(pa),
        boot_el=1
        if "loader v2 installed EL1" in serial_text
        else 2
        if "loader v2 installed EL2" in serial_text
        else 0,
        accelerator="hvf" if a.hvf else "tcg",
        clock="icount" if a.icount else "host",
        framebuffer_text=not a.no_text,
        cpus=a.cpus,
        sha256=digest(kernel),
        root_wait=any(
            volume in s and "Waiting on " in s and "IOMedia" in s for s in txt.splitlines()
        ),
        panic=result["panic_bytes"] != 0
        or any(
            x in txt
            for x in (
                "panic(",
                "ppaanniicc((",
                "MACH Reboot",
                "DebuggerXCallEnter: cpu_signal failed",
            )
        ),
        hand_off="DARWINBOOT: hand-off to the kernel" in serial_text,
        offline="GaokunA690: offline status=0" in txt,
    )
    # XNU calls kprintf only if should_kprintf. CPU readiness is verified
    # from hardware IDs, the scheduler, driver state and one-shots instead.
    result["logged_online_ids"] = sorted(
        set(map(int, re.findall(r"arm_cpu_init\(\): cpu (\d+) online", txt)))
    )
    result["affinities"] = [
        x & 0xFFFFFF
        for x in [result["armcpu_boot_mpidr"], *result["armcpu_smp_seen_mpidr"][1 : a.cpus]]
    ]
    result["preparation"] = next(
        (l.split("GaokunA690: ", 1)[1] for l in txt.splitlines() if "GaokunA690: offline" in l),
        None,
    )
    if a.gpu_build and report.get("provider_vm"):
        result["gpu_provider"] = re.findall(r"GaokunA690: (provider [^\r\n]+)", txt)
    if a.gpu_dma:
        if "syncOwned" in report["gpu_functions"]:
            if "auditTables" in report["gpu_functions"]:
                result["table_walk"] = "GaokunA690: private descriptors=1536/6656 leaves=21/4111" in txt
            result["dma_sync"] = "GaokunA690: DMA sync allowed=11 refused=9" in txt
        if "attachResident" in report["gpu_functions"]:
            result["owner_refused"] = "GaokunA690: absent owner refused=1 retained=0" in txt
            result["pinned_or_submitted"] = "submitted=0 completed=0 pinned=0" not in txt
        result["gpu_dma"] = re.findall(r"GaokunA690: (dma pass=[^\r\n]+)", txt)
    result["software_aes"] = "SoftwareAES: IOAESAccelerator registered" in txt
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    if a.storage:
        if a.display_only:
            result["dma"] = None
            result["trace_scope"] = "Display-only sample. No independent QEMU DMA trace."
        else:
            result["dma"] = storage_disk.audit_trace(work, txt)
        (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(result)
    require(
        result["hand_off"]
        and result["boot_el"] == (1 if a.hvf else 2)
        and (
            result["root_wait"]
            if a.storage not in ("system", "verified", "cache")
            else result["root"]["root_vnode"] and result["root"]["device"].startswith("disk")
        )
        and result["page_size"] == 16384
        and result["native_legacy_stage"] == 10
        and not result["panic"],
        "incomplete boot",
    )
    require(
        result["processor_count"] == result["processor_avail_count"] == a.cpus
        and result["affinities"] == list(range(a.cpus)),
        "unexpected CPU affinity or scheduler count",
    )
    require(result["software_aes"] and result["armcpu_gic_ready"] == 1, "platform services missing")
    if a.gpu_build and report.get("provider_vm"):
        require(result["gpu_provider"] == [
            "provider resources=10 exclusive=1 bad=3 nolease=1 released=5"
        ], "incomplete provider ownership check")
    if a.gpu_dma:
        if "syncOwned" in report["gpu_functions"]:
            require(result["dma_sync"], "DMA transfer range or direction checks failed")
            if "auditTables" in report["gpu_functions"]:
                require(result["table_walk"], "missing or incomplete private SMMU walk")
        if "attachResident" in report["gpu_functions"]:
            require(result["owner_refused"] and not result["pinned_or_submitted"],
                    "unowned GPU startup did not fail closed")
        require(result["gpu_dma"] == [
            f"dma pass={i} ok=1 pages=1028/8/4/4 attrs=6/6/2/2" for i in (1, 2)
        ], "unexpected GPU DMA mappings")
    if not a.control:
        require(result["armcpu_smp_running"] == a.cpus - 1, "secondary CPU count")
        require(
            result["preparation"]
            == "offline status=0 tables=21/4111 votes=9/3 zap=6708 submitted=0",
            "unexpected GPU preflight",
        )
        require(not any(result["armcpu_smp_fail"][: a.cpus]), "SMP failure")
        require(
            result["armcpu_smp_step"][1 : a.cpus] == [7] * (a.cpus - 1), "secondary state mismatch"
        )
        require(all(result["armcpu_core_timer"][: a.cpus]), "missing timer")
        mask = (1 << a.cpus) - 1
        require(
            result.get("timer_test") == {"armed": mask, "fired": mask, "wrong": 0},
            "missing or misdelivered local timer",
        )
        if a.cpus > 1:
            require(all(result["armcpu_core_sgi"][: a.cpus]), "missing SGI")
    if a.storage:
        s = result["storage"]
        if a.storage in ("verified", "cache"):
            v = result["policy"]
            require(
                result["root"]["owner_accepted"]
                and v["decision"]
                and v["readonly"]
                and v["volume_matches"]
                and v["verified_blocks"]
                and not v["rejected_blocks"],
                "missing owner verification",
            )
        if a.storage == "cache":
            c = result["cache"]
            require(
                c["status"] == 0
                and c["mount_status"] == 0
                and c["readonly"]
                and c["authorized"]
                and c["root_recheck"],
                "cache mount incomplete",
            )
            uid = storage_disk.PROFILE["root"]["systemos_volume_uuid"]
            require(f"uuid={uid} write=0" in txt, "missing read-only SystemOS")
        if a.storage in ("app", "system", "verified", "cache"):
            require(
                s["verified"]
                and s["published"]
                and s["media"]
                and s["requests"]
                and s["bytes"]
                and not (s["event"] or s["fault"])
                and "media AppleAPFSVolume " in txt,
                "no verified read-only APFS path",
            )
            key = "app_volume_uuid" if a.storage == "app" else "os_volume_uuid"
            uid = storage_disk.PROFILE["root"][key]
            require(
                any(
                    "media AppleAPFSVolume" in line and f"uuid={uid} write=0" in line
                    for line in txt.splitlines()
                ),
                "wrong volume UUID or writable volume",
            )
        elif a.storage in ("bad-policy", "bad-block"):
            v = result["policy"]
            require(
                not result["root"]["owner_accepted"]
                and not v["volume_matches"]
                and not result["root"]["root_vnode"],
                "untrusted mount",
            )
            if a.storage == "bad-policy":
                require(
                    "stopped policy-invalid" in txt
                    and not v["verified_policy"]
                    and not s["published"],
                    "tampered signature accepted",
                )
            else:
                require(
                    v["verified_policy"] and v["rejected_blocks"] and "stopped policy-block" in txt,
                    "bad block not detected",
                )
        else:
            reason = {"bad-gpt": "array-crc", "bad-nx": "bad-nxsb", "bad-type": "unexpected-gpt"}[
                a.storage
            ]
            require(
                not any(s.values()) and "GK3Storage: stopped " + reason + " " in txt,
                "failure not contained",
            )
    if a.data:
        state = result["data"]
        require(
            state["data_stage"] >= 5
            and state["data_status"] == 0
            and state["data_readonly"] == 0
            and state["boot_shim_status"] == 0
            and result["ramdisk"]["writes"] > 0
            and not result["ramdisk"]["failures"],
            "Data startup incomplete",
        )
    if a.clock_interface:
        require(result["clock_interface"]["stage"] == 6, "VM clock identity not installed")
    if a.metal_service:
        m = result["metal"]
        require(
            m["stage"] == 5 and m["registry_id"] and m["files"] == 12 and not m["failed"],
            "software renderer registration failed",
        )
    print(
        "PASS local root mount sample"
        if a.storage in ("system", "verified", "cache")
        else "PASS local boot to root wait only"
    )


if __name__ == "__main__":
    main()
