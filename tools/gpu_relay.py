"""One isolated HVF -> p12 MSM -> HVF readback. No arbitrary device work."""

import base64
import hashlib
import re
import socket
import struct
import subprocess as sp
import time

import scratch
from d30 import require
from probe import GUARD, ssh

WORDS = 453
GUARD_WORD = 0xA55A5AA5
PAGE = 4096
OFFSET = 0xC000
SIZE = WORDS * 4


def sha(data):
    return hashlib.sha256(data).hexdigest()


def expected(rgb):
    # Independently compute the source and clockwise-rotated page. This
    # reference is never sent to the guest. Only DRM readback goes back.
    out = [GUARD_WORD] * 1024
    for i in range(64):
        value = (0xFF304080 + 0x10101 * i) ^ rgb
        out[64 + i] = value
        out[256 + (i % 8) * 8 + 7 - i // 8] = value
    return struct.pack("<1024I", *out)


def execute(ip, program, rgb):
    binary = scratch.RELAY_BIN.read_bytes()
    require(len(program) == SIZE and 0 < rgb <= 0xFFFFFF, "bad challenge length or tag")
    command = (
        GUARD
        + """
test "$(findmnt -T /tmp -no FSTYPE)" = tmpfs
test -r /dev/dri/renderD128 && test -w /dev/dri/renderD128
test -z "$(lsblk -ndo MOUNTPOINTS /dev/nvme0n1p5)"
boot=$(cat /proc/sys/kernel/random/boot_id)
umask 077
work=$(mktemp -d /tmp/gk-roundtrip.XXXXXXXX)
trap 'rm -rf -- "$work"' EXIT
ulimit -c 0
cd "$work"
dd iflag=fullblock bs=BIN_SIZE count=1 status=none of=helper
printf '%s  helper\\n' 'BIN_HASH' | sha256sum -c --status -
chmod 700 helper
timeout -k 2 10 ./helper
test "$boot" = "$(cat /proc/sys/kernel/random/boot_id)"
test -z "$(lsblk -ndo MOUNTPOINTS /dev/nvme0n1p5)"
""".replace("BIN_SIZE", str(len(binary))).replace("BIN_HASH", sha(binary))
    )
    res = sp.run(
        ssh(ip) + [command],
        check=True,
        input=binary + struct.pack("<I", rgb) + program,
        stdout=sp.PIPE,
        timeout=22,
    )
    require(len(res.stdout) > PAGE, "missing MSM readback")
    log = res.stdout[:-PAGE].decode("ascii")
    output = res.stdout[-PAGE:]
    require(
        f"verified XNU program words=453 rgb={rgb:06x}" in log
        and "PASS A690 PM4" in log
        and "wait=ok src_errors=0 dst_errors=0 guard_errors=0" in log,
        "missing Linux submission evidence",
    )
    require(output == expected(rgb), "independent host page mismatch")
    print(log, end="", flush=True)
    return output, log.splitlines(), sha(binary)


def exercise(qmp, channel, kernel, work, ip, deadline):
    nm = sp.check_output(
        ["/opt/homebrew/opt/llvm/bin/llvm-nm", "--defined-only", kernel], text=True
    )
    addr = int(
        re.search(r"^([a-f0-9]+) . _gaokun_relay_state$", nm, re.MULTILINE)[1], 16
    )
    nodes = qmp.do("qom-list", path="/machine/unattached")
    gic = [n["name"] for n in nodes if n["type"] == "child<hvf-arm-gicv3>"]
    require(len(gic) == 1, "expected one HVF GIC")

    def status():
        tmp = work / "relay.tmp"
        try:
            qmp.do("memsave", val=addr, size=40, filename=str(tmp), **{"cpu-index": 0})
            return struct.unpack("<10I", tmp.read_bytes())
        finally:
            tmp.unlink(missing_ok=True)

    def until(want):
        while time.monotonic() < deadline:
            state = status()
            require(state[0] < 10, f"XNU relay refused: {state}")
            if state[0] == want:
                return state
            time.sleep(0.02)
        raise TimeoutError(f"guest completion missing: {status()}")

    ready = until(1)
    pa = ready[1] | ready[2] << 32
    rgb = ready[3]
    require(
        0x40000000 <= pa <= 0xC0000000 - 0x20000
        and not (pa & 0x3FFF)
        and 0 < rgb <= 0xFFFFFF
        and ready[4] == SIZE
        and not any(ready[5:]),
        "inconsistent guest request",
    )
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(3)
        s.connect(str(channel))
        with s.makefile("rwb", buffering=0) as ct:

            def command(msg):
                ct.write(msg.encode() + b"\n")
                reply = ct.readline(8192).strip()
                require(
                    reply == b"OK" or reply.startswith(b"OK "), "QTest transport failed"
                )
                return reply[3:]

            def read(at, n):
                data = base64.b64decode(command(f"b64read {at:#x} {n}"), validate=True)
                require(len(data) == n, "short guest RAM read")
                return data

            program = read(pa, SIZE)
            guard = struct.pack("<I", GUARD_WORD) * 1024
            require(
                read(pa + OFFSET, PAGE) == guard, "guest page not freshly initialized"
            )
            require(
                time.monotonic() + 23 < deadline, "insufficient offscreen test budget"
            )
            page, log, helper = execute(ip, program, rgb)
            require(
                ready == status()
                and read(pa, SIZE) == program
                and read(pa + OFFSET, PAGE) == guard,
                "guest changed while DRM owned work",
            )
            command(
                f"b64write {pa + OFFSET:#x} {PAGE} " + base64.b64encode(page).decode()
            )
            require(read(pa + OFFSET, PAGE) == page, "guest memory transfer failed")
            pin = f"set_irq_in /machine/unattached/{gic[0]} unnamed-gpio-in 160"
            command(pin + " 1")
            try:
                done = until(2)
            finally:
                command(pin + " 0")
    first = struct.unpack_from("<I", page, 1024)[0]
    require(
        ready[1:5] == done[1:5] and done[5:] == (1, 0, 0, 0, first),
        "XNU page check failed",
    )
    print(
        f"PASS guest verified MSM response tag={rgb:06x} first={first:08x}", flush=True
    )
    return {
        "scope": "HVF XNU encoded and checked. Linux MSM ran one A690 program. QTest copied the page and asserted a virtual SPI.",
        "rgb": f"{rgb:06x}",
        "program_bytes": len(program),
        "program_sha256": sha(program),
        "helper_sha256": helper,
        "linux": log,
        "page_sha256": sha(page),
        "returned_bytes": len(page),
        "xnu_irq": done[5],
        "xnu_mismatches": list(done[6:9]),
        "first_rotated_pixel": f"{first:08x}",
    }
