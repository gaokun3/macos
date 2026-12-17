"""Inspect launchd and selected startup services in a stopped, local HVF test guest."""

import json
import re
import subprocess
import tempfile
from pathlib import Path

from d30 import require


def part(tree, bsd):
    r = json.loads(
        (
            tree
            / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
            / ("bsd/DEVELOPMENT/kern_exec.o.json" if bsd else "osfmk/DEVELOPMENT/startup.o.json")
        )
        .read_text()
        .strip()
        .rstrip(",")
    )
    fields = {
        "proc": "p_pid p_comm p_list.le_next p_ppid",
        "task": "threads thread_count task_shared_region_slide map",
        "_vm_map": "pmap",
        "pmap": "ttep",
        "thread": "task_threads thread_id state wait_event continuation block_hint kernel_stack machine.kstackptr machine.upcb",
        "arm_saved_state": "ss_64.lr ss_64.pc ss_64.esr ss_64.far ss_64.fp",
        "arm_kernel_saved_state": "lr fp",
    }
    code = (
        "#include <sys/param.h>\n#include <sys/proc_internal.h>\n"
        if bsd
        else "#include <kern/task.h>\n#include <kern/thread.h>\n#include <vm/vm_map_xnu.h>\n#include <arm/pmap/pmap.h>\n"
    )
    fields = {k: v for k, v in fields.items() if (k == "proc") == bsd}
    wanted = {}
    for name, keys in fields.items():
        for key in keys.split():
            sym = key.replace(".", "_")
            wanted[sym] = f"__builtin_offsetof(struct {name},{key})"
    code += "".join(f"const unsigned gk_{key}={value};\n" for key, value in wanted.items())
    with tempfile.TemporaryDirectory() as t:
        c = Path(t) / "layout.c"
        c.write_text(code)
        out = Path(t) / "layout.s"
        cmd = []
        args = iter(r["arguments"])
        for arg in args:
            if arg in ("-o", "-MJ", "-MT", "-MF"):
                next(args)
            elif arg == r["file"]:
                cmd.append(c)
            elif arg not in ("-MD", "-MP", "-c"):
                cmd.append(arg)
        subprocess.run([*cmd, "-w", "-S", "-o", out], check=True, cwd=r["directory"])
        txt = out.read_text()
        matches = dict(re.findall(r"^_gk_(\w+):[^\n]*\n\s*\.long\s+(\w+)", txt, re.MULTILINE))
        require(set(matches) == set(wanted), "incomplete kernel debug offsets")
        return {key: int(num, 0) for key, num in matches.items()}


def offsets(tree):
    return part(tree, True) | part(tree, False)


