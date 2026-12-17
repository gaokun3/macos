"""Observe the p12 GIC lines spanning one unprivileged offscreen workload."""

import argparse
import io
import json
import os
import subprocess as sp
from contextlib import redirect_stdout

from d30 import digest, require
from probe import BIN, GUARD, ssh, test
from stack import R

IRQ = r"""
from pathlib import Path
import json, re, struct
root = Path('/sys/firmware/devicetree/base/soc@0')
lines = {}
def ints(node, prop):
    data = (root/node/prop).read_bytes()
    return list(struct.unpack('>%dI' % (len(data)//4), data))
for node,names in [('gpu@3d00000',['gpu-irq']), ('gmu@3d6a000',['hfi','gmu']),
                   ('iommu@3da0000',['arm-smmu global fault']*2+['arm-smmu-context-fault']*2)]:
    if node.startswith('iommu') and ints(node,'#global-interrupts') != [2]:
        raise RuntimeError('unexpected SMMU layout')
    data = ints(node,'interrupts')
    for i,name in enumerate(names):
        kind, spi, trigger = data[i*3:i*3+3]
        if kind or trigger != 4 or spi+32 in lines: raise RuntimeError('unexpected IRQ specifier')
        lines[spi+32] = name
rows = Path('/proc/interrupts').read_text().splitlines()
ncpu = len(rows[0].split())
hits = {}
for row in rows[1:]:
    m = re.search(r'GICv3\s+(\d+)\s+Level\s+(.+)',row)
    if not m: continue
    line = int(m[1])
    if line not in lines: continue
    if line in hits or lines[line] != m[2].strip(): raise RuntimeError('incorrect IRQ consumer')
    hits[line] = sum(map(int,row.split()[1:ncpu+1]))
if set(hits) != set(lines): raise RuntimeError('missing IRQ')
print(json.dumps([Path('/proc/sys/kernel/random/boot_id').read_text().strip(), lines, hits]))
"""


def snapshot(ip):
    return json.loads(
        sp.check_output(
            ssh(ip) + [GUARD + "python3 -I -"], input=IRQ.encode(), timeout=20
        )
    )


def run(ip):
    boot, lines, before = snapshot(ip)
    require(
        list(map(int, lines)) == [332, 336, 337, 704, 705, 712, 713],
        "unexpected routes",
    )
    log = io.StringIO()
    with redirect_stdout(log):
        test(ip, panel=True)
    print(log.getvalue(), end="")
    post, names, after = snapshot(ip)
    require(boot == post and names == lines, "boot or interrupt mapping changed")
    delta = {n: after[n] - before[n] for n in lines}
    print(delta)
    require(delta["332"] > 0 and all(v >= 0 for v in delta.values()), "no GPU activity")
    require(not any(delta[n] for n in ("704", "705", "712", "713")), "GPU SMMU fault")
    record = {
        "scope": "Linux p12, CPU totals over the interval. Includes other DRM clients. No XNU IRQs.",
        "lines": lines,
        "before": before,
        "after": after,
        "delta": delta,
        "same_boot": True,
        "probe": digest(BIN),
        "output": log.getvalue().strip().splitlines(),
    }
    path = R / ".local/p12-irq.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(record, indent=2) + "\n")


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ip")
    run(parser.parse_args().ip)
