"""Read the running Gaokun3 GPU device tree and only the associated cmd-db rows."""

import argparse
import getpass
import json
import os
import shlex
import subprocess as sp

from probe import GUARD, ssh
from stack import R

TREE = r"""
from pathlib import Path
import json,struct
dt=Path('/sys/firmware/devicetree/base')
def ints(p):
    b=p.read_bytes()
    return list(struct.unpack('>'+str(len(b)//4)+'I', b))
def read(node):
    out={}
    for k in ['compatible','reg-names','interrupt-names','power-domain-names','interconnect-names','clock-names','firmware-name']:
        if (node/k).exists():out[k]=(node/k).read_bytes().rstrip(b'\x00').decode().split('\x00')
    for k in ['reg','interrupts','iommus','phandle','clocks','qcom,drv-id','qcom,tcs-config','qcom,tcs-offset','power-domains','interconnects','memory-region','qcom,gmu']:
        if (node/k).exists():out[k]=ints(node/k)
    if (node/'opp-table').exists():
        out['opp']=[]
        for pt in sorted((node/'opp-table').glob('opp-*')):
            if (pt/'status').exists() and (pt/'status').read_bytes().startswith(b'disabled'):continue
            out['opp'].append([int.from_bytes((pt/k).read_bytes(),'big') if (pt/k).exists() else 0 for k in ['opp-hz','opp-level','opp-peak-kBps','qcom,opp-acd-level']])
        out['opp'].sort()
    out['dma_coherent']=(node/'dma-coherent').exists()
    return out
paths=['soc@0/'+x for x in ('gpu@3d00000','gpu@3d00000/zap-shader','gmu@3d6a000','clock-controller@3d90000','iommu@3da0000','rsc@18200000')]+['reserved-memory/gpu-mem@8bf00000','reserved-memory/cmd-db-region@80860000']
out={k:read(dt/k) for k in paths}
out['freq_hz']=list(map(int,Path('/sys/class/devfreq/3d00000.gpu/available_frequencies').read_text().strip().split()))
out['kernel']=Path('/proc/sys/kernel/osrelease').read_text().strip()
print(json.dumps(out))
"""
SELECT = r"""import json,re
out={}
for line in open('/sys/kernel/debug/cmd-db'):
    m=re.search(r'0x([a-fA-F0-9]+):\s+(cx\.lvl|mx\.lvl|gmxc\.lvl|gfx\.lvl|SH0|MC0|ACV|CN0)\s+\[([0-9a-fA-F ]*)\]', line)
    if m:
        name=m[2]
        if name in out:raise RuntimeError('ambiguous entry')
        out[name]={'address':int(m[1],16),'aux_hex':bytes.fromhex(m[3]).hex()}
if not {'cx.lvl','mx.lvl','gfx.lvl','ACV','SH0','MC0','CN0'}.issubset(out):raise SystemExit('incomplete cmd-db selection: '+str(sorted(out)))
print(json.dumps(out))
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("ip")
    a = ap.parse_args()
    os.umask(0o077)
    snapshot = json.loads(
        sp.check_output(ssh(a.ip) + [GUARD + "python3 -I -"], input=TREE.encode(), timeout=30)
    )
    db = GUARD + shlex.join(["sudo", "-S", "-p", "", "--", "/usr/bin/python3", "-I", "-c", SELECT])
    snapshot["cmd_db"] = json.loads(
        sp.check_output(
            ssh(a.ip) + [db], input=(getpass.getpass("Ubuntu sudo: ") + "\n").encode(), timeout=30
        )
    )
    out = R / "board/a690-live.json"
    if out.exists() and json.loads(out.read_text()) != snapshot:
        raise SystemExit("board data changed: check GMxC and power configuration")
    out.write_text(json.dumps(snapshot, indent=2, sort_keys=True) + "\n")
    print("Read only", out)


if __name__ == "__main__":
    main()