def sample(tree, read, word, nm, panic_log=b"", physical=None):
    """Only register metadata and resolved kernel function names leave the VM."""
    import bisect

    offsets_by_field = offsets(tree)

    def ptr(x):
        return (x | 0xFFFFFF8000000000) if x else 0

    def integer(base, field, n=8):
        return int.from_bytes(read(base + offsets_by_field[field], n), "little")

    names = {
        int(addr, 16): name
        for addr, name in re.findall(r"^([a-f0-9]{16}) [tTsS] (\S+)$", nm, re.MULTILINE)
    }
    keys = sorted(names)

    def fn(value):
        addr = ptr(value)
        idx = bisect.bisect_right(keys, addr) - 1
        if idx < 0 or addr - keys[idx] > 65536:
            return None
        return names[keys[idx]] + "+" + hex(addr - keys[idx])

    proc = ptr(word("initproc", 8))
    if not proc:
        return {"pid": None}
    require(integer(proc, "p_pid", 4) == 1, "unexpected PID")

    def window_frames(task, th):
        # The stopped vCPU need not have WindowServer's TTBR0. Walk only
        # resident 16K stack pages and retain return PCs, never stack data.
        vm = ptr(integer(task, "map"))
        pm = ptr(integer(vm, "pmap"))
        root = integer(pm, "ttep")
        upcb = ptr(integer(th, "machine_upcb"))
        slide = integer(task, "task_shared_region_slide", 4)
        if not upcb or not root:
            return {}

        def pair(addr):
            base = root
            for shift in (36, 25, 14):
                pte = int.from_bytes(physical(base + 8 * ((addr >> shift) & 2047), 8), "little")
                if pte & 3 != 3:
                    return None
                base = pte & 0xFFFFFFFFC000
            return physical(base + (addr & 16383), 16)

        def canon(pc):
            pc &= (1 << 47) - 1
            return hex(pc - slide if 0x180000000 + slide <= pc < 0x400000000 else pc)

        frames = [canon(integer(upcb, "ss_64_pc")), canon(integer(upcb, "ss_64_lr") - 4)]
        fp = integer(upcb, "ss_64_fp")
        stop = "end"
        while fp % 16 == 0 and 0x100000000 <= fp < 1 << 47 and len(frames) < 36:
            frame = pair(fp)
            if not frame:
                stop = "not resident"
                break
            prev = int.from_bytes(frame[:8], "little")
            ra = int.from_bytes(frame[8:], "little")
            if ra:
                frames.append(canon(ra - 4))
            if prev <= fp:
                break
            fp = prev
        return {"shared_slide": hex(slide), "stack": frames, "stop": stop}

    def process(proc):
        name = (
            read(proc + offsets_by_field["p_comm"], 16)
            .split(b"\0", 1)[0]
            .decode("ascii", "replace")
        )
        task = proc + word("proc_struct_size", 8)
        count = integer(task, "thread_count", 4)
        require(count <= 1024, "bad thread count")
        node = ptr(integer(task, "threads"))
        result = {
            "pid": integer(proc, "p_pid", 4),
            "name": name,
            "thread_count": count,
            "threads": [],
        }
        for i in range(min(count, 16)):
            if node == task + offsets_by_field["threads"]:
                break
            # queue_iterate uses an object pointer followed by object->field.next.
            th = node
            node = ptr(integer(th, "task_threads"))
            t = {
                "id": integer(th, "thread_id"),
                "state": integer(th, "state", 4),
                "block_hint": integer(th, "block_hint", 2),
                "continuation": fn(integer(th, "continuation")),
            }
            require(0 < t["id"] < 1 << 48 and t["state"], "invalid thread reading")
            crash = re.search(rb"panic\(cpu (\d+).*?initproc (?:failed|exited)", panic_log)
            stopped = re.search(rb"Panicked thread:[^\n]*tid: (\d+)", panic_log)
            if crash and stopped and t["id"] == int(stopped[1]) and result["pid"] == 1:
                user = ptr(integer(th, "machine_upcb"))
                slide = integer(task, "task_shared_region_slide", 4)
                info = {k: hex(integer(user, "ss_64_" + k)) for k in ("pc", "lr", "far", "esr")}
                info["slide"] = hex(slide)
                t["fault"] = info
                pc = int(info["pc"], 16)
                cpu = int(crash[1])
                try:
                    if 0x100000000 <= pc < 0x400000000:
                        info["instruction"] = read(pc, 4, cpu).hex()
                    fp = integer(user, "ss_64_fp")
                    frames = []
                    while fp % 16 == 0 and 0x100000000 <= fp < 0x200000000 and len(frames) < 16:
                        pair = read(fp, 16, cpu)
                        frames.append(hex(int.from_bytes(pair[8:], "little") & 0xFFFFFFFFF))
                        prev = int.from_bytes(pair[:8], "little")
                        if prev <= fp:
                            break
                        fp = prev
                    info["user_returns"] = frames
                except RuntimeError:
                    info["user_memory_unavailable"] = True
            result["threads"].append(t)
            if name in ("WindowServer", "loginwindow") and physical and i < 4:
                t["user"] = window_frames(task, th)
            base = ptr(integer(th, "kernel_stack"))
            ctx = ptr(integer(th, "machine_kstackptr"))
            end = base + 16384
            t["resident_stack"] = bool(base and base <= ctx <= end - 96)
            if not t["resident_stack"]:
                continue
            frames = [fn(integer(ctx, "lr") - 4)]
            fp = ptr(integer(ctx, "fp"))
            for _ in range(32):
                if not base <= fp <= end - 16 or fp % 16:
                    break
                frame = read(fp, 16)
                frames.append(fn(int.from_bytes(frame[8:], "little") - 4))
                parent = ptr(int.from_bytes(frame[:8], "little"))
                if parent <= fp:
                    break
                fp = parent
            t["frames"] = [f for f in frames if f]
        if count <= 16:
            require(
                len(result["threads"]) == count and node == task + offsets_by_field["threads"],
                "invalid task thread chain",
            )
        return result

    init = process(proc)
    # Inspect only startup services on the disposable VM, never host processes.
    if not panic_log:
        nextp = ptr(word("allproc", 8))
        helpers = []
        services = {}
        for _ in range(512):
            if not nextp:
                break
            label = read(nextp + offsets_by_field["p_comm"], 16).split(b"\0", 1)[0]
            if label in (
                b"WindowServer",
                b"loginwindow",
                b"Setup Assistant",
                b"SetupAssistant",
                b"SecurityAgent",
                b"coreauthd",
                b"clocksyncd",
                b"Finder",
                b"Dock",
                b"configd",
                b"securityd",
                b"opendirectoryd",
                b"logd",
                b"notifyd",
                b"launchd",
            ):
                services[label.decode("ascii")] = integer(nextp, "p_pid", 4)
            if label == b"WindowServer":
                init["window_server"] = process(nextp)
            if label == b"loginwindow" and physical:
                init["login_window"] = process(nextp)
            if label in (b"apfs_boot_util", b"mount", b"fsck_apfs"):
                helpers.append(process(nextp))
            nextp = ptr(integer(nextp, "p_list_le_next"))
        init["mount_helpers"] = helpers
        init["sampled_services"] = services
        init["process_list_complete"] = not nextp
    return init
